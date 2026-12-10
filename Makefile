# Joe & Mac for the Nintendo DSi (and DS), built with BlocksDS.
#
#   make                 -> joemac.nds
#   make DECOMP=path     use another checkout of joemac-decomp (default: the submodule)
#
# The game is the C of joemac-decomp (port/decomp, port/zdecomp) on its
# runtime (port/runtime) and its front-end API (port/api); this repository
# only has the DS side (source/). No ROM data is built in: the game reads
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

ARM7ELF     := $(BLOCKSDS)/sys/default_arm7/arm7.elf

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
INCLUDES    := -I$(P)/runtime -I$(P)/api -I$(GEN) $(foreach d,$(LIBDIRS),-I$(d)/include)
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
LDFLAGS     := $(ARCH) $(foreach d,$(LIBDIRS),-L$(d)/lib) -Wl,-Map,$(MAP) -Wl,--gc-sections -Wl,--defsym=__dtcm_data_size=8192 \
               -Wl,--start-group -lnds9 -lc -lm -Wl,--end-group -specs=$(SPECS)

V := $(if $(filter 1,$(VERBOSE)),,@)

.PHONY: all clean

all: $(ROM)

ifneq ($(NITROFSDIR),)
NDSTOOL_ARGS := -d $(NITROFSDIR)
endif

$(ROM): $(ELF)
	@echo "  NDSTOOL $@"
	$(V)$(BLOCKSDS)/tools/ndstool/ndstool -c $@ -7 $(ARM7ELF) -9 $(ELF) \
		-b $(GAME_ICON) "$(GAME_TITLE);$(GAME_SUBTITLE);$(GAME_AUTHOR)" $(NDSTOOL_ARGS)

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

-include $(OBJS:.o=.d)
