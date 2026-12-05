#!/bin/bash
# Build the SCPU drawing worker image: OUT/scpu-gpu.img
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); OUT=${1:-$HERE/out}
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
# Compile in OUT with relative paths through the link OUT/nzsrc: GCC keys a profile to the source
# and object paths, so the bundled profile then fits any checkout and any OUT.
ln -sfn "$(cd "$HERE/../.." && pwd)" "$OUT/nzsrc"
cd "$OUT"
S=nzsrc/src; HERE=nzsrc/nzeus/avp
# Toolchain: Debian 12's gcc-12-mipsel-linux-gnu on PATH and the Debian 12 mipsel sysroot in NZSYS
# (or SYSROOT, as for the Makefile). ~/.cache/nzeus-gcc/env sets both on the machine this was made on.
[ -f ~/.cache/nzeus-gcc/env ] && source ~/.cache/nzeus-gcc/env
NZSYS=${NZSYS:-${SYSROOT:-$HOME/.cache/nzeus-research/sysroot-bookworm-mipsel}}
P=mipsel-linux-gnu-
# MIPS32 release 1 (Config.AR=0), no FPU use, no traps (no exception vectors of our own).
# Jump tables are plain R_MIPS_32 words in .rodata, which the loader relocates.
# SCPU_OPT: optimization level (default -O3).
# PGO (gpubench, SCPU alone: -O2 19.08, -O3 + jump tables 18.88, -O3 + PGO 18.56 ms/frame):
#   default: the bundled profile nzeus/pgo/scpu-gpu.gcda.gz (stale after renderer changes: retrain);
#   SCPU_PGO=FILE.gpurec: train under qemu-mipsel on that recording (scpu-pgo-train.c, SCPU_PGO_SHARE
#   rows of 12, default 8); add SCPU_PGO_SAVE=1 to store the new profile as the bundled one;
#   SCPU_PGO=0: no PGO.
SCPU_PGO=${SCPU_PGO:-bundled}
F=(-march=mips32 -mtune=24kc ${SCPU_OPT:--O3} -mno-abicalls -fno-pic -G0 -fno-stack-protector -fno-strict-aliasing
   -mno-check-zero-division ${SCPU_EXTRA:-} -ffunction-sections -fdata-sections -w
   -DNZ_ROW_SPLIT ${NZ_AVP_DEBUG:+-DNZ_AVP_DEBUG} -DHW_SCALE -DUSE_GPULIB -DGPU_UNAI -DUSE_BGR15 -DNZ_VRAM_STRIDE=${VRAM_STRIDE:-1024}
   '-DINLINE=static __inline__' '-Dasm=__asm__ __volatile__'
   -I"$S" -I"$S/gpu/gpu_unai" -I"$S/port/sdl" -I"$S/plugin_lib" -I"$S/port/common" -I"nzsrc/nzeus/sdlshim" -I"$HERE"
   --sysroot="$NZSYS")
sed -n '/^const unsigned char cmd_lengths\[256\]/,/^};/p' "$S/gpu/gpulib/gpu.c" > cmd_lengths.inc
${P}gcc-12 "${F[@]}" -c "$HERE/scpu_start.S" -o "$OUT/scpu_start.o"
${P}gcc-12 "${F[@]}" -ffreestanding -fno-builtin -I. -c "$HERE/scpu_main.c" -o "$OUT/scpu_main.o"
CXXF=(-fno-exceptions -fno-rtti -fno-threadsafe-statics -isystem "$NZSYS/usr/include/mipsel-linux-gnu/c++/12")
PGO=()
rm -f scpu_gpulib_if.gcda
if [ "$SCPU_PGO" = bundled ]; then
	# The .gcda is looked up next to the object, under the object's name.
	gzip -dc "$HERE/../pgo/scpu-gpu.gcda.gz" > scpu_gpulib_if.gcda
	PGO=(-fprofile-use -fprofile-correction)
elif [ "$SCPU_PGO" != 0 ]; then
	# Same object path for training and use: the .gcda lands next to it and is found again.
	${P}g++-12 "${F[@]}" "${CXXF[@]}" -fprofile-generate -fprofile-update=single \
		-c "$S/gpu/gpu_unai/gpulib_if.cpp" -o scpu_gpulib_if.o
	${P}gcc-12 "${F[@]}" -I. -c "$HERE/scpu-pgo-train.c" -o scpu-pgo-train.o
	${P}g++-12 -march=mips32 -static --sysroot="$NZSYS" scpu-pgo-train.o scpu_gpulib_if.o \
		-fprofile-generate -o scpu-pgo-train
	qemu-mipsel ./scpu-pgo-train "$SCPU_PGO"
	[ "${SCPU_PGO_SAVE:-0}" = 1 ] && gzip -9n < scpu_gpulib_if.gcda > "$HERE/../pgo/scpu-gpu.gcda.gz"
	PGO=(-fprofile-use -fprofile-correction)
fi
${P}g++-12 "${F[@]}" "${CXXF[@]}" "${PGO[@]}" -c "$S/gpu/gpu_unai/gpulib_if.cpp" -o scpu_gpulib_if.o
LIBGCC=$(${P}gcc-12 -print-libgcc-file-name)
${P}ld -EL --emit-relocs --gc-sections -T "$HERE/scpu.ld" -o "$OUT/scpu-gpu.elf" \
	"$OUT/scpu_start.o" "$OUT/scpu_main.o" "$OUT/scpu_gpulib_if.o" "$LIBGCC"
if ${P}objdump -d "$OUT/scpu-gpu.elf" | grep -E '\s(teq|tne|tge|tlt|break|syscall|ext|ins|seb|seh|wsbh|rotr|lwc1|swc1|ldc1|sdc1|mtc1|mfc1|cfc1|ctc1)\s'; then
	echo "ERROR: forbidden instruction in the SCPU image"; exit 1; fi
if ${P}readelf -S "$OUT/scpu-gpu.elf" | grep -q '\.init_array.*[0-9a-f]\{8\} [0-9a-f]\{6\} 0*[1-9a-f]'; then
	echo "ERROR: static constructors (not run by scpu_start.S)"; exit 1; fi
python3 "$HERE/mkimage.py" "$OUT/scpu-gpu.elf" "$OUT/scpu-gpu.img"
${P}size "$OUT/scpu-gpu.elf"
# Check the loader's relocation against a direct link at a sample base (must be byte-identical)
sed 's/  \. = 0;/  . = 0x84b10000;/' "$HERE/scpu.ld" > "$OUT/scpu-at.ld"
${P}ld -EL --gc-sections -T "$OUT/scpu-at.ld" -o "$OUT/at.elf" \
	"$OUT/scpu_start.o" "$OUT/scpu_main.o" "$OUT/scpu_gpulib_if.o" "$LIBGCC"
${P}objcopy -O binary -j .text -j .rodata -j .data "$OUT/at.elf" "$OUT/at.bin"
python3 - "$OUT/scpu-gpu.img" "$OUT/at.bin" <<'PY'
import struct, sys
d = open(sys.argv[1], 'rb').read()
m, fb, tot, nr, ent = struct.unpack_from('<5I', d)
img = bytearray(d[20:20 + fb]); rel = struct.unpack_from(f'<{nr}I', d, 20 + fb); base = 0x84b10000
for r in rel:
    off, t = r & 0xfffffff, r >> 28
    w, = struct.unpack_from('<I', img, off)
    if t == 1: w = (w + base) & 0xffffffff
    elif t == 2: w = (w & 0xfc000000) | (((w & 0x3ffffff) + (base >> 2)) & 0x3ffffff)
    elif t == 3: w = (w & 0xffff0000) | ((w + (base >> 16)) & 0xffff)
    struct.pack_into('<I', img, off, w)
if bytes(img) != open(sys.argv[2], 'rb').read():
    sys.exit('ERROR: relocated image differs from a direct link')
print('relocation check: identical to a direct link at 0x84b10000')
PY
