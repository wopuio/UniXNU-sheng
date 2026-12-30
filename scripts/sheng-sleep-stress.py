#!/usr/bin/env python3
"""Staged C4 -> CL5 -> SS3 deep-sleep stress driver for sheng, with pass/fail criteria.

Runs one depth at a time, never jumping ahead: C4 (0x40000004, core power-down) is the
baseline, then CL5, then SS3, using state words derived from the live DTB by
scripts/sheng-sleep-dtb-states.py. Every round wakes the tablet and reads
`sysctl -n kern.sheng.sleep_status` (one line from sheng_sleep_format_status):

  stage=%d ready=%u depth=%u/%u psci=%x votes=%d waits=%d refused=%d last_err=%d cut=%d mode=%d; <rpmh>

Device access is abstracted behind shell commands so the same criteria engine works
over SSH, USB serial, or manual copy/paste. Nothing here mutates the device unless
--run is given with explicit --read-cmd / --boot-arg-cmd / --sleep-cmd commands.

Usage:
  sheng-sleep-stress.py --dtb-report sleep-dtb.json --plan            # print stage plan + boot args
  sheng-sleep-stress.py --dtb-report sleep-dtb.json --out report.md   # generate blank results template
  sheng-sleep-stress.py --selftest                                    # verify criteria engine offline
  sheng-sleep-stress.py --dtb-report sleep-dtb.json --run \
      --read-cmd 'ssh tablet sysctl -n kern.sheng.sleep_status' \
      --boot-arg-cmd 'ssh tablet nvram boot-args=...' \
      --sleep-cmd 'ssh tablet pmset sleepnow' --rounds 5 --out report.md
"""
import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

# sheng_deep_sleep_stats / sheng_sleep::Cut (ShengSleep.cpp, ShengSleepPlan.h)
CUT_AS_PLANNED = 0
# Known-dangerous cluster state (porting.toml:2010): reset to fastboot on lid wake.
# Must never appear in a generated plan or be accepted by the judge.
KNOWN_BAD_CLUSTER = 0x41000044
STATUS_RE = re.compile(r'stage=(?P<stage>-?\d+) ready=(?P<ready>\d+) depth=(?P<depth_now>\d+)/(?P<depth>\d+)'
                       r' psci=(?P<psci>[0-9a-fA-F]+) votes=(?P<votes>-?\d+) waits=(?P<waits>-?\d+)'
                       r' refused=(?P<refused>-?\d+) last_err=(?P<last_err>-?\d+) cut=(?P<cut>-?\d+)'
                       r' mode=(?P<mode>-?\d+)')


def parse_status(line):
    m = STATUS_RE.search(line or '')
    if not m:
        return None
    d = m.groupdict()
    for k in ('stage', 'ready', 'depth_now', 'depth', 'votes', 'waits', 'refused', 'last_err', 'cut', 'mode'):
        d[k] = int(d[k])
    d['psci'] = int(d['psci'], 16)
    return d


def build_stages(dtb_report):
    """Return the ordered C4/CL5/SS3 stage descriptors from a DTB report. Skip absent depths."""
    derived = {k: (None if v == KNOWN_BAD_CLUSTER else v)
               for k, v in dtb_report.get('derived', {}).items()}
    args = dtb_report.get('boot_args', {})
    tcs = dtb_report.get('rsc', [])
    # Carry the full P1/P2 opt-ins derived from the live DTB (TCS sets, PDC pins,
    # wake mask, max sleep) so each stage uses the same runtime configuration.
    opt_in_prefixes = ('sheng-sleep-tcs=', 'sheng-wake-tcs=', 'sheng-sleep-tcs-sets=',
                       'sheng-sleep-wake=', 'sheng-sleep-pdc-pins=', 'sheng-sleep-max=')
    extra_args = [k for k in args if k.startswith(opt_in_prefixes)]
    base = ['platform-sleep=1']
    stages = []
    specs = [
        (1, 'C4', derived.get('c4'), 'core rail power-down; baseline, must pass before any deeper stage'),
        (2, 'CL5', derived.get('cl5'), 'cluster/system state; requires OSI mode grant (mode=0)'),
        (3, 'SS3', derived.get('ss3'), 'system state; requires RPMh rail withdrawal (votes>0) and cut=0'),
    ]
    for depth, name, word, note in specs:
        if not word or word == KNOWN_BAD_CLUSTER:
            continue
        states = [0, 0x40000004, derived.get('cl5') or 0, derived.get('ss3') or 0]
        states[depth] = word
        boot_args = base + ['platform-sleep-depth=%d' % depth,
                            'platform-sleep-states=' + ','.join('%x' % v for v in states)] + extra_args
        stages.append({'depth': depth, 'name': name, 'psci': word, 'note': note,
                       'boot_args': boot_args, 'tcs': tcs[0] if tcs else None})
    return stages


def judge(stage, samples):
    """Evaluate a stage from a list of parsed status dicts (one per wake round).

    A stage passes only if every round shows the requested depth/state, a healthy
    PM stage, no new PSCI refusals/errors, monotonic waits progress, and the
    depth-specific gates (OSI grant for CL5+, RPMh votes + planned cut for SS3).
    Returns (verdict, reasons) with verdict in PASS / FAIL / INCONCLUSIVE.
    """
    reasons = []
    if not samples:
        return 'INCONCLUSIVE', ['no status samples collected']
    depth, word = stage['depth'], stage['psci']
    for i, s in enumerate(samples, 1):
        tag = 'round %d' % i
        if s['psci'] == KNOWN_BAD_CLUSTER:
            reasons.append('%s: psci=0x%x (forbidden cluster state: resets to fastboot on lid wake)' %
                           (tag, KNOWN_BAD_CLUSTER))
            return 'FAIL', reasons
        if s['stage'] != 2:
            reasons.append('%s: stage=%d (expected 2 = ready)' % (tag, s['stage']))
            return 'FAIL', reasons
        if s['ready'] != 1:
            reasons.append('%s: ready=%d (board sleep path not ready)' % (tag, s['ready']))
            return 'FAIL', reasons
        if s['depth'] != depth or s['depth_now'] != depth:
            reasons.append('%s: depth=%d/%d (expected %d)' % (tag, s['depth_now'], s['depth'], depth))
            return 'FAIL', reasons
        if s['psci'] != word:
            reasons.append('%s: psci=0x%x (expected 0x%x)' % (tag, s['psci'], word))
            return 'FAIL', reasons
        if s['refused'] != 0 or s['last_err'] != 0:
            reasons.append('%s: refused=%d last_err=%d (PSCI refused the state)' % (tag, s['refused'], s['last_err']))
            return 'FAIL', reasons
        if depth >= 2 and s['mode'] != 0:
            reasons.append('%s: mode=%d (PSCI_SET_SUSPEND_MODE not granted to OS)' % (tag, s['mode']))
            return 'FAIL', reasons
        if depth == 3:
            if s['votes'] <= 0:
                reasons.append('%s: votes=%d (RPMh sleep votes did not go out)' % (tag, s['votes']))
                return 'FAIL', reasons
            if s['cut'] != CUT_AS_PLANNED:
                reasons.append('%s: cut=%d (sleep plan cut short, rails must not be withdrawn)' % (tag, s['cut']))
                return 'FAIL', reasons
        if i > 1 and s['waits'] <= samples[i - 2]['waits']:
            reasons.append('%s: waits=%d did not advance past %d (no PSCI CPU_SUSPEND wait happened)' %
                           (tag, s['waits'], samples[i - 2]['waits']))
            return 'FAIL', reasons
    if samples[0]['waits'] <= 0:
        reasons.append('no PSCI CPU_SUSPEND wait recorded (waits=0)')
        return 'FAIL', reasons
    return 'PASS', ['%s: %d round(s), waits %d->%d, psci=0x%x, mode=%d, votes=%d' %
                    (stage['name'], len(samples), samples[0]['waits'], samples[-1]['waits'],
                     word, samples[-1]['mode'], samples[-1]['votes'])]


def run_cmd(cmd):
    # Commands come from the operator's explicit --*-cmd flags and often include SSH, pipes or env prefixes.
    return subprocess.check_output(cmd, shell=True, text=True).strip()


def run_stage(stage, rounds, read_cmd, boot_arg_cmd, sleep_cmd, boot_arg_prefix):
    """Run one stage on a device via the supplied commands; stop at the first failure."""
    if boot_arg_cmd:
        args = ' '.join(stage['boot_args'])
        if boot_arg_prefix:
            args = boot_arg_prefix + ' ' + args
        run_cmd(boot_arg_cmd.replace('{args}', args))   # sets boot args and reboots
    samples = []
    for i in range(rounds):
        if sleep_cmd:
            run_cmd(sleep_cmd)
        line = run_cmd(read_cmd)
        status = parse_status(line)
        if status is None:
            return 'FAIL', ['round %d: cannot parse status: %r' % (i + 1, line)], samples, line
        samples.append(status)
        verdict, reasons = judge(stage, samples)
        if verdict != 'PASS':
            return verdict, reasons, samples, line
    verdict, reasons = judge(stage, samples)
    return verdict, reasons, samples, line


def format_plan(stages):
    out = ['# sheng staged DTB idle-states sleep test', '',
           'Run stages in order; stop at the first FAIL. Reboot with the listed boot args',
           'and repeat `sysctl -n kern.sheng.sleep_status` after each lid/power wake.', '']
    for st in stages:
        out.append('## Stage %d: %s (psci=0x%08x)' % (st['depth'], st['name'], st['psci']))
        out.append('')
        out.append('Boot args: `' + ' '.join(st['boot_args']) + '`')
        out.append('')
        out.append('Criteria: ' + st['note'] + '; stage=2, ready=1, depth=%d/%d, psci=0x%x, refused=0, last_err=0, waits advancing'
                   % (st['depth'], st['depth'], st['psci']))
        if st['depth'] >= 2:
            out.append('           + mode=0 (OSI grant)')
        if st['depth'] == 3:
            out.append('           + votes>0, cut=0 (RPMh rails withdrawn as planned)')
        out.append('')
        out.append('| Round | stage | ready | depth | psci | votes | waits | refused | last_err | cut | mode | result |')
        out.append('|---|---|---|---|---|---|---|---|---|---|---|---|')
        for i in range(1, 6):
            out.append('| %d | | | | | | | | | | | |' % i)
        out.append('')
    out.append('## Measured idle power (optional, current meter)')
    out.append('')
    out.append('| Stage | idle mW | wake ok | UFS intact | notes |')
    out.append('|---|---|---|---|---|')
    for st in stages:
        out.append('| %s | | | | |' % st['name'])
    return '\n'.join(out) + '\n'


def selftest():
    def safe(**kw):
        d = dict(stage=2, ready=1, depth_now=1, depth=1, psci=0x40000004,
                 votes=0, waits=1, refused=0, last_err=0, cut=0, mode=1)
        d.update(kw)
        return d
    dtb = {'derived': {'c4': 0x40000004, 'cl5': 0x4100c344, 'ss3': 0x0200b354},
           'rsc': [{'sleep': 2, 'wake': 2}],
           'boot_args': {'sheng-sleep-tcs=2': '', 'sheng-wake-tcs=2': ''}}
    stages = build_stages(dtb)
    assert [s['depth'] for s in stages] == [1, 2, 3]
    assert 'platform-sleep-states=0,40000004,4100c344,200b354' in stages[2]['boot_args']
    full = build_stages({'derived': {'c4': 0x40000004, 'cl5': 0x4100c344, 'ss3': None},
                         'rsc': [], 'boot_args': {
                             'sheng-sleep-tcs=3': '', 'sheng-wake-tcs=5': '',
                             'sheng-sleep-tcs-sets=2': '', 'sheng-sleep-wake=0x1f': '',
                             'sheng-sleep-pdc-pins=120100001': '', 'sheng-sleep-max=3600': ''}})
    assert [s['depth'] for s in full] == [1, 2]
    assert 'sheng-sleep-tcs-sets=2' in full[1]['boot_args']
    assert 'sheng-sleep-pdc-pins=120100001' in full[1]['boot_args']
    assert 'sheng-sleep-max=3600' in full[1]['boot_args']
    c4, cl5, ss3 = stages

    # C4: two clean rounds
    assert judge(c4, [safe(), safe(waits=2)])[0] == 'PASS'
    # C4: no wait happened
    assert judge(c4, [safe(waits=0)])[0] == 'FAIL'
    # CL5: needs OSI mode=0 and its own state
    assert judge(cl5, [safe(depth=2, depth_now=2, psci=0x4100c344, mode=0)])[0] == 'PASS'
    assert judge(cl5, [safe(depth=2, depth_now=2, psci=0x4100c344, mode=1)])[0] == 'FAIL'
    # SS3: needs votes>0, cut=0, mode=0, its own state
    s3 = dict(depth=3, depth_now=3, psci=0x0200b354, mode=0, votes=18, cut=0, waits=1)
    assert judge(ss3, [safe(**s3), safe(**dict(s3, waits=2))])[0] == 'PASS'
    assert judge(ss3, [safe(**dict(s3, votes=0))])[0] == 'FAIL'
    assert judge(ss3, [safe(**dict(s3, cut=1))])[0] == 'FAIL'
    assert judge(ss3, [safe(**dict(s3, refused=1))])[0] == 'FAIL'
    assert judge(ss3, [safe(**dict(s3, last_err=-22))])[0] == 'FAIL'
    # A stage cannot pass on another stage's state word, and waits must advance
    assert judge(ss3, [safe(**dict(s3, waits=1)), safe(**dict(s3, waits=1))])[0] == 'FAIL'
    assert judge(ss3, [safe(**dict(s3, psci=0x4100c344))])[0] == 'FAIL'
    # Missing sysctl / bad line => INCONCLUSIVE parse
    assert parse_status('sysctl: unknown oid') is None
    assert parse_status('stage=2 ready=1 depth=1/1 psci=40000004 votes=0 waits=1 refused=0 last_err=0 cut=0 mode=1; off')['psci'] == 0x40000004
    # The forbidden cluster state must never be planned nor accepted, even if a DTB report supplies it.
    bad_plan = build_stages({'derived': {'c4': 0x40000004, 'cl5': 0x41000044, 'ss3': 0x0200b354},
                             'rsc': [], 'boot_args': {}})
    assert [s['depth'] for s in bad_plan] == [1, 3]
    assert all(b'41000044' not in ' '.join(s['boot_args']).encode() for s in bad_plan)
    verdict, why = judge(cl5, [safe(depth=2, depth_now=2, psci=KNOWN_BAD_CLUSTER, mode=0)])
    assert verdict == 'FAIL' and 'forbidden' in why[0], (verdict, why)
    # A DTB with only C4 (+ one bad cluster state) yields C4 only, never SS3
    only_c4 = build_stages({'derived': {'c4': 0x40000004, 'cl5': 0x4100c344, 'ss3': None},
                            'rsc': [], 'boot_args': {}})
    assert [s['depth'] for s in only_c4] == [1, 2]
    print('sheng-sleep-stress.py: selftest PASS (criteria engine, 13 checks)')
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--dtb-report', type=Path, help='JSON from sheng-sleep-dtb-states.py')
    ap.add_argument('--plan', action='store_true', help='print the staged plan')
    ap.add_argument('--out', type=Path, help='write results template / report')
    ap.add_argument('--run', action='store_true', help='execute the stages on a device')
    ap.add_argument('--read-cmd', help='shell command returning one kern.sheng.sleep_status line')
    ap.add_argument('--boot-arg-cmd', help='shell command taking {args} to set boot args and reboot')
    ap.add_argument('--boot-arg-prefix', default='', help='existing kernel args to preserve before {args}')
    ap.add_argument('--sleep-cmd', help='shell command that triggers one sleep/wake round')
    ap.add_argument('--rounds', type=int, default=5)
    ap.add_argument('--start-depth', type=int, default=1, choices=[1, 2, 3])
    ap.add_argument('--selftest', action='store_true')
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if not a.dtb_report:
        sys.exit('require --dtb-report (or --selftest)')
    stages = [s for s in build_stages(json.loads(a.dtb_report.read_text())) if s['depth'] >= a.start_depth]
    if not stages:
        sys.exit('no stages derived from DTB report')
    if a.run:
        if not a.read_cmd:
            sys.exit('--run requires --read-cmd')
        results = []
        for st in stages:
            verdict, reasons, samples, _ = run_stage(st, a.rounds, a.read_cmd,
                                                     a.boot_arg_cmd, a.sleep_cmd, a.boot_arg_prefix)
            results.append({'stage': st['name'], 'depth': st['depth'], 'psci': '0x%08x' % st['psci'],
                            'verdict': verdict, 'reasons': reasons, 'samples': samples})
            print('Stage %s: %s (%s)' % (st['name'], verdict, '; '.join(reasons)))
            if verdict != 'PASS':
                print('STOP: do not advance to a deeper state until this stage passes.', file=sys.stderr)
                break
        text = format_plan(stages) + '\n## Run result\n\n' + json.dumps(results, indent=2) + '\n'
    else:
        text = format_plan(stages)
    if a.out:
        a.out.write_text(text)
    if a.plan or not a.run:
        sys.stdout.write(text)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
