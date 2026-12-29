#!/usr/bin/env python3
"""Host tests of sheng's low-power deep sleep port (adapted from OPPO Pad Mini's sleep tests):
RPMh sleep/wake TCS votes, sleep plan / PSCI OSI suspend mode, Gunyah watchdog guard,
UFS link hibernation, PSCI state-word parsing, and the ShengSleep.cpp integration tests.
No hardware or kernel dependency: UBSan on the host only."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PACKAGE = ROOT / 'kits/sheng' if (ROOT / 'kits/sheng').is_dir() else ROOT / 'package'
SAN = os.environ.get('SHENG_SLEEP_HOST_SANITIZER', 'address,undefined')

CPP_TESTS = [
    'sheng_sleep_votes_host.cpp',
    'sheng_sleep_plan_host.cpp',
    'sheng_sleep_guard_host.cpp',
    'sheng_ufs_park_host.cpp',
]
C_TESTS = ['sheng_sleep_states_host.c']

with tempfile.TemporaryDirectory() as tmp:
    for name in CPP_TESTS:
        exe = Path(tmp) / name[:-4]
        subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Wno-unused-function', '-O1', '-g',
                        '-fsanitize=' + SAN, '-I', str(PACKAGE), str(PACKAGE / 'tests' / name), '-o', str(exe)], check=True)
        res = subprocess.run([str(exe)], capture_output=True, text=True)
        sys.stderr.write(res.stderr)
        if res.returncode != 0:
            raise SystemExit('FAIL: ' + name)
        print(name + ': ' + res.stdout.strip())
    for name in C_TESTS:
        exe = Path(tmp) / name[:-2]
        subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-O1', '-g',
                        '-fsanitize=' + SAN, str(PACKAGE / 'tests' / name), '-o', str(exe)], check=True)
        res = subprocess.run([str(exe)], capture_output=True, text=True)
        sys.stderr.write(res.stderr)
        if res.returncode != 0:
            raise SystemExit('FAIL: ' + name)
        print(name + ': ' + res.stdout.strip())

# Source-level wiring checks: the pieces must actually be used by ShengSleep.cpp and the build.
sleep_src = (PACKAGE / 'ShengSleep.cpp').read_text()
for marker in ('gSuspendMode.enter', 'sheng_rpmh_sleep_votes_prepare', 'sheng_rpmh_sleep_votes_write',
               'sheng_rpmh_sleep_votes_drop', 'sheng_ufs_park(kShengUfsParkAll', 'sheng_ufs_unpark()',
               'armcpu_sleep_register_wait(deepWait)', 'armcpu_sleep_psci_control(1, safePsciState(gStates[gDepth]))',
               'sheng_sleep_sanitize_states(parsed)', 'sheng_sleep_state_forbidden(psciArg)', 'safePsciState('):
    if marker not in sleep_src:
        raise SystemExit('FAIL: ShengSleep.cpp missing %r' % marker)
builder = (ROOT / 'scripts/build-gop-legacy-display-27.py').read_text()
for marker in ('ShengSleepRpmh.cpp', 'ShengUfsPark.cpp', 'ShengSleepVotes.h', 'ShengSleepPlan.h'):
    if marker not in builder:
        raise SystemExit('FAIL: build-gop-legacy-display-27.py missing %r' % marker)
series = (ROOT / 'patches/xnu-12377/series').read_text()
if 'sheng-sleep-late-clients.patch' not in series:
    raise SystemExit('FAIL: sheng-sleep-late-clients.patch missing from series')
armcpu_patch = ROOT / 'patches/armcpu/sheng-sleep-deep-wait.patch'
if not armcpu_patch.exists():
    raise SystemExit('FAIL: ArmCpu deep-wait patch missing')
armcpu_patch_src = armcpu_patch.read_text()
for marker in ('armcpu_sleep_register_poll', 'armcpu_sleep_register_wait', 'armcpu_sleep_wake_after',
               'gSleepBoardPoll', 'gSleepBoardWait', 'boardWait ()',
               '(deepState != 0 || boardWait != nullptr) && gSleepDeep != nullptr',
               'cleanToMemory (gSleepDeep, sizeof (*gSleepDeep));'):
    if marker not in armcpu_patch_src:
        raise SystemExit('FAIL: ArmCpu deep-wait patch missing %r' % marker)
# Until display cold-save is ported, MMCX must stay powered: keep mmcx.lvl out of the sleep rail table.
rpmh_src = (PACKAGE / 'ShengSleepRpmh.cpp').read_text()
rails = rpmh_src.split('kRailResources[] = {', 1)[1].split('};', 1)[0]
if '"mmcx.lvl"' in rails:
    raise SystemExit('FAIL: mmcx.lvl must be excluded from kRailResources until display cold-save is ported')
# UFS park GCC offsets must be SM8550 (gcc-sm8550.c), not OPPO SM8845P (gcc-alor.c):
# SM8550 AHB = 0x024, while 0x028 is tx_symbol_0_clk; OPPO used AHB = 0x028 and unipro 0x06c.
ufs_src = (PACKAGE / 'ShengUfsParkProto.h').read_text()
branches = ufs_src.split('kBranches[] = {', 1)[1].split('};', 1)[0]
for marker in ('0x068', '0x064', '0x0cc', '0x0e0', '0x028', '0x054', '0x074', '0x0b0', '0x0e4', '0x024'):
    if marker not in branches:
        raise SystemExit('FAIL: ShengUfsParkProto.h kBranches missing SM8550 offset %s' % marker)
for stale in ('0x06c', '0x030', '0x0d8', '0x0ec', '0x058', '0x07c', '0x0bc', '0x0f0'):
    if stale in branches:
        raise SystemExit('FAIL: ShengUfsParkProto.h kBranches still has OPPO SM8845P offset %s' % stale)
# The observable entry points for staged C4 -> CL5 -> SS3 power testing must exist.
diag_src = (PACKAGE / 'BootDiagExport.c').read_text()
for marker in ('sheng_sleep_format_status', 'SYSCTL_NODE(_kern, OID_AUTO, sheng',
               'SYSCTL_PROC(_kern_sheng, OID_AUTO, sleep_status', '[sleep deep]'):
    if marker not in diag_src:
        raise SystemExit('FAIL: BootDiagExport.c missing %r' % marker)
# The writable sysctl must refuse the forbidden cluster state, and the deep-sleep log must expose blocks.
for marker in ('if ((uint32_t)value == 0x41000044u) return EINVAL;', 'blocked=%d'):
    if marker not in diag_src:
        raise SystemExit('FAIL: BootDiagExport.c missing forbidden-state sysctl guard: %r' % marker)
# The DTB idle-states extractor and the staged stress driver must pass their own self-tests.
for script in ('sheng-sleep-dtb-states.py', 'sheng-sleep-stress.py'):
    res = subprocess.run([sys.executable, str(ROOT / 'scripts' / script), '--selftest'],
                         capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit('FAIL: %s --selftest: %s' % (script, res.stderr.strip()))

env = dict(os.environ, SHENG_SLEEP_HOST_SANITIZER=SAN)
subprocess.run([sys.executable, str(ROOT / 'scripts/check-sheng-sleep-host.py')], check=True, env=env)
print('PASS: sheng deep sleep host tests')
