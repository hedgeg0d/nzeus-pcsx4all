#!/usr/bin/env python3
"""ELF (linked at 0 with --emit-relocs) -> SCPU image for nz_avp_host.c.

Image file: header (5 little-endian words: 'NZAI', file bytes, total bytes incl. bss/stack,
number of relocations, entry), the bytes, then one word per relocation: offset | type << 28,
type 1 = R_MIPS_32 (add base), 2 = R_MIPS_26 (add base >> 2 to the 26-bit field),
3 = R_MIPS_HI16 (add base >> 16; the base is 64 KiB aligned so LO16 never changes)."""
import struct, sys

def main(elf_path, out_path):
    d = open(elf_path, 'rb').read()
    assert d[:4] == b'\x7fELF' and d[4] == 1 and d[5] == 1
    shoff, = struct.unpack_from('<I', d, 0x20)
    shentsize, shnum, shstrndx = struct.unpack_from('<HHH', d, 0x2e)
    sh = [struct.unpack_from('<IIIIIIIIII', d, shoff + i * shentsize) for i in range(shnum)]
    strtab = sh[shstrndx]
    name = lambda off: d[strtab[4] + off:d.index(b'\0', strtab[4] + off)].decode()
    secs = {name(s[0]): s for s in sh}
    # symbols
    symtab = next(s for s in sh if s[1] == 2)
    symstr = sh[symtab[6]]
    def symval(want):
        for i in range(symtab[5] // 16):
            st_name, st_value, st_size, st_info, st_other, st_shndx = struct.unpack_from('<IIIBBH', d, symtab[4] + i * 16)
            n = d[symstr[4] + st_name:d.index(b'\0', symstr[4] + st_name)].decode()
            if n == want:
                return st_value
        raise KeyError(want)
    file_end, total = symval('__image_file_end'), symval('__image_end')
    img = bytearray(file_end)
    loaded = {}
    for n, s in secs.items():
        if s[1] == 1 and (s[2] & 2):           # PROGBITS + ALLOC
            addr, off, size = s[3], s[4], s[5]
            assert addr + size <= file_end, n
            img[addr:addr + size] = d[off:off + size]
            loaded[sh.index(s)] = addr
    relocs, unknown = [], {}
    assert all(not (x[1] == 1 and (x[2] & 2)) or x[3] + x[5] <= file_end for x in sh)
    for s in sh:
        if s[1] != 9:                           # SHT_REL
            continue
        target = s[7]
        if target not in loaded:
            continue
        sec = sh[target]
        for i in range(s[5] // 8):
            r_off, r_info = struct.unpack_from('<II', d, s[4] + i * 8)
            t = r_info & 0xff
            off = r_off                         # ET_EXEC: r_offset is the address itself
            if not (sec[3] <= off < sec[3] + sec[5]) or off + 4 > file_end or off % 4:
                sys.exit(f'relocation at {off:#x} outside its section {name(sec[0])}')
            if t == 2:
                v, = struct.unpack_from('<I', img, off)
                if v >= total:
                    sys.exit(f'R_MIPS_32 at {off:#x} points outside the image ({v:#x})')
            if t == 2: relocs.append(off | 1 << 28)
            elif t == 4: relocs.append(off | 2 << 28)
            elif t == 5: relocs.append(off | 3 << 28)
            elif t in (6, 10, 0):               # LO16, PC16, NONE: unchanged
                pass
            else:
                unknown[t] = unknown.get(t, 0) + 1
    if unknown:
        sys.exit(f'unsupported relocation types {unknown}')
    hdr = struct.pack('<5I', 0x49415a4e, file_end, total, len(relocs), symval('_start'))
    open(out_path, 'wb').write(hdr + bytes(img) + struct.pack(f'<{len(relocs)}I', *relocs))
    print(f'{out_path}: {file_end} bytes, {total} with bss+stack, {len(relocs)} relocations')

main(*sys.argv[1:])
