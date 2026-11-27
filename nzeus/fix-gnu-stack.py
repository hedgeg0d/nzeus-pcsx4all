#!/usr/bin/env python3
"""Clear the exec flag on PT_GNU_STACK of a 32-bit LE ELF. Debian's mipsel
glibc objects lack .note.GNU-stack, so lld needs -z execstack to link; this
puts the non-executable stack back afterwards."""
import struct, sys
p = sys.argv[1]
b = bytearray(open(p, 'rb').read())
assert b[:4] == b'\x7fELF' and b[4] == 1 and b[5] == 1
phoff, = struct.unpack_from('<I', b, 0x1c)
phentsize, phnum = struct.unpack_from('<HH', b, 0x2a)
for i in range(phnum):
    o = phoff + i * phentsize
    t, = struct.unpack_from('<I', b, o)
    if t == 0x6474e551:                       # PT_GNU_STACK
        f, = struct.unpack_from('<I', b, o + 24)
        struct.pack_into('<I', b, o + 24, f & ~1)
        open(p, 'wb').write(b)
        print('PT_GNU_STACK flags %#x -> %#x' % (f, f & ~1))
        break
else:
    sys.exit('no PT_GNU_STACK')
