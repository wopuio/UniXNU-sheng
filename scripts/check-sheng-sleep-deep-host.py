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
    'sheng_rpmh_cache_host.cpp',
    'sheng_sleep_wake_host.cpp',
    'sheng_sleep_power_host.cpp',
    'sheng_sleep_idle_host.cpp',
]
C_TESTS = ['sheng_sleep_states_host.c']

with tempfile.TemporaryDirectory() as tmp:
    rpmh_obj = Path(tmp) / 'QcomRpmh.o'
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-O1', '-g',
                    '-fsanitize=' + SAN, '-I', str(PACKAGE), '-c', str(PACKAGE / 'QcomRpmh.c'),
                    '-o', str(rpmh_obj)], check=True)
    for name in CPP_TESTS:
        exe = Path(tmp) / name[:-4]
        cmd = ['c++', '-std=c++17', '-Wall', '-Wextra', '-Wno-unused-function', '-O1', '-g',
               '-fsanitize=' + SAN, '-I', str(PACKAGE), str(PACKAGE / 'tests' / name)]
        if name == 'sheng_rpmh_cache_host.cpp':
            cmd.append(str(rpmh_obj))
        cmd += ['-o', str(exe)]
        subprocess.run(cmd, check=True)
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

    # Compile the actual osfmk/arm64/sheng_sleep_time.c extracted from the XNU patch, against
    # minimal XNU stubs, so the time-compensation patch is behaviourally tested too.
    tp = (ROOT / 'patches/xnu-12377/sheng-sleep-time-compensation.patch').read_text().splitlines()
    start = next(i for i, l in enumerate(tp) if l.startswith('@@ -0,0 +1,'))
    body = [l[1:] for l in tp[start + 1:] if l.startswith('+')]
    time_c = Path(tmp) / 'sheng_sleep_time.c'
    time_c.write_text('\n'.join(body) + '\n')
    stubs = Path(tmp) / 'xnu-stubs'
    for rel, text in (
        ('kern/clock.h', '#pragma once\n#include <stdint.h>\n'
         'typedef unsigned int clock_sec_t;\ntypedef unsigned int clock_usec_t;\n'
         'uint64_t mach_absolute_time(void);\n'
         'void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *abs);\n'
         'void clock_get_calendar_microtime(clock_sec_t *s, clock_usec_t *us);\n'
         'void commpage_update_timebase(void);\nvoid timer_resync_deadlines(void);\n'),
        ('kern/cpu_number.h', '#pragma once\n#define MAX_CPUS 8\n'),
        ('kern/processor.h', '#pragma once\n'),
        ('arm/cpu_data_internal.h', '#pragma once\n#include <stddef.h>\n#include <stdint.h>\n'
         'typedef struct { uint64_t cpu_base_timebase; } cpu_data_t;\n'
         'cpu_data_t *cpu_datap(int c);\n'),
        ('arm/machine_routines.h', '#pragma once\n#include <stdint.h>\n'
         'uint64_t ml_get_hwclock(void);\n'),
        ('arm/rtclock.h', '#pragma once\n#include <stdint.h>\n'
         'extern uint64_t rtclock_base_abstime;\n'),
        ('machine/atomic.h', '#pragma once\n#define relaxed\n'
         '#define os_atomic_store(p, v, o) (*(p) = (v))\n'
         '#define os_atomic_load(p, o) (*(p))\n'),
    ):
        header = stubs / rel
        header.parent.mkdir(parents=True, exist_ok=True)
        header.write_text(text)
    exe = Path(tmp) / 'sheng_sleep_time_host'
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-O1', '-g',
                    '-fsanitize=' + SAN, '-I', str(stubs), str(time_c),
                    str(PACKAGE / 'tests/sheng_sleep_time_host.c'), '-o', str(exe)], check=True)
    res = subprocess.run([str(exe)], capture_output=True, text=True)
    sys.stderr.write(res.stderr)
    if res.returncode != 0:
        raise SystemExit('FAIL: sheng_sleep_time_host.c')
    print('sheng_sleep_time_host.c: ' + res.stdout.strip())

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
rpmh_src = (PACKAGE / 'ShengSleepRpmhCache.h').read_text()
rails = rpmh_src.split('isSleepRail(', 1)[1].split('static inline bool isPreservedRail', 1)[0]
if '"mmcx.lvl"' in rails:
    raise SystemExit('FAIL: mmcx.lvl must be excluded from isSleepRail until display cold-save is ported')
for marker in ('seedBootWord', 'bcm_withdraw', 'setProxy', 'xoWakeRestore', 'buildPlan'):
    if marker not in rpmh_src or marker not in (PACKAGE / 'ShengSleepRpmh.cpp').read_text():
        raise SystemExit('FAIL: unified RPMh sleep cache missing %r' % marker)
# Extended wake sources, PDC arming and time compensation (P1-5).
wake_src = (PACKAGE / 'ShengSleep.cpp').read_text()
for marker in ('sheng_sleep_alarm', 'pdcArm()', 'pdcDisarm()', 'sheng_wake::usbChanged',
               'sheng_wake::keyboardWake', 'compensateSleepTime', 'armcpu_sleep_wake_after(1, timerS)',
               'sheng_sleep_note_slept', 'sheng_sleep_format_wake'):
    if marker not in wake_src:
        raise SystemExit('FAIL: ShengSleep.cpp missing %r' % marker)
# P1-5 / P1-6 / P2-7 / P2-8 kernel patches, board wiring and diagnostics.
for name, marker in (('sheng-sleep-time-compensation.patch', 'sheng_sleep_take_wake_utc'),
                     ('sheng-sleep-external-power.patch', 'lowBatteryCondition = false')):
    if marker not in (ROOT / 'patches/xnu-12377' / name).read_text():
        raise SystemExit('FAIL: %s missing %r' % (name, marker))
    if name not in (ROOT / 'patches/xnu-12377/series').read_text():
        raise SystemExit('FAIL: %s missing from series' % name)
battery_src = (PACKAGE / 'ShengBattery.cpp').read_text()
kbd_src = (PACKAGE / 'KeyboardProbe.cpp').read_text()
for marker in ('sheng_sleep_typec_misc', 'sheng_sleep_power_user_active'):
    if marker not in battery_src:
        raise SystemExit('FAIL: ShengBattery.cpp missing %r' % marker)
if 'sheng_sleep_kbd_status' not in kbd_src:
    raise SystemExit('FAIL: KeyboardProbe.cpp missing sheng_sleep_kbd_status')
dpu_src = (PACKAGE / 'ShengDpu9Backend.cpp').read_text()
for marker in ('sheng_disp_idle_frames', 'sheng_disp_idle_refresh', 'hz == 30u'):
    if marker not in dpu_src:
        raise SystemExit('FAIL: ShengDpu9Backend.cpp missing %r' % marker)
if 'sheng_disp_idle_refresh' not in (PACKAGE / 'ShengPowerPolicy.cpp').read_text():
    raise SystemExit('FAIL: ShengPowerPolicy.cpp missing idle refresh thread')
if 'sheng_ufs_ahit_encode_ms(150u)' not in (PACKAGE / 'ShengUfsPark.cpp').read_text():
    raise SystemExit('FAIL: ShengUfsPark.cpp missing UFS Auto-Hibern8 150 ms')
if 'sheng_sleep_wake' not in (PACKAGE / 'BootDiagExport.c').read_text():
    raise SystemExit('FAIL: BootDiagExport.c missing kern.sheng.sleep_wake sysctl')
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
for script in ('sheng-sleep-dtb-states.py', 'sheng-sleep-stress.py', 'sheng-sleep-accept.py'):
    res = subprocess.run([sys.executable, str(ROOT / 'scripts' / script), '--selftest'],
                         capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit('FAIL: %s --selftest: %s' % (script, res.stderr.strip()))

env = dict(os.environ, SHENG_SLEEP_HOST_SANITIZER=SAN)
subprocess.run([sys.executable, str(ROOT / 'scripts/check-sheng-sleep-host.py')], check=True, env=env)
print('PASS: sheng deep sleep host tests')
