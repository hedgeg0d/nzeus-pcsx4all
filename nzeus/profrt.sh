#!/bin/bash
# compiler-rt's profile runtime (PGO) for the console: mipsel, static, same code model as the players.
# The sources: a sparse clone of llvm-project at the clang version used (here llvmorg-23.1.5):
#   git clone --depth 1 --filter=blob:none --sparse -b llvmorg-23.1.5 https://github.com/llvm/llvm-project lp
#   git -C lp sparse-checkout set compiler-rt
set -e
C=$HOME/.cache/nzeus-research/compiler-rt-src/lp/compiler-rt
O=$HOME/.cache/nzeus-research/compiler-rt-src/build-mipsel
SY=$HOME/.cache/nzeus-research/sysroot-bookworm-mipsel
G=$SY/usr/lib/gcc/mipsel-linux-gnu/12
mkdir -p $O; rm -f $O/*.o $O/*.a
F=(--target=mipsel-linux-gnu --sysroot=$SY -B$G -I$SY/usr/include/mipsel-linux-gnu -march=mips32r2 -mfp32 -G0 -fno-pic
   -mno-abicalls -O2 -I$C/include -I$C/lib/profile -DCOMPILER_RT_HAS_UNAME=1 -DCOMPILER_RT_HAS_ATOMICS=1
   -DCOMPILER_RT_HAS_FCNTL_LCK=1 -fvisibility=hidden -w)
for f in GCDAProfiling InstrProfilingBuffer InstrProfiling InstrProfilingFile InstrProfilingInternal InstrProfilingMerge \
         InstrProfilingMergeFile InstrProfilingNameVar InstrProfilingPlatformLinux InstrProfilingPlatformOther \
         InstrProfilingUtil InstrProfilingValue InstrProfilingVersionVar InstrProfilingWriter; do
  clang "${F[@]}" -c $C/lib/profile/$f.c -o $O/$f.o
done
clang++ "${F[@]}" -I$SY/usr/include/c++/12 -I$SY/usr/include/mipsel-linux-gnu/c++/12 -fno-rtti -fno-exceptions \
  -c $C/lib/profile/InstrProfilingRuntime.cpp -o $O/InstrProfilingRuntime.o
llvm-ar rcs $O/libclang_rt.profile-mipsel.a $O/*.o
ls -la $O/libclang_rt.profile-mipsel.a
