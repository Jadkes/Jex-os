# SPDX-License-Identifier: GPL-2.0-only
#
# Makefile - JexOS build system
#
# Targets:
#   all             Build kernel + disk image + boot image (default)
#   run             Boot in QEMU via GRUB (GUI) [default]
#   run-native      Boot in QEMU via the custom stage-1/2 bootloader
#   boot            Alias for run-native
#   clean           Remove build artifacts
#   distclean       Remove everything (incl. build directory)
#   docs            Generate Doxygen HTML documentation
#   iso             Build bootable GRUB ISO
#   help            Show this help
#
# Options:
#   V=1             Verbose output (show full commands)
#   DEBUG=1         Build with ftrace instrumentation

## Toolchain 
CC        = gcc
AS        = as
LD        = ld
HOSTCC    = gcc
OBJCOPY   = objcopy
NM        = nm
PYTHON    = python3
QEMU      = qemu-system-i386

## QEMU options shared by all run targets
# out.mixing-engine=off matters: with QEMU's software mixer in the path the
# AC'97 voice is fed a full mixer window per audio timer tick, which runs the
# stream ~2.3x faster than the codec rate.  Bypassing it hands the samples to
# the backend and the DMA position advances at the programmed 44.1 kHz.
# It also turns fixed settings off, so each voice opens the backend at its own
# format -- no resampler in the path.  That works because pa accepts
# 44.1 kHz / s16 / stereo and PipeWire converts to the device rate itself;
# a backend that insists on 48 kHz would play the stream fast.
QEMU_OPTS = -serial stdio \
            -smp 4 \
            -machine pcspk-audiodev=audio0 \
            -audiodev pa,id=audio0,out.mixing-engine=off \
            -netdev user,id=net0,hostfwd=tcp::8080-:80 \
            -device rtl8139,netdev=net0 \
            -device AC97,audiodev=audio0

## Architecture 
# -mno-80387 is a correctness guard, not an optimization.  Nothing saves the
# x87 state across a task switch, so a float in kernel C would silently
# corrupt whatever the preempted task had in its registers.  With the flag,
# such a float compiles to a soft-float call that nothing provides and the
# link fails -- loud, immediate, and impossible to miss.  See TODO.md
# "FPU/SSE State" before removing it.
CFLAGS    = -m32 -march=i486 -ffreestanding -std=gnu99 -fno-pie -fno-stack-protector
CFLAGS   += -mno-80387
CFLAGS   += -O2 -Wall -Wextra
CFLAGS   += -fno-omit-frame-pointer
CFLAGS   += -Isrc/include -Isrc/tests
ASFLAGS   = --32
LDFLAGS   = -m elf_i386 -T linker.ld -nostdlib

# ftrace support (see src/debug/ftrace.c)
ifeq ($(DEBUG),1)
CFLAGS += -finstrument-functions
endif

# Scheduler switch tracing: per-context-switch SAVE2/SW2 dumps for PID 2.
# Off by default -- it floods serial (~2000 lines/60s idle) and buries the
# boot log.  Enable with `make SWITCH_TRACE=1` when debugging the
# switch/trampoline path.
ifeq ($(SWITCH_TRACE),1)
CFLAGS += -DJEXOS_SWITCH_TRACE
endif

# Mutex-path counters (MTX f=/MTX-ALIVE) emitted from the tick handlers.
# Off by default -- two lines every ~200 slices forever.  Enable with
# `make MUTEX_TRACE=1` when a mutex wedge needs the transition counters.
ifeq ($(MUTEX_TRACE),1)
CFLAGS += -DJEXOS_MUTEX_TRACE
endif

## Output files
KERNEL    = jexos.bin
IMG       = jexos.img
ISO       = jexos.iso
DELIVERY  = jexosg.img
BUILD     = build
OBJ_DIR   = $(BUILD)/obj
BOOT_IMG  = jexos.boot.img

## GRUB menu wait.  measurement runs set this to 0 so the host timing
## does not include menu idle time.
GRUB_TIMEOUT ?= 5

## Build flavors: make / make debug / make test
#   debug: JEXOS_DEBUG  -- insanely verbose serial logging, normal shell boot
#   test:  JEXOS_SELFTEST -- same core + boots straight into the self-test
#          suite and exits QEMU via the isa-debug-exit port when done.
#   Each flavor gets its own object dir and artifact names so flavors
#   never clobber each other's stale objects.
FLAVOR =
ifeq ($(FLAVOR),debug)
CFLAGS   += -DJEXOS_DEBUG
KERNEL    = jexos-debug.bin
IMG       = jexos-debug.img
ISO       = jexos-debug.iso
DELIVERY  = jexosg-debug.img
OBJ_DIR   = $(BUILD)/obj-debug
endif
ifeq ($(FLAVOR),test)
CFLAGS   += -DJEXOS_SELFTEST -DJEXOS_DEBUG
KERNEL    = jexos-test.bin
IMG       = jexos-test.img
ISO       = jexos-test.iso
DELIVERY  = jexosg-test.img
OBJ_DIR   = $(BUILD)/obj-test
# The v3 driver has one global mount, so its fixture tests can only mount
# their own images when the live root is v2.  Keep this flavor on v2 and let
# `run-test-v3` exercise the production v3 image through the compat layer.
ROOTFS_VERSION = 2
endif
ifeq ($(FLAVOR),boottime)
# Measurement clone of the debug flavor: same kernel plus a boot timer.
CFLAGS   += -DJEXOS_BOOTTIME -DJEXOS_DEBUG
KERNEL    = jexos-boottime.bin
IMG       = jexos-boottime.img
ISO       = jexos-boottime.iso
DELIVERY  = jexosg-boottime.img
OBJ_DIR   = $(BUILD)/obj-boottime
endif
ifeq ($(FLAVOR),gfx)
# Linear-framebuffer build.  The regular kernel keeps VGA text; only this
# flavor sets the Multiboot VIDEO flag and gets a VBE mode from GRUB.
CFLAGS   += -DJEXOS_GFX
ASFLAGS  += --defsym JEXOS_GFX=1
KERNEL    = jexos-gfx.bin
IMG       = jexos-gfx.img
ISO       = jexos-gfx.iso
DELIVERY  = jexosg-gfx.img
BOOT_IMG  = $(BUILD)/jexos-gfx.boot.img
OBJ_DIR   = $(BUILD)/obj-gfx
endif
ifeq ($(FLAVOR),gfx-test)
# Same graphics path, but exits QEMU after the framebuffer self-test instead
# of starting the shell.  No rootfs image is needed for this flavor.
CFLAGS   += -DJEXOS_GFX -DJEXOS_GFX_TEST
ASFLAGS  += --defsym JEXOS_GFX=1
KERNEL    = jexos-gfx-test.bin
ISO       = jexos-gfx-test.iso
DELIVERY  = jexosg-gfx-test.img
BOOT_IMG  = $(BUILD)/jexos-gfx-test.boot.img
OBJ_DIR   = $(BUILD)/obj-gfx-test
endif
ifeq ($(FLAVOR),gfx-runtime)
# Runtime VBE switch spike.  JEXOS_GFX enables the framebuffer console in C,
# but ASFLAGS deliberately omit JEXOS_GFX so boot.s keeps the multiboot video
# flag clear: this flavor starts in normal VGA text mode.
CFLAGS   += -DJEXOS_GFX -DJEXOS_GFX_RUNTIME
KERNEL    = jexos-gfx-runtime.bin
IMG       = jexos-gfx-runtime.img
ISO       = jexos-gfx-runtime.iso
DELIVERY  = jexosg-gfx-runtime.img
BOOT_IMG  = $(BUILD)/jexos-gfx-runtime.boot.img
OBJ_DIR   = $(BUILD)/obj-gfx-runtime
endif
ifeq ($(FLAVOR),gfx-input)
# Input-capture variant of gfx-runtime.  The selftest holds LFB for longer so
# the host can inject PS/2 mouse motion and buttons through QEMU's monitor.
CFLAGS   += -DJEXOS_GFX -DJEXOS_GFX_RUNTIME -DJEXOS_GFX_INPUT_TEST
KERNEL    = jexos-gfx-input.bin
IMG       = jexos-gfx-input.img
ISO       = jexos-gfx-input.iso
DELIVERY  = jexosg-gfx-input.img
BOOT_IMG  = $(BUILD)/jexos-gfx-input.boot.img
OBJ_DIR   = $(BUILD)/obj-gfx-input
endif
ifeq ($(FLAVOR),gfx-widgets)
# Widget-demo variant of gfx-runtime.  Draws a libgfx window, button, text
# field and open menu, then dwells so the host can capture the framebuffer.
CFLAGS   += -DJEXOS_GFX -DJEXOS_GFX_RUNTIME -DJEXOS_GFX_WIDGETS_TEST
KERNEL    = jexos-gfx-widgets.bin
IMG       = jexos-gfx-widgets.img
ISO       = jexos-gfx-widgets.iso
DELIVERY  = jexosg-gfx-widgets.img
BOOT_IMG  = $(BUILD)/jexos-gfx-widgets.boot.img
OBJ_DIR   = $(BUILD)/obj-gfx-widgets
endif
ifeq ($(FLAVOR),gfx-apps)
# Phase-5 apps flavor: boots in normal VGA text, starts the text shell, and
# lets `paint`/`demo` switch to the LFB on demand.  Doom is compiled only
# into this flavor so the test images stay lean.
CFLAGS   += -DJEXOS_GFX -DJEXOS_GFX_APPS -DJEXOS_DOOM
KERNEL    = jexos-gfx-apps.bin
IMG       = jexos-gfx-apps.img
ISO       = jexos-gfx-apps.iso
DELIVERY  = jexosg-gfx-apps.img
BOOT_IMG  = $(BUILD)/jexos-gfx-apps.boot.img
OBJ_DIR   = $(BUILD)/obj-gfx-apps
IMG_DOOM_WAD = $(DOOM_WAD)
endif
BOOTSECT  = $(BUILD)/bootsect.bin
LOADER    = $(BUILD)/loader.bin
LOADER_ELF = $(BUILD)/loader.elf

## Source discovery
SRC_C     = $(shell find src -name '*.c' ! -path '*/lib/type.c' ! -path 'src/doom/*')
ifeq ($(FLAVOR),gfx-apps)
SRC_C    += $(shell find src/doom -name '*.c')
endif
SRC_S     = $(shell find src/arch -name '*.s' ! -name 'bootsect.s' ! -name 'loader.s')
OBJECTS   = $(patsubst src/%.c, $(OBJ_DIR)/%.o, $(SRC_C)) \
            $(patsubst src/%.s, $(OBJ_DIR)/%.o, $(SRC_S))

## Doom is old C compiled into the kernel: it needs x87 because the map
## code uses float division for slope checks, and the per-task FPU image
## already makes that safe.  CMAP256 keeps Doom's 8-bit 320x200 buffer and
## lets the platform layer own palette expansion.
DOOM_CFLAGS = -m80387 -DCMAP256 -DNORMALUNIX -DLINUX -D_DEFAULT_SOURCE \
              -DFEATURE_SOUND \
              -DDOOMGENERIC_RESX=320 -DDOOMGENERIC_RESY=200 \
              -Ithird_party \
              -Isrc/doom/include -Isrc/doom/doomgeneric
$(OBJ_DIR)/doom/%.o: CFLAGS += $(DOOM_CFLAGS)
# Vendored engine code carries hundreds of classic-C warnings that the
# project's -Wall -Wextra would otherwise bury the platform layer in.
$(OBJ_DIR)/doom/doomgeneric/%.o: CFLAGS += -w

## Doom shareware IWAD.  Downloaded on demand instead of being committed:
## the file is 4 MB and freely redistributable, but the repo does not need
## to carry it.  gfx-apps images depend on it; other flavors never fetch it.
DOOM_WAD     ?= rootfs/doom1.wad
DOOM_WAD_URL ?= https://github.com/Akbar30Bill/DOOM_wads/raw/master/doom1.wad

$(DOOM_WAD):
	$(Q)mkdir -p $(@D)
	$(Q)printf "  FETCH   $@\n"
	$(Q)curl -fL --retry 3 -o $@.part $(DOOM_WAD_URL) && mv $@.part $@ || \
		{ rm -f $@.part; \
		  printf "  ERROR   could not fetch %s\n" $(DOOM_WAD_URL); exit 1; }

doom-wad: $(DOOM_WAD)

## Doom's music lumps are MUS scores, which need a synthesiser.  The
## gfx-apps image renders them through fluidsynth into mono MP3s at build
## time (rootfs/ is gitignored, and the MP3 is what the kernel streams).
DOOM_SONGS = d_e1m1 d_e1m2 d_e1m3 d_e1m4 d_e1m5 d_e1m6 d_e1m7 d_e1m8 \
             d_e1m9 d_inter d_intro d_introa d_victor
SOUNDFONT ?= /usr/share/soundfonts/default.sf2
DOOM_MUSIC = $(addprefix $(BUILD)/assets/doom-,$(addsuffix .mp3,$(DOOM_SONGS)))
ifeq ($(FLAVOR),gfx-apps)
IMG_DOOM_MUSIC = $(DOOM_MUSIC)
endif

$(BUILD)/assets/doom-%.mp3: $(DOOM_WAD) tools/mus2midi.py
	$(Q)mkdir -p $(@D)
	$(Q)python3 tools/mus2midi.py $(DOOM_WAD) $* $(@D)/$*.mid
	$(Q)printf "  MUSIC   %s -> %s\n" "$*" "$@"
	$(Q)fluidsynth -ni -F $(@D)/$*.wav -O s16 -r 44100 -g 0.7 \
		$(SOUNDFONT) $(@D)/$*.mid
	$(Q)ffmpeg -hide_banner -loglevel error -y -i $(@D)/$*.wav -vn \
		-map 0:a:0 -map_metadata -1 -ac 1 -ar 44100 \
		-c:a libmp3lame -b:a 48k -f mp3 $@.part && mv $@.part $@
	$(Q)rm -f $(@D)/$*.mid $(@D)/$*.wav

## Dependency files (auto-generated by -MMD) 
DEPS      = $(OBJECTS:.o=.d)

## Third-party code
# minimp3 is float-based and cannot be built with -mno-80387, so the x87 is
# switched back on for that one object only.  That is safe now that fpu.c
# saves a per-task FPU image on every switch; what it preserves is the guard
# everywhere else -- a stray float in any other kernel file still fails at
# link time instead of silently trashing a task's registers.
MP3_CFLAGS = -m80387 -Ithird_party
$(OBJ_DIR)/drivers/mp3.o: CFLAGS += $(MP3_CFLAGS)

## Flag stamp
# The object rules depend on the source and the generated .d files only, so
# editing CFLAGS used to reuse stale objects: the change looked applied while
# the binary still held the old code.  Each object dir keeps a stamp of the
# command line; touching it is enough to force a rebuild, and the recipe
# never rewrites the file unless the flags really changed.
FLAG_STAMP = $(OBJ_DIR)/.flags
FLAG_LINE  = $(CC) $(CFLAGS) $(MP3_CFLAGS) $(ASFLAGS) $(LDFLAGS)

## Host tools 
MKJEXFS   = $(BUILD)/tools/mkjexfs
MKJEXFS3  = $(BUILD)/tools/mkjexfs3
JEXFS2TO3 = $(BUILD)/tools/jexfs2to3
JEXFSCK3  = $(BUILD)/tools/jexfsck3
J3CRASH   = $(BUILD)/tools/j3crash
V3_JOURNAL_SRC = src/fs/jexfs3_journal.c
V3_WRITE_SRC   = src/fs/jexfs3_write.c
# Disk-boot ISO: same staging as $(ISO) but without the rootfs module.
RUN_ISO   = $(BUILD)/run-$(notdir $(ISO))
GEN_KS    = $(BUILD)/tools/gen_kallsyms
KALLSYMS_S = src/kernel/kallsyms_data.S

## Rootfs (trigger disk image rebuild when these change)
ROOTFS_FILES = $(wildcard rootfs/*)

## Rootfs staging for the disk image
# JexFS inodes store block numbers as u16 and the block bitmap is 8 blocks
# (65536 bits), so 65536 blocks -- 64 MB at 1 KB per block -- is the largest
# v2 image the on-disk format can address.
IMG_BLOCKS ?= 65536

## Rootfs format
# v3 is the production format; the v2 driver stays linked to mount old
# images and to give the v3 fixture tests a root they can mount alongside.
# v3 blocks are 4 KB, so 16384 of them keeps the default 64 MB image size,
# and the journal is required for the writes the shell and apps perform.
ROOTFS_VERSION ?= 3
V3_IMG_BLOCKS  ?= 16384
V3_IMG_JOURNAL ?= 64

# MP3s in rootfs/ are re-encoded at image build time: the kernel decoder
# only accepts 44.1 kHz, and the lower bitrate keeps the image compact.
# rootfs/ itself is never modified, so the originals stay untouched.
ROOTFS_STAGE       = $(BUILD)/rootfs
ROOTFS_MP3_BITRATE ?= 96

## JexFS v3 test image
# Phase 1 mounts a host-built v3 image read-only.  The test flavor packs it
# into the v2 rootfs so the kernel can mount it through a file-backed block
# callback; other flavors stay lean.  The odd --split makes data.bin span
# five extents, which exercises the leaf extent block.
V3_TREE        = $(BUILD)/jexfs3tree
V3_TREE_STAMP  = $(BUILD)/jexfs3tree.stamp
V3_TEST_IMAGE  = $(BUILD)/jexfs3-test.img
V3_TEST_BLOCKS ?= 256
V3_TEST_JOURNAL ?= 64
V3_CRASH_DIR   = $(BUILD)/j3crash
V3_DEEP_CRASH_DIR = $(BUILD)/j3crash-deep
V3_HASH_CRASH_DIR = $(BUILD)/j3crash-hash

# Fifteen maximum-length names leave only 108 bytes of tail in growth/'s
# 4 KB block, less than the 264 bytes a 255-character dirent needs.  The
# next create there therefore has to append a data block, which is what the
# growth tests exercise.
define V3_FILL_GROWTH
	$(Q)i=0; while [ $$i -lt 15 ]; do \
		name=$$(printf 'g%.0s' $$(seq 1 252))$$(printf '%03d' $$i); \
		: > $(1)/growth/$$name; \
		i=$$((i+1)); \
	done
endef

# Small image for the in-kernel journal and lifecycle tests.  It has to
# fit in a static buffer in the kernel (64 * 4 KB = 256 KB) and carries an
# 8-block journal, which is enough for the two-block transaction the test
# logs; the spare blocks let the write tests create files, directories and
# symlinks without rebuilding the image.
V3_JOURNAL_TREE       = $(BUILD)/jexfs3-journal-tree
V3_JOURNAL_TREE_STAMP = $(BUILD)/jexfs3-journal-tree.stamp
V3_JOURNAL_IMAGE      = $(BUILD)/jexfs3-journal-test.img
V3_JOURNAL_BLOCKS     ?= 64
V3_JOURNAL_LOG        ?= 8

# Read-only depth-2 fixture: 260 one-block extents need a root plus two
# leaves, so the kernel test can cross both the block and leaf boundaries.
# The file bytes follow block b -> ((b * 7 + 3) & 0xff) so the test can
# verify content at any offset without carrying a second copy of the image.
V3_DEEP_TREE       = $(BUILD)/jexfs3-deep-tree
V3_DEEP_TREE_STAMP = $(BUILD)/jexfs3-deep-tree.stamp
V3_DEEP_IMAGE      = $(BUILD)/jexfs3-deep-test.img
V3_DEEP_BLOCKS     ?= 288
V3_DEEP_LOG        ?= 8
V3_DEEP_FILE_BLOCKS = 260

# Hashed-directory fixture: root and hash/ both get an on-disk index over
# their dirents.  The many distinct names exercise bucket collisions, and
# a subdirectory proves nested indexed lookups still resolve.
V3_HASH_TREE       = $(BUILD)/jexfs3-hash-tree
V3_HASH_TREE_STAMP = $(BUILD)/jexfs3-hash-tree.stamp
V3_HASH_IMAGE      = $(BUILD)/jexfs3-hash-test.img
V3_HASH_BLOCKS     ?= 128
V3_HASH_LOG        ?= 8

# Phase 4: convert the built v2 rootfs image to v3.  The extracted tree is
# kept so jexfsck3 can compare every converted file byte-for-byte.
V3_CONVERT_TREE = $(BUILD)/convert-tree
V3_CONVERT_IMG  = $(BUILD)/jexos-v3.img

ifeq ($(FLAVOR),test)
V3_PACK_DEP = $(V3_TEST_IMAGE) $(V3_JOURNAL_IMAGE) $(V3_DEEP_IMAGE) $(V3_HASH_IMAGE)
V3_PACK_CMD = cp $(V3_TEST_IMAGE) $(ROOTFS_STAGE)/jexfs3.img && \
              cp $(V3_JOURNAL_IMAGE) $(ROOTFS_STAGE)/jexfs3-journal.img && \
              cp $(V3_DEEP_IMAGE) $(ROOTFS_STAGE)/jexfs3-deep.img && \
              cp $(V3_HASH_IMAGE) $(ROOTFS_STAGE)/jexfs3-hash.img
else
V3_PACK_DEP =
V3_PACK_CMD = :
endif

## Generated audio sample
# Not committed: a four-second arpeggio at the codec's format (440/660/880/
# 1100 Hz, the same notes sndtest plays), so `play /test.mp3` and `sndtest`
# can be compared by ear or by capture.  Two files, because the stereo and
# mono decode paths differ: /test.mp3 is 64 kbit/s stereo, /test-mono.mp3
# is 32 kbit/s mono and exercises the channel duplication.  They are packed
# into the image from $(ASSETS_DIR) alongside rootfs/ (the user's untracked
# runtime directory) rather than being written into it.  Best-effort: without
# ffmpeg the image still builds, it just ships no sample.
ASSETS_DIR      = $(BUILD)/assets
MP3_ASSET       = $(ASSETS_DIR)/test.mp3
MP3_MONO_ASSET  = $(ASSETS_DIR)/test-mono.mp3
SAMPLE_SOURCE   = aevalsrc=0.35*sin(2*PI*(440+220*floor(t))*t):s=44100:d=4

$(MP3_ASSET):      MP3_CHANNELS = 2
$(MP3_ASSET):      MP3_BITRATE  = 64
$(MP3_MONO_ASSET): MP3_CHANNELS = 1
$(MP3_MONO_ASSET): MP3_BITRATE  = 32

$(MP3_ASSET) $(MP3_MONO_ASSET):
	$(Q)mkdir -p $(@D)
	$(Q)ffmpeg -hide_banner -loglevel error -y \
		-f lavfi -i "$(SAMPLE_SOURCE)" \
		-ac $(MP3_CHANNELS) -ar 44100 -c:a libmp3lame \
		-b:a $(MP3_BITRATE)k -f mp3 $@.part && mv $@.part $@ \
		|| { rm -f $@.part; printf "  WARN    ffmpeg unavailable, no sample mp3 in image\n"; }


ifeq ($(V),1)
Q         =
else
Q         = @
endif
 
all: $(KERNEL) $(IMG) $(BOOT_IMG)

$(KERNEL): $(OBJECTS) $(GEN_KS)
	$(Q)printf "  LD      $@\n"
	$(Q)$(LD) $(LDFLAGS) -o $@.tmp $(OBJECTS)
	$(Q)nm -n -S $@.tmp | $(GEN_KS) > $(KALLSYMS_S)
	$(Q)$(AS) $(ASFLAGS) $(KALLSYMS_S) -o $(OBJ_DIR)/kallsyms_data.o
	$(Q)$(LD) $(LDFLAGS) -o $@ $(OBJECTS) $(OBJ_DIR)/kallsyms_data.o
	$(Q)rm -f $@.tmp
	$(Q)printf "  KERNEL  $@ (`wc -c < $@` bytes)\n"

# The v3 builder is the production path.  The v2 builder is kept for the
# test flavor, whose live root has to stay v2 so the v3 fixture tests can
# mount their own images.
ifeq ($(ROOTFS_VERSION),3)
IMG_BUILDER     = ./$(MKJEXFS3) $@ $(V3_IMG_BLOCKS) --journal=$(V3_IMG_JOURNAL)
IMG_BUILDER_DEP = $(MKJEXFS3)
else
IMG_BUILDER     = ./$(MKJEXFS) $@ $(IMG_BLOCKS)
IMG_BUILDER_DEP = $(MKJEXFS)
endif

# Makefile is a prerequisite because it holds the builder/format knobs: a
# stale v2 image must not survive a flip to v3 just because its mtime is
# newer than the builder binary.
$(IMG): Makefile $(IMG_BUILDER_DEP) $(ROOTFS_FILES) $(MP3_ASSET) $(MP3_MONO_ASSET) $(V3_PACK_DEP) $(IMG_DOOM_WAD) $(IMG_DOOM_MUSIC)
	$(Q)printf "  IMG     $@\n"
	$(Q)rm -rf $(ROOTFS_STAGE) && mkdir -p $(ROOTFS_STAGE)
	$(Q)if [ -d rootfs ]; then \
		for f in rootfs/*.mp3; do \
			[ -e "$$f" ] || continue; \
			name=$${f##*/}; \
			printf "  MP3     %s -> %s kbit/s\n" "$$name" $(ROOTFS_MP3_BITRATE); \
			if ffmpeg -hide_banner -loglevel error -y -i "$$f" -vn \
				-map 0:a:0 -map_metadata -1 -id3v2_version 0 \
				-ar 44100 -c:a libmp3lame -b:a $(ROOTFS_MP3_BITRATE)k \
				-f mp3 "$(ROOTFS_STAGE)/$$name.part"; then \
				mv "$(ROOTFS_STAGE)/$$name.part" "$(ROOTFS_STAGE)/$$name"; \
			else \
				rm -f "$(ROOTFS_STAGE)/$$name.part"; \
				printf "  WARN    ffmpeg failed on %s, packing the original\n" "$$name"; \
				cp "$$f" "$(ROOTFS_STAGE)/$$name"; \
			fi; \
		done; \
		for f in rootfs/*; do \
			[ -e "$$f" ] || continue; \
			case "$$f" in *.mp3) continue;; esac; \
			cp "$$f" "$(ROOTFS_STAGE)/"; \
		done; \
	fi
	$(Q)$(V3_PACK_CMD)
	$(Q)$(IMG_BUILDER) $(if $(ROOTFS_FILES)$(IMG_DOOM_WAD),$(ROOTFS_STAGE)) $(ASSETS_DIR)

$(FLAG_STAMP): FORCE
	$(Q)mkdir -p $(@D)
	$(Q)printf '%s\n' '$(FLAG_LINE)' | cmp -s - $@ || \
	    printf '%s\n' '$(FLAG_LINE)' > $@

$(OBJ_DIR)/%.o: src/%.c $(FLAG_STAMP)
	$(Q)mkdir -p $(@D)
	$(Q)printf "  CC      $<\n"
	$(Q)$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

$(OBJ_DIR)/%.o: src/%.s $(FLAG_STAMP)
	$(Q)mkdir -p $(@D)
	$(Q)printf "  AS      $<\n"
	$(Q)$(AS) $(ASFLAGS) $< -o $@


$(GEN_KS): tools/gen_kallsyms.c
	$(Q)mkdir -p $(@D)
	$(Q)printf "  HOSTCC $<\n"
	$(Q)$(HOSTCC) -o $@ $<

$(MKJEXFS): tools/mkjexfs.c
	$(Q)mkdir -p $(@D)
	$(Q)printf "  HOSTCC $<\n"
	$(Q)$(HOSTCC) -o $@ $<

$(MKJEXFS3): tools/mkjexfs3.c tools/jexfs3_image.c tools/jexfs3_image.h \
             src/include/jexfs3.h
	$(Q)mkdir -p $(@D)
	$(Q)printf "  HOSTCC tools/mkjexfs3.c tools/jexfs3_image.c\n"
	$(Q)$(HOSTCC) -Wall -Wextra -o $@ tools/mkjexfs3.c tools/jexfs3_image.c

$(JEXFS2TO3): tools/jexfs2to3.c tools/jexfs3_image.c tools/jexfs3_image.h \
              src/include/jexfs3.h src/include/jexfs.h
	$(Q)mkdir -p $(@D)
	$(Q)printf "  HOSTCC tools/jexfs2to3.c tools/jexfs3_image.c\n"
	$(Q)$(HOSTCC) -Wall -Wextra -o $@ tools/jexfs2to3.c tools/jexfs3_image.c

$(JEXFSCK3): tools/jexfsck3.c $(V3_JOURNAL_SRC) src/include/jexfs3.h \
             src/include/jexfs3_journal.h
	$(Q)mkdir -p $(@D)
	$(Q)printf "  HOSTCC $<\n"
	$(Q)$(HOSTCC) -Wall -Wextra -Isrc/include -o $@ tools/jexfsck3.c \
		$(V3_JOURNAL_SRC)

$(J3CRASH): tools/j3crash.c $(V3_JOURNAL_SRC) $(V3_WRITE_SRC) \
            src/include/jexfs3.h src/include/jexfs3_journal.h \
            src/include/jexfs3_write.h
	$(Q)mkdir -p $(@D)
	$(Q)printf "  HOSTCC $<\n"
	$(Q)$(HOSTCC) -Wall -Wextra -Isrc/include -o $@ tools/j3crash.c \
		$(V3_JOURNAL_SRC) $(V3_WRITE_SRC)

# Fixed test tree: a small file, a 300 KB file split across five extents
# (leaf block), a 200 KB file with four inline extents, and two nesting
# levels.  The stamp keeps the tree from being rebuilt on every make while
# still picking up a clean build dir.
$(V3_TREE_STAMP): Makefile
	$(Q)rm -rf $(V3_TREE) && mkdir -p $(V3_TREE)/dir/sub $(V3_TREE)/growth
	$(Q)printf 'hello jexfs3\n' > $(V3_TREE)/hello.txt
	$(Q)dd if=/dev/zero bs=1000 count=300 2>/dev/null | tr '\0' 'A' > $(V3_TREE)/data.bin
	$(Q)dd if=/dev/zero bs=1000 count=200 2>/dev/null | tr '\0' 'B' > $(V3_TREE)/inline.bin
	$(Q)printf 'nested jexfs3\n' > $(V3_TREE)/dir/nested.txt
	$(Q)printf 'deep jexfs3\n' > $(V3_TREE)/dir/sub/deep.txt
	$(Q)ln -s nested.txt $(V3_TREE)/dir/nested.link
	$(Q)ln -s ../hello.txt $(V3_TREE)/dir/up.link
	$(Q)ln -s /hello.txt $(V3_TREE)/dir/abs.link
	$(Q)ln -s sub $(V3_TREE)/dir/sub.link
	$(Q)ln -s b.link $(V3_TREE)/dir/a.link
	$(Q)ln -s nested.txt $(V3_TREE)/dir/b.link
	$(Q)ln -s loop.link $(V3_TREE)/dir/loop.link
	$(call V3_FILL_GROWTH,$(V3_TREE))
	$(Q)touch $@

$(V3_TEST_IMAGE): $(MKJEXFS3) $(V3_TREE_STAMP)
	$(Q)printf "  JEXFS3  $@\n"
	$(Q)./$(MKJEXFS3) $@ $(V3_TEST_BLOCKS) --split=16 \
		--journal=$(V3_TEST_JOURNAL) $(V3_TREE)

# Tiny tree for the kernel-side journal test: one file is enough to prove
# replay did not disturb ordinary data.
$(V3_JOURNAL_TREE_STAMP): Makefile
	$(Q)rm -rf $(V3_JOURNAL_TREE) && mkdir -p $(V3_JOURNAL_TREE)/growth
	$(Q)printf 'hello jexfs3\n' > $(V3_JOURNAL_TREE)/hello.txt
	$(Q)dd if=/dev/zero bs=1000 count=21 2>/dev/null | tr '\0' 'C' > $(V3_JOURNAL_TREE)/big.bin
	$(call V3_FILL_GROWTH,$(V3_JOURNAL_TREE))
	$(Q)touch $@

$(V3_JOURNAL_IMAGE): $(MKJEXFS3) $(V3_JOURNAL_TREE_STAMP)
	$(Q)printf "  JEXFS3  $@\n"
	$(Q)./$(MKJEXFS3) $@ $(V3_JOURNAL_BLOCKS) --split=1 \
		--journal=$(V3_JOURNAL_LOG) $(V3_JOURNAL_TREE)

$(V3_DEEP_TREE_STAMP): Makefile
	$(Q)rm -rf $(V3_DEEP_TREE) && mkdir -p $(V3_DEEP_TREE)
	$(Q)$(PYTHON) -c "open('$(V3_DEEP_TREE)/deep.bin','wb').write(b''.join(bytes([(b * 7 + 3) & 0xff]) * 4096 for b in range($(V3_DEEP_FILE_BLOCKS))))"
	$(Q)touch $@

$(V3_DEEP_IMAGE): $(MKJEXFS3) $(V3_DEEP_TREE_STAMP)
	$(Q)printf "  JEXFS3  $@\n"
	$(Q)./$(MKJEXFS3) $@ $(V3_DEEP_BLOCKS) --split=1 \
		--journal=$(V3_DEEP_LOG) $(V3_DEEP_TREE)

# 32 varied names in hash/ plus a root-level file and a subdirectory.  The
# root index covers three entries; hash/ covers 35, forcing collisions.
$(V3_HASH_TREE_STAMP): Makefile
	$(Q)rm -rf $(V3_HASH_TREE) && mkdir -p $(V3_HASH_TREE)/hash/sub
	$(Q)printf 'root file\n' > $(V3_HASH_TREE)/root.txt
	$(Q)printf 'nested\n' > $(V3_HASH_TREE)/hash/sub/nested.txt
	$(Q)i=0; while [ $$i -lt 32 ]; do \
		name=$$(printf 'item_%02d_' $$i)$$(printf 'x%.0s' $$(seq 1 $$((i % 9 + 1)))); \
		printf 'contents %d\n' $$i > $(V3_HASH_TREE)/hash/$$name; \
		i=$$((i+1)); \
	done
	$(Q)touch $@

$(V3_HASH_IMAGE): $(MKJEXFS3) $(V3_HASH_TREE_STAMP)
	$(Q)printf "  JEXFS3  $@\n"
	$(Q)./$(MKJEXFS3) $@ $(V3_HASH_BLOCKS) --hash \
		--journal=$(V3_HASH_LOG) $(V3_HASH_TREE)

# Host-side verification of the same images the kernel mounts.
check-v3: $(JEXFSCK3) $(V3_TEST_IMAGE) $(V3_DEEP_IMAGE) $(V3_HASH_IMAGE)
	$(Q)./$(JEXFSCK3) $(V3_TEST_IMAGE) $(V3_TREE)
	$(Q)./$(JEXFSCK3) $(V3_DEEP_IMAGE) $(V3_DEEP_TREE)
	$(Q)./$(JEXFSCK3) $(V3_HASH_IMAGE) $(V3_HASH_TREE)

## Crash simulation: log a transaction, replay every truncation point of
## it, then run the full verifier over every resulting image.  No QEMU.
crash-sim: $(J3CRASH) $(JEXFSCK3) $(V3_TEST_IMAGE) $(V3_DEEP_IMAGE) $(V3_HASH_IMAGE)
	$(Q)rm -rf $(V3_CRASH_DIR) $(V3_DEEP_CRASH_DIR) $(V3_HASH_CRASH_DIR)
	$(Q)mkdir -p $(V3_CRASH_DIR) $(V3_DEEP_CRASH_DIR) $(V3_HASH_CRASH_DIR)
	$(Q)./$(J3CRASH) $(V3_TEST_IMAGE) --out $(V3_CRASH_DIR)
	$(Q)set -e; for img in $(V3_CRASH_DIR)/*.img; do \
		./$(JEXFSCK3) $$img --replay >/dev/null || \
			{ echo "  CRASHSIM FAILED: $$img"; exit 1; }; \
	done
	$(Q)./$(J3CRASH) $(V3_DEEP_IMAGE) --depth2 --out $(V3_DEEP_CRASH_DIR)
	$(Q)set -e; for img in $(V3_DEEP_CRASH_DIR)/*.img; do \
		./$(JEXFSCK3) $$img --replay >/dev/null || \
			{ echo "  CRASHSIM FAILED: $$img"; exit 1; }; \
	done
	$(Q)./$(J3CRASH) $(V3_HASH_IMAGE) --hash --out $(V3_HASH_CRASH_DIR)
	$(Q)set -e; for img in $(V3_HASH_CRASH_DIR)/*.img; do \
		./$(JEXFSCK3) $$img --replay >/dev/null || \
			{ echo "  CRASHSIM FAILED: $$img"; exit 1; }; \
	done
	$(Q)printf "  CRASHSIM %s image(s) verified\n" \
		"$$(ls $(V3_CRASH_DIR)/*.img $(V3_DEEP_CRASH_DIR)/*.img $(V3_HASH_CRASH_DIR)/*.img | wc -l)"

## Convert a v2 rootfs image to v3, then verify it and compare every file
## against the tree extracted from the source.  The production $(IMG) is v3
## now, so the converter needs a v2 source; the test flavor is the one build
## that stays v2.  Use `make FLAVOR=test convert` (check-convert does).
ifeq ($(ROOTFS_VERSION),2)
convert: $(JEXFS2TO3) $(JEXFSCK3) $(IMG)
else
convert: $(JEXFS2TO3) $(JEXFSCK3)
endif
ifeq ($(ROOTFS_VERSION),3)
	$(Q)printf "  CONVERT needs a v2 source image; run 'make FLAVOR=test convert'\n"; \
	exit 1
else
	$(Q)printf "  CONVERT $(IMG) -> $(V3_CONVERT_IMG)\n"
	$(Q)rm -rf $(V3_CONVERT_TREE)
	$(Q)./$(JEXFS2TO3) $(IMG) $(V3_CONVERT_IMG) --tree $(V3_CONVERT_TREE) \
		--journal=$(V3_IMG_JOURNAL)
endif

check-convert:
	$(Q)$(MAKE) FLAVOR=test convert
	$(Q)./$(JEXFSCK3) $(V3_CONVERT_IMG) $(V3_CONVERT_TREE)


## Build an ISO staging tree.  $(1) is the output name for the log line,
## $(2) the staging directory, and $(3) says whether to embed the rootfs
## module.  CD-only boots need the module; run targets always attach a
## disk and mount it directly, so there the module is dead weight -- and
## GRUB spends seconds reading its 64 MB before the kernel starts.
define iso_tree
	$(Q)printf "  ISO     $(1)\n"
	$(Q)rm -rf $(2) && mkdir -p $(2)/boot/grub
	$(Q)cp $(KERNEL) $(2)/boot/jexos.bin
	$(Q)if [ "$(3)" = "1" ]; then cp $(IMG) $(2)/boot/jexos.img; fi
	$(Q)printf 'set timeout=%s\n' '$(GRUB_TIMEOUT)' > $(2)/boot/grub/grub.cfg
	$(Q)printf 'menuentry "JexOS" {\n' >> $(2)/boot/grub/grub.cfg
	$(Q)printf '    multiboot /boot/jexos.bin\n' >> $(2)/boot/grub/grub.cfg
	$(Q)if [ "$(3)" = "1" ]; then printf '    module /boot/jexos.img\n' >> $(2)/boot/grub/grub.cfg; fi
	$(Q)printf '    boot\n' >> $(2)/boot/grub/grub.cfg
	$(Q)printf '}\n' >> $(2)/boot/grub/grub.cfg
endef

$(ISO): $(KERNEL) $(IMG)
	$(call iso_tree,$@,iso,1)
	$(Q)grub2-mkrescue -o $@ iso

# GRUB menu / module paths are fixed, so each flavor stages under the
# same name; a stale default kernel must never be booted.
$(RUN_ISO): $(KERNEL) $(IMG)
	$(call iso_tree,$@,$(BUILD)/iso-run,0)
	$(Q)grub2-mkrescue -o $@ $(BUILD)/iso-run

iso: $(ISO)

## Delivery image: hybrid ISO with a fresh rootfs appended at the tail.
## Attached as an IDE hard disk (86box), the kernel finds that tail and
## mounts it directly -- it is the live rootfs, so writes persist without
## a mirror copy.
$(DELIVERY): $(ISO) $(IMG)
	$(Q)printf "  DELIVER $@\n"
	$(Q)cp $(ISO) $@
	$(Q)cat $(IMG) >> $@

deliver: $(DELIVERY)


## Boot image (native boot, no GRUB)

$(BOOTSECT): src/arch/i386/bootsect.s
	$(Q)mkdir -p $(BUILD)
	$(Q)printf "  AS      $<\n"
	$(Q)$(AS) $(ASFLAGS) $< -o $(BUILD)/bootsect.o
	$(Q)$(LD) -m elf_i386 -Ttext=0x7C00 -N -nostdlib $(BUILD)/bootsect.o -o $(BUILD)/bootsect.elf
	$(Q)$(OBJCOPY) --remove-section=.note.gnu.property -O binary $(BUILD)/bootsect.elf $@

$(LOADER): src/arch/i386/loader.s src/arch/i386/loader_defs.h
	$(Q)mkdir -p $(BUILD)
	$(Q)printf "  AS      $<\n"
	$(Q)$(AS) $(ASFLAGS) -Isrc/arch/i386 $< -o $(BUILD)/loader.o
	$(Q)$(LD) -m elf_i386 -Ttext=0x7E00 -N -nostdlib $(BUILD)/loader.o -o $(LOADER_ELF)
	$(Q)$(OBJCOPY) --remove-section=.note.gnu.property -O binary $(LOADER_ELF) $@

# mkbootimg.py patches the loader/bootsect DAP fields with the actual
# kernel size/LBA and lays the sectors out (see its docstring).
$(BOOT_IMG): $(BOOTSECT) $(LOADER) $(KERNEL)
	$(Q)printf "  BOOTIMG $@\n"
	$(Q)$(PYTHON) tools/mkbootimg.py \
		--bootsect $(BOOTSECT) --bootsect-elf $(BUILD)/bootsect.elf \
		--loader $(LOADER) --loader-elf $(LOADER_ELF) \
		--kernel $(KERNEL) --output $@

# Default boot path: GRUB ISO.  GRUB hands the kernel a real e820 memory
# map (the custom loader only fakes mem_lower/mem_upper) and lets the
# JexFS data disk live on hda, which the native bootloader cannot do
# because boot.img needs hda for itself.
#
# Boot a runtime copy of the image: the disk is the live rootfs now, not a
# mirror, so guest writes would otherwise dirty the build artifact.
RUN_DISK = $(BUILD)/run-$(notdir $(IMG))

$(RUN_DISK): $(IMG)
	$(Q)mkdir -p $(@D)
	$(Q)cp $(IMG) $@

run: $(RUN_ISO) $(RUN_DISK)
	$(Q)printf "  QEMU    %s (disk rootfs, no module)\n" "$(QEMU)"
	$(Q)$(QEMU) -cdrom $(RUN_ISO) \
		-drive file=$(RUN_DISK),format=raw,if=ide,index=0 $(QEMU_OPTS)

# Headless self-test run: boots the test flavor, QEMU exits itself via
# the isa-debug-exit port when the suite finishes.  timeout catches a
# hung test -- the last "[RUN  ] <name>" line in the log names the
# culprit.  Exit codes: 33 = all passed, 7 = failures, 124 = timeout,
# anything else = QEMU died before or during boot.
test:
	$(Q)$(MAKE) FLAVOR=test iso

# stdin is /dev/null on purpose: with a real tty on stdin, qemu's
# stdio serial flips the terminal into raw mode and Ctrl-C stops
# working (it becomes a byte sent to the guest).  /dev/null keeps
# the tty cooked, serial still streams live to stdout.
SELFTEST_TIMEOUT ?= 90

run-test:
	$(Q)$(MAKE) FLAVOR=test iso
	$(Q)timeout $(SELFTEST_TIMEOUT) $(QEMU) -cdrom jexos-test.iso \
		-display none -serial stdio -no-reboot \
		-device isa-debug-exit,iobase=0xf4 </dev/null ; \
	status=$$?; \
	if [ $$status -eq 33 ]; then echo "  SELFTEST PASS"; \
	elif [ $$status -eq 7 ]; then echo "  SELFTEST FAIL (see log above)"; exit 1; \
	else echo "  SELFTEST HANG/CRASH (exit $$status, see log above)"; exit 1; fi

## Live v3 root: build the production v3 disk and boot the test kernel
## against it.  The disk wins over the test ISO's v2 module, so the
## v2-shaped API tests exercise the v3 compatibility layer on the exact
## image `make all` produces; the v3 fixture tests skip themselves because
## the live root already owns the driver's single mount.
RUN_V3_DISK = $(BUILD)/run-jexos-v3.img

run-test-v3:
	$(Q)$(MAKE) $(IMG)
	$(Q)$(MAKE) FLAVOR=test iso
	$(Q)mkdir -p $(BUILD)
	$(Q)cp $(IMG) $(RUN_V3_DISK)
	$(Q)timeout $(SELFTEST_TIMEOUT) $(QEMU) -cdrom jexos-test.iso \
		-drive file=$(RUN_V3_DISK),format=raw,if=ide \
		-display none -serial stdio -no-reboot \
		-device isa-debug-exit,iobase=0xf4 </dev/null ; \
	status=$$?; \
	if [ $$status -eq 33 ]; then echo "  V3 ROOT SELFTEST PASS"; \
	elif [ $$status -eq 7 ]; then echo "  V3 ROOT SELFTEST FAIL (see log above)"; exit 1; \
	else echo "  V3 ROOT SELFTEST HANG/CRASH (exit $$status, see log above)"; exit 1; fi

# Minimal ISO for the graphics self-test: no rootfs module, because the
# gfx-test flavor exits before the filesystem is mounted.
GFX_TEST_ISO = $(BUILD)/gfx-test.iso
$(GFX_TEST_ISO): $(KERNEL)
	$(call iso_tree,$@,$(BUILD)/iso-gfx-test,0)
	$(Q)grub2-mkrescue -o $@ $(BUILD)/iso-gfx-test

test-gfx:
	$(Q)$(MAKE) FLAVOR=gfx-test $(GFX_TEST_ISO)
	$(Q)timeout $(SELFTEST_TIMEOUT) $(QEMU) -cdrom $(GFX_TEST_ISO) \
		-display none -serial stdio -no-reboot \
		-device isa-debug-exit,iobase=0xf4 </dev/null ; \
	status=$$?; \
	if [ $$status -eq 33 ]; then echo "  GFX SELFTEST PASS"; \
	elif [ $$status -eq 7 ]; then echo "  GFX SELFTEST FAIL (see log above)"; exit 1; \
	else echo "  GFX SELFTEST HANG/CRASH (exit $$status, see log above)"; exit 1; fi

# Host-side tests for libgfx.  No QEMU: the same surface code runs against
# ordinary memory, with ASan/UBSan catching clipping and index mistakes.
LIBGFX_TEST = $(BUILD)/test-libgfx

test-libgfx:
	$(Q)mkdir -p $(BUILD)
	$(Q)$(HOSTCC) -std=gnu99 -O2 -Wall -Wextra -Werror \
		-fsanitize=address,undefined -fno-omit-frame-pointer \
		-Isrc/include tools/test_libgfx.c src/lib/libgfx.c \
		src/lib/libgfx_widgets.c -o $(LIBGFX_TEST)
	$(Q)$(LIBGFX_TEST)

# Visual graphics boot: this one does open a QEMU window on purpose.
# Use the module-free ISO plus a rootfs disk like the normal run target.
# Embedding the 64 MB rootfs module in the CD image makes GRUB spend
# several seconds reading it; keeping it on the primary master avoids that.
# The menu has a single entry, so there is no reason to wait for it here.
run-gfx:
	$(Q)rm -f $(BUILD)/run-jexos-gfx.iso
	$(Q)$(MAKE) FLAVOR=gfx GRUB_TIMEOUT=0 \
		$(BUILD)/run-jexos-gfx.iso $(BUILD)/run-jexos-gfx.img
	$(Q)$(QEMU) -cdrom $(BUILD)/run-jexos-gfx.iso \
		-drive file=$(BUILD)/run-jexos-gfx.img,format=raw,if=ide,index=0 \
		-display gtk $(QEMU_OPTS)

# Headless framebuffer capture.  Boots the gfx kernel, waits for the
# self-test marker, asks the QEMU monitor for a PPM, then verifies the
# expected colors on the host.
gfx-shot:
	$(Q)$(MAKE) FLAVOR=gfx-test iso
	$(Q)tools/gfx-shot.sh jexos-gfx-test.iso $(BUILD)/gfx-serial.log \
		$(BUILD)/gfx.ppm $(BUILD)/gfx-monitor.sock

# Headless framebuffer-console check.  The gfx shell flavor clears the
# selftest bars and draws text; verify that through a screendump so the
# console cannot regress silently.  Uses the module-free ISO + disk layout
# so the shell starts in about a second.
test-gfx-console:
	$(Q)rm -f $(BUILD)/run-jexos-gfx-console.iso $(BUILD)/gfx-console.img
	$(Q)$(MAKE) FLAVOR=gfx GRUB_TIMEOUT=0 ISO=jexos-gfx-console.iso \
		$(BUILD)/run-jexos-gfx-console.iso $(BUILD)/run-jexos-gfx.img
	$(Q)cp $(BUILD)/run-jexos-gfx.img $(BUILD)/gfx-console.img
	$(Q)tools/gfx-console-shot.sh $(BUILD)/run-jexos-gfx-console.iso \
		$(BUILD)/gfx-console.img $(BUILD)/gfx-console-serial.log \
		$(BUILD)/gfx-console.ppm $(BUILD)/gfx-console-monitor.sock \
		$(BUILD)/gfx-console-help.ppm

# Headless runtime VBE round trip: boot in VGA text, switch to the LFB,
# draw the selftest bars, switch back, and verify all three screendumps.
test-gfx-runtime:
	$(Q)rm -f $(BUILD)/run-jexos-gfx-runtime.iso $(BUILD)/gfx-runtime.img
	$(Q)$(MAKE) FLAVOR=gfx-runtime GRUB_TIMEOUT=0 \
		$(BUILD)/run-jexos-gfx-runtime.iso $(BUILD)/run-jexos-gfx-runtime.img
	$(Q)cp $(BUILD)/run-jexos-gfx-runtime.img $(BUILD)/gfx-runtime.img
	$(Q)SMP_CPUS=$(or $(GFXRT_SMP),1) tools/gfx-runtime-shot.sh \
		$(BUILD)/run-jexos-gfx-runtime.iso \
		$(BUILD)/gfx-runtime.img $(BUILD)/gfx-runtime-serial.log \
		$(BUILD)/gfx-runtime-monitor.sock $(BUILD)/gfx-runtime-before.ppm \
		$(BUILD)/gfx-runtime-active.ppm $(BUILD)/gfx-runtime-restored.ppm

# Same round trip with two CPUs, to exercise AP quiescing around the
# real-mode VBE thunk.  Needs a QEMU whose ACPI tables expose the APs.
test-gfx-runtime-smp: GFXRT_SMP = 2
test-gfx-runtime-smp: test-gfx-runtime

# End-to-end libgfx rendering check: boot, draw the widget demo, and verify
# the window, button, text field, menu highlight and label pixels through a
# headless screendump.
test-gfx-widgets:
	$(Q)rm -f $(BUILD)/run-jexos-gfx-widgets.iso $(BUILD)/gfx-widgets.img
	$(Q)$(MAKE) FLAVOR=gfx-widgets GRUB_TIMEOUT=0 \
		$(BUILD)/run-jexos-gfx-widgets.iso $(BUILD)/run-jexos-gfx-widgets.img
	$(Q)cp $(BUILD)/run-jexos-gfx-widgets.img $(BUILD)/gfx-widgets.img
	$(Q)tools/gfx-runtime-shot.sh \
		$(BUILD)/run-jexos-gfx-widgets.iso \
		$(BUILD)/gfx-widgets.img $(BUILD)/gfx-widgets-serial.log \
		$(BUILD)/gfx-widgets-monitor.sock $(BUILD)/gfx-widgets-before.ppm \
		$(BUILD)/gfx-widgets-active.ppm \
		$(BUILD)/gfx-widgets-restored.ppm tools/check_libgfx_demo.py

# End-to-end Phase-5 app check: boot the text shell, run `paint`, inject a
# real mouse stroke, quit back to text, then run the widget-sharing `demo`
# app and quit again.  Screendumps prove both the LFB rendering and the
# text-mode restore.
test-gfx-apps:
	$(Q)rm -f $(BUILD)/run-jexos-gfx-apps.iso $(BUILD)/gfx-apps.img
	$(Q)$(MAKE) FLAVOR=gfx-apps GRUB_TIMEOUT=0 \
		$(BUILD)/run-jexos-gfx-apps.iso $(BUILD)/run-jexos-gfx-apps.img
	$(Q)cp $(BUILD)/run-jexos-gfx-apps.img $(BUILD)/gfx-apps.img
	$(Q)SMP_CPUS=$(or $(GFXAPPS_SMP),1) tools/gfx-apps-shot.sh \
		$(BUILD)/run-jexos-gfx-apps.iso \
		$(BUILD)/gfx-apps.img $(BUILD)/gfx-apps-serial.log \
		$(BUILD)/gfx-apps-monitor.sock $(BUILD)/gfx-apps-paint.ppm \
		$(BUILD)/gfx-apps-cleared.ppm \
		$(BUILD)/gfx-apps-restored.ppm $(BUILD)/gfx-apps-demo.ppm

# Same app round trip on four CPUs, the count `make run` uses.  Launch parks
# every AP around the VBE thunk, so this is the configuration that caught a
# fixed-IPI addressed to the wrong LAPIC.
test-gfx-apps-smp: GFXAPPS_SMP = 4
test-gfx-apps-smp: test-gfx-apps

# End-to-end Doom check: the built-in ring-0 port renders 320x200 into the
# VBE LFB, a real Escape press opens the pause menu, and quitting restores
# the text console.  Needs the shareware WAD, which is fetched (rootfs/ is
# gitignored) rather than committed.
test-gfx-doom: $(DOOM_WAD)
	$(Q)rm -f $(BUILD)/run-jexos-gfx-apps.iso $(BUILD)/gfx-doom.img
	$(Q)$(MAKE) FLAVOR=gfx-apps GRUB_TIMEOUT=0 \
		$(BUILD)/run-jexos-gfx-apps.iso $(BUILD)/run-jexos-gfx-apps.img
	$(Q)cp $(BUILD)/run-jexos-gfx-apps.img $(BUILD)/gfx-doom.img
	$(Q)SMP_CPUS=$(or $(DOOM_SMP),1) tools/doom-shot.sh \
		$(BUILD)/run-jexos-gfx-apps.iso \
		$(BUILD)/gfx-doom.img $(BUILD)/gfx-doom-serial.log \
		$(BUILD)/gfx-doom-monitor.sock $(BUILD)/gfx-doom-game.ppm \
		$(BUILD)/gfx-doom-menu.ppm $(BUILD)/gfx-doom-restored.ppm

# Two CPUs exercises the AP park/unpark around the VBE thunk while the game
# stays pinned to the BSP.
test-gfx-doom-smp: DOOM_SMP = 2
test-gfx-doom-smp: test-gfx-doom

# Music player check: the same gfx-apps flavor, with a null AC'97 backend so
# the decoder is paced exactly as it is on real hardware.  Plays the short
# test.mp3, seeks to the middle, pauses, stops and quits, verifying the list,
# progress bar and every transport state through serial markers and dumps.
test-gfx-music:
	$(Q)$(MAKE) FLAVOR=gfx-apps GRUB_TIMEOUT=0 \
		$(BUILD)/run-jexos-gfx-apps.iso $(BUILD)/run-jexos-gfx-apps.img
	$(Q)cp $(BUILD)/run-jexos-gfx-apps.img $(BUILD)/gfx-music.img
	$(Q)SMP_CPUS=$(or $(MUSIC_SMP),1) tools/music-shot.sh \
		$(BUILD)/run-jexos-gfx-apps.iso \
		$(BUILD)/gfx-music.img $(BUILD)/gfx-music-serial.log \
		$(BUILD)/gfx-music-monitor.sock $(BUILD)/gfx-music-paused.ppm \
		$(BUILD)/gfx-music-stopped.ppm $(BUILD)/gfx-music-restored.ppm

# Two CPUs is the case where the decoder is actually pinned away from the
# shell: CPU 0 draws while CPU 1 decodes.
test-gfx-music-smp: MUSIC_SMP = 2
test-gfx-music-smp: test-gfx-music

# Headless PS/2 input check.  The gfx-input flavor dwells longer in LFB while
# the host injects mouse motion and button clicks through QEMU's monitor.
test-gfx-input:
	$(Q)rm -f $(BUILD)/run-jexos-gfx-input.iso $(BUILD)/gfx-input.img
	$(Q)$(MAKE) FLAVOR=gfx-input GRUB_TIMEOUT=0 \
		$(BUILD)/run-jexos-gfx-input.iso $(BUILD)/run-jexos-gfx-input.img
	$(Q)cp $(BUILD)/run-jexos-gfx-input.img $(BUILD)/gfx-input.img
	$(Q)tools/gfx-input-shot.sh $(BUILD)/run-jexos-gfx-input.iso \
		$(BUILD)/gfx-input.img $(BUILD)/gfx-input-serial.log \
		$(BUILD)/gfx-input-monitor.sock $(BUILD)/gfx-input-moved.ppm \
		$(BUILD)/gfx-input-restored.ppm

debug:
	$(Q)$(MAKE) FLAVOR=debug all

run-debug:
	$(Q)$(MAKE) FLAVOR=debug run

## Boot-time measurement: a debug clone that times kernel entry ->
## shell ready and powers off at the prompt.  run-boottime keeps the
## normal GRUB menu so a human can pick the entry; measure-boot zeroes
## the menu wait and reports the host wall time around QEMU.
run-boottime:
	$(Q)$(MAKE) FLAVOR=boottime run

BOOTTIME_TIMEOUT ?= 120

measure-boot:
	$(Q)$(MAKE) FLAVOR=boottime $(BUILD)/run-jexos-boottime.img
	$(Q)rm -f $(BUILD)/run-jexos-boottime.iso
	$(Q)$(MAKE) FLAVOR=boottime GRUB_TIMEOUT=0 $(BUILD)/run-jexos-boottime.iso
	$(Q)start=$$(date +%s%N); \
	timeout $(BOOTTIME_TIMEOUT) $(QEMU) -cdrom $(BUILD)/run-jexos-boottime.iso \
		-drive file=$(BUILD)/run-jexos-boottime.img,format=raw,if=ide,index=0 \
		-display none -serial stdio -no-reboot -smp 2 \
		-netdev user,id=net0,hostfwd=tcp::8080-:80 \
		-device rtl8139,netdev=net0 \
		-device AC97,audiodev=audio0 -audiodev none,id=audio0 \
		</dev/null; \
	status=$$?; end=$$(date +%s%N); \
	printf "  HOST TOTAL %s ms (qemu launch -> poweroff, GRUB included)\n" \
		"$$(( (end - start) / 1000000 ))"; \
	[ $$status -eq 0 ] || echo "  qemu exit $$status"

# Fallback: boot through the custom stage-1/stage-2 bootloader.
run-native: $(BOOT_IMG) $(IMG)
	$(Q)printf "  QEMU    %s (native bootloader)\n" "$(QEMU)"
	$(Q)$(QEMU) -drive file=$(BOOT_IMG),format=raw,if=ide,index=0 \
		-drive file=$(IMG),format=raw,if=ide,index=1 $(QEMU_OPTS)

# Backwards-compatible alias
boot: run-native


docs:
	$(Q)printf "  DOXYGEN\n"
	$(Q)doxygen Doxyfile

docs-run: docs
	$(Q)printf "  SERVE   http://localhost:8000\n"
	$(Q)cd docs/html && python3 -m http.server 8000


clean:
	$(Q)printf "  CLEAN\n"
	rm -rf $(BUILD) $(KERNEL) $(IMG) $(ISO) $(DELIVERY) $(KALLSYMS_S) $(BOOT_IMG) iso/

distclean: clean
	$(Q)printf "  DISTCLEAN\n"
	rm -rf iso/


help:
	@echo "JexOS Build System"
	@echo ""
	@echo "Targets:"
	@echo "  make              Build kernel + disk + boot image"
	@echo "  make run          Boot in QEMU via GRUB (GUI)"
	@echo "  make run-native   Boot via the custom bootloader"
	@echo "  make boot         Alias for run-native"
	@echo "  make docs         Generate HTML docs via Doxygen"
	@echo "  make docs-run     Generate docs + serve at :8000"
	@echo "  make iso          Build GRUB bootable ISO"
	@echo "  make check-v3     Verify the host-built JexFS v3 test image"
	@echo "  make check-convert Convert the v2 rootfs to v3 and verify it"
	@echo "  make run-test     Headless self-test suite on a v2 root (exit 33 = pass)"
	@echo "  make run-test-v3  Same suite against the production v3 disk root"
	@echo "  make run-boottime Boot the timer build; powers off at shell ready"
	@echo "  make measure-boot Time qemu launch -> shell ready -> poweroff"
	@echo "  make deliver      Build delivery image (ISO + persistence mirror)"
	@echo "  make clean        Remove build artifacts"
	@echo "  make distclean    Remove everything"
	@echo ""
	@echo "Options:"
	@echo "  V=1               Verbose output"
	@echo "  DEBUG=1           Build with ftrace"
	@echo ""

-include $(DEPS)

.PHONY: all run run-native clean distclean iso deliver docs docs-run boot help debug run-debug test run-test run-test-v3 test-gfx test-gfx-runtime test-gfx-runtime-smp test-gfx-input test-gfx-widgets test-gfx-apps test-gfx-apps-smp test-gfx-doom test-gfx-doom-smp test-gfx-music test-gfx-music-smp test-libgfx run-gfx gfx-shot test-gfx-console check-v3 check-convert convert crash-sim run-boottime measure-boot FORCE

FORCE:
