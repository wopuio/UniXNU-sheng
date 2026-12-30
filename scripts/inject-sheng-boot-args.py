#!/usr/bin/env python3
"""Inject staged deep-sleep boot arguments into a sheng boot/payload image copy.

Two independent injection points, neither of which requires external tools or
writes to a partition:

  --boot-img  SRC --out DST --dtb-bootargs "ARG ..."
      Rebuild only the appended FDT at the end of Android boot-12gb.img, setting
      /chosen/bootargs. The gzip(BootShim + UEFI FD) prefix is copied verbatim.

  --payload-img SRC --out DST --kernel-arg "ARG" --kernel-arg "ARG" ...
      Edit EFI/UniXNU/unixnu.toml in place inside the FAT32 payload volume,
      appending arguments to every [[entry]] of type "xnu" (the config fits in
      its existing cluster chain; no FAT table or other cluster is modified).

Both modes leave the input untouched and only write --out.
"""
import argparse
import json
import re
import struct
import tomllib
import zlib
from pathlib import Path

FDT_MAGIC = 0xd00dfeed
FDT_BEGIN_NODE, FDT_END_NODE, FDT_PROP, FDT_NOP, FDT_END = 1, 2, 3, 4, 9


def align4(n):
    return (n + 3) & ~3


def parse_fdt_events(data):
    (magic, totalsize, off_struct, off_strings, off_rsvmap, version,
     last_comp, cpuid, size_strings, size_struct) = struct.unpack_from('>10I', data, 0)
    if magic != FDT_MAGIC or version < 16:
        raise ValueError('not a valid FDT v16+ blob')
    if totalsize > len(data) or off_struct + size_struct > len(data) or off_strings + size_strings > len(data):
        raise ValueError('FDT bounds out of range')
    strings = data[off_strings:off_strings + size_strings]
    sb = data[off_struct:off_struct + size_struct]
    rsv = []
    pos = off_rsvmap
    while pos + 16 <= len(data):
        addr, size = struct.unpack_from('>QQ', data, pos)
        pos += 16
        if addr == 0 and size == 0:
            break
        rsv.append((addr, size))
    events = []
    stack = []
    at = 0
    while at + 4 <= len(sb):
        tok = struct.unpack_from('>I', sb, at)[0]
        at += 4
        if tok == FDT_BEGIN_NODE:
            end = sb.find(b'\x00', at)
            if end < 0:
                raise ValueError('unterminated node name')
            name = sb[at:end].decode('utf-8')
            at = align4(end + 1)
            stack.append(name)
            events.append(('begin', name))
        elif tok == FDT_END_NODE:
            if not stack:
                raise ValueError('unbalanced END_NODE')
            stack.pop()
            events.append(('end',))
        elif tok == FDT_PROP:
            plen, nameoff = struct.unpack_from('>II', sb, at)
            at += 8
            val = sb[at:at + plen]
            at += align4(plen)
            end = strings.find(b'\x00', nameoff)
            name = strings[nameoff:end].decode('utf-8')
            events.append(('prop', name, val))
        elif tok == FDT_NOP:
            continue
        elif tok == FDT_END:
            break
        else:
            raise ValueError('unknown FDT token %#x' % tok)
    if stack:
        raise ValueError('unclosed FDT nodes')
    return {'rsv': rsv, 'events': events, 'cpuid': cpuid, 'last_comp': last_comp}


def build_fdt(tree, bootargs):
    """Serialize a parsed FDT, replacing /chosen/bootargs with bootargs bytes."""
    strings = bytearray()
    nameoffs = {}

    def nameoff(name):
        raw = name.encode('utf-8') + b'\x00'
        idx = strings.find(raw)
        if idx < 0:
            idx = len(strings)
            strings.extend(raw)
        nameoffs[name] = idx
        return idx

    sb = bytearray()
    stack = []
    replaced = False
    for ev in tree['events']:
        if ev[0] == 'begin':
            stack.append(ev[1])
            sb.extend(struct.pack('>I', FDT_BEGIN_NODE))
            sb.extend(ev[1].encode('utf-8') + b'\x00')
            sb.extend(b'\x00' * (-len(ev[1].encode('utf-8') + b'\x00') % 4))
        elif ev[0] == 'end':
            stack.pop()
            sb.extend(struct.pack('>I', FDT_END_NODE))
        elif ev[0] == 'prop':
            name, val = ev[1], ev[2]
            if '/'.join([''] + [s for s in stack if s]) == '/chosen' and name == 'bootargs':
                val = bootargs.encode('utf-8') + b'\x00'
                replaced = True
            off = nameoff(name)
            sb.extend(struct.pack('>III', FDT_PROP, len(val), off))
            sb.extend(val)
            sb.extend(b'\x00' * (-len(val) % 4))
    if not replaced:
        raise ValueError('DTB has no /chosen/bootargs property')
    sb.extend(struct.pack('>I', FDT_END))
    rsv = bytearray()
    for addr, size in tree['rsv']:
        rsv.extend(struct.pack('>QQ', addr, size))
    rsv.extend(b'\x00' * 16)
    off_rsvmap = 40
    off_struct = off_rsvmap + len(rsv)
    off_strings = off_struct + len(sb)
    totalsize = off_strings + len(strings)
    header = struct.pack('>10I', FDT_MAGIC, totalsize, off_struct, off_strings,
                         off_rsvmap, 17, tree['last_comp'], tree['cpuid'],
                         len(strings), len(sb))
    return header + bytes(rsv) + bytes(sb) + bytes(strings)


def inject_boot_img(src, dst, extra):
    blob = src.read_bytes()
    if blob[:8] != b'ANDROID!':
        raise ValueError('boot image must start with ANDROID!')
    page = 4096
    dec = zlib.decompressobj(16 + 15)
    dec.decompress(blob[page:])
    dtb = dec.unused_data
    if dtb[:4] != b'\xd0\x0d\xfe\xed':
        raise ValueError('no appended DTB after gzip kernel')
    tree = parse_fdt_events(dtb)
    # Read the current /chosen/bootargs exactly.
    cur = None
    stack = []
    for ev in tree['events']:
        if ev[0] == 'begin':
            stack.append(ev[1])
        elif ev[0] == 'end':
            stack.pop()
        elif ev[0] == 'prop' and '/'.join([''] + [s for s in stack if s]) == '/chosen' and ev[1] == 'bootargs':
            cur = ev[2].rstrip(b'\x00').decode('utf-8')
    if cur is None:
        raise ValueError('no /chosen/bootargs')
    new_args = (cur + ' ' + extra).strip()
    new_dtb = build_fdt(tree, new_args)
    prefix = blob[:page + (len(blob) - page - len(dtb))]
    padded_dtb = new_dtb + b'\x00' * (len(dtb) - len(new_dtb))
    if len(new_dtb) > len(dtb):
        raise ValueError('new DTB does not fit in the original appended DTB window')
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(prefix + padded_dtb)
    return {'old_bootargs': cur, 'new_bootargs': new_args,
            'old_dtb_bytes': len(dtb), 'new_dtb_bytes': len(new_dtb),
            'output_bytes': dst.stat().st_size}


# --- FAT32 in-place unixnu.toml editor ---

def fat_layout(blob):
    bps, spc, rsv, nfats = struct.unpack_from('<HBHB', blob, 11)
    spf = struct.unpack_from('<I', blob, 36)[0]
    root = struct.unpack_from('<I', blob, 44)[0]
    return {'bps': bps, 'spc': spc, 'rsv': rsv, 'nfats': nfats,
            'spf': spf, 'root': root, 'fat': rsv * bps,
            'data': (rsv + nfats * spf) * bps}


def fat_chain(blob, lay, first):
    out = bytearray()
    clusters = []
    c = first
    seen = set()
    size = lay['spc'] * lay['bps']
    while 2 <= c < 0x0ffffff0 and c not in seen:
        seen.add(c)
        clusters.append(c)
        off = lay['data'] + (c - 2) * size
        out += blob[off:off + size]
        c = struct.unpack_from('<I', blob, lay['fat'] + c * 4)[0] & 0x0fffffff
    return bytes(out), clusters


def fat_find(blob, lay, target):
    """Return (file_offset, file_size, clusters) for an exact FAT path."""
    parts = [p for p in target.strip('/').split('/') if p]
    cluster = lay['root']
    found = None
    for depth, part in enumerate(parts):
        dir_bytes, _ = fat_chain(blob, lay, cluster)
        lfn = ''
        for i in range(0, len(dir_bytes), 32):
            e = dir_bytes[i:i + 32]
            if e[0] == 0:
                break
            if e[0] == 0xe5:
                lfn = ''
                continue
            if e[11] == 0x0f:
                lfn = (e[1:11].decode('utf-16le', 'replace') +
                       e[14:26].decode('utf-16le', 'replace') +
                       e[28:32].decode('utf-16le', 'replace'))
                continue
            name = lfn or (e[:8].decode('ascii', 'replace').rstrip() +
                           ('.' + e[8:11].decode('ascii', 'replace').rstrip() if e[8:11].strip() else ''))
            lfn = ''
            cl = (struct.unpack_from('<H', e, 20)[0] << 16) | struct.unpack_from('<H', e, 26)[0]
            size = struct.unpack_from('<I', e, 28)[0]
            if name == part:
                if depth == len(parts) - 1:
                    return cl, size
                cluster = cl
                break
        else:
            raise ValueError('FAT path not found: ' + target)
    return found


def inject_payload_img(src, dst, added, removed=None):
    blob = bytearray(src.read_bytes())
    lay = fat_layout(blob)
    first, size = fat_find(blob, lay, 'EFI/UniXNU/unixnu.toml')
    raw, clusters = fat_chain(blob, lay, first)
    text = raw[:size].decode('utf-8')
    names = {a.split('=', 1)[0] for a in added} | {r.split('=', 1)[0] for r in (removed or [])}
    blocks = re.split(r'(?m)(?=^\[\[entry\]\]\s*$)', text)
    entries = 0
    for idx, block in enumerate(blocks):
        if not block.startswith('[[entry]]'):
            continue
        entry = tomllib.loads(block)['entry'][0]
        if entry.get('type') != 'xnu':
            continue
        values = [v for v in entry.get('args', '').split() if v.split('=', 1)[0] not in names]
        values += added
        line = ' '.join(values)
        if len(line.encode()) > 1016:
            raise ValueError('XNU args exceed the 1016-byte limit: %d' % len(line.encode()))
        block, n = re.subn(r'(?m)^args[ \t]*=[ \t]*"(?:\\.|[^"\\])*"[ \t]*$',
                           lambda _: 'args = ' + json.dumps(line), block)
        if n != 1:
            raise ValueError('expected one quoted args line per XNU entry')
        blocks[idx] = block
        entries += 1
    if entries == 0:
        raise ValueError('no XNU entry in unixnu.toml')
    new_text = ''.join(blocks)
    capacity = len(clusters) * lay['spc'] * lay['bps']
    if len(new_text.encode()) > capacity:
        raise ValueError('new unixnu.toml exceeds existing FAT cluster chain (%d > %d)' %
                         (len(new_text.encode()), capacity))
    padded = new_text.encode('utf-8') + b'\x00' * (capacity - len(new_text.encode()))
    for i, c in enumerate(clusters):
        off = lay['data'] + (c - 2) * lay['spc'] * lay['bps']
        blob[off:off + len(padded) // len(clusters)] = padded[i * len(padded) // len(clusters):
                                                               (i + 1) * len(padded) // len(clusters)]
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(bytes(blob))
    return {'entries': entries, 'old_bytes': size, 'new_bytes': len(new_text.encode()),
            'cluster_capacity': capacity, 'output_bytes': dst.stat().st_size}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--boot-img', type=Path)
    p.add_argument('--payload-img', type=Path)
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--dtb-bootargs')
    p.add_argument('--kernel-arg', action='append', default=[])
    p.add_argument('--remove-arg', action='append', default=[])
    a = p.parse_args()
    if a.boot_img:
        if not a.dtb_bootargs:
            p.error('--boot-img needs --dtb-bootargs')
        print(json.dumps(inject_boot_img(a.boot_img, a.out, a.dtb_bootargs), indent=2))
    elif a.payload_img:
        if not a.kernel_arg:
            p.error('--payload-img needs --kernel-arg')
        print(json.dumps(inject_payload_img(a.payload_img, a.out, a.kernel_arg, a.remove_arg), indent=2))
    else:
        p.error('choose --boot-img or --payload-img')


if __name__ == '__main__':
    main()
