#!/usr/bin/env python3
"""Inject kernel boot arguments into a sheng Android boot image's embedded UNXNFAT1 payload.

sheng's boot-12gb.img carries gzip(BootShim + UEFI FD) + appended DTB. The UEFI FD
contains a UNXNFAT1 volume: 256 independently UEFI(Tiano)-compressed 1 MiB chunks
holding the FAT payload with EFI/UniXNU/unixnu.toml. UniXNU reads that file's
[[entry]] args and passes them to DarwinBoot -> XNU boot_args.CommandLine.

This tool:
  1. decompresses the boot image's gzip(BootShim + FD) and appended FDT;
  2. locates the UNXNFAT1 header and chunk table;
  3. finds the chunk containing EFI/UniXNU/unixnu.toml, edits the xnu entry
     arguments (appending staged args, removing selected optional defaults so
     the line stays under UniXNU's 1000-byte limit);
  4. recompresses only that chunk with TianoCompress;
  5. deduplicates the identical trailing zero chunks to make room for the new
     chunk and rewrites the chunk table;
  6. re-gzips the FD, appends the original (or bootargs-updated) FDT, fixes the
     boot image header kernel_size and writes the output copy.

Nothing on the device is flashed; use `fastboot boot <output>` to test.
"""
import argparse
import gzip
import importlib.util
import json
import re
import struct
import subprocess
import sys
import tempfile
import tomllib
import zlib
from pathlib import Path

_spec = importlib.util.spec_from_file_location(
    'inject_sheng_boot_args', Path(__file__).resolve().parent / 'inject-sheng-boot-args.py')
_boot_args = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_boot_args)
parse_fdt_events, build_fdt = _boot_args.parse_fdt_events, _boot_args.build_fdt

MAGIC = b'UNXNFAT1'
HEADER = struct.Struct('<8sQII')
ENTRY = struct.Struct('<II')
CHUNK = 1024 * 1024
FAT_SIZE = 268435456
COUNT = FAT_SIZE // CHUNK
PAGE = 4096
TOML_PATH = 'EFI/UniXNU/unixnu.toml'
TOML_HEAD = b'version = 1\n[boot]\n'


def tiano(tool, dec, src, dst):
    subprocess.run([str(tool), '-d' if dec else '-e', '--uefi', '-q',
                    '-o', str(dst), str(src)], check=True, capture_output=True)
    return Path(dst).read_bytes()


def find_unxnfat(fd):
    pat = MAGIC + struct.pack('<QII', FAT_SIZE, CHUNK, COUNT)
    at = fd.find(pat)
    if at < 0:
        raise ValueError('no UNXNFAT1 ramdisk embedded in the UEFI FD')
    return at


def edit_toml_text(text, added, removed):
    names = {a.split('=', 1)[0] for a in added} | {r.split('=', 1)[0] for r in removed}
    blocks = re.split(r'(?m)(?=^\[\[entry\]\]\s*$)', text)
    changed = 0
    for idx, block in enumerate(blocks):
        if not block.startswith('[[entry]]'):
            continue
        entry = tomllib.loads(block)['entry'][0]
        if entry.get('type') != 'xnu':
            continue
        values = [v for v in entry.get('args', '').split() if v.split('=', 1)[0] not in names]
        values += added
        line = ' '.join(values)
        if len(line.encode()) > 1000:
            raise ValueError('XNU args %d bytes exceed the 1000-byte limit' % len(line.encode()))
        block, n = re.subn(r'(?m)^args[ \t]*=[ \t]*"(?:\\.|[^"\\])*"[ \t]*$',
                           lambda _: 'args = ' + json.dumps(line), block)
        if n != 1:
            raise ValueError('expected one quoted args line per XNU entry')
        blocks[idx] = block
        changed += 1
    if not changed:
        raise ValueError('no XNU entry in unixnu.toml')
    return ''.join(blocks)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--boot-img', type=Path, required=True)
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--tiano', type=Path, required=True)
    p.add_argument('--kernel-arg', action='append', default=[])
    p.add_argument('--remove-arg', action='append', default=[])
    p.add_argument('--dtb-bootargs', help='optional extra /chosen/bootargs in the appended FDT')
    a = p.parse_args()

    blob = a.boot_img.read_bytes()
    if blob[:8] != b'ANDROID!':
        raise ValueError('require an Android boot image')
    dec = zlib.decompressobj(16 + 15)
    fd = dec.decompress(blob[PAGE:])
    fdt = dec.unused_data
    if fdt[:4] != b'\xd0\x0d\xfe\xed':
        raise ValueError('no appended FDT')
    # FDT may include zero padding after totalsize.
    fdt_size = struct.unpack_from('>I', fdt, 4)[0]
    fdt_body = fdt[:fdt_size]
    fdt_pad = fdt[fdt_size:]
    start = find_unxnfat(fd)
    magic, size, chunk, count = HEADER.unpack_from(fd, start)
    table = [ENTRY.unpack_from(fd, start + HEADER.size + i * ENTRY.size) for i in range(count)]
    payload_end = start + max(off + length for off, length in table)
    payload_window = payload_end - start
    print('UNXNFAT1 @%d, %d chunks, table=%d bytes, payload window=%d bytes' %
          (start, count, count * ENTRY.size, payload_window))

    with tempfile.TemporaryDirectory(prefix='sheng-unxnfat-') as tmp:
        work = Path(tmp)
        raw_chunk = work / 'chunk.raw'
        cmp_chunk = work / 'chunk.uefi'
        target = None
        for idx, (off, length) in enumerate(table):
            cmp_chunk.write_bytes(fd[start + off:start + off + length])
            data = tiano(a.tiano, True, cmp_chunk, raw_chunk)
            pos = data.find(TOML_HEAD)
            if pos >= 0 and data.find(b'[[entry]]', pos) >= 0:
                target = (idx, pos, data)
                break
        if target is None:
            raise ValueError('could not find a FAT chunk containing unixnu.toml')
        idx, toml_pos, data = target
        end = data.find(b'\x00', toml_pos)
        toml_end = end if end > toml_pos else toml_pos + 4096
        text = data[toml_pos:toml_end].decode('utf-8')
        if not tomllib.loads(text).get('entry'):
            raise ValueError('unixnu.toml tail not found in chunk %d' % idx)
        new_text = edit_toml_text(text, a.kernel_arg, a.remove_arg)
        new_data = bytearray(data)
        new_data[toml_pos:toml_end] = b'\x00' * (toml_end - toml_pos)
        new_data[toml_pos:toml_pos + len(new_text.encode())] = new_text.encode()
        raw_chunk.write_bytes(bytes(new_data))
        cmp_chunk.write_bytes(b'')
        new_compressed = tiano(a.tiano, False, raw_chunk, cmp_chunk)
        print('chunk %d: unixnu.toml @%d, %d -> %d bytes, compressed %d -> %d bytes' %
              (idx, toml_pos, len(text.encode()), len(new_text.encode()), table[idx][1], len(new_compressed)))

        # Trailing zero chunks are byte-identical; share one copy to make room.
        tail_start = idx + 1
        tails = [fd[start + off:start + off + length] for off, length in table[tail_start:]]
        unique = set(tails)
        shared = tails[-1]
        if len(unique) != 1:
            print('warning: trailing chunks are not identical (%d variants), keeping them verbatim' % len(unique))
            shared = None

        new_fd = bytearray(fd[:start])
        new_table = []
        for i, (off, length) in enumerate(table[:tail_start]):
            if i == idx:
                new_table.append((len(new_fd) - start, len(new_compressed)))
                new_fd += new_compressed
                new_fd += b'\x00' * (-len(new_fd) % 8)
            else:
                new_table.append((off, length))
                new_fd += fd[start + off:start + off + length]
        if shared is not None:
            shared_off = len(new_fd) - start
            new_fd += shared
            new_fd += b'\x00' * (-len(new_fd) % 8)
            for i in range(tail_start, count):
                new_table.append((shared_off, len(shared)))
        else:
            for i in range(tail_start, count):
                off, length = table[i]
                new_table.append((len(new_fd) - start, length))
                new_fd += fd[start + off:start + off + length]
        new_payload_end = start + max(off + length for off, length in new_table)
        if new_payload_end > payload_end:
            raise ValueError('new UNXNFAT1 payload exceeds the original FD window by %d bytes' %
                             (new_payload_end - payload_end))
        if len(new_fd) > payload_end:
            raise ValueError('new payload plus alignment exceeds the original FD window')
        new_fd += b'\x00' * (payload_end - len(new_fd))
        new_fd += fd[payload_end:]
        assert len(new_fd) == len(fd), (len(new_fd), len(fd))
        HEADER.pack_into(new_fd, start, MAGIC, size, chunk, count)
        for i, (off, length) in enumerate(new_table):
            ENTRY.pack_into(new_fd, start + HEADER.size + i * ENTRY.size, off, length)

    if a.dtb_bootargs:
        tree = parse_fdt_events(fdt_body)
        stack = []
        cur = None
        for ev in tree['events']:
            if ev[0] == 'begin':
                stack.append(ev[1])
            elif ev[0] == 'end':
                stack.pop()
            elif ev[0] == 'prop' and '/'.join([''] + [s for s in stack if s]) == '/chosen' and ev[1] == 'bootargs':
                cur = ev[2].rstrip(b'\x00').decode('utf-8')
        fdt_body = build_fdt(tree, (cur + ' ' + a.dtb_bootargs).strip() if cur else a.dtb_bootargs)
        fdt_pad = b'\x00' * max(0, len(fdt) - len(fdt_body))

    new_gzip = gzip.compress(bytes(new_fd), compresslevel=9, mtime=0)
    header = bytearray(blob[:PAGE])
    struct.pack_into('<I', header, 8, len(new_gzip) + len(fdt_body))
    a.out.parent.mkdir(parents=True, exist_ok=True)
    a.out.write_bytes(bytes(header) + new_gzip + fdt_body + fdt_pad)
    print('wrote %s (%d bytes; gzip %d -> %d, FDT %d -> %d)' %
          (a.out, a.out.stat().st_size, len(blob) - PAGE - len(fdt), len(new_gzip),
           len(fdt), len(fdt_body) + len(fdt_pad)))


if __name__ == '__main__':
    main()
