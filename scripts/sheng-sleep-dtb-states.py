#!/usr/bin/env python3
"""Extract sheng's live PSCI idle-states, RPMh TCS layout and PDC wake pins for staged deep-sleep testing.

Reads one of:
  --dtb FILE              a flattened device tree blob (pure-Python FDT parser, no dtc needed)
  --proc-device-tree DIR  a /proc/device-tree directory tree (as on the tablet)
  --dts FILE              a decompiled DTS text (fallback, regex based)
  (default: /proc/device-tree if present, else error)

Prints a JSON report on stdout with:
  * every arm,idle-state / domain-idle-state's arm,psci-suspend-param;
  * the qcom,rpmh-rsc qcom,tcs-config / qcom,tcs-offset decoded into the exact TCS
    indices used by sheng's own drivers (WifiProbe.cpp:321, AdspProbe.cpp:239,
    ShengSleepVotes.h:23: type 2=active x3, 0=sleep x2, 1=wake x2, 3=control x0,
    4=fast x1);
  * qcom,pdc-ranges (PDC pin -> GIC INTID) plus every interrupt / interrupts-extended
    referencing the PDC phandle;
  * the key TLMM GPIO -> PDC pin wakeirq map from Linux pinctrl-sm8550.c translated to
    INTIDs through the live DTB's qcom,pdc-ranges;
  * derived candidate boot-args for platform-sleep-states, sheng-sleep-tcs,
    sheng-wake-tcs, sheng-sleep-tcs-sets and sheng-sleep-pdc-pins.

State numbers are NEVER invented: only values actually found in the DTB are emitted,
classified by PSCI power level and state id. The known-bad 0x41000044 cluster state
is never emitted into boot-args.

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

# sheng's apps_rsc TCS type numbering, confirmed by three independent sources in the
# UniXNU-sheng tree plus the live stock DTB <2 3>,<0 2>,<1 2>,<3 0>,<4 1>:
#   WifiProbe.cpp:321  "type 2 (active) x3, type 0 (sleep) x2, type 1 (wake) x2, TCSs numbered in that order"
#   AdspProbe.cpp:239  "the active TCSs are 0 to 2 (tcs-config lists the active type first)"
#   ShengSleepVotes.h:23 kDefaultTcs = {3, 3, 5, 2, 16}
SHENG_TCS_TYPE = {2: 'active', 0: 'sleep', 1: 'wake', 3: 'control', 4: 'fast'}
SHENG_EXPECTED_TCS = {'active_sets': 3, 'sleep_set': 3, 'wake_set': 5, 'sets_each': 2}

# Linux drivers/pinctrl/qcom/pinctrl-sm8550.c sm8550_pdc_map[] (gpio -> PDC wakeirq/pin).
# Used only to translate sheng's keyboard-cover GPIOs (KeyboardProbe.cpp:111) into PDC pins;
# the resulting GIC INTIDs come from the live DTB's qcom,pdc-ranges.
SM8550_PDC_GPIO_MAP = {
    0: 118, 2: 90, 3: 101, 8: 60, 9: 67, 11: 103, 14: 136, 15: 78, 16: 138, 17: 80,
    18: 71, 19: 59, 25: 57, 26: 74, 27: 76, 28: 62, 31: 88, 32: 63, 35: 124, 39: 92,
    40: 77, 41: 83, 43: 86, 44: 75, 45: 93, 46: 96, 47: 64, 48: 110, 51: 89, 55: 95,
    56: 68, 59: 87, 60: 65, 62: 100, 63: 81, 67: 79, 71: 102, 73: 82, 75: 72, 79: 140,
    82: 105, 83: 104, 84: 126, 85: 142, 86: 106, 87: 107, 88: 61, 89: 111, 95: 108,
    96: 109, 98: 97, 99: 58, 107: 139, 119: 94, 120: 135, 133: 52, 137: 84, 148: 66,
    150: 73, 153: 70, 154: 53, 155: 69, 156: 54, 159: 55, 162: 56, 166: 116, 169: 119,
    171: 120, 172: 85, 174: 98, 176: 112, 177: 51, 181: 114, 182: 115, 185: 117,
    187: 91, 188: 123, 190: 127, 191: 113, 192: 128, 193: 129, 196: 133, 197: 134,
    198: 50, 199: 99, 200: 49, 201: 48, 203: 125, 205: 141, 206: 137, 207: 47,
    208: 121, 209: 122,
}
# KeyboardProbe.cpp:111: kIrqPin=62 (WN8030 MCU IRQ), kStatusPin=56, kLidPin=171, kTabletPin=172.
SHENG_WAKE_GPIOS = {'lid_hall': 171, 'keyboard_irq': 62, 'cover_status': 56, 'tablet_hall': 172}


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


def words_be(raw):
    return [struct.unpack_from('>I', raw, i)[0] for i in range(0, len(raw) - 3, 4)]


def pdc_pin_to_intid(ranges, pin):
    """Mirror sheng_wake::pdcPinToIntid(): qcom,pdc-ranges pin -> GIC INTID (SPI + 32)."""
    for r in ranges:
        if r['pin_base'] <= pin < r['pin_base'] + r['count']:
            return r['spi_base'] + (pin - r['pin_base']) + 32
    return None


def inherited(nodes, path, prop):
    """Look up a property on a node or its nearest ancestor (for qcom,tcs-offset / interrupt-parent)."""
    while path:
        if prop in nodes.get(path, {}):
            return cell(nodes[path], prop)
        path = path.rsplit('/', 1)[0] if '/' in path else ''
    return None


def decode_tcs_config(raw, path, tcs_offset):
    """Decode qcom,tcs-config <type count> pairs into numbered TCS indices in DT order."""
    words = words_be(raw)
    sets = []
    idx = 0
    for i in range(0, len(words) - 1, 2):
        typ, count = words[i], words[i + 1]
        sets.append({'type': typ, 'label': SHENG_TCS_TYPE.get(typ, 'unknown'),
                     'count': count, 'first': idx if count else None,
                     'last': idx + count - 1 if count else None})
        idx += count
    by_type = {s['label']: s for s in sets}
    active, sleep, wake = by_type.get('active'), by_type.get('sleep'), by_type.get('wake')
    derived = {
        'active_sets': active['count'] if active else None,
        'sleep_set': sleep['first'] if sleep else None,
        'wake_set': wake['first'] if wake else None,
        'sets_each': sleep['count'] if sleep else None,
        'per_set': 16,
        'matches_sheng_default': all((
            active is not None and sleep is not None and wake is not None,
            active['count'] == SHENG_EXPECTED_TCS['active_sets'],
            sleep['first'] == SHENG_EXPECTED_TCS['sleep_set'],
            wake['first'] == SHENG_EXPECTED_TCS['wake_set'],
            sleep['count'] == wake['count'] == SHENG_EXPECTED_TCS['sets_each'],
        )),
    }
    return {'path': path, 'tcs_offset': tcs_offset, 'raw_u32': words,
            'total': idx, 'sets': sets, 'derived': derived}


def extract(nodes):
    states = []
    tcs = []
    pdc = []
    # Resolve phandles so interrupts / interrupts-extended can be mapped to a PDC pin.
    phandles = {}
    for path, props in nodes.items():
        h = cell(props, 'phandle')
        if h is not None:
            phandles[h] = path
    for path, props in nodes.items():
        raw = props.get('qcom,pdc-ranges')
        if raw:
            w = words_be(raw)
            ranges = [{'pin_base': w[i], 'spi_base': w[i + 1], 'count': w[i + 2],
                       'intid_first': w[i + 1] + 32,
                       'intid_last': w[i + 1] + w[i + 2] - 1 + 32}
                      for i in range(0, len(w) - 2, 3)]
            pdc.append({'path': path, 'phandle': cell(props, 'phandle'),
                        'interrupt_cells': cell(props, '#interrupt-cells'),
                        'ranges': ranges})
    pdc_ranges = [r for p in pdc for r in p['ranges']]
    pdc_handles = {p['phandle']: p['path'] for p in pdc if p['phandle'] is not None}
    pdc_ints = []
    for path, props in nodes.items():
        # (a) explicit <... &pdc pin type ...> in interrupts-extended
        w = words_be(props.get('interrupts-extended', b''))
        i = 0
        while i < len(w):
            h = w[i]
            if h not in phandles:
                i += 1
                continue
            target = phandles[h]
            ncells = cell(nodes[target], '#interrupt-cells') or 3
            if i + 1 + ncells > len(w):
                break
            if h in pdc_handles:
                spec = w[i + 1:i + 1 + ncells]
                pdc_ints.append({'path': path, 'prop': 'interrupts-extended',
                                 'pdc_path': pdc_handles[h], 'pin': spec[0],
                                 'irq_type': spec[1] if ncells > 1 else None,
                                 'intid': pdc_pin_to_intid(pdc_ranges, spec[0])})
            i += 1 + ncells
        # (b) interrupt-parent = <&pdc>; interrupts = <pin type>
        w = words_be(props.get('interrupts', b''))
        if w and w[0] in pdc_handles:
            ncells = cell(nodes[pdc_handles[w[0]]], '#interrupt-cells') or 2
            for i in range(0, len(w) - ncells + 1, ncells):
                pdc_ints.append({'path': path, 'prop': 'interrupts',
                                 'pdc_path': pdc_handles[w[0]], 'pin': w[i],
                                 'irq_type': w[i + 1] if ncells > 1 else None,
                                 'intid': pdc_pin_to_intid(pdc_ranges, w[i])})
        elif w:
            ip = inherited(nodes, path, 'interrupt-parent')
            if ip in pdc_handles:
                ncells = cell(nodes[pdc_handles[ip]], '#interrupt-cells') or 2
                for i in range(0, len(w) - ncells + 1, ncells):
                    pdc_ints.append({'path': path, 'prop': 'interrupts',
                                     'pdc_path': pdc_handles[ip], 'pin': w[i],
                                     'irq_type': w[i + 1] if ncells > 1 else None,
                                     'intid': pdc_pin_to_intid(pdc_ranges, w[i])})
    # Translate sheng's keyboard-cover GPIOs to PDC pins/INTIDs via the live ranges.
    gpio_wakeirqs = {}
    for name, gpio in SHENG_WAKE_GPIOS.items():
        pin = SM8550_PDC_GPIO_MAP.get(gpio)
        gpio_wakeirqs[name] = {'gpio': gpio, 'pdc_pin': pin,
                               'intid': pdc_pin_to_intid(pdc_ranges, pin) if pin is not None else None}
    # Preserve DTB declaration order: it is the shallow-to-deep idle-state ordering.
    rsc_nodes = []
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
        # qcom,tcs-config sits on /soc/apps_rsc/drv@N/channel@0, while
        # compatible=qcom,rpmh-rsc and qcom,tcs-offset sit on parent nodes.
        if 'qcom,tcs-config' in props:
            rsc_nodes.append(path)
        if 'qcom,rpmh-rsc' in comp and 'qcom,tcs-offset' in props:
            rsc_nodes.append(path)
    seen = set()
    for path in sorted(set(rsc_nodes)):
        props = nodes[path]
        raw = props.get('qcom,tcs-config')
        if raw is None:
            # Child channel@0 inherits the parent's tcs-offset.
            child = next((p for p in rsc_nodes if p.startswith(path + '/') and 'qcom,tcs-config' in nodes[p]), None)
            if child is None:
                continue
            raw = nodes[child]['qcom,tcs-config']
            path = child
        if path in seen:
            continue
        seen.add(path)
        offset = inherited(nodes, path, 'qcom,tcs-offset')
        entry = decode_tcs_config(raw, path, offset)
        entry['role'] = 'apps' if '/apps_rsc@' in path else 'other'
        tcs.append(entry)
    return states, tcs, {'controllers': pdc, 'interrupts': pdc_ints,
                         'gpio_wakeirqs': gpio_wakeirqs}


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


def build_boot_args(cls, tcs, pdc=None):
    # Belt-and-braces: never emit the known-dangerous cluster state even if classify() is later changed.
    words = [0 if (w is None or w == KNOWN_BAD_CLUSTER) else w
             for w in (0, cls['c4'], cls['cl5'], cls['ss3'])]
    states = ','.join('%x' % v for v in words)
    apps = next((x for x in tcs if x.get('role') == 'apps'), tcs[0] if tcs else None)
    d = apps['derived'] if apps else {}
    args = {
        'platform-sleep=1': True,
        'platform-sleep-depth=1': 'C4 baseline (safe default)',
        'platform-sleep-states=' + states: 'depth 0..3 words from live DTB',
    }
    # Only emit TCS boot-args when the decoded DTB layout matches sheng's own driver
    # expectations; otherwise another SoC's numbering could be applied by mistake.
    if d.get('matches_sheng_default'):
        args['sheng-sleep-tcs=%d' % d['sleep_set']] = 'apps_rsc SLEEP TCS first index (DTB qcom,tcs-config)'
        args['sheng-wake-tcs=%d' % d['wake_set']] = 'apps_rsc WAKE TCS first index (DTB qcom,tcs-config)'
        args['sheng-sleep-tcs-sets=%d' % d['sets_each']] = 'TCS count per direction (DTB qcom,tcs-config)'
    # P1/P2 staged opt-ins (not DTB-derived, kept here so staged plans carry the full set).
    args['sheng-sleep-wake=0x1f'] = 'P1-5 default wake mask (lid/power/keyboard/USB-C/alarm)'
    args['sheng-sleep-max=3600'] = 'P1-5 1 h safety wake timer (s)'
    if pdc:
        g = pdc.get('gpio_wakeirqs', {})
        spmi = [i['pin'] for i in pdc['interrupts'] if 'spmi' in i['path'].lower()]
        hall = g.get('lid_hall', {}).get('pdc_pin')
        kbd = g.get('keyboard_irq', {}).get('pdc_pin')
        if hall is not None and kbd is not None and spmi:
            encoded = hall * 1000000 + kbd * 1000 + spmi[0]
            args['sheng-sleep-pdc-pins=%d' % encoded] = (
                'hall(GPIO %d)->PDC %d, kbd(GPIO %d)->PDC %d, SPMI->PDC %d; '
                'INTIDs from live qcom,pdc-ranges' % (
                    g['lid_hall']['gpio'], hall, g['keyboard_irq']['gpio'], kbd, spmi[0]))
    return args


def selftest():
    # Synthetic FDT blob mirroring the real sheng stock DTB layout:
    # /cpus/idle-states/* + /soc/apps_rsc/drv@2/channel@0 + /soc/interrupt-controller@b220000.
    names = ['compatible', 'arm,psci-suspend-param', 'idle-state-name', 'min-residency-us',
             'qcom,tcs-config', 'qcom,tcs-offset', 'qcom,drv-id', 'phandle', 'qcom,pdc-ranges',
             'interrupts', 'interrupts-extended', 'interrupt-parent', '#interrupt-cells']
    strings = b''.join(n.encode() + b'\x00' for n in names)
    off = {name: strings.find(name.encode() + b'\x00') for name in names}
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
    begin('apps_rsc@17a00000')
    prop('compatible', b'qcom,rpmh-rsc\x00')
    begin('drv@2')
    prop('qcom,drv-id', struct.pack('>I', 2))
    prop('qcom,tcs-offset', struct.pack('>I', 0xd00))
    begin('channel@0')
    prop('qcom,tcs-config', b''.join(struct.pack('>I', v) for v in (2, 3, 0, 2, 1, 2, 3, 0, 4, 1)))
    end()
    end()
    end()
    begin('interrupt-controller@b220000')
    prop('compatible', b'qcom,kalama-pdc\x00qcom,pdc\x00')
    prop('phandle', struct.pack('>I', 0x99))
    prop('#interrupt-cells', struct.pack('>I', 2))
    prop('qcom,pdc-ranges', b''.join(struct.pack('>I', v) for v in
                                     (0, 480, 94, 94, 609, 31, 125, 63, 1,
                                      126, 716, 12, 138, 251, 5)))
    end()
    begin('spmi@c400000')
    prop('interrupt-parent', struct.pack('>I', 0x99))
    prop('interrupts', struct.pack('>II', 1, 4))  # <pin=1 IRQ_TYPE_LEVEL_HIGH>
    end()
    begin('ssusb@a600000')
    prop('interrupts-extended', struct.pack('>III', 0x99, 14, 1))  # <&pdc 14 1>
    end()
    end()
    sb.extend(struct.pack('>I', FDT_END))
    header = struct.pack('>10I', FDT_MAGIC, 40 + len(sb) + len(strings),
                         40, 40 + len(sb), 40, 17, 16, 0, len(strings), len(sb))
    nodes, ver = parse_dtb(header + bytes(sb) + strings)
    states, tcs, pdc = extract(nodes)
    cls = classify(states)
    assert ver == 17 and len(states) == 4 and len(tcs) == 1
    assert cls['c4'] == 0x40000004
    assert cls['cl5'] == 0x4100c344, cls  # 0x41000044 excluded as known-bad
    assert cls['ss3'] == 0x0200b354
    d = tcs[0]['derived']
    assert tcs[0]['path'] == '/soc/apps_rsc@17a00000/drv@2/channel@0'
    assert tcs[0]['tcs_offset'] == 0xd00 and tcs[0]['total'] == 8 and d['matches_sheng_default']
    assert (d['active_sets'], d['sleep_set'], d['wake_set'], d['sets_each']) == (3, 3, 5, 2)
    assert [(s['label'], s['first'], s['last']) for s in tcs[0]['sets']] == [
        ('active', 0, 2), ('sleep', 3, 4), ('wake', 5, 6), ('control', None, None), ('fast', 7, 7)]
    assert len(pdc['controllers']) == 1 and len(pdc['controllers'][0]['ranges']) == 5
    assert pdc['interrupts'] == [
        {'path': '/soc/spmi@c400000', 'prop': 'interrupts', 'pdc_path': '/soc/interrupt-controller@b220000',
         'pin': 1, 'irq_type': 4, 'intid': 513},
        {'path': '/soc/ssusb@a600000', 'prop': 'interrupts-extended',
         'pdc_path': '/soc/interrupt-controller@b220000',
         'pin': 14, 'irq_type': 1, 'intid': 526}]
    assert pdc_pin_to_intid(pdc['controllers'][0]['ranges'], 94) == 641
    assert pdc['gpio_wakeirqs']['lid_hall'] == {'gpio': 171, 'pdc_pin': 120, 'intid': 667}
    assert pdc['gpio_wakeirqs']['keyboard_irq'] == {'gpio': 62, 'pdc_pin': 100, 'intid': 647}
    args = build_boot_args(cls, tcs, pdc)
    assert 'platform-sleep-states=0,40000004,4100c344,200b354' in args
    assert 'sheng-sleep-tcs=3' in args and 'sheng-wake-tcs=5' in args and 'sheng-sleep-tcs-sets=2' in args
    assert 'sheng-sleep-pdc-pins=120100001' in args
    # Even if a bad cluster state is forced into the derived table, it must never reach the boot-arg.
    forced = build_boot_args({'c4': 0x40000004, 'cl5': KNOWN_BAD_CLUSTER, 'ss3': 0x0200b354}, tcs)
    assert 'platform-sleep-states=0,40000004,0,200b354' in forced
    # Mismatched TCS layout must not emit TCS boot-args.
    other = [{'derived': {'matches_sheng_default': False, 'sleep_set': 0, 'wake_set': 1, 'sets_each': 1}}]
    assert not any(k.startswith(('sheng-sleep-tcs=', 'sheng-wake-tcs=')) for k in build_boot_args(cls, other))
    # parse_states parity with ShengSleep.h
    toks = next(k for k in args if k.startswith('platform-sleep-states=')).split('=', 1)[1].split(',')
    assert [int(t, 16) for t in toks] == [0, 0x40000004, 0x4100c344, 0x0200b354]
    print('sheng-sleep-dtb-states.py: selftest PASS (4 states, ACTIVE 0-2/SLEEP 3-4/WAKE 5-6/FAST 7, '
          '5 PDC ranges, SPMI pin 1 -> INTID 513, lid hall -> 667, kbd -> 647)')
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
    states, tcs, pdc = extract(nodes)
    cls = classify(states)
    args = build_boot_args(cls, tcs, pdc)
    warnings = [s['path'] + ': ' + ','.join(s['flags']) for s in states if s['flags']]
    if tcs and not tcs[0]['derived']['matches_sheng_default']:
        warnings.append('qcom,tcs-config does not match sheng_votes::kDefaultTcs; no TCS boot-args emitted')
    if cls['ss3'] is None:
        warnings.append('no SS3 system-sleep state in this DTB; deepest safe state is CL5 candidate')
    report = {
        'fdt_version': version,
        'measured': {
            'psci': cls,
            'rsc': tcs,
            'pdc': pdc,
        },
        # What still needs real-hardware confirmation before enabling by default.
        'pending': [
            'CL5 / SS3 wake stability and 8 h drain (P0 acceptance)',
            'sleep/wake TCS solver execution on real low-power entry',
            'PDC hall/keyboard/SPMI arming and SPI unmask on lid wake',
            'UFS park/unpark, Wi-Fi reconnect, 8 GiB machine 1 s dark wake',
        ],
        'states': states,
        'rsc': tcs,
        'pdc': pdc,
        'derived': {'c4': cls['c4'], 'cl5': cls['cl5'], 'ss3': cls['ss3']},
        'boot_args': args,
        'warnings': warnings,
    }
    text = json.dumps(report, indent=2) + '\n'
    if a.out:
        a.out.write_text(text)
    sys.stdout.write(text)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
