/*
 * zpager: compressed tier for the default pager, a bounded wired arena
 * in front of the disk partitions.  Pages the kernel returns dirty or
 * precious are kept compressed in RAM when they shrink; everything else
 * follows today's disk path unchanged, so tier failure can never lose
 * data that the disk path would have kept.
 *
 * The zram_* identifiers in this header name the mechanism; zpager is
 * the project name for the tier as a whole, because the tier lives
 * inside mach-defpager rather than replacing it.
 *
 * This header is the whole public surface between default_pager.c and
 * the tier.  It carries no Mach types in host-test mode so the core file can
 * be unit-tested on the host with plain gcc; the pager glue (locks,
 * ihash, ports) stays in zram_mach.c.
 */
#ifndef ZRAM_H
#define ZRAM_H

#include <stdint.h>

/* Page size is fixed by the kernel ABI (4 KiB on this target); the tier
 * never sees a partial page because the byte_limit tail bypasses it. */
#define ZRAM_PAGE_SIZE 4096

/* Per-page states, checked in this order on the read path. */
enum zram_state {
  ZNONE = 0,   /* never written or freed: absent (zero-fill if external) */
  ZSAME,       /* kernel explicitly returned a uniform page */
  ZCOMP,       /* compressed blob in an arena slot */
  ZDRAW,       /* uncompressed page on disk (today's path) */
};

/* ZINCOMP is remembered on a ZDRAW entry after a failed shrink so the
 * same hopeless content is not recompressed on every eviction; it is
 * cleared on overwrite and on truncate-free, never set on ZCOMP/ZSAME. */
#define ZRAM_FLAG_INCOMP 0x1
/* Evict-first marks a double-paged clean-copy duplicate: the kernel may
 * still hold the authoritative copy, so spill reclaims these slots
 * before any other compressed entry. */
#define ZRAM_FLAG_EVICT_FIRST 0x2

/* Codec identifiers stored per entry, so a default change never corrupts
 * entries written by the previous codec (the zswap rule: old pages stay
 * in the old pool). */
enum zram_algo {
  ZALGO_NONE = 0, /* ZSAME only, no codec */
  ZALGO_LZ4 = 1,
  ZALGO_ZLIB = 2,
};

/* Map entry: 12 bytes, beside the 4-byte block map.  ZSAME/ZCOMP pages
 * hold NO_BLOCK in the block map and this entry is authoritative;
 * ZDRAW pages hold a valid block-map entry and a ZNONE tier entry
 * (possibly with ZRAM_FLAG_INCOMP).  Length counts compressed bytes,
 * zero for ZSAME/ZNONE; fill holds the uniform byte for ZSAME and the
 * codec id for ZCOMP.  The full CRC32 lives in the slot header, so the
 * map only carries a 16-bit triage tag: a page whose tag mismatches is
 * rejected before any codec call, and a collision still fails the
 * authoritative full-CRC check after decompress. */
struct zram_entry {
  uint32_t arena_offset; /* slot offset in arena, ZRAM_NO_SLOT if none */
  uint16_t length;       /* compressed length */
  uint8_t state_flags;   /* state:4, flags:4 */
  uint8_t fill_or_algo;  /* ZSAME byte or ZCOMP codec id */
  uint16_t generation;   /* triage tag; slot header carries the u32 */
  uint16_t crc_tag;      /* low 16 bits of the page CRC32 */
};
#define ZRAM_NO_SLOT 0xffffffffu
#define ZRAM_STATE(e) ((e).state_flags & 0x0fu)
#define ZRAM_FLAGS(e) ((e).state_flags & 0xf0u)
#define ZRAM_SET(e, st, fl) ((e).state_flags = (uint8_t)(((st) & 0x0fu) | ((fl) & 0xf0u)))

/* Slot header: fixed 48 bytes at the head of every arena slot.  Payload
 * capacity is class_size - 48, so the 4 KiB class holds at most 4048
 * blob bytes; anything larger goes to disk rather than overflowing.
 * (Fields below pack to 40 bytes; reserved2 pads to the normative 48
 * so future fields do not shift payload offsets.)
 * Offsets (not pointers) link the LRU because the arena base is fixed
 * at init but offsets survive any future relocation and are testable
 * on the host.  owner_pager is the reverse link spill needs to find
 * the owning dstruct from a bare slot offset without scanning objects;
 * retired defers freelist return until refcount drains, because a
 * reader or spiller may still be decompressing from the slot. */
struct zram_slot_header {
  uint32_t magic;        /* ZRAM_SLOT_MAGIC on every live slot */
  uint32_t crc32;        /* full CRC32 of the uncompressed page */
  uint16_t length;       /* blob length */
  uint16_t class_id;
  uint32_t refcount;     /* spill/read pins */
  uint32_t lru_prev_off;
  uint32_t lru_next_off;
  uint32_t generation;   /* authoritative copy of the entry generation */
  uint32_t owner_pager;  /* mach_port_t of owning object, 0 if none */
  uint32_t retired;      /* dead but refcount > 0: recycle on last unref */
  uint32_t in_use;       /* 1 while allocated; guards double-free */
  uint32_t reserved;   /* legacy pad (was reserved) */
  uint32_t page_index; /* owning f_page when it fits in uint32_t,
                          stamped at publish for O(1) spill lookup;
                          UINT32_MAX means no hint (page beyond
                          uint32_t range).  Always validated against
                          the entry at pin time, never trusted alone */
};
#define ZRAM_SLOT_MAGIC 0x5a52414du /* "ZRAM" */
#define ZRAM_SLOT_OFF_NONE 0xffffffffu
_Static_assert(sizeof(struct zram_entry) == 12, "entry layout is the on-memory ABI");
_Static_assert(sizeof(struct zram_slot_header) == 48, "slot header is the arena ABI");

/* Size classes: powers of two from 64 bytes (16 payload bytes -- too
 * small to ever hold a page blob, but keeps the table honest) to 4 KiB.
 * Coarse classes bound freelist complexity; spill rebalances by freeing
 * whole slots, so a class-empty miss degrades that one page to disk
 * instead of stealing from another class. */
#define ZRAM_NCLASSES 7
extern const uint16_t zram_class_sizes[ZRAM_NCLASSES]; /* 64..4096 */

/* Counters over the stats RPC.  The array index is the API: vmstat and
 * probes must use these constants, never raw positions.  The RPC
 * returns exactly this many values; a reader asking for fewer gets a
 * prefix. */
enum zram_stat_index {
  ZSTAT_ORIG_BYTES = 0,
  ZSTAT_COMPR_BYTES,
  ZSTAT_ARENA_USED,
  ZSTAT_ARENA_MAX,
  ZSTAT_SAME_PAGES,
  ZSTAT_INCOMPRESSIBLE_PAGES,
  ZSTAT_SPILLED_PAGES,
  ZSTAT_DECOMPRESS_ERRORS,
  ZSTAT_MAP_BYTES,
  ZSTAT_TIER_ARRAY_BYTES,
  ZSTAT_SPILL_ERRORS,
  ZSTAT_TIER_STATE, /* 0=off, 1=degraded, 2=on */
  ZSTAT_NSTATS
};

/* Config: flags override file override defaults.  Arena size is
 * init-only (restart to change, like zram disksize) because growing a
 * wired arena under page-out pressure is exactly the failure the
 * preallocated arena exists to avoid. */
struct zram_config {
  uint64_t size_bytes;       /* resolved arena size, 0 = tier off */
  int algo;                  /* enum zram_algo */
  unsigned min_saving;       /* don't store unless len <= PAGE - this */
  unsigned accept_watermark; /* percent; stop accepting at/over this */
  unsigned spill_rate;       /* victims/sec token bucket refill */
  unsigned spill_burst;      /* token bucket capacity */
};

void zram_config_defaults(struct zram_config *cfg);
/* Parse one "key=value" line.  Unknown keys and malformed values warn
 * (when warn != NULL) and are skipped; returns 1 if consumed. */
int zram_config_parse_line(struct zram_config *cfg, const char *line,
                           void (*warn)(const char *msg, void *ctx), void *ctx);
/* Resolve a size token ("32M", "134217728", "20%") against RAM bytes.
 * Percent clamps to 25% because an arena near full RAM would wedge the
 * pager at startup; unparseable keeps *out and returns 0. */
int zram_parse_size(const char *tok, uint64_t ram_bytes, uint64_t *out,
                    void (*warn)(const char *msg, void *ctx), void *ctx);
/* Round a byte count up to a 4096-byte page multiple.  Returns 0 on
 * overflow.  Allocation and release share this value. */
uint64_t zram_round_up_page(uint64_t bytes);

/* CRC32 (IEEE) of a page: the integrity check that makes corruption a
 * PAGER_ERROR instead of silently supplied wrong data. */
uint32_t zram_crc32(const unsigned char *data, unsigned len);

/* Uniform check: returns 1 and *byte when every byte is equal. */
int zram_page_uniform(const unsigned char *page, unsigned len,
                      unsigned char *byte);

/* Codec glue.  Compress returns blob length or 0 when it does not fit
 * the destination (incompressible: caller falls back to disk).  ctx is
 * per-thread scratch (LZ4 workmem / zlib stream) owned by the caller so
 * the fault path never locks. */
int zram_compress(int algo, const unsigned char *src, unsigned srclen,
                  unsigned char *dst, unsigned dstcap, void *ctx);
int zram_decompress(int algo, const unsigned char *src, unsigned srclen,
                    unsigned char *dst, unsigned dstcap, void *ctx);
/* Size of the opaque per-thread codec context (workmem + stream),
 * exported so the Mach glue can carve the ctx pool without seeing
 * the core's struct layout. */
unsigned zram_codec_ctx_size(void);

/* Arena allocator (host-testable core; Mach glue in zram_mach.c). */
struct zram_arena;
struct zram_arena *zram_arena_create(unsigned char *base, uint32_t bytes);
void zram_arena_destroy(struct zram_arena *a);
/* Allocate a slot fitting len blob bytes.  Returns offset or
 * ZRAM_NO_SLOT (class empty / too large: caller falls back to disk). */
uint32_t zram_arena_alloc(struct zram_arena *a, uint16_t len);
/* Free honors deferred-free: refcount > 0 marks retired instead. */
void zram_arena_free(struct zram_arena *a, uint32_t off);
void zram_arena_retire(struct zram_arena *a, uint32_t off);
void zram_arena_ref(struct zram_arena *a, uint32_t off);
uint32_t zram_arena_unref(struct zram_arena *a, uint32_t off); /* 1 if recycled */
struct zram_slot_header *zram_arena_header(struct zram_arena *a, uint32_t off);
unsigned char *zram_arena_payload(struct zram_arena *a, uint32_t off);
uint32_t zram_arena_used(const struct zram_arena *a);
uint32_t zram_arena_total(const struct zram_arena *a);
/* LRU: touched on store; on access the entry is recreated so no
 * touch-on-read bookkeeping is needed.  Victim is the evict-first tail
 * first, then the plain tail; refcounted slots stay linked and are
 * skipped, never unlinked mid-flight. */
uint32_t zram_arena_victim(struct zram_arena *a);
uint32_t zram_arena_victim_next(struct zram_arena *a, uint32_t after_off);
void zram_arena_lru_touch(struct zram_arena *a, uint32_t off);
int zram_class_for_len(uint16_t len); /* -1 if len never fits (4048 cap) */
uint32_t zram_class_payload(int class_id);

/* Tier-wide counters, mirrored to the stats RPC. */
struct zram_stats {
  uint64_t orig_bytes;
  uint64_t compr_bytes;
  uint64_t same_pages;
  uint64_t incompressible_pages;
  uint64_t spilled_pages;
  uint64_t decompress_errors;
  uint64_t spill_errors;
  uint64_t map_bytes;
  uint64_t tier_array_bytes;
  uint32_t arena_max;
  int state; /* 0 off, 1 degraded, 2 on */
};
void zram_stats_init(struct zram_stats *s);

#ifndef ZRAM_HOST_TEST
/* Mach-integrated surface (implemented in zram_mach.c, called from
 * default_pager.c / main.c).  None of these panic: tier failure
 * degrades to disk, because a pager that refuses to start over its
 * cache is strictly worse than today's pager. */
struct dpager;
struct dstruct;
typedef struct dstruct *zram_ds_t;

/* Pre-fork config load in main(): file then defaults, never fatal.
 * host_port is needed to resolve percent sizes; may be 0 in tests. */
void zram_load_config_initial(int argc, char **argv, uint32_t host_port);
/* Arena init inside default_pager_initialize(), before wire_task_self
 * so VM_WIRE_ALL wires it with no extra vm_wire call.  Starts the
 * spill thread when a partition may later accept spills. */
int zram_init(uint32_t host_port);
int zram_enabled(void);
/* Partition epoch: bumped at exactly the three normative sites
 * (create tail, destroy entry, destroy failure-restore).  Spill
 * snapshots it under all_partitions.lock briefly and revalidates at
 * publish, so a spill never publishes into a dying partition. */
uint32_t zram_partition_epoch(void);
void zram_bump_partition_epoch(void);
/* Rate-limited console diagnostics (post-fork fds 0-2 are closed, so
 * plain printf is best-effort at most; counters are primary). */
void zram_log(const char *fmt, ...);

/* Write wrappers: tier hit returns before pager_write_offset, so no
 * disk block (and no map growth for a disk block) is allocated for a
 * compressed page.  kernel_copy/dirty only affect the double-paging
 * evict-first marking; data_initialize passes FALSE/TRUE. */
int zram_default_write(struct dstruct *ds, unsigned char *addr,
                       unsigned size, uint64_t offset,
                       int kernel_copy, int dirty);
int zram_default_read(struct dstruct *ds, unsigned char *addr,
                      unsigned size, uint64_t offset,
                      unsigned char **out_addr, int deallocate,
                      int external, void *thread_ctx);
/* Tier-aware precious release: no-op (early, no assert) for tier and
 * absent entries, disk release only for ZDRAW. */
void zram_release_offset(struct dstruct *ds, uint64_t offset);
/* default_has_page extension: any non-ZNONE state counts as present so
 * data_initialize never clobbers a live tier entry. */
int zram_has_page(struct dstruct *ds, uint64_t offset);
/* Lifecycle hooks called from pager_dealloc/pager_truncate BEFORE their
 * !map early returns, because a tier-only object can hold entries with
 * a NULL block map.  Terminate detaches from the spill LRU only. */
void zram_object_dealloc(struct dstruct *ds);
void zram_object_terminate(struct dstruct *ds);
/* Truncate tail, called under pager->lock with pager->size already the
 * new size: retire tier entries in [new_size, old_size) and shrink the
 * top.  Also does the pre-pass retire for the map==NULL case via
 * zram_truncate_prepass (own lock).  Never panics; grow-shrink is
 * best-effort so a pool failure only leaks top slots, never data. */
void zram_truncate_locked(struct dpager *pager, unsigned old_size,
                          unsigned new_size);
void zram_truncate_prepass(struct dpager *pager, unsigned new_size,
                           unsigned old_size);
/* Enumeration lockstep: counts tier pages alongside disk blocks.
 * Caller must hold pager->lock (enumeration paths already do). */
unsigned zram_count_present_locked(struct dstruct *ds, uint64_t *compr_bytes_out);
/* Iterate present (ZCOMP/ZSAME) tier pages in offset order; callback
 * returns nonzero to stop.  Caller must hold pager->lock.  This is the
 * only enumeration walk over the tier map; pager_pages uses it so the
 * direct/indirect shape is interpreted in exactly one place. */
typedef int (*zram_present_cb)(void *ctx, unsigned long long f_page,
                               const struct zram_entry *e);
unsigned zram_iterate_present_locked(struct dstruct *ds,
                                     zram_present_cb cb, void *ctx);
/* Stats RPC array fill (ZSTAT_NSTATS entries). */
void zram_fill_stats(uint64_t *counters, unsigned count);
/* Resize the tier top to cover new_size pages.  Called under
 * pager->lock from pager_extend (grow) and the truncate tail (shrink).
 * Blocks are never copied: grow only enlarges the top, shrink only
 * frees trailing blocks.  On allocation failure returns 0 and the old
 * top/cap stay intact (caller degrades that page to disk). */
struct dpager;
int zram_map_resize(struct dpager *pager, unsigned old_size,
                    unsigned new_size);
/* Spill thread entry; started by zram_init when enabled. */
void zram_start_spill_thread(void);
/* Origin enum lives on dstruct; values:
 * 0 unset, 1 INTERNAL_KERNEL, 2 EXTERNAL_KERNEL, 3 DEFPAGER_CREATED. */
#define ZRAM_ORIGIN_UNSET 0
#define ZRAM_ORIGIN_INTERNAL 1
#define ZRAM_ORIGIN_EXTERNAL_KERNEL 2
#define ZRAM_ORIGIN_DEFPAGER_CREATED 3
#endif /* !ZRAM_HOST_TEST */

#endif /* ZRAM_H */
