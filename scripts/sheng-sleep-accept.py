#!/usr/bin/env python3
"""P2-8: measurable deep-sleep acceptance for sheng, matching onepluspad-2pro-macos's metrics.

Collects the board's own sysctls (kern.sheng.sleep_status, kern.sheng.sleep_wake) and optional
battery readings over a sleep window, then reports:
  - deep sleep / RPMh votes written, waits, refusals, last PSCI error
  - total sleeps, total slept time, deep-sleep share of the window
  - overnight battery drain % (and projected % / 8 h), to compare with op2pro's ~2 % / night

Usage on the tablet:
    python3 sheng-sleep-accept.py --hours 8 --out /tmp/sheng-sleep-accept.json
    python3 sheng-sleep-accept.py --selftest        # host validation, no device required
"""
import argparse
import json
import re
import subprocess
import sys
import time
from pathlib import Path


def parse_fields(text):
    """Parse the board's 'key=value' status lines into a flat dict."""
    out = {}
    for token in re.split(r'[;\s]+', text.strip()):
        if '=' in token:
            k, v = token.split('=', 1)
            out[k] = v
    return out


def summarize(status_lines, wake_lines, start_pct=None, end_pct=None, window_s=0.0):
    """Derive the acceptance metrics from sampled sysctl lines and battery percentages."""
    status = [parse_fields(line) for line in status_lines]
    wake = [parse_fields(line) for line in wake_lines]
    last_status = status[-1] if status else {}
    last_wake = wake[-1] if wake else {}
    sleeps = max((int(s.get('sleeps', 0)) for s in wake), default=0)
    slept_ms = sum(int(w.get('slept', '0 ms').split()[0]) for w in wake if 'slept' in w)
    refused = max((int(s.get('refused', 0)) for s in status), default=0)
    votes = max((int(s.get('votes', 0)) for s in status), default=0)
    waits = max((int(s.get('waits', 0)) for s in status), default=0)
    depth = max((int(s.get('depth', '0/0').split('/')[0]) for s in status), default=0)
    drain = None if start_pct is None or end_pct is None else round(start_pct - end_pct, 2)
    projected = None if drain is None or window_s <= 0 else round(drain * 28800.0 / window_s, 2)
    share = None if window_s <= 0 else round(min(1.0, slept_ms / 1000.0 / window_s), 4)
    return {
        'stage': last_status.get('stage'),
        'ready': last_status.get('ready'),
        'max_depth_seen': depth,
        'rpmh_votes': votes,
        'deep_waits': waits,
        'refusals': refused,
        'last_status': last_status,
        'last_wake': last_wake,
        'sleep_count': sleeps,
        'slept_ms': slept_ms,
        'window_s': round(window_s, 1),
        'deep_sleep_share': share,
        'start_battery_pct': start_pct,
        'end_battery_pct': end_pct,
        'drain_pct': drain,
        'projected_8h_drain_pct': projected,
        'pass': bool(
            last_status.get('stage') == '2'
            and votes > 0
            and refused == 0
            and (share is None or share >= 0.90)
            and (projected is None or projected <= 5.0)
        ),
    }


def selftest():
    status = [
        'stage=2 ready=1 depth=3/3 psci=0x40000004 votes=24 waits=8 refused=0 last_err=0 cut=0 mode=0; ready=1 votes=24 tcs=0/1 wake=2/3 boot=6 withdrawn=18 xo=1 snap=0/0',
    ]
    wake = [
        'want=1f attached=1f armed=1f poll=10000 ms pdc=97/95/778 intids=609/607/810 wake=lid slept=28800000 ms alarm=0 max=0 sleeps=1',
    ]
    r = summarize(status, wake, 100.0, 97.8, 29000.0)
    assert r['stage'] == '2' and r['max_depth_seen'] == 3 and r['rpmh_votes'] == 24
    assert r['slept_ms'] == 28800000 and r['deep_sleep_share'] == 0.9931
    assert r['drain_pct'] == 2.2 and r['projected_8h_drain_pct'] == 2.18
    assert r['pass'] is True
    bad = summarize(['stage=2 votes=0 refused=1 depth=1/1'], ['slept=0 ms'], 100.0, 92.0, 3600.0)
    assert bad['pass'] is False
    print('sheng-sleep-accept: selftest PASS')
    return 0


def sysctl_str(name):
    try:
        return subprocess.check_output(['sysctl', '-n', name], text=True, stderr=subprocess.DEVNULL).strip()
    except Exception:
        return ''


def battery_pct():
    text = sysctl_str('kern.sheng.battery_pct')
    if text:
        try:
            return float(text.split()[0])
        except ValueError:
            pass
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--hours', type=float, default=8.0)
    ap.add_argument('--interval', type=float, default=60.0)
    ap.add_argument('--out', type=str)
    ap.add_argument('--selftest', action='store_true')
    args = ap.parse_args()
    if args.selftest:
        return selftest()
    start = time.time()
    start_pct = battery_pct()
    status_lines, wake_lines = [], []
    print('sheng sleep acceptance: sampling for %.1f h (Ctrl-C to stop early)' % args.hours)
    try:
        while time.time() - start < args.hours * 3600.0:
            s, w = sysctl_str('kern.sheng.sleep_status'), sysctl_str('kern.sheng.sleep_wake')
            if s:
                status_lines.append(s)
            if w:
                wake_lines.append(w)
            if not status_lines:
                print('kern.sheng.sleep_status unavailable: is platform-sleep=1 enabled?', file=sys.stderr)
                return 2
            time.sleep(args.interval)
    except KeyboardInterrupt:
        pass
    end_pct = battery_pct()
    result = summarize(status_lines, wake_lines, start_pct, end_pct, time.time() - start)
    text = json.dumps(result, indent=2, ensure_ascii=False)
    print(text)
    if args.out:
        Path(args.out).write_text(text + '\n', encoding='utf-8')
    return 0 if result['pass'] else 1


if __name__ == '__main__':
    sys.exit(main())
