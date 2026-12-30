#!/usr/bin/env python3
"""Watch a sheng fastboot device across a temporary `fastboot boot` stress round.

Records how long the device stays out of fastboot, and whether it returns by
itself (unexpected reset / watchdog / sleep-wake failure) or stays up until the
monitor window ends. Run it right after `fastboot boot <img>`:

    python scripts/sheng-sleep-hw-monitor.py --seconds 300 --label C4-r1

Nothing is flashed; this only polls `fastboot devices` and appends JSONL events.
"""
import argparse
import json
import subprocess
import time
from datetime import datetime, timezone
from pathlib import Path

FASTBOOT = Path(__file__).resolve().parents[2] / 'tools' / 'platform-tools' / 'fastboot.exe'


def devices():
    cmd = [str(FASTBOOT), 'devices'] if FASTBOOT.is_file() else ['fastboot', 'devices']
    try:
        out = subprocess.run(cmd, capture_output=True, text=True, timeout=8).stdout
    except Exception:
        return []
    return [line.split()[0] for line in out.splitlines() if line.strip() and 'fastboot' in line]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--seconds', type=int, default=300)
    ap.add_argument('--interval', type=float, default=2.0)
    ap.add_argument('--label', default='round')
    ap.add_argument('--serial', default='1061b595')
    ap.add_argument('--out', type=Path, default=Path('reports/fastboot-capture/hw-monitor.jsonl'))
    a = ap.parse_args()
    a.out.parent.mkdir(parents=True, exist_ok=True)
    t0 = time.monotonic()
    events = []
    state = None
    while time.monotonic() - t0 < a.seconds:
        now = time.monotonic() - t0
        seen = a.serial in devices()
        cur = 'fastboot' if seen else 'running'
        if cur != state:
            ev = {'t_s': round(now, 1), 'label': a.label, 'state': cur,
                  'utc': datetime.now(timezone.utc).isoformat()}
            events.append(ev)
            print('%7.1fs %s -> %s' % (now, a.label, cur), flush=True)
            with a.out.open('a', encoding='utf-8') as f:
                f.write(json.dumps(ev, ensure_ascii=False) + '\n')
            state = cur
        time.sleep(a.interval)
    summary = {'label': a.label, 'seconds': a.seconds,
               'final_state': state,
               'returned_to_fastboot': any(e['state'] == 'fastboot' for e in events[1:]),
               'events': events}
    print(json.dumps(summary, ensure_ascii=False))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
