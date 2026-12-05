# Builds nzeus-ps1: PCSX4ALL (with its MIPS dynamic recompiler) + the SDL shim,
# for the NZEUS console (MIPS 74Kc, Debian 12 mipsel).
#
#   make -C nzeus                 # -O3, LTO and the profile in pgo/ (PGO)
#   make -C nzeus PGO=0           # without the profile
#   make -C nzeus pgo-gen         # a build that records a new profile (see README)
#   make -C nzeus pgo-merge RAW="a.profraw b.profraw"
#
# Needs clang + lld, a Debian 12 mipsel sysroot in SYSROOT, and the
# nzeus-emulators tree in NZEUS_EMULATORS (the screen, sound, GE and menu code
# shared with the other players lives in its common/).
HERE := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
.DEFAULT_GOAL := all
SYSROOT ?= $(HOME)/.cache/nzeus-research/sysroot-bookworm-mipsel
NZEUS_EMULATORS ?= $(HOME)/Projects/nzeus-emulators
TOOLCHAIN ?= clang
ifeq ($(TOOLCHAIN),gcc)
OUT ?= $(HERE)out-gcc
else
OUT ?= $(HERE)out
endif
GCCDIR := $(SYSROOT)/usr/lib/gcc/mipsel-linux-gnu/12
GUI := $(NZEUS_EMULATORS)/common
S := $(abspath $(HERE)../src)
SDL_SHIM ?= $(HERE)sdlshim/sdlshim.c

# PGO: the profile in pgo/ (taken with `make pgo-gen` on the console)
PGO ?= $(if $(filter gcc,$(TOOLCHAIN)),0,1)
PROFILE ?= $(OUT)/nzeus-ps1.profdata
# compiler-rt's profile runtime for mipsel (nzeus/profrt.sh builds it), for pgo-gen only
PROFRT ?= $(HOME)/.cache/nzeus-research/compiler-rt-src/build-mipsel/libclang_rt.profile-mipsel.a

# VRAM rows this many pixels apart (1024 on the PS1): with 1040 the rows stop
# fighting over the same few sets of the 74Kc's data cache; the renderer took
# 26% less time on a recording of Crash Bandicoot (gpubench), same picture
VRAM_STRIDE ?= 1040

OPT ?= -O3
LTO ?= 1
ARCH := -march=mips32r2 -mfp32
ifeq ($(LTO),1)
OPT_C := $(OPT) -flto
# lld's LTO puts small data in .sdata (gp-relative) unless told not to, which this
# non-PIC, -G0 program cannot use
OPT_LD := $(OPT) -flto
ifeq ($(TOOLCHAIN),clang)
OPT_LD += -Wl,-mllvm,-mips-ssection-threshold=0
endif
else
OPT_C := $(OPT)
OPT_LD := $(OPT)
endif
ifeq ($(PGO),1)
ifneq ($(TOOLCHAIN),clang)
$(error The bundled PGO profile requires TOOLCHAIN=clang)
endif
OPT_C += -fprofile-instr-use=$(PROFILE) -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date
endif

# ccache when it is installed (CCACHE= turns it off)
CCACHE ?= $(shell command -v ccache)
ifeq ($(TOOLCHAIN),gcc)
CROSS_COMPILE ?= mipsel-linux-gnu-
GCC_SUFFIX ?=
ARCH += -mtune=74kc
CC := $(CCACHE) $(CROSS_COMPILE)gcc$(GCC_SUFFIX) --sysroot=$(SYSROOT)
CXX := $(CCACHE) $(CROSS_COMPILE)g++$(GCC_SUFFIX) --sysroot=$(SYSROOT) -isystem $(SYSROOT)/usr/include/mipsel-linux-gnu/c++/12
else ifeq ($(TOOLCHAIN),clang)
CXX := $(CCACHE) clang++ --target=mipsel-linux-gnu --sysroot=$(SYSROOT) -fuse-ld=lld -B$(GCCDIR) -L$(GCCDIR) \
      -I$(SYSROOT)/usr/include/c++/12 -I$(SYSROOT)/usr/include/mipsel-linux-gnu/c++/12 -I$(SYSROOT)/usr/include/mipsel-linux-gnu
CC := $(CCACHE) clang --target=mipsel-linux-gnu --sysroot=$(SYSROOT) -fuse-ld=lld -B$(GCCDIR) -L$(GCCDIR) \
      -I$(SYSROOT)/usr/include/mipsel-linux-gnu
else
$(error Unknown TOOLCHAIN=$(TOOLCHAIN))
endif
WARN_CFLAGS ?= -w
CFLAGS := $(ARCH) $(OPT_C) -G0 -fno-pic -mno-abicalls -fno-strict-aliasing $(WARN_CFLAGS) \
      -ffunction-sections -fdata-sections -std=gnu99 \
      -DSHMEM_MIRRORING -DUSE_BGR15 -DHW_SCALE -DFORCE_MEMCPY32 -DXA_HACK -DPSXREC -Dmips \
      -DSPU_PCSXREARMED -DUSE_GPULIB -DGPU_UNAI -DSPU_UPDATE_FREQ_DEFAULT=2 -DFORCED_XA_UPDATES_DEFAULT=1 \
      -DNZ_VRAM_STRIDE=$(VRAM_STRIDE) -DHAVE_SDL '-DMCD1_FILE="mcd001.mcr"' '-DMCD2_FILE="mcd002.mcr"' \
      '-DINLINE=static __inline__' '-Dasm=__asm__ __volatile__' \
      -I$(S) -I$(S)/spu/spu_pcsxrearmed -I$(S)/gpu/gpu_unai -I$(S)/port/sdl -I$(S)/plugin_lib \
      -I$(S)/port/common -I$(HERE)sdlshim -MMD -MP $(EXTRA_CFLAGS)
# Reproducible: no checkout paths in the program (assert messages use __FILE__), and __DATE__ /
# __TIME__ (the menu's "Built on") from the last commit, so the same commit and toolchain give the
# same binary in any directory. Override with SOURCE_DATE_EPOCH=seconds.
SOURCE_DATE_EPOCH ?= $(shell git -C $(HERE) log -1 --format=%ct 2>/dev/null)
ifneq ($(SOURCE_DATE_EPOCH),)
export SOURCE_DATE_EPOCH
endif
CFLAGS += -ffile-prefix-map=$(abspath $(HERE)..)/= -ffile-prefix-map=$(abspath $(NZEUS_EMULATORS))/=nzeus-emulators/

SRCS := r3000a misc plugins psxmem psxhw psxcounters psxdma psxbios psxhle psxevents psxcommon \
 plugin_lib/plugin_lib plugin_lib/pl_sshot plugin_lib/perfmon psxinterpreter mdec decode_xa cdriso cdrom ppf sio pad \
 gte cheat gpu/gpulib/gpu gpu/gpulib/vout_port \
 spu/spu_pcsxrearmed/spu spu/spu_pcsxrearmed/dma spu/spu_pcsxrearmed/freeze spu/spu_pcsxrearmed/out \
 spu/spu_pcsxrearmed/nullsnd spu/spu_pcsxrearmed/registers spu/spu_pcsxrearmed/sdl \
 port/sdl/port port/common/frontend port/common/cdrom_hacks \
 recompiler/mips/recompiler recompiler/mips/mem_mapping recompiler/mips/mips_codegen recompiler/mips/mips_disasm
CXXSRCS := gpu/gpu_unai/gpulib_if
OBJS := $(addprefix $(OUT)/obj/,$(addsuffix .o,$(subst /,_,$(CXXSRCS)))) $(addprefix $(OUT)/obj/,$(addsuffix .o,$(subst /,_,$(SRCS)))) \
        $(OUT)/obj/host_asm.o $(OUT)/obj/sdlshim.o $(OUT)/obj/gpurec.o $(OUT)/obj/hw_sound.o $(OUT)/obj/btcopy.o $(OUT)/obj/hw_ge.o $(OUT)/obj/gameui.o $(OUT)/obj/gamefont.o $(OUT)/obj/font8.o

$(OUT)/nzeus-ps1.profdata: $(HERE)pgo/nzeus-ps1.profdata.gz
	@mkdir -p $(dir $@)
	gzip -dc $< > $@.tmp
	mv $@.tmp $@

# BENCH=1: benchmark build: input record/replay, frame timing and picture CRCs
# (NZ_BENCH in sdlshim.c; see BENCHMARKS.md and bench/)
ifeq ($(BENCH),1)
CFLAGS += -DNZ_BENCH
endif

# PROF=1: the sampling profiler (prof.c) built in; the program is static, so
# LD_PRELOAD cannot add it
ifeq ($(PROF),1)
OBJS += $(OUT)/obj/prof.o
endif

# NZ_AVP=1: the emulator can split the drawing with the AVP (any VRAM_STRIDE; enabled at
#  run time with NZ_AVP=rows-of-12 and NZ_AVP_IMG=scpu-gpu.img, built by avp/build-scpu.sh)
ifeq ($(NZ_AVP),1)
OBJS += $(OUT)/obj/nz_avp_host.o
CFLAGS += -DNZ_AVP_SPLIT -DNZ_ROW_SPLIT -I$(HERE)avp $(if $(NZ_AVP_DEBUG),-DNZ_AVP_DEBUG)
endif

all: $(OUT)/nzeus-ps1

# (the stack flag: see fix-gnu-stack.py)
$(OUT)/nzeus-ps1: $(OBJS)
	$(CXX) $(ARCH) -G0 -fno-pic -mno-abicalls $(OPT_LD) -static -Wl,-z,execstack -Wl,--gc-sections $(EXTRA_LDFLAGS) $^ $(SYSROOT)/usr/lib/mipsel-linux-gnu/libz.a -lm -lpthread -lrt -o $@
	python3 $(HERE)fix-gnu-stack.py $@

define rule
$(OUT)/obj/$(subst /,_,$(1)).o: $(S)/$(1).c
	@mkdir -p $(OUT)/obj
	$(CC) $(CFLAGS) -c $$< -o $$@
endef
$(foreach f,$(SRCS),$(eval $(call rule,$(f))))
$(OUT)/obj/gpu_gpu_unai_gpulib_if.o: $(S)/gpu/gpu_unai/gpulib_if.cpp
	@mkdir -p $(OUT)/obj
	$(CXX) $(subst -std=gnu99,-std=gnu++03 -fno-rtti -fno-exceptions,$(CFLAGS)) -c $< -o $@

$(OUT)/obj/host_asm.o: $(S)/recompiler/mips/host_asm.S
	@mkdir -p $(OUT)/obj
	$(CC) $(CFLAGS) -x assembler-with-cpp -c $< -o $@
$(OUT)/obj/sdlshim.o: $(SDL_SHIM) $(GUI)/hw_ge.h $(GUI)/gameui.h $(GUI)/select_hold.h
	@mkdir -p $(OUT)/obj
	$(CC) $(CFLAGS) -I$(GUI) -c $< -o $@
$(OUT)/obj/gpurec.o: $(HERE)gpurec.c
	@mkdir -p $(OUT)/obj
	$(CC) $(CFLAGS) -c $< -o $@
$(OUT)/obj/prof.o: $(HERE)prof.c
	@mkdir -p $(OUT)/obj
	$(CC) $(subst -w ,,$(CFLAGS)) -Wall -c $< -o $@
$(OUT)/obj/font8.o: $(GUI)/font8.c $(GUI)/font8.h
	@mkdir -p $(OUT)/obj
	$(CC) $(CFLAGS) -I$(GUI) -c $< -o $@
$(OUT)/obj/hw_sound.o: $(GUI)/hw_sound.c $(GUI)/hw.h $(GUI)/btcopy.h
	@mkdir -p $(OUT)/obj
	$(CC) $(CFLAGS) -I$(GUI) -c $< -o $@
$(OUT)/obj/btcopy.o: $(GUI)/btcopy.c $(GUI)/btcopy.h
	@mkdir -p $(OUT)/obj
	$(CC) $(CFLAGS) -I$(GUI) -c $< -o $@
$(OUT)/obj/hw_ge.o: $(GUI)/hw_ge.c $(GUI)/hw_ge.h
	@mkdir -p $(OUT)/obj
	$(CC) $(CFLAGS) -I$(GUI) -c $< -o $@
$(OUT)/obj/gameui.o: $(GUI)/gameui.c $(GUI)/gameui.h $(GUI)/gamefont.h $(GUI)/font8.h $(GUI)/hw_ge.h
	@mkdir -p $(OUT)/obj
	$(CC) $(CFLAGS) -I$(GUI) -c $< -o $@
$(OUT)/obj/gamefont.o: $(GUI)/gamefont.c $(GUI)/gamefont.h
	@mkdir -p $(OUT)/obj
	$(CC) $(CFLAGS) -I$(GUI) -c $< -o $@

# gpubench: the GPU (gpulib + Unai) alone, playing back a gpurec recording
GPUBENCH_OBJS := $(OUT)/obj/gpu_gpu_unai_gpulib_if.o $(OUT)/obj/gpu_gpulib_gpu.o $(OUT)/obj/gpubench.o
# NZ_AVP=1: gpubench that can split the drawing with the AVP (SCPU).
#  The SCPU image is built by avp/build-scpu.sh.
ifeq ($(NZ_AVP),1)
GPUBENCH_OBJS += $(OUT)/obj/nz_avp_host.o
$(OUT)/obj/nz_avp_host.o: $(HERE)avp/nz_avp_host.c $(HERE)avp/nz_avp.h
	@mkdir -p $(OUT)/obj
	$(CC) $(CFLAGS) -c $< -o $@
endif
gpubench: $(OUT)/gpubench
$(OUT)/gpubench: $(GPUBENCH_OBJS)
	$(CXX) $(ARCH) -G0 -fno-pic -mno-abicalls $(OPT_LD) -static -Wl,-z,execstack -Wl,--gc-sections $(EXTRA_LDFLAGS) $^ -lm -lpthread -o $@
	python3 $(HERE)fix-gnu-stack.py $@
$(OUT)/obj/gpubench.o: $(HERE)gpubench.c
	@mkdir -p $(OUT)/obj
	$(CC) $(CFLAGS) -c $< -o $@

ifeq ($(PGO),1)
$(OBJS) $(OUT)/obj/gpubench.o: $(PROFILE)
endif

# A build that counts how often each piece of code runs: play with it on the
# console (LLVM_PROFILE_FILE=/somewhere/%p.profraw), then pgo-merge the files.
pgo-gen:
	$(MAKE) -f $(HERE)Makefile OUT=$(HERE)out-pgo-gen OPT=-O2 LTO=0 PGO=0 \
		EXTRA_CFLAGS=-fprofile-instr-generate \
		"EXTRA_LDFLAGS=-Wl,-u,__llvm_profile_runtime -Wl,--whole-archive $(PROFRT) -Wl,--no-whole-archive"

pgo-merge:
	@mkdir -p $(dir $(PROFILE))
	llvm-profdata merge -o $(PROFILE) $(RAW)

clean:
	rm -rf $(OUT) $(HERE)out-pgo-gen

# (the headers each object was built from: the renderer is mostly headers)
-include $(wildcard $(OUT)/obj/*.d)

.PHONY: all gpubench pgo-gen pgo-merge clean
