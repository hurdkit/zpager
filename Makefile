# zpager: out-of-tree mach-defpager with a compressed RAM tier for GNU/Hurd.
#
# Built against the x86_64-gnu cross prefix by the hurdkit toolchain
# ((make -C toolchain zram-defpager) passes CC/CPATH/LIBS the same way
# as the virtio drivers); for a manual build set them the same way.

CC ?= cc
CFLAGS ?= -O2 -g -Wall
# hurdkit passes CFLAGS through the environment; command-line CFLAGS
# would override per-target flags, so this Makefile only defaults.
HURD_PREFIX ?= $(HOME)/opt/x86_64-gnu
HURD_SRC ?= $(abspath ../hurdkit/3p/hurd)
HURD_INCLUDE ?= $(HURD_PREFIX)/include
MIG ?= $(HURD_PREFIX)/bin/mig
MIG_CPP ?= cpp

# The vpager's MIG servers come from the pinned Hurd tree's defs, with
# our renamed default-pager.defs added (the zram_info routine lives at
# the end; every existing routine keeps its id, so storage calls from
# unmodified swapon keep working).
MIGCPPFLAGS_DEFPAGER = -I$(HURD_INCLUDE) -I$(HURD_SRC) -Idefpager \
  -imacros defpager/mig-mutate.h -DHURD_DEFAULT_PAYLOAD_TO_PORT=1 \
  -DSEQNOS -DMACH_PAYLOAD_TO_PORT=ports_payload_get_name -DHURD_SERVER=1 -DHURD_DEFAULT_PAYLOAD_TO_PORT=ports_payload_get_name

DEFS = defpager/default_pager.defs
# memory_object / exc defs come from the cross prefix (gnumach headers).
MEM_DEFS = $(HURD_INCLUDE)/mach/memory_object.defs
EXC_DEFS = $(HURD_INCLUDE)/mach/exc.defs

BUILD_DIR := build
MIGDIR := $(BUILD_DIR)/mig

SRCS = defpager/default_pager.c defpager/main.c defpager/setup.c \
       defpager/wiring.c defpager/zram_core.c defpager/zram_mach.c \
       zlib/adler32.c zlib/compress.c zlib/crc32.c zlib/deflate.c \
       zlib/inflate.c zlib/inffast.c zlib/inftrees.c zlib/trees.c \
       zlib/uncompr.c zlib/zutil.c \
       lz4/lz4_compress.c lz4/lz4_decompress.c
OBJS = $(patsubst %.c,$(BUILD_DIR)/%.o,$(SRCS))

# MIG-generated servers: default_pager (ours, hurd copy + zram_info),
# memory_object, exc (prefix copies).  default_pager_replyUser is the
# reply stub for object_set_size, generated the Hurd way.
MIG_SRV = $(MIGDIR)/default_pagerServer.c $(MIGDIR)/memory_objectServer.c \
          $(MIGDIR)/excServer.c
MIG_REPLY = $(MIGDIR)/default_pager_replyUser.c
MIG_OBJS = $(MIG_SRV:.c=.o) $(MIG_REPLY:.c=.o)

LIBS = -lpthread -lshouldbeinlibc -lihash -lhurduser -lmachuser

TARGET = $(BUILD_DIR)/mach-defpager

PROBE = $(BUILD_DIR)/zram_probe
PRESSURE = $(BUILD_DIR)/zram_pressure
CYCLE = $(BUILD_DIR)/zram_cycle

.PHONY: all clean unit check mig probe pressure cycle zram-test

all: $(TARGET)

$(BUILD_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -Idefpager -I$(MIGDIR) -Izlib -Ilz4 -I$(HURD_INCLUDE) -I$(HURD_SRC) \
	  -D_GNU_SOURCE=1 -DHAVE_RTLD_NODUMP=0 -c $< -o $@

# --- MIG generation (mirrors the Hurd tree's Makeconf rules) ---
$(MIGDIR)/%.sdefsi: $(DEFS) defpager/mig-mutate.h defpager/mig-decls.h
	@mkdir -p $(MIGDIR)
	$(MIG_CPP) $(MIGCPPFLAGS_DEFPAGER) -DSERVERPREFIX=S_ $< -o $@
$(MIGDIR)/default_pagerServer.stamp: $(MIGDIR)/default_pager.sdefsi
	$(MIG) -cc cat - /dev/null -subrprefix __ -sheader $(MIGDIR)/default_pager_S.h -server $(MIGDIR)/default_pagerServer.c -user /dev/null -header /dev/null < $<
	touch $@
$(MIGDIR)/default_pager_S.h $(MIGDIR)/default_pagerServer.c: $(MIGDIR)/default_pagerServer.stamp

# User stub from the same defs, for the stats probe client.  The probe
# and the server must agree on routine ids, so both generate from
# DEFS (the zram_info id discrepancy vs the plan is resolved here:
# ids come from the defs file actually used).
$(MIGDIR)/default_pager.udefsi: $(DEFS) defpager/mig-mutate.h defpager/mig-decls.h
	@mkdir -p $(MIGDIR)
	$(MIG_CPP) $(MIGCPPFLAGS_DEFPAGER) $< -o $@
$(MIGDIR)/default_pagerUser.stamp: $(MIGDIR)/default_pager.udefsi
	$(MIG) -cc cat - /dev/null -subrprefix __ -user $(MIGDIR)/default_pagerUser.c -server /dev/null -header $(MIGDIR)/default_pager_U.h < $<
	touch $@
$(MIGDIR)/default_pager_U.h $(MIGDIR)/default_pagerUser.c: $(MIGDIR)/default_pagerUser.stamp

$(MIGDIR)/memory_object.sdefsi: $(MEM_DEFS) defpager/mig-mutate.h defpager/mig-decls.h
	@mkdir -p $(MIGDIR)
	$(MIG_CPP) $(MIGCPPFLAGS_DEFPAGER) -DSERVERPREFIX=S_ $< -o $@
$(MIGDIR)/memory_objectServer.stamp: $(MIGDIR)/memory_object.sdefsi
	$(MIG) -cc cat - /dev/null -subrprefix __ -sheader $(MIGDIR)/memory_object_S.h -server $(MIGDIR)/memory_objectServer.c -user /dev/null -header /dev/null < $<
	touch $@
$(MIGDIR)/memory_object_S.h $(MIGDIR)/memory_objectServer.c: $(MIGDIR)/memory_objectServer.stamp

$(MIGDIR)/exc.sdefsi: $(EXC_DEFS)
	@mkdir -p $(MIGDIR)
	$(MIG_CPP) $(MIGCPPFLAGS_DEFPAGER) -DSERVERPREFIX=S_ $< -o $@
$(MIGDIR)/excServer.stamp: $(MIGDIR)/exc.sdefsi
	$(MIG) -cc cat - /dev/null -subrprefix __ -sheader $(MIGDIR)/exc_S.h -server $(MIGDIR)/excServer.c -user /dev/null -header /dev/null < $<
	touch $@
$(MIGDIR)/exc_S.h $(MIGDIR)/excServer.c: $(MIGDIR)/excServer.stamp

$(MIGDIR)/default_pager_reply.udefsi: defpager/default_pager_reply.defs
	@mkdir -p $(MIGDIR)
	$(MIG_CPP) $(MIGCPPFLAGS_DEFPAGER) -I$(HURD_SRC)/hurd $< -o $@
$(MIGDIR)/default_pager_replyUser.stamp: $(MIGDIR)/default_pager_reply.udefsi
	$(MIG) -cc cat - /dev/null -subrprefix __ -user $(MIGDIR)/default_pager_replyUser.c -server /dev/null -header $(MIGDIR)/default_pager_replyUser.h < $<
	touch $@
$(MIGDIR)/default_pager_replyUser.h $(MIGDIR)/default_pager_replyUser.c: $(MIGDIR)/default_pager_replyUser.stamp

$(MIGDIR)/%.o: $(MIGDIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -Idefpager -I$(MIGDIR) -I$(HURD_INCLUDE) -I$(HURD_SRC) -D_GNU_SOURCE=1 -include hurd/ports.h -c $< -o $@

# memory_object_default server: same source as memory_object but the
# SEQNOS default interface; generated from memory_object_default.defs
# in the prefix (copy of memory_object.defs under a different name).
$(MIGDIR)/memory_object_default.sdefsi: $(HURD_INCLUDE)/mach/memory_object_default.defs defpager/mig-mutate.h
	@mkdir -p $(MIGDIR)
	$(MIG_CPP) $(MIGCPPFLAGS_DEFPAGER) -DSERVERPREFIX=S_ $< -o $@
$(MIGDIR)/memory_object_defaultServer.stamp: $(MIGDIR)/memory_object_default.sdefsi
	$(MIG) -cc cat - /dev/null -subrprefix __ -sheader $(MIGDIR)/memory_object_default_S.h -server $(MIGDIR)/memory_object_defaultServer.c -user /dev/null -header /dev/null < $<
	touch $@
$(MIGDIR)/memory_object_default_S.h $(MIGDIR)/memory_object_defaultServer.c: $(MIGDIR)/memory_object_defaultServer.stamp
$(MIGDIR)/memory_object_defaultServer.o: $(MIGDIR)/memory_object_defaultServer.c $(MIGDIR)/memory_object_default_S.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -Idefpager -I$(MIGDIR) -I$(HURD_INCLUDE) -I$(HURD_SRC) -D_GNU_SOURCE=1 -include hurd/ports.h -c $< -o $@

$(BUILD_DIR)/defpager/default_pager.o $(BUILD_DIR)/defpager/setup.o: $(MIGDIR)/default_pager_S.h $(MIGDIR)/memory_object_S.h $(MIGDIR)/memory_object_default_S.h $(MIGDIR)/exc_S.h $(MIGDIR)/default_pager_replyUser.h

# Header dependencies: layout-changing headers must rebuild every
# includer (stale ABI mixes were a real failure class here).
$(OBJS): defpager/zram.h defpager/priv.h defpager/default_pager.h defpager/file_io.h defpager/mig-decls.h defpager/mig-mutate.h defpager/queue.h defpager/wiring.h zlib/zlib.h zlib/zconf.h lz4/lz4.h
$(PROBE) $(PRESSURE) $(CYCLE): tests/zram/page_pattern.h

$(TARGET): $(OBJS) $(MIG_OBJS) $(MIGDIR)/memory_object_defaultServer.o
	$(CC) $(CFLAGS) $^ -o $@ $(LIBS)

mig: $(MIGDIR)/default_pager_S.h $(MIGDIR)/memory_object_S.h \
     $(MIGDIR)/memory_object_default_S.h $(MIGDIR)/exc_S.h \
     $(MIGDIR)/default_pager_replyUser.h $(MIGDIR)/default_pager_U.h

probe: $(PROBE)
pressure: $(PRESSURE)
cycle: $(CYCLE)

# In-guest validation (boots a throwaway hurdkit overlay; see
# scripts/zram_test.sh for env knobs: SIZE/ALGO/RAM_MB/SSH_PORT/...).
zram-test: all probe pressure cycle
	./scripts/zram_test.sh

$(PROBE): tests/zram/zram_probe.c $(MIGDIR)/default_pagerUser.c $(MIGDIR)/default_pager_U.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -Idefpager -I$(MIGDIR) -I$(HURD_INCLUDE) -I$(HURD_SRC) \
	  -D_GNU_SOURCE=1 tests/zram/zram_probe.c $(MIGDIR)/default_pagerUser.c \
	  -o $@ -lhurduser -lmachuser

$(PRESSURE): tests/zram/zram_pressure.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -D_GNU_SOURCE=1 tests/zram/zram_pressure.c -o $@

$(CYCLE): tests/zram/zram_cycle.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -D_GNU_SOURCE=1 tests/zram/zram_cycle.c -o $@

unit:
	$(MAKE) -C tests/zram unit

check: unit

clean:
	rm -rf $(BUILD_DIR)
	$(MAKE) -C tests/zram clean
