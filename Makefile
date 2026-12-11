# Joe & Mac for the Nintendo DSi (and DS), built with BlocksDS.
#
#   make                 -> joemac.nds
#   make DECOMP=path     use another checkout of joemac-decomp (default: the submodule)
#
# The game is the C of joemac-decomp (port/decomp, port/zdecomp) on its
# runtime (port/runtime) and its front-end API (port/api); this repository
# only has the DS side (source/: the ARM9; arm7/: the ARM7). No ROM data is built in: the game reads
# your ROM from the SD card at run time (see README.md).

BLOCKSDS            ?= /opt/blocksds/core
WONDERFUL_TOOLCHAIN ?= /opt/wonderful
ARM_NONE_EABI_PATH  ?= $(WONDERFUL_TOOLCHAIN)/toolchain/gcc-arm-none-eabi/bin/

NAME        := joemac
GAME_TITLE  := Joe & Mac
GAME_SUBTITLE := DSi port
GAME_AUTHOR := joemac-decomp
GAME_ICON   := $(BLOCKSDS)/sys/icon.gif

DECOMP      ?= joemac-decomp
P           := $(DECOMP)/port

# NitroFS (local testing only: put a ROM in nitrofs/ to have it built into the
# .nds. Never commit or share such a build.)
NITROFSDIR  := $(wildcard nitrofs)

# The ARM7's program is ours (arm7/): libnds's usual ARM7 work plus the
# YM2612's synthesis
ARM7_OURS    = $(BUILDDIR)/arm7.elf
ARM7ELF      = $(ARM7_OURS)
# make ARM7=default: BlocksDS's own ARM7 instead (no FM sound; the PSG
# still plays)
ifeq ($(ARM7),default)
ARM7ELF      = $(BLOCKSDS)/sys/default_arm7/arm7.elf
endif

BUILDDIR    := build
ELF         := $(BUILDDIR)/$(NAME).elf
MAP         := $(BUILDDIR)/$(NAME).map
ROM         := $(NAME).nds

PREFIX      := $(ARM_NONE_EABI_PATH)arm-none-eabi-
CC          := $(PREFIX)gcc
LD          := $(PREFIX)gcc

# ---- sources ----
SRC_DS      := $(wildcard source/*.c)
SRC_GAME    := $(wildcard $(P)/decomp/*.c) $(wildcard $(P)/zdecomp/*.c) \
               $(P)/runtime/md.c $(P)/runtime/vdp.c $(P)/runtime/z80bus.c $(P)/runtime/z80/z80.c \
               $(P)/runtime/audio.c $(P)/runtime/ym3438/ym3438.c $(P)/runtime/decomp_rt.c \
               $(P)/api/game.c $(P)/api/levelmap.c
GEN         := $(BUILDDIR)/gen
SRC_GEN     := $(GEN)/decomp_table.c

# Objects: the game's under build/game/, ours under build/ds/
OBJ_DS      := $(patsubst source/%.c,$(BUILDDIR)/ds/%.o,$(SRC_DS))
OBJ_GAME    := $(patsubst $(P)/%.c,$(BUILDDIR)/game/%.o,$(SRC_GAME))
OBJ_GEN     := $(BUILDDIR)/gen/decomp_table.o
OBJS        := $(OBJ_DS) $(OBJ_GAME) $(OBJ_GEN)

# ---- flags ----
DEFINES     := -D__NDS__ -D__BLOCKSDS__ -DARM9 -DMD_LEAN
ARCH        := -mthumb -mcpu=arm946e-s+nofp
SPECS       := $(BLOCKSDS)/sys/crts/ds_arm9.specs
LIBDIRS     := $(BLOCKSDS)/libs/libnds
INCLUDES    := -Icommon -I$(P)/runtime -I$(P)/api -I$(GEN) $(foreach d,$(LIBDIRS),-I$(d)/include)
OPT         ?= -O2
ifneq ($(AUTOPLAY),)
DEFINES     += -DAUTOPLAY $(if $(STAGE),-DAUTOPLAY_STAGE=$(STAGE)) $(if $(FOLLOW),-DAUTOPLAY_FOLLOW)
endif
CFLAGS      := $(OPT) -Wall -Wno-unused-function -ffunction-sections -fdata-sections \
               $(ARCH) $(DEFINES) $(INCLUDES) -specs=$(SPECS)
# The game's C is someone else's code style: keep its warnings down.
# GAME_ARCH: ARM or Thumb code for the game (ARM is faster from the cache)
GAME_ARCH   ?= -marm
CFLAGS_GAME := $(CFLAGS) -w $(GAME_ARCH)
LDFLAGS     := $(ARCH) $(foreach d,$(LIBDIRS),-L$(d)/lib) -Wl,-Map,$(MAP) -Wl,--gc-sections \
               -Wl,--start-group -lnds9 -lc -lm -Wl,--end-group -specs=$(SPECS)

# ---- the ARM7: built as BlocksDS's own ARM7 template builds it (Thumb;
# files named *.arm.c as ARM code with long calls; no section garbage
# collection) ----
SRC_ARM7    := $(wildcard arm7/*.c)
OBJ_ARM7    := $(patsubst arm7/%.c,$(BUILDDIR)/arm7/%.o,$(SRC_ARM7))
SPECS7      := $(BLOCKSDS)/sys/crts/ds_arm7.specs
ARCH7       := -mthumb -mcpu=arm7tdmi
# Newer BlocksDS (from late November 2026) runs the ARM7's FIFO handlers in a
# thread of their own, which the main loop has to yield to; older ones (1.24
# and before) run them in the interrupt, and the ARM7 has no threads. The
# ARM7 linker script has the FIFO thread's TLS section only in the newer.
ARM7_THREADS := $(shell grep -q __tls_fifo_start $(BLOCKSDS)/sys/crts/ds_arm7.ld 2>/dev/null && echo 1)
CFLAGS7     := -O2 -Wall -ffunction-sections -fdata-sections $(ARCH7) -D__NDS__ -D__BLOCKSDS__ -DARM7 \
               $(if $(ARM7_THREADS),-DARM7_THREADS) \
               -Icommon $(foreach d,$(LIBDIRS),-I$(d)/include) -specs=$(SPECS7)
LDFLAGS7    := $(ARCH7) $(foreach d,$(LIBDIRS),-L$(d)/lib) -Wl,-Map,$(BUILDDIR)/arm7.map \
               -Wl,--start-group -lnds7 -lc -Wl,--end-group -specs=$(SPECS7)

V := $(if $(filter 1,$(VERBOSE)),,@)

.PHONY: all clean

all: $(ROM)

ifneq ($(NITROFSDIR),)
NDSTOOL_ARGS := -d $(NITROFSDIR)
endif

$(ROM): $(ELF) $(ARM7ELF)
	@echo "  NDSTOOL $@"
	$(V)$(BLOCKSDS)/tools/ndstool/ndstool -c $@ -7 $(ARM7ELF) -9 $(ELF) \
		-b $(GAME_ICON) "$(GAME_TITLE);$(GAME_SUBTITLE);$(GAME_AUTHOR)" $(NDSTOOL_ARGS)

$(ARM7_OURS): $(OBJ_ARM7)
	@echo "  LD      $@"
	$(V)$(LD) -o $@ $(OBJ_ARM7) $(LDFLAGS7)

$(BUILDDIR)/arm7/%.o: arm7/%.c
	@echo "  CC      $<"
	@mkdir -p $(@D)
	$(V)$(CC) $(CFLAGS7) -MMD -MP -c -o $@ $<

$(BUILDDIR)/arm7/%.arm.o: arm7/%.arm.c
	@echo "  CC      $<"
	@mkdir -p $(@D)
	$(V)$(CC) $(CFLAGS7) -MMD -MP -marm -mlong-calls -c -o $@ $<

$(ELF): $(OBJS)
	@echo "  LD      $@"
	$(V)$(LD) -o $@ $(OBJS) $(LDFLAGS)

# The C-only build's dispatcher: every decompiled routine by address
# (joemac-decomp's tools; rewritten only when the list changes)
$(GEN)/decomp_list.txt: FORCE
	@mkdir -p $(GEN)
	$(V)python3 $(DECOMP)/tools/decomp/collect.py $(P)/decomp $@ $(GEN)/decomp_list.h
$(GEN)/decomp_table.c: $(GEN)/decomp_list.txt $(DECOMP)/tools/decomp/ctable.py
	$(V)python3 $(DECOMP)/tools/decomp/ctable.py $< $@
FORCE:

$(BUILDDIR)/ds/%.o: source/%.c
	@echo "  CC      $<"
	@mkdir -p $(@D)
	$(V)$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(BUILDDIR)/game/%.o: $(P)/%.c | $(GEN)/decomp_table.c
	@echo "  CC      $<"
	@mkdir -p $(@D)
	$(V)$(CC) $(CFLAGS_GAME) -MMD -MP -c -o $@ $<

$(BUILDDIR)/gen/%.o: $(GEN)/%.c
	@echo "  CC      $<"
	$(V)$(CC) $(CFLAGS_GAME) -MMD -MP -c -o $@ $<

clean:
	rm -rf $(BUILDDIR) $(ROM)

-include $(OBJS:.o=.d) $(OBJ_ARM7:.o=.d)
