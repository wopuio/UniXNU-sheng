#!/usr/bin/env python3
"""Extract sheng's live PSCI idle-states and RPMh TCS config for staged deep-sleep testing.

Reads one of:
  --dtb FILE              a flattened device tree blob (pure-Python FDT parser, no dtc needed)
  --proc-device-tree DIR  a /proc/device-tree directory tree (as on the tablet)
  --dts FILE              a decompiled DTS text (fallback, regex based)
  (default: /proc/device-tree if present, else error)

Prints a JSON report on stdout with every arm,idle-state / domain-idle-state's
arm,psci-suspend-param, the qcom,rpmh-rsc qcom,tcs-config / qcom,tcs-offset, and the
derived candidate boot-args for platform-sleep-states / platform-sleep-tcs /
platform-sleep-wake-tcs. State numbers are NEVER invented: only values actually found
in the DTB are emitted, classified by PSCI power level and state id.

Usage:
  sheng-sleep-dtb-states.py --dtb build/sheng/sheng.dtb [--out report.json]
  sheng-sleep-dtb-states.py --proc-device-tree /proc/device-tree --out sleep-dtb.json
  sheng-sleep-dtb-states.py --selftest
"""
import argparse
import json
import re
import struct
import sys
from pathlib import Path

FDT_MAGIC = 0xd00dfeed
FDT_BEGIN_NODE, FDT_END_NODE, FDT_PROP, FDT_NOP, FDT_END = 1, 2, 3, 4, 9

# PSCI CPU_SUSPEND power_state (ARM PSCI 1.0 / Qualcomm Gunyah) fields reported verbatim:
#   bit 0      = 0 (suspend, not WFI), 1 = WFI
#   bit 30     = 1 platform-coordinated, 0 OS-initiated (OSI)
#   bits 15:0  = state id (C4 = 4, cluster = 0x44, ...)
# Qualcomm's domain/level encoding in bits[31:24] is firmware-specific, so this script
# does NOT guess level from bit patterns: the DTB's idle-states declaration order
# (and domain-idle-states phandle order) is the authoritative shallow-to-deep ordering.
KNOWN_SAFE_C4 = 0x40000004
KNOWN_BAD_CLUSTER = 0x41000044   # reset to fastboot on lid wake (porting.toml:2010)
ACTIVE_TCS, SLEEP_TCS, WAKE_TCS, CONTROL_TCS = 0, 1, 2, 3


def _align4(n):
    return (n + 3) & ~3


def parse_dtb(data):
    """Parse a flattened device tree blob into {node_path: {prop: bytes}}."""
    if len(data) < 40:
        raise ValueError('DTB too short')
    (magic, totalsize, off_struct, off_strings, _off_rsvmap, version,
     _last, _cpuid, size_strings, size_struct) = struct.unpack_from('>10I', data, 0)
    if magic != FDT_MAGIC:
        raise ValueError('bad FDT magic')
    if totalsize > len(data) or off_struct + size_struct > len(data) or off_strings + size_strings > len(data):
        raise ValueError('DTB bounds out of range')
    strings = data[off_strings:off_strings + size_strings]
    struct_block = data[off_struct:off_struct + size_struct]

    def cstr(buf, off):
        end = buf.find(b'\x00', off)
        if end < 0:
            raise ValueError('unterminated string')
        return buf[off:end].decode('utf-8', 'replace')

    nodes = {}
    stack = []
    at = 0
    while at + 4 <= len(struct_block):
        tok = struct.unpack_from('>I', struct_block, at)[0]
        at += 4
        if tok == FDT_BEGIN_NODE:
            end = struct_block.find(b'\x00', at)
            if end < 0:
                raise ValueError('unterminated node name')
            name = struct_block[at:end].decode('utf-8', 'replace')
            at = _align4(end + 1)
            stack.append(name)
            nodes['/'.join([''] + [s for s in stack if s])] = {}
        elif tok == FDT_END_NODE:
            if not stack:
                raise ValueError('unbalanced END_NODE')
            stack.pop()
        elif tok == FDT_PROP:
            if at + 8 > len(struct_block):
                raise ValueError('truncated property header')
            length, nameoff = struct.unpack_from('>II', struct_block, at)
            at += 8
            if at + length > len(struct_block):
                raise ValueError('truncated property value')
            value = struct_block[at:at + length]
            at = _align4(at + length)
            if stack:
                nodes['/'.join([''] + [s for s in stack if s])][cstr(strings, nameoff)] = value
        elif tok == FDT_NOP:
            continue
        elif tok == FDT_END:
            break
        else:
            raise ValueError('unknown FDT token %d' % tok)
    return nodes, version


def parse_proc_device_tree(root):
    """Parse a /proc/device-tree directory tree into the same {path: {prop: bytes}} map."""
    nodes = {}
    for path in sorted(root.rglob('*')):
        rel = '/' + str(path.relative_to(root))
        if path.is_dir():
            nodes.setdefault(rel, {})
        elif path.is_file():
            parent = '/' + str(path.parent.relative_to(root)) if path.parent != root else '/'
            nodes.setdefault(parent, {})[path.name] = path.read_bytes()
    return nodes, 17


def parse_dts(text):
    """Stack-based DTS text parser: exact node paths and each node's own properties, in order."""
    text = re.sub(r'/\*.*?\*/', '', text, flags=re.S)          # strip C comments
    text = re.sub(r'//[^\n]*', '', text)                       # strip // comments
    nodes = {}
    stack = []
    # Tokens: node headers "label: name {", properties "name = <...>|"..." ;", plain flags ";", braces
    token = re.compile(r'''(?P<node>(?:[\w,]+\s*:\s*)?[\w@,.\-]+\s*\{)
                          |(?P<prop>[\w,.\-#]+)\s*=\s*(?P<cells><[^>]*>|"[^"]*")
                          |(?P<open>\{)|(?P<close>\})
                          |(?P<flag>[\w,.\-#]+)\s*;''', re.X | re.S)
    for m in token.finditer(text):
        if m.group('node'):
            raw = m.group('node').rstrip('{').strip()
            name = raw.split(':')[-1].strip()                  # drop label(s)
            stack.append(name)
            nodes['/' + '/'.join(stack)] = {}
        elif m.group('open'):
            continue
        elif m.group('close'):
            if stack:
                stack.pop()
        elif m.group('prop') and stack:
            path = '/' + '/'.join(stack)
            val = m.group('cells')
            if val.startswith('<'):
                words = [w.strip() for w in val[1:-1].split() if not w.strip().startswith('&')]
                ints = []
                for w in words:
                    try:
                        ints.append(int(w, 0))
                    except ValueError:
                        pass
                if ints:
                    nodes[path][m.group('prop')] = b''.join(struct.pack('>I', v) for v in ints)
            else:
                nodes[path][m.group('prop')] = val[1:-1].encode('utf-8') + b'\x00'
        elif m.group('flag') and stack:
            nodes['/' + '/'.join(stack)][m.group('flag')] = b''
    return nodes, 17


def cell(props, name, idx=0):
    raw = props.get(name)
    if raw is None or len(raw) < 4 * (idx + 1):
        return None
    return struct.unpack_from('>I', raw, idx * 4)[0]


def decode_state(word):
    return {
        'word': word,
        'hex': '0x%08x' % word,
        'wfi': bool(word & 1),
        'osi': not bool(word & (1 << 30)),
        'top_byte': (word >> 24) & 0xff,
        'state_id': word & 0xffff,
    }


def extract(nodes):
    states = []
    tcs = []
    # Preserve DTB declaration order: it is the shallow-to-deep idle-state ordering.
    for path, props in nodes.items():
        comp = props.get('compatible', b'').decode('utf-8', 'replace')
        param = cell(props, 'arm,psci-suspend-param')
        if param is not None and ('arm,idle-state' in comp or 'domain-idle-state' in comp or 'idle-state-name' in props):
            info = decode_state(param)
            info['path'] = path
            info['compatible'] = comp
            info['name'] = props.get('idle-state-name', b'').decode('utf-8', 'replace')
            info['min_residency_us'] = cell(props, 'min-residency-us')
            info['local_timer_stop'] = 'local-timer-stop' in props
            info['flags'] = []
            if param == KNOWN_SAFE_C4:
                info['flags'].append('known-safe-c4')
            if param == KNOWN_BAD_CLUSTER:
                info['flags'].append('known-bad-resets-to-fastboot-on-lid-wake')
            states.append(info)
        if 'qcom,rpmh-rsc' in comp:
            raw = props.get('qcom,tcs-config', b'')
            words = [struct.unpack_from('>I', raw, i)[0] for i in range(0, len(raw) - 3, 4)]
            tcs.append({
                'path': path,
                'tcs_offset': cell(props, 'qcom,tcs-offset'),
                'active': words[ACTIVE_TCS] if len(words) > ACTIVE_TCS else None,
                'sleep': words[SLEEP_TCS] if len(words) > SLEEP_TCS else None,
                'wake': words[WAKE_TCS] if len(words) > WAKE_TCS else None,
                'control': words[CONTROL_TCS] if len(words) > CONTROL_TCS else None,
            })
    return states, tcs


def classify(states):
    """Derive C4/CL5/SS3 candidates from discovered states in DTB order. Never synthesize a state number."""
    by_word = {}
    for s in states:
        by_word.setdefault(s['word'], s)
    safe = [s for s in states if 'known-safe-c4' in s['flags']]
    c4 = safe[0]['word'] if safe else (KNOWN_SAFE_C4 if KNOWN_SAFE_C4 in by_word else None)
    # Candidate deep states: every declared state after the core-level C4 in DTB order,
    # excluding the known-bad cluster state. The shallowest surviving candidate is CL5,
    # the deepest is SS3. A DTB with only one extra state leaves SS3 unset (0 = WFI).
    deep = []
    for s in states:
        w = s['word']
        if w == c4 or 'known-bad-resets-to-fastboot-on-lid-wake' in s['flags'] or s['wfi']:
            continue
        deep.append(s)
    cl5 = deep[0]['word'] if len(deep) >= 1 else None
    ss3 = deep[-1]['word'] if len(deep) >= 2 else None
    return {'c4': c4, 'cl5': cl5, 'ss3': ss3, 'candidates': deep}


def build_boot_args(cls, tcs):
    # Belt-and-braces: never emit the known-dangerous cluster state even if classify() is later changed.
    words = [0 if (w is None or w == KNOWN_BAD_CLUSTER) else w
             for w in (0, cls['c4'], cls['cl5'], cls['ss3'])]
    states = ','.join('%x' % v for v in words)
    rsc = tcs[0] if tcs else {}
    args = {
        'platform-sleep=1': True,
        'platform-sleep-depth=1': 'C4 baseline (safe default)',
        'platform-sleep-states=' + states: 'depth 0..3 words from live DTB',
    }
    if rsc.get('sleep') is not None and rsc.get('wake') is not None:
        args['sheng-sleep-tcs=%d' % rsc['sleep']] = 'apps_rsc SLEEP_TCS'
        args['sheng-wake-tcs=%d' % rsc['wake']] = 'apps_rsc WAKE_TCS'
    return args


def selftest():
    # Synthetic FDT blob: /cpus/idle-states/{c4,cluster0,cluster1} + /soc/apps_rsc
    strings = b'compatible\x00arm,psci-suspend-param\x00idle-state-name\x00min-residency-us\x00qcom,tcs-config\x00qcom,tcs-offset\x00'
    off = {}
    for name in ['compatible', 'arm,psci-suspend-param', 'idle-state-name',
                 'min-residency-us', 'qcom,tcs-config', 'qcom,tcs-offset']:
        off[name] = strings.find(name.encode() + b'\x00')
    sb = bytearray()

    def prop(name, value):
        sb.extend(struct.pack('>III', FDT_PROP, len(value), off[name]))
        sb.extend(value)
        sb.extend(b'\x00' * (-len(value) % 4))

    def begin(name):
        sb.extend(struct.pack('>I', FDT_BEGIN_NODE))
        sb.extend(name.encode() + b'\x00')
        sb.extend(b'\x00' * (-len(name.encode() + b'\x00') % 4))

    def end():
        sb.extend(struct.pack('>I', FDT_END_NODE))

    begin('')
    begin('cpus')
    begin('idle-states')
    for name, word, res in [('cpu-sleep-0-0', 0x40000004, 4090),
                            ('cluster-sleep-0', 0x41000044, 5309),
                            ('cluster-sleep-1', 0x4100c344, 13959),
                            ('system-sleep-0', 0x0200b354, 20000)]:
        begin(name)
        prop('compatible', b'arm,idle-state\x00' if word == 0x40000004 else b'domain-idle-state\x00')
        prop('arm,psci-suspend-param', struct.pack('>I', word))
        prop('idle-state-name', name.encode() + b'\x00')
        prop('min-residency-us', struct.pack('>I', res))
        end()
    end()
    end()
    begin('soc')
    begin('apps_rsc')
    prop('compatible', b'qcom,rpmh-rsc\x00')
    prop('qcom,tcs-offset', struct.pack('>I', 0xd00))
    prop('qcom,tcs-config', b''.join(struct.pack('>I', v) for v in (3, 2, 2, 0)))
    end()
    end()
    sb.extend(struct.pack('>I', FDT_END))
    header = struct.pack('>10I', FDT_MAGIC, 40 + len(sb) + len(strings),
                         40, 40 + len(sb), 40, 17, 16, 0, len(strings), len(sb))
    nodes, ver = parse_dtb(header + bytes(sb) + strings)
    states, tcs = extract(nodes)
    cls = classify(states)
    assert ver == 17 and len(states) == 4 and len(tcs) == 1
    assert cls['c4'] == 0x40000004
    assert cls['cl5'] == 0x4100c344, cls  # 0x41000044 excluded as known-bad
    assert cls['ss3'] == 0x0200b354
    assert tcs[0]['sleep'] == 2 and tcs[0]['wake'] == 2 and tcs[0]['tcs_offset'] == 0xd00
    args = build_boot_args(cls, tcs)
    assert 'platform-sleep-states=0,40000004,4100c344,200b354' in args
    assert 'sheng-sleep-tcs=2' in args and 'sheng-wake-tcs=2' in args
    # Even if a bad cluster state is forced into the derived table, it must never reach the boot-arg.
    forced = build_boot_args({'c4': 0x40000004, 'cl5': KNOWN_BAD_CLUSTER, 'ss3': 0x0200b354}, tcs)
    assert 'platform-sleep-states=0,40000004,0,200b354' in forced
    # parse_states parity with ShengSleep.h
    toks = next(k for k in args if k.startswith('platform-sleep-states=')).split('=', 1)[1].split(',')
    assert [int(t, 16) for t in toks] == [0, 0x40000004, 0x4100c344, 0x0200b354]
    print('sheng-sleep-dtb-states.py: selftest PASS (4 states, 1 rsc, C4/CL5/SS3 derived)')
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    src = ap.add_mutually_exclusive_group()
    src.add_argument('--dtb', type=Path)
    src.add_argument('--proc-device-tree', type=Path)
    src.add_argument('--dts', type=Path)
    ap.add_argument('--out', type=Path)
    ap.add_argument('--selftest', action='store_true')
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if a.dtb:
        nodes, version = parse_dtb(a.dtb.read_bytes())
    elif a.proc_device_tree:
        nodes, version = parse_proc_device_tree(a.proc_device_tree)
    elif a.dts:
        nodes, version = parse_dts(a.dts.read_text())
    elif Path('/proc/device-tree').is_dir():
        nodes, version = parse_proc_device_tree(Path('/proc/device-tree'))
    else:
        sys.exit('no DTB source: pass --dtb, --proc-device-tree or --dts')
    states, tcs = extract(nodes)
    cls = classify(states)
    report = {
        'fdt_version': version,
        'states': states,
        'rsc': tcs,
        'derived': {'c4': cls['c4'], 'cl5': cls['cl5'], 'ss3': cls['ss3']},
        'boot_args': build_boot_args(cls, tcs),
        'warnings': [s['path'] + ': ' + ','.join(s['flags']) for s in states if s['flags']],
    }
    text = json.dumps(report, indent=2) + '\n'
    if a.out:
        a.out.write_text(text)
    sys.stdout.write(text)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
