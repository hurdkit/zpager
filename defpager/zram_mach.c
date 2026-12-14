/*
 * Mach integration for the zpager tier: pager glue (map pool,
 * transition core, read/write wrappers), spill thread, config load,
 * and init.  Talks to dpager/dstruct under the pager's existing
 * locking discipline: pager->lock for map words, dstruct counts for
 * lifetime, all_pagers.lock for lookup.  The host-testable core
 * (arena, codecs, config) is in zram_core.c.
 */
#include "zram.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdio.h>
#include <stdint.h>

/* ================================================================== */
/* Mach-integrated tier.  Everything below talks to dpager/dstruct     */
/* under the pager's existing locking discipline: pager->lock for map  */
/* words, dstruct counts for lifetime, all_pagers.lock for lookup.     */
/* ================================================================== */
#include <mach.h>
#include <mach/message.h>
#include <mach/thread_switch.h>
#include <pthread.h>
#include <errno.h>
#include <stdarg.h>
#include <error.h>
#include <unistd.h>
#include <time.h>
#include <signal.h>

#include "priv.h"
#include "default_pager.h"
#include "file_io.h"
#include "mig-decls.h"
#define atop(a) ((a) / vm_page_size)
#define ptoa(p) ((p) * vm_page_size)

/* Mach glue shared with default_pager.c. */
/* vm_allocate/vm_deallocate come from <mach/mach_interface.h> via
 * <mach.h>; no local redeclaration (types must match exactly). */
/* Exported from default_pager.c's CHECKSUM block when enabled; with
 * CHECKSUM off these are unused.  The tier refuses the combination at
 * startup (v1) because truncate cannot handle checksums today. */
#ifndef CHECKSUM
#define CHECKSUM 0
#endif

extern mach_port_t default_pager_self;
extern struct partitions all_partitions;
extern struct pager_port all_pagers;

/* Forward declarations of default_pager.c internals used here. */
union dp_map pager_read_offset (dpager_t pager, vm_offset_t offset);
union dp_map pager_write_offset (dpager_t pager, vm_offset_t offset);
int default_write (dpager_t ds, vm_offset_t addr, vm_size_t size,
                   vm_offset_t offset);
void pager_dealloc_page (p_index_t pindex, vm_offset_t page, boolean_t lock_it);
vm_offset_t pager_alloc_page (p_index_t pindex, boolean_t lock_it);
p_index_t choose_partition (unsigned int size, p_index_t cur_part);
partition_t partition_of (int x);
void pager_release_offset (dpager_t pager, vm_offset_t offset);
dp_map_t pager_get_direct_map (dpager_t pager);
void pager_port_finish_write (default_pager_t ds);
extern void synchronized_printf (const char *fmt, ...);

/* Tier entry array mirrors the block map's direct/indirect shape so
 * growth stays proportional to pager->size, never to limit.  It is
 * stored beside struct dpager in priv.h (zram_map). */
static struct zram_config zram_cfg;
/* Precomputed watermark thresholds in bytes (set at init):
 * accepting stops at accept_bytes; spill wakes there and drains to
 * low_bytes.  Avoids per-write multiply/divide on the fault path. */
static uint64_t zram_accept_bytes;
static uint64_t zram_low_bytes;
static struct zram_stats zram_st;
static struct zram_arena *zram_arena_global;
static unsigned char *zram_arena_base;
static uint32_t zram_arena_bytes;
static int zram_is_enabled;
static int zram_spill_started;
static uint32_t zram_epoch;
/* Monotonic publish counter: entry u16 generation is its low half,
 * slot header carries the full u32.  Revalidation compares the u32,
 * so u16 wrap alone can never alias a recycled slot (needs 2^32
 * publishes system-wide between two reads microseconds apart). */
static uint32_t zram_gen_counter;
static pthread_mutex_t zram_epoch_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t zram_spill_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t zram_spill_cond = PTHREAD_COND_INITIALIZER;
static int zram_spill_wake;
static uint64_t zram_ram_bytes;
static int zram_config_loaded;
static uint32_t zram_host_for_sizing;

/* Per-thread codec scratch.  dpt (in default_pager.c) gives each pager
 * thread its buffer; codec contexts follow the same pattern via TLS
 * so the fault path never contends on a shared scratch lock. */
static __thread struct zram_codec_ctx *zram_tls_ctx;
static __thread unsigned char *zram_tls_scratch; /* compress output */

/* Per-thread contexts are carved from the wired reserve at init
 * (before wire_task_self), never lazily on the fault path: a lazy
 * vm_allocate page that faults back into this pager before wiring
 * completes would deadlock or exception.  Thread count is derived
 * from host_info in default_pager_initialize (internal + external +
 * spill, max ~14); reserve a fixed generous pool. */
#define ZRAM_MAX_CTX 32
#define ZRAM_CTX_BYTES (zram_codec_ctx_size() + ZRAM_PAGE_SIZE + (ZRAM_PAGE_SIZE / 4) + 64)
static unsigned char *zram_ctx_pool;
static vm_size_t zram_ctx_pool_bytes;
static unsigned zram_ctx_next;
static pthread_mutex_t zram_ctx_lock = PTHREAD_MUTEX_INITIALIZER;

/* Pre-touched wired allocation: vm_allocate + touch every page so no
 * later fault can recurse into this pager.  Used for every pool the
 * fault path carves from (arena handled separately by size logic).
 * Returns NULL on failure; caller degrades. */
static unsigned char *
zram_prewired_alloc (vm_size_t bytes, vm_size_t *rounded_out)
{
  uint64_t rounded64 = zram_round_up_page (bytes);
  if (rounded64 == 0 || rounded64 > (uint64_t) ((vm_size_t) -1))
    return NULL;
  vm_size_t rounded = (vm_size_t) rounded64;
  vm_address_t addr = 0;
  if (vm_allocate (mach_task_self (), &addr, rounded, TRUE) != KERN_SUCCESS)
    return NULL;
  if (rounded_out)
    *rounded_out = rounded;
  unsigned char *p = (unsigned char *) addr;
  for (vm_size_t off = 0; off < rounded; off += vm_page_size)
    p[off] = 0;
  return p;
}

static int
zram_ctx_pool_reserve (void)
{
  vm_size_t bytes = (vm_size_t) ZRAM_MAX_CTX * ZRAM_CTX_BYTES;
  zram_ctx_pool = zram_prewired_alloc (bytes, &zram_ctx_pool_bytes);
  if (!zram_ctx_pool)
    return 0;
  memset (zram_ctx_pool, 0, bytes);
  return 1;
}

static void
zram_ctx_pool_release (void)
{
  if (zram_ctx_pool)
    {
      vm_deallocate (mach_task_self (), (vm_address_t) zram_ctx_pool,
                     zram_ctx_pool_bytes);
      zram_ctx_pool = NULL;
      zram_ctx_pool_bytes = 0;
      zram_ctx_next = 0;
    }
}

static struct zram_codec_ctx *
zram_ctx(void)
{
  if (!zram_tls_ctx)
    {
      if (!zram_ctx_pool)
        return NULL; /* no reserve (host test / tier off): disk fallback */
      pthread_mutex_lock (&zram_ctx_lock);
      unsigned slot = zram_ctx_next++;
      pthread_mutex_unlock (&zram_ctx_lock);
      if (slot >= ZRAM_MAX_CTX)
        {
          /* Pool exhausted (threads beyond reserve): share slot 0's
           * workmem is unsafe concurrently, so return NULL and the
           * caller falls back to disk for this page. */
          return NULL;
        }
      zram_tls_ctx = (struct zram_codec_ctx *) (zram_ctx_pool + slot * ZRAM_CTX_BYTES);
      zram_tls_scratch = (unsigned char *) zram_tls_ctx + zram_codec_ctx_size();
    }
  return zram_tls_ctx;
}

static unsigned char *
zram_scratch(void)
{
  struct zram_codec_ctx *c = zram_ctx();
  return c ? zram_tls_scratch : NULL;
}

/* Rate-limited console log: post-daemonize fds are closed, so this goes
 * through the console path default_pager.c already serializes.  Tier
 * warnings must not spam the console under pressure, hence the token
 * bucket by count, not by time (no clock read on the fault path). */
static unsigned zram_log_budget = 20;
/* stdio on the console devstream is not thread-safe for concurrent
 * vprintf (stock pager serializes its variant for this reason):
 * concurrent callers corrupt the FILE buffer and abort later in
 * malloc, with no diagnostic surviving post-daemonize. */
static pthread_mutex_t zram_log_lock = PTHREAD_MUTEX_INITIALIZER;
void
zram_log (const char *fmt, ...)
{
  va_list ap; va_start (ap, fmt);
  pthread_mutex_lock (&zram_log_lock);
  if (zram_log_budget > 0)
    {
      zram_log_budget--;
      vprintf (fmt, ap);
      fputc ('\n', stdout);
      fflush (stdout);
    }
  pthread_mutex_unlock (&zram_log_lock);
  va_end (ap);
}

static void cfg_warn (const char *msg, void *ctx) { (void) ctx; error (0, 0, "%s", msg); }

int
zram_enabled (void)
{
  return zram_is_enabled;
}


uint32_t
zram_partition_epoch (void)
{
  pthread_mutex_lock (&zram_epoch_lock);
  uint32_t e = zram_epoch;
  pthread_mutex_unlock (&zram_epoch_lock);
  return e;
}

void
zram_bump_partition_epoch (void)
{
  pthread_mutex_lock (&zram_epoch_lock);
  zram_epoch++;
  pthread_mutex_unlock (&zram_epoch_lock);
}

/* Resolve percent sizes now that host_port is known.  Called from
 * main() pre-fork path and again (idempotently for absolute sizes) in
 * zram_init once host_info has succeeded. */
static void
resolve_percent_size (uint32_t host_port)
{
  if (host_port != MACH_PORT_NULL)
    {
      host_basic_info_data_t hi;
      natural_t cnt = HOST_BASIC_INFO_COUNT;
      if (host_info (host_port, HOST_BASIC_INFO, (host_info_t) &hi, &cnt)
          == KERN_SUCCESS && hi.memory_size > 0)
        zram_ram_bytes = hi.memory_size;
    }
  (void) zram_ram_bytes;
}

char zram_cfg_raw_size[64] = "";

/* Record the raw zram_size token from whichever source assigned it
 * last (file, then argv).  Percent tokens are re-resolved in
 * zram_init once RAM bytes are known; absolute tokens were already
 * applied by the parser and only clear a stale percent token. */
static void
zram_note_raw_size (const char *val)
{
  char v[64];
  snprintf (v, sizeof v, "%s", val ? val : "");
  char *t = v;
  while (*t && isspace ((unsigned char) *t)) t++;
  char *e = t + strlen (t);
  while (e > t && isspace ((unsigned char) e[-1])) *--e = 0;
  snprintf (zram_cfg_raw_size, sizeof zram_cfg_raw_size, "%s", t);
}

void
zram_load_config_initial (int argc, char **argv, uint32_t host_port)
{
  (void) argc; (void) argv;
  zram_config_defaults (&zram_cfg);
  zram_stats_init (&zram_st);
  zram_host_for_sizing = host_port;

  /* File first, then argv overrides (flags > file > defaults).  Both
   * loaders are best-effort: a missing or malformed file degrades to
   * built-in defaults (tier off), because the pager starting degraded
   * beats no pager at all. */
  FILE *f = fopen ("/etc/mach-defpager.conf", "r");
  if (f)
    {
      char line[256];
      /* Percent resolution needs RAM bytes; read may see % before
       * host_info here, so defer: rewrite pass happens in zram_init
       * via stored raw token.  For now absolute sizes apply and %
       * sizes resolve through resolve_percent_size() against the
       * stored token text kept in zram_cfg_raw_size. */
      while (fgets (line, sizeof line, f))
        {
          char *eq = strchr (line, '=');
          if (eq && !strncmp (line, "zram_size", 9))
            zram_note_raw_size (eq + 1);
          zram_config_parse_line (&zram_cfg, line, cfg_warn, NULL);
        }
      fclose (f);
    }
  /* argv: --key=value (manual -d starts; autostart passes none). */
  for (int i = 1; i < argc; i++)
    {
      const char *a = argv[i];
      if (!strncmp (a, "--zram_", 7) || !strncmp (a, "--zram-", 7))
        {
          char buf[128];
          snprintf (buf, sizeof buf, "%s", a + 2); /* drop -- */
          /* Normalize --zram-size= to zram_size= for the parser. */
          for (char *p = buf; *p; p++) if (*p == '-') *p = '_';
          {
            char *eq = strchr (buf, '=');
            if (eq && !strncmp (buf, "zram_size", 9))
              zram_note_raw_size (eq + 1);
          }
          zram_config_parse_line (&zram_cfg, buf, cfg_warn, NULL);
        }
    }
  zram_config_loaded = 1;
  (void) host_port;
}
/* Tier array access.  Mirror of the block map shape: direct array of
 * entries when size <= PAGEMAP_ENTRIES, else indirect pointers to
 * 64-entry blocks.  Allocation is lazy on first tier store so tier-off
 * objects pay exactly today's overhead.  Growth failure degrades that
 * page to ZDRAW; it never panics (the block map's panic stays as-is).
 * Maps come from a pre-touched pool: fresh heap/vm pages fault back
 * into this pager on first touch, which kills the essential task. */

/* Tier-map pool: pre-touched wired pages carved at init.  Fresh heap
 * pages fault back into this pager even outside pager->lock (the
 * faulting worker thread cannot service its own fault), so maps must
 * come from pages already resident before the server loop starts,
 * exactly like the arena and codec pools.  Bump allocation with
 * exact-size free reuse; exhaustion degrades pages to disk. */
#define ZRAM_MAP_POOL_BYTES (8 * 1024 * 1024)
static unsigned char *zram_map_pool;
static vm_size_t zram_map_pool_bytes;
static uint32_t zram_map_pool_off;
static pthread_mutex_t zram_map_pool_lock = PTHREAD_MUTEX_INITIALIZER;
struct zram_map_blk { uint32_t size; uint32_t next_off; };
static uint32_t zram_map_free_head; /* offset or 0xffffffff */

static void *
zram_map_alloc (uint32_t bytes)
{
  if (!zram_map_pool)
    return NULL;
  uint32_t need = (bytes + sizeof (struct zram_map_blk) + 15) & ~15u;
  pthread_mutex_lock (&zram_map_pool_lock);
  /* exact-size reuse walk */
  uint32_t prev = 0xffffffffu, cur = zram_map_free_head;
  unsigned walk_guard = ZRAM_MAP_POOL_BYTES / 64 + 16;
  while (cur != 0xffffffffu)
    {
      struct zram_map_blk *b;
      if (walk_guard-- == 0)
        break; /* corrupted freelist cycle: fall through to bump */
      b = (struct zram_map_blk *) (zram_map_pool + cur);
      if ((b->size & 0x7fffffffu) == need)
        {
          uint32_t nxt = b->next_off;
          if (prev == 0xffffffffu)
            zram_map_free_head = nxt;
          else
            ((struct zram_map_blk *) (zram_map_pool + prev))->next_off = nxt;
          b->size = need | 0x80000000u;
          pthread_mutex_unlock (&zram_map_pool_lock);
          return (zram_map_pool + cur + sizeof (struct zram_map_blk));
        }
      prev = cur; cur = b->next_off;
    }
  if (zram_map_pool_off + need > ZRAM_MAP_POOL_BYTES)
    {
      pthread_mutex_unlock (&zram_map_pool_lock);
      return NULL; /* pool exhausted: caller falls back to disk */
    }
  uint32_t off = zram_map_pool_off;
  zram_map_pool_off += need;
  struct zram_map_blk *b = (struct zram_map_blk *) (zram_map_pool + off);
  b->size = need | 0x80000000u; b->next_off = 0xffffffffu;
  pthread_mutex_unlock (&zram_map_pool_lock);
  return (zram_map_pool + off + sizeof (struct zram_map_blk));
}

static void
zram_map_free (void *ptr)
{
  if (!ptr || !zram_map_pool)
    return;
  unsigned char *p = (unsigned char *) ptr;
  if (p < zram_map_pool || p >= zram_map_pool + ZRAM_MAP_POOL_BYTES)
    {
      free (ptr); /* foreign (should not happen after conversion) */
      return;
    }
  struct zram_map_blk *b = (struct zram_map_blk *) (p - sizeof (struct zram_map_blk));
  pthread_mutex_lock (&zram_map_pool_lock);
  if (!(b->size & 0x80000000u))
    {
      /* Double-free: block already on freelist.  Pushing again would
       * cycle the list and hang the next allocation walk. */
      pthread_mutex_unlock (&zram_map_pool_lock);
      return;
    }
  b->size &= 0x7fffffffu;
  b->next_off = zram_map_free_head;
  zram_map_free_head = (uint32_t) ((unsigned char *) b - zram_map_pool);
  pthread_mutex_unlock (&zram_map_pool_lock);
}

static int
zram_map_pool_reserve (void)
{
  zram_map_pool = zram_prewired_alloc (ZRAM_MAP_POOL_BYTES, &zram_map_pool_bytes);
  if (!zram_map_pool)
    return 0;
  zram_map_free_head = 0xffffffffu;
  return 1;
}

static void
zram_map_pool_release (void)
{
  if (zram_map_pool)
    {
      vm_deallocate (mach_task_self (), (vm_address_t) zram_map_pool,
                     zram_map_pool_bytes);
      zram_map_pool = NULL;
      zram_map_pool_bytes = 0;
      zram_map_pool_off = 0;
      zram_map_free_head = 0xffffffffu;
    }
}

/* ------------------------------------------------------------------ */
/* Tier map: always two-level.  The top is an array of block pointers  */
/* sized for pager->size (one slot per PAGEMAP_ENTRIES pages); second- */
/* level blocks are allocated lazily on first store into their range. */
/* A single shape means no consumer ever re-derives layout from size:  */
/* every read goes through zram_map_entry or zram_map_foreach, and    */
/* grow/shrink only ever change the top, never copy entries.          */
/* ------------------------------------------------------------------ */

static vm_size_t
zram_top_slots (vm_size_t size)
{
  vm_size_t n = (size + PAGEMAP_ENTRIES - 1) / PAGEMAP_ENTRIES;
  return n ? n : 1;
}

/* Checked byte size for a top covering size pages.  Returns 0 when
 * any intermediate calculation would overflow vm_size_t, uint32_t
 * (the pool allocator's unit), or the fixed map pool.  Callers treat
 * 0 as allocation failure and preserve any existing top. */
static vm_size_t
zram_top_bytes_checked (vm_size_t size, vm_size_t *slots_out)
{
  if (size > (vm_size_t) -1 - (PAGEMAP_ENTRIES - 1))
    return 0;
  vm_size_t slots = zram_top_slots (size);
  if (slots > ZRAM_MAP_POOL_BYTES / sizeof (zram_blk_t *)
      || slots > UINT32_MAX / sizeof (zram_blk_t *)
      || slots > (vm_size_t) -1 / sizeof (zram_blk_t *))
    return 0;
  if (slots_out)
    *slots_out = slots;
  return slots * sizeof (zram_blk_t *);
}

static void
zram_blk_init (struct zram_blk *b)
{
  for (int i = 0; i < PAGEMAP_ENTRIES; i++)
    {
      b->e[i].arena_offset = ZRAM_NO_SLOT;
      ZRAM_SET (b->e[i], ZNONE, 0);
      b->e[i].length = 0;
      b->e[i].generation = 0;
      b->e[i].crc_tag = 0;
      b->e[i].fill_or_algo = 0;
    }
}

/* Caller holds pager->lock. */
static int
zram_map_ensure (dpager_t pager)
{
  if (pager->zram_top)
    return 1;
  if (pager->zram_dying)
    return 0;
  /* Tier maps come from the pre-touched pool (see zram_map_alloc):
   * any fresh mapping faults back into this pager on first touch. */
  vm_size_t slots;
  vm_size_t alloc = zram_top_bytes_checked (pager->size, &slots);
  if (alloc == 0)
    return 0;
  zram_blk_t *top = (zram_blk_t *) zram_map_alloc ((uint32_t) alloc);
  if (!top)
    return 0;
  memset (top, 0, alloc);
  pager->zram_top = top;
  pager->zram_top_cap = slots;
  return 1;
}

static struct zram_entry *
zram_map_entry (dpager_t pager, vm_size_t f_page, int create_block)
{
  if (f_page >= pager->size || !pager->zram_top)
    {
      if (!create_block || f_page >= pager->size)
        return NULL;
      if (!zram_map_ensure (pager))
        return NULL;
    }
  vm_size_t blk = f_page / PAGEMAP_ENTRIES;
  if (blk >= pager->zram_top_cap)
    return NULL; /* top sized for smaller size: caller falls back */
  zram_blk_t b = pager->zram_top[blk];
  if (!b)
    {
      if (!create_block)
        return NULL;
      b = (zram_blk_t) zram_map_alloc (sizeof (struct zram_blk));
      if (!b)
        return NULL;
      zram_blk_init (b);
      pager->zram_top[blk] = b;
    }
  return &b->e[f_page % PAGEMAP_ENTRIES];
}

/* Walk existing entries in [first, past) in page order.  Blocks that
 * were never allocated are skipped (their entries are all ZNONE by
 * construction).  Caller holds pager->lock and must not allocate tier
 * blocks during the walk.  cb returns nonzero to stop early. */
typedef int (*zram_walk_cb) (void *ctx, vm_size_t f_page,
                             struct zram_entry *e);

static unsigned
zram_map_foreach (dpager_t pager, vm_size_t first, vm_size_t past,
                  zram_walk_cb cb, void *ctx)
{
  if (!pager->zram_top)
    return 0;
  if (past > pager->size)
    past = pager->size;
  unsigned n = 0;
  vm_size_t blk0 = first / PAGEMAP_ENTRIES;
  vm_size_t blk1 = past ? (past - 1) / PAGEMAP_ENTRIES : blk0;
  for (vm_size_t bi = blk0; bi <= blk1 && bi < pager->zram_top_cap; bi++)
    {
      zram_blk_t b = pager->zram_top[bi];
      if (!b)
        continue;
      vm_size_t lo = (bi == blk0 && first > bi * PAGEMAP_ENTRIES)
        ? first - bi * PAGEMAP_ENTRIES : 0;
      vm_size_t hi = PAGEMAP_ENTRIES;
      if (bi == blk1 && past < (bi + 1) * PAGEMAP_ENTRIES)
        hi = past - bi * PAGEMAP_ENTRIES;
      for (vm_size_t j = lo; j < hi; j++)
        {
          n++;
          if (cb (ctx, bi * PAGEMAP_ENTRIES + j, &b->e[j]))
            return n;
        }
    }
  return n;
}

/* Pre-allocate tier top + the second-level block for f_page WITHOUT
 * pager->lock held.  Touching fresh heap/vm pages faults back into
 * this pager; doing it under pager->lock deadlocks against the fault
 * handler's pager_read_offset on the same object (observed: essential
 * pager exception on first tier store).  Allocation here is
 * idempotent: if another thread installed first, ours is freed. */
static int
zram_map_prepare_try (dpager_t pager, vm_size_t f_page, int allow_retry)
{
  if (pager->zram_top)
    return 1;
  if (pager->zram_dying)
    return 0;
  vm_size_t size = pager->size;
  vm_size_t slots;
  vm_size_t top_bytes = zram_top_bytes_checked (size, &slots);
  if (top_bytes == 0)
    return 0;
  zram_blk_t *top = (zram_blk_t *) zram_map_alloc ((uint32_t) top_bytes);
  if (!top)
    return 0;
  memset (top, 0, top_bytes);
  zram_blk_t blk = NULL;
  vm_size_t blkidx = f_page / PAGEMAP_ENTRIES;
  if (blkidx < slots)
    {
      blk = (zram_blk_t) zram_map_alloc (sizeof (struct zram_blk));
      if (!blk)
        {
          zram_map_free (top);
          return 0;
        }
      zram_blk_init (blk);
      top[blkidx] = blk;
    }
  pthread_mutex_lock (&pager->lock);
  if (pager->zram_top)
    {
      /* Lost the race: free ours (blocks first). */
      if (blk)
        zram_map_free (blk);
      zram_map_free (top);
      pthread_mutex_unlock (&pager->lock);
      return 1;
    }
  /* Size may have grown (pager_extend) while we allocated unlocked:
   * installing a top sized for the old size would be harmless now
   * (entries beyond cap fall back to disk and the next extend grows
   * the top), but retrying at the new size keeps the common case
   * single-shaped. */
  if (pager->size != size)
    {
      if (blk)
        zram_map_free (blk);
      zram_map_free (top);
      pthread_mutex_unlock (&pager->lock);
      /* One retry only: unbounded recursion under extend churn would
       * re-allocate the top per size change.  Second failure returns
       * 0 and the caller degrades this page to disk. */
      return allow_retry ? zram_map_prepare_try (pager, f_page, 0) : 0;
    }
  pager->zram_top = top;
  pager->zram_top_cap = slots;
  pthread_mutex_unlock (&pager->lock);
  return 1;
}

static int
zram_map_prepare (dpager_t pager, vm_size_t f_page)
{
  return zram_map_prepare_try (pager, f_page, 1);
}

/* Snapshot entry under pager->lock (brief). */
static int
zram_entry_snapshot (dpager_t pager, vm_offset_t offset,
                     struct zram_entry *out)
{
  vm_size_t f_page = atop (offset);
  pthread_mutex_lock (&pager->lock);
  struct zram_entry *e = zram_map_entry (pager, f_page, 0);
  if (!e || f_page >= pager->size)
    {
      pthread_mutex_unlock (&pager->lock);
      return 0;
    }
  *out = *e;
  pthread_mutex_unlock (&pager->lock);
  return 1;
}

static union dp_map *zram_disk_slot_locked (dpager_t pager, vm_size_t f_page);
static void zram_free_disk_locked (dpager_t pager, vm_size_t f_page);

/* Transition core (locked): move f_page to the desired tier state in
 * one atomic step.  This is the ONLY place a tier entry and its disk
 * slot change together, which is what makes the dual-array invariant
 * (acceptable tier state <=> NO_BLOCK on disk, unless install_block
 * is given) hold by construction instead of by caller discipline.
 *
 *   ne            entry to install, or NULL for ZNONE (retire only;
 *                 generation still bumps so in-flight acquirers fail
 *                 revalidation)
 *   free_disk     detach/free any disk block present (publish and
 *                 precious-release semantics; truncate passes FALSE
 *                 because stock surgery frees disk blocks itself)
 *   install_block when non-NULL, store this block in the disk slot
 *                 (spill publish; the write already happened unlocked
 *                 and the block was never visible before this point)
 *
 * Caller holds pager->lock.  Returns the retired ZCOMP arena slot
 * (NO_SLOT if none) for the caller to free after unlocking, or
 * (uint32_t)-1 when no tier entry exists at all. */
static uint32_t
zram_transition_locked (dpager_t pager, vm_size_t f_page,
                        const struct zram_entry *ne, int free_disk,
                        const union dp_map *install_block)
{
  struct zram_entry *e = zram_map_entry (pager, f_page, 0);
  if (!e)
    {
      if (free_disk)
        zram_free_disk_locked (pager, f_page);
      return (uint32_t) -1;
    }
  uint32_t old = (ZRAM_STATE (*e) == ZCOMP) ? e->arena_offset : ZRAM_NO_SLOT;
  if (free_disk)
    zram_free_disk_locked (pager, f_page);
  if (install_block)
    {
      union dp_map *slot = zram_disk_slot_locked (pager, f_page);
      if (!slot && INDIRECT_PAGEMAP (pager->size) && pager->map)
        {
          dp_map_t blk = pager->map[f_page / PAGEMAP_ENTRIES].indirect;
          if (!blk)
            {
              blk = (dp_map_t) malloc (PAGEMAP_SIZE (PAGEMAP_ENTRIES));
              if (blk)
                {
                  int i;
                  for (i = 0; i < PAGEMAP_ENTRIES; i++)
                    invalidate_block (blk[i]);
                  pager->map[f_page / PAGEMAP_ENTRIES].indirect = blk;
                  slot = &blk[f_page % PAGEMAP_ENTRIES];
                }
            }
          else
            slot = &blk[f_page % PAGEMAP_ENTRIES];
        }
      if (slot)
        *slot = *install_block;
    }
  if (ne)
    *e = *ne; /* caller owns generation (publish counter, low half) */
  else
    {
      e->arena_offset = ZRAM_NO_SLOT;
      e->length = 0;
      ZRAM_SET (*e, ZNONE, 0);
      e->fill_or_algo = 0;
      e->crc_tag = 0;
      e->generation++; /* retire epoch bump invalidates acquirers */
    }
  return old;
}

/* Retire old tier content for one offset (transition to ZNONE, disk
 * untouched).  Caller holds pager->lock.  Returns the old ZCOMP slot
 * offset or NO_SLOT (or (uint32_t)-1 when no entry exists). */
static uint32_t
zram_entry_retire_locked (dpager_t pager, vm_size_t f_page)
{
  return zram_transition_locked (pager, f_page, NULL, 0, NULL);
}

/* The single disk-slot accessor.  Caller holds pager->lock.  Every
 * disk-slot read/write in the tier goes through here so the stock
 * direct/indirect shape is interpreted in exactly one place (the
 * tier-side mirror of pager_read_offset's walk).  Returns NULL when
 * no block map exists yet or the second-level block is absent. */
static union dp_map *
zram_disk_slot_locked (dpager_t pager, vm_size_t f_page)
{
  if (!pager->map || f_page >= pager->size)
    return NULL;
  if (INDIRECT_PAGEMAP (pager->size))
    {
      dp_map_t blk = pager->map[f_page / PAGEMAP_ENTRIES].indirect;
      if (!blk)
        return NULL;
      return &blk[f_page % PAGEMAP_ENTRIES];
    }
  return &pager->map[f_page];
}

/* Detach and free any disk block for f_page.  Caller holds pager->lock
 * and KEEPS it across the free: pager_dealloc_page takes only the
 * partition lock (pager->part is the stock order, cf. pager_truncate),
 * so the invalidate+free is atomic against every other tier
 * transition.  The previous drop/retake around the free opened a
 * window where a concurrent transition could act on a half-detached
 * slot. */
static void
zram_free_disk_locked (dpager_t pager, vm_size_t f_page)
{
  union dp_map *slot = zram_disk_slot_locked (pager, f_page);
  if (slot && !no_block (*slot))
    {
      p_index_t pi = slot->block.p_index;
      vm_offset_t po = slot->block.p_offset;
      invalidate_block (*slot);
      pager_dealloc_page (pi, po, TRUE);
    }
}

/* Unified publish: store ne at f_page under pager->lock, retiring any
 * old tier slot (deferred-freed after unlock) and, when the old state
 * was ZDRAW, freeing its disk block first (dual-array invariant: tier
 * state <=> NO_BLOCK in the block map).  Returns 1 on success, 0 when
 * the tier map could not be created (caller falls back to disk).  The
 * generation stored is retire-bumped + 1, synced by the caller into
 * the slot header for ZCOMP. */
static int
zram_publish (dpager_t pager, vm_size_t f_page, const struct zram_entry *ne,
              struct zram_entry *published_out,
              struct zram_slot_header *slot_hdr)
{
  pthread_mutex_lock (&pager->lock);
  struct zram_entry *e = zram_map_entry (pager, f_page, 1);
  if (!e)
    {
      pthread_mutex_unlock (&pager->lock);
      return 0;
    }
  /* One atomic transition: free any disk block (tier state alone
   * does not prove absence; ZNONE entries front disk-written pages),
   * retire the old slot, install the new entry, bump generation. */
  struct zram_entry ne2 = *ne;
  uint32_t gen32 = __sync_fetch_and_add (&zram_gen_counter, 1) + 1;
  if (gen32 == 0)
    gen32 = 1; /* 0 reserved: never a valid published generation */
  ne2.generation = (uint16_t) gen32;
  uint32_t old = zram_transition_locked (pager, f_page, &ne2, 1, NULL);
  if (slot_hdr)
    {
      /* Stamp the authoritative u32 generation while still under
       * pager->lock: the entry only becomes visible here, and no
       * post-unlock write can land in a recycled slot header. */
      slot_hdr->generation = gen32;
      slot_hdr->page_index = f_page <= UINT32_MAX ? (uint32_t) f_page : UINT32_MAX;
    }
  if (published_out)
    {
      struct zram_entry *ne2 = zram_map_entry (pager, f_page, 0);
      if (ne2)
        *published_out = *ne2; /* copy under lock: caller syncs header */
    }
  pthread_mutex_unlock (&pager->lock);
  if (old != ZRAM_NO_SLOT && zram_arena_global)
    zram_arena_free (zram_arena_global, old);
  return 1;
}

/* Shrink the top to cover new_size: free trailing blocks (entries
 * already retired by the truncate pre-pass).  Grow: allocate a new
 * top and copy slot pointers; blocks themselves never move, so no
 * entry copying (and no stale-pointer window) exists.  Caller holds
 * pager->lock.  On grow allocation failure the old top/cap are kept. */
int
zram_map_resize (struct dpager *pager_, unsigned old_size, unsigned new_size)
{
  dpager_t pager = (dpager_t) pager_;
  if (!pager->zram_top)
    return 1; /* lazy: next store allocates at the new size */
  (void) old_size;
  vm_size_t want = zram_top_slots (new_size);
  if (want == pager->zram_top_cap)
    return 1;
  if (want > pager->zram_top_cap)
    {
      vm_size_t want_bytes = zram_top_bytes_checked (new_size, NULL);
      if (want_bytes == 0)
        return 0;
      zram_blk_t *ntop = (zram_blk_t *) zram_map_alloc ((uint32_t) want_bytes);
      if (!ntop)
        return 0;
      memcpy (ntop, pager->zram_top, pager->zram_top_cap * sizeof (zram_blk_t));
      memset (ntop + pager->zram_top_cap, 0,
              (want - pager->zram_top_cap) * sizeof (zram_blk_t));
      zram_map_free (pager->zram_top);
      pager->zram_top = ntop;
      pager->zram_top_cap = want;
      return 1;
    }
  /* Shrink: free blocks at/after want, keep the (now larger than
   * needed) top allocation but report the smaller cap so no walker
   * reaches freed blocks. */
  for (vm_size_t i = want; i < pager->zram_top_cap; i++)
    {
      if (pager->zram_top[i])
        {
          zram_map_free (pager->zram_top[i]);
          pager->zram_top[i] = NULL;
        }
    }
  pager->zram_top_cap = want;
  return 1;
}

/* Decide acceptance before compression: over the watermark, skip the
 * codec entirely.  Hysteresis (stop at high, resume below low) is
 * carried by the spill thread signaling; here a simple high-water
 * gate suffices because spill drains promptly once started. */
/* Accepting check on a caller-supplied used_bytes snapshot: the
 * write path reads used once (arena lock is contended) and shares
 * it with the wake + high-water checks below. */
static int
zram_accepting_used (uint32_t used)
{
  if (!zram_is_enabled || !zram_arena_global)
    return 0;
  return (uint64_t) used < zram_accept_bytes;
}

static void
zram_maybe_wake_spill_used (uint32_t used)
{
  if (!zram_arena_global)
    return;
  if ((uint64_t) used >= zram_accept_bytes && zram_accept_bytes > 0)
    {
      pthread_mutex_lock (&zram_spill_lock);
      zram_spill_wake = 1;
      pthread_cond_signal (&zram_spill_cond);
      pthread_mutex_unlock (&zram_spill_lock);
    }
}

/* Disk-only write used by spill: allocates a block and writes without
 * re-entering tier store logic (which would recursively spill and
 * corrupt the putatively-retired entry).  The block-map slot is NOT
 * installed here: publish (under pager->lock, after revalidation)
 * installs it atomically with the ZCOMP->ZDRAW flip.  Installing via
 * pager_write_offset exposed the slot before the publish decision,
 * so a concurrent precious read or publish-free could free/reuse the
 * block while this write was still in flight into it.  Returns 0 on
 * success; on failure any allocated block is freed internally. */
static int
zram_spill_write_page (dpager_t pager, unsigned char *addr,
                       vm_offset_t offset, union dp_map *block_out)
{
  (void) offset; /* slot position is resolved at publish time */
  vm_offset_t off;
  p_index_t pindex;
  pthread_mutex_lock (&pager->lock);
  pindex = pager->cur_partition;
  if (no_partition (pindex))
    {
      pindex = choose_partition (ptoa (1), P_INDEX_INVALID);
      if (!no_partition (pindex))
        pager->cur_partition = pindex;
    }
  pthread_mutex_unlock (&pager->lock);
  if (no_partition (pindex))
    return -1;
  off = pager_alloc_page (pindex, TRUE);
  if (off == (vm_offset_t) -1)
    {
      p_index_t np = choose_partition (ptoa (1), pindex);
      if (no_partition (np))
        return -1;
      pthread_mutex_lock (&pager->lock);
      pager->cur_partition = np;
      pthread_mutex_unlock (&pager->lock);
      pindex = np;
      off = pager_alloc_page (pindex, FALSE);
      if (off == (vm_offset_t) -1)
        return -1;
    }
  partition_t part = partition_of (pindex);
  if (!part || part->going_away)
    {
      pager_dealloc_page (pindex, off, TRUE);
      return -1;
    }
  mach_msg_type_number_t wsize;
  int rc = page_write_file_direct (part->file, ptoa (off),
                                   (vm_offset_t) addr,
                                   vm_page_size, &wsize);
  if (rc != 0 || wsize != vm_page_size)
    {
      pager_dealloc_page (pindex, off, TRUE);
      return -1;
    }
  union dp_map block;
  block.block.p_offset = off;
  block.block.p_index = pindex;
  if (block_out)
    *block_out = block;
  return 0;
}

/* Object pin for spill: Mach send right (kernel-enforced lifetime) +
 * ihash lookup under all_pagers.lock + writer count.  The send right
 * prevents new no-senders delivery; default_pager_no_senders' second
 * wait (gated on zram_enabled) closes the pre-delivered race.  Returns
 * ds or NULL; on success *right_out holds the send right to drop last. */
static default_pager_t
zram_pin_object (mach_port_t pager_port, mach_port_t *right_out)
{
  *right_out = MACH_PORT_NULL;
  if (!MACH_PORT_VALID (pager_port))
    return NULL;
  kern_return_t kr = mach_port_insert_right (mach_task_self (), pager_port,
                                             pager_port,
                                             MACH_MSG_TYPE_MAKE_SEND);
  if (kr != KERN_SUCCESS)
    return NULL;
  *right_out = pager_port;
  pthread_mutex_lock (&all_pagers.lock);
  default_pager_t ds = (default_pager_t) hurd_ihash_find (
      &all_pagers.htable, (hurd_ihash_key_t) pager_port);
  if (!ds)
    {
      pthread_mutex_unlock (&all_pagers.lock);
      mach_port_deallocate (mach_task_self (), pager_port);
      *right_out = MACH_PORT_NULL;
      return NULL;
    }
  /* ds trusted only under all_pagers.lock until writers++ registers. */
  pthread_mutex_lock (&ds->lock);
  ds->writers++;
  pthread_mutex_unlock (&ds->lock);
  pthread_mutex_unlock (&all_pagers.lock);
  return ds;
}

static void
zram_unpin_object (default_pager_t ds, mach_port_t right)
{
  pager_port_finish_write (ds); /* broadcasts waiting_write */
  if (MACH_PORT_VALID (right))
    mach_port_deallocate (mach_task_self (), right);
}

/* One spill victim: pin, decompress, disk-write, publish ZDRAW.
 * Returns 1 if a victim was processed, 0 if none available. */
static int
zram_spill_once (unsigned char *spill_buf)
{
  static __thread int in_spill;
  int published = 0;
  if (in_spill)
    return 0;
  if (!zram_arena_global)
    return 0;
  /* Victim selection: walk the LRU tail segment preferring
   * evict-first entries (droppable clean-copy duplicates).  Each
   * candidate needs a pin+scan to read its entry flags, so the walk
   * is bounded (16); the first valid non-evict-first candidate is
   * remembered and used when no evict-first appears in the window.
   * The chosen offset is re-validated by the body below as usual. */
  uint32_t off = ZRAM_NO_SLOT;
  {
    uint32_t cand = ZRAM_SLOT_OFF_NONE;
    uint32_t first_valid = ZRAM_NO_SLOT;
    for (int tries = 0; tries < 16; tries++)
      {
        cand = zram_arena_victim_next (zram_arena_global, cand);
        if (cand == ZRAM_NO_SLOT || cand >= zram_arena_total (zram_arena_global))
          break;
        struct zram_slot_header *ch = zram_arena_header (zram_arena_global, cand);
        mach_port_t cowner = ch->owner_pager;
        mach_port_t cright;
        default_pager_t cds = zram_pin_object (cowner, &cright);
        if (!cds)
          continue;
        dpager_t cpager = &cds->dpager;
        int is_evict_first = 0, valid = 0;
        pthread_mutex_lock (&cpager->lock);
        {
          vm_size_t hint = ch->page_index;
          struct zram_entry *e = (hint != UINT32_MAX && hint < cpager->size)
            ? zram_map_entry (cpager, hint, 0) : NULL;
          if (e && ZRAM_STATE (*e) == ZCOMP && e->arena_offset == cand)
            {
              valid = 1;
              is_evict_first = (ZRAM_FLAGS (*e) & (ZRAM_FLAG_EVICT_FIRST << 4)) != 0;
            }
          else
            for (vm_size_t fp = 0; fp < cpager->size && !valid; fp++)
              {
                struct zram_entry *fe = zram_map_entry (cpager, fp, 0);
                if (fe && ZRAM_STATE (*fe) == ZCOMP && fe->arena_offset == cand)
                  {
                    valid = 1;
                    is_evict_first = (ZRAM_FLAGS (*fe) & (ZRAM_FLAG_EVICT_FIRST << 4)) != 0;
                  }
              }
        }
        pthread_mutex_unlock (&cpager->lock);
        zram_unpin_object (cds, cright);
        if (!valid)
          continue;
        if (is_evict_first)
          {
            first_valid = cand;
            break;
          }
        if (first_valid == ZRAM_NO_SLOT)
          first_valid = cand;
      }
    off = first_valid;
  }
  if (off == ZRAM_NO_SLOT)
    return 0;
  struct zram_slot_header *h = zram_arena_header (zram_arena_global, off);
  mach_port_t owner = h->owner_pager;
  uint32_t gen = h->generation;
  uint16_t len = h->length;
  int algo;
  /* algo/offset live in the map entry; pin must precede any trust in
   * header fields beyond identifying the owner. */
  mach_port_t right;
  default_pager_t ds = zram_pin_object (owner, &right);
  if (!ds)
    return 0;
  in_spill = 1;
  dpager_t pager = &ds->dpager;
  /* Ref the slot before decompress so a concurrent overwrite retires
   * (deferred-free) instead of reusing the storage under us. */
  zram_arena_ref (zram_arena_global, off);
  h = zram_arena_header (zram_arena_global, off);
  if (h->magic != ZRAM_SLOT_MAGIC || h->length != len
      || (uint16_t) h->generation != (uint16_t) gen || h->retired)
    goto spill_done;
  /* Find entry (offset) by scanning for this slot: the header carries
   * no offset by design (spill must not trust a stale one), so resolve
   * under pager->lock by matching arena_offset. */
  vm_size_t found_page = (vm_size_t) -1;
  struct zram_entry snap; int have_snap = 0;
  pthread_mutex_lock (&pager->lock);
  /* O(1) first: header page_index stamped at publish.  Validated
   * against the live entry (state/offset/generation below and at
   * publish), so a stale hint only costs the fallback scan. */
  {
    vm_size_t hint = h->page_index;
    struct zram_entry *e = (hint != UINT32_MAX && hint < pager->size)
      ? zram_map_entry (pager, hint, 0) : NULL;
    if (e && ZRAM_STATE (*e) == ZCOMP && e->arena_offset == off)
      { found_page = hint; snap = *e; have_snap = 1; }
  }
  if (!have_snap)
    for (vm_size_t fp = 0; fp < pager->size && !have_snap; fp++)
      {
        struct zram_entry *e = zram_map_entry (pager, fp, 0);
        if (e && ZRAM_STATE (*e) == ZCOMP && e->arena_offset == off)
          { found_page = fp; snap = *e; have_snap = 1; }
      }
  pthread_mutex_unlock (&pager->lock);
  if (!have_snap || found_page == (vm_size_t) -1)
    goto spill_done;
  algo = snap.fill_or_algo;
  const unsigned char *blob = zram_arena_payload (zram_arena_global, off);
  int dn = zram_decompress (algo, blob, len, spill_buf, ZRAM_PAGE_SIZE,
                            zram_ctx ());
  if (dn != (int) ZRAM_PAGE_SIZE
      || zram_crc32 (spill_buf, ZRAM_PAGE_SIZE) != h->crc32)
    {
      __sync_fetch_and_add (&zram_st.decompress_errors, 1);
      goto spill_done;
    }

  vm_offset_t offset = ptoa (found_page);
  uint32_t epoch = zram_partition_epoch ();
  /* Disk write without pager->lock/arena lock held. */
  union dp_map block;
  int rc = zram_spill_write_page (pager, spill_buf, offset, &block);
  if (rc != 0)
    {
      __sync_fetch_and_add (&zram_st.spill_errors, 1);
      static unsigned spill_fail_log_budget = 5;
      if (spill_fail_log_budget > 0) { spill_fail_log_budget--; zram_log ("zram: spill disk write failed, retaining entry"); }
      goto spill_done;
    }
  /* Publish ZCOMP -> ZDRAW only if state/generation/epoch unchanged
   * (epoch was snapshot before the disk write). */
  published = 0;
  {
    (void) epoch;
    pthread_mutex_lock (&pager->lock);
    struct zram_entry *e = zram_map_entry (pager, found_page, 0);
    /* Epoch revalidation under its own lock (leaf): a partition
     * destroy/restore between the disk write and here bumps it and
     * aborts the publish instead of resurrecting a stale target. */
    uint32_t now = zram_partition_epoch ();
    if (e && ZRAM_STATE (*e) == ZCOMP && e->arena_offset == off
        && e->generation == snap.generation
        && (uint16_t) h->generation == snap.generation && now == epoch)
      {
        /* Install the disk block atomically with the ZCOMP->ZDRAW
         * flip via the transition core: the slot was never visible
         * before this point, so no reader could have released or
         * reused the block under our write.  Ensure slot storage
         * exists first so the install cannot half-apply. */
        union dp_map *slot = NULL;
        {
          dp_map_t top = pager_get_direct_map (pager);
          if (INDIRECT_PAGEMAP (pager->size))
            {
              dp_map_t blk = top[found_page / PAGEMAP_ENTRIES].indirect;
              if (!blk)
                {
                  blk = (dp_map_t) malloc (PAGEMAP_SIZE (PAGEMAP_ENTRIES));
                  if (blk)
                    {
                      int i;
                      for (i = 0; i < PAGEMAP_ENTRIES; i++)
                        invalidate_block (blk[i]);
                      top[found_page / PAGEMAP_ENTRIES].indirect = blk;
                    }
                }
              if (blk)
                slot = &blk[found_page % PAGEMAP_ENTRIES];
            }
          else
            slot = &top[found_page];
        }
        if (slot)
          {
            struct zram_entry ne;
            memset (&ne, 0, sizeof ne);
            ne.arena_offset = ZRAM_NO_SLOT;
            ZRAM_SET (ne, ZDRAW, 0);
            ne.generation =
              (uint16_t) (__sync_fetch_and_add (&zram_gen_counter, 1) + 1);
            (void) zram_transition_locked (pager, found_page, &ne, 0, &block);
            published = 1;
          }
      }
    pthread_mutex_unlock (&pager->lock);
  }
  if (!published)
    {
      /* Entry changed under us: free the orphan disk page.  No slot
       * was ever installed, so nothing else to clear.  lock_it TRUE
       * is normative: the helper takes part->p_lock itself. */
      pager_dealloc_page (block.block.p_index, block.block.p_offset, TRUE);
    }
  else
    __sync_fetch_and_add (&zram_st.spilled_pages, 1);

spill_done:
  /* Single cleanup: every exit above lands here exactly once-pinned
   * and once-refed.  Published victims additionally free the slot
   * (now unreferenced by the ZDRAW entry; deferred path recycles
   * immediately since the ref drained just above). */
  zram_arena_unref (zram_arena_global, off);
  if (published)
    zram_arena_free (zram_arena_global, off);
  zram_unpin_object (ds, right);
  in_spill = 0;
  return published;
}

static void *
zram_spill_thread (void *arg)
{
  (void) arg;
  pthread_setname_np (pthread_self (), "zram-spill");
  /* Unprivileged by design (default option b): wire_thread panics on
   * failure, and calling it lazily under pressure adds a panic site
   * startup never had.  Buffers are preallocated wired pages, and a
   * transient allocation failure merely retains entries in RAM. */
  unsigned char *spill_buf = NULL;
  vm_address_t addr = 0;
  kern_return_t skr = vm_allocate (mach_task_self (), &addr, vm_page_size, TRUE);
  if (skr == KERN_SUCCESS)
    spill_buf = (unsigned char *) addr;
  if (!spill_buf)
    {
      zram_st.state = 1; /* degraded: store-only, no spill */
      zram_log ("zram: spill buffer allocation failed, spill disabled");
      return NULL;
    }
  /* Token bucket: refill by mach_absolute_time, never a sleep loop. */
  uint32_t tokens = zram_cfg.spill_burst;
  uint64_t last_ns = 0;
  for (;;)
    {
      pthread_mutex_lock (&zram_spill_lock);
      while (!zram_spill_wake)
        pthread_cond_wait (&zram_spill_cond, &zram_spill_lock);
      zram_spill_wake = 0;
      pthread_mutex_unlock (&zram_spill_lock);

      /* Monotonic refill clock: mach_absolute_time is absent in this
       * gnumach, so use clock_gettime (CLOCK_MONOTONIC).  Refill is
       * by elapsed time only, never a sleep loop in the spiller. */
      uint64_t now_ns = 0;
      {
	struct timespec ts;
	if (clock_gettime (CLOCK_MONOTONIC, &ts) == 0)
	  now_ns = (uint64_t) ts.tv_sec * 1000000000ull + (uint64_t) ts.tv_nsec;
	else
	  now_ns = last_ns;
      }
      if (last_ns == 0)
        last_ns = now_ns;
      uint64_t elapsed = now_ns - last_ns;
      if (elapsed > 0)
        {
          uint64_t add = elapsed / 10000000ull * zram_cfg.spill_rate / 100;
          if (add > zram_cfg.spill_burst) add = zram_cfg.spill_burst;
          tokens += (uint32_t) add;
          if (tokens > zram_cfg.spill_burst) tokens = zram_cfg.spill_burst;
          last_ns = now_ns;
        }
      if (tokens == 0)
        {
          /* Rate exhausted (including spill_rate=0 configs): sleep
           * briefly instead of spinning.  Re-arm wake so the next
           * store crossing (or timeout) re-runs the refill. */
          struct timespec wts;
          clock_gettime (CLOCK_REALTIME, &wts);
          wts.tv_nsec += 100000000L; /* 100 ms */
          if (wts.tv_nsec >= 1000000000L)
            { wts.tv_sec += 1; wts.tv_nsec -= 1000000000L; }
          pthread_mutex_lock (&zram_spill_lock);
          zram_spill_wake = 1;
          pthread_cond_timedwait (&zram_spill_cond, &zram_spill_lock, &wts);
          pthread_mutex_unlock (&zram_spill_lock);
          continue;
        }
      tokens--;
      uint32_t used = zram_arena_used (zram_arena_global);
      if ((uint64_t) used < zram_low_bytes)
        continue; /* drained enough; wait for next crossing */
      int did = zram_spill_once (spill_buf);
      if (did)
        {
          /* Keep draining while over low watermark without re-waiting
           * (bounded by tokens); stores re-signal on crossing. */
          pthread_mutex_lock (&zram_spill_lock);
          if ((uint64_t) zram_arena_used (zram_arena_global) >= zram_low_bytes)
            zram_spill_wake = 1;
          pthread_mutex_unlock (&zram_spill_lock);
        }
    }
  return NULL;
}


void
zram_start_spill_thread (void)
{
  if (!zram_is_enabled || zram_spill_started)
    return;
  pthread_t th;
  if (pthread_create (&th, NULL, zram_spill_thread, NULL) == 0)
    {
      pthread_detach (th);
      zram_spill_started = 1;
    }
  else
    {
      zram_st.state = 1;
      zram_log ("zram: spill thread create failed, store-only mode");
    }
}

/* Single disk-fallback exit for the write path: transition the entry
 * to ZNONE (retiring any tier slot) BEFORE the stock disk write, so
 * the dual-array invariant holds on every path that reaches disk.
 * Exits that skipped the retire (arena exhaust, publish failure,
 * scratch exhaustion) left a live ZCOMP entry pointing at the old
 * generation while the new data went to disk -- reads then supplied
 * stale tier data over the fresh disk copy. */
static int
zram_write_disk_fallback (dpager_t pager, unsigned char *addr,
                           unsigned size, uint64_t offset)
{
  vm_size_t f_page = atop (offset);
  pthread_mutex_lock (&pager->lock);
  uint32_t old = zram_transition_locked (pager, f_page, NULL, 0, NULL);
  pthread_mutex_unlock (&pager->lock);
  if (old != ZRAM_NO_SLOT && old != (uint32_t) -1 && zram_arena_global)
    zram_arena_free (zram_arena_global, old);
  return default_write (pager, (vm_offset_t) addr, size, ptoa (f_page));
}

/* Write path wrapper: uniform, budget, compress, store; disk fallback
 * is today's path unchanged.  Returns PAGER_SUCCESS-equivalent 0 or
 * PAGER_ERROR-equivalent 2 (matching default_write's codes via the
 * caller's mapping: 0 success, nonzero error). */
int
zram_default_write (struct dstruct *ds, unsigned char *addr,
                    unsigned size, uint64_t offset,
                    int kernel_copy, int dirty)
{
  dpager_t pager = &ds->dpager;
  if (!zram_is_enabled || size != vm_page_size)
    return default_write (pager, (vm_offset_t) addr, size, (vm_offset_t) offset);

  vm_size_t f_page = atop (offset);
  (void) zram_map_prepare (pager, f_page);
  /* Double-paging policy: a clean kernel-retained copy (kernel_copy &&
   * !dirty) on a kernel-external object is a droppable duplicate, so
   * mark evict-first rather than refusing the optimization.  Internal
   * and defpager-created objects are authoritative: compress freely.
   * Origin alone must not drive this (ds->external describes port-set
   * placement); the flag pair is the contract. */
  int evict_first = (kernel_copy && !dirty
                     && ds->origin == ZRAM_ORIGIN_EXTERNAL_KERNEL);

  /* 1. Uniform first: no arena, no disk, no codec. */
  unsigned char fill = 0;
  if (zram_page_uniform (addr, size, &fill))
    {
      struct zram_entry ne;
      memset (&ne, 0, sizeof ne);
      ne.arena_offset = ZRAM_NO_SLOT;
      ne.state_flags = (uint8_t) (ZSAME | (evict_first ? 0x20u : 0u));
      ne.fill_or_algo = fill;
      ne.crc_tag = (uint16_t) (zram_crc32 (addr, size) & 0xffff);
      if (!zram_publish (pager, f_page, &ne, NULL, NULL))
        return zram_write_disk_fallback (pager, addr, size, offset);
      __sync_fetch_and_add (&zram_st.same_pages, 1);
      __sync_fetch_and_add (&zram_st.orig_bytes, size);
      return 0;
    }

  /* 1b. Known-incompressible: previous eviction of this page failed
   * to shrink; do not pay the codec again.  Flag lives on a ZNONE
   * entry (disk copy is authoritative); cleared by any publish. */
  {
    struct zram_entry cur;
    if (zram_entry_snapshot (pager, ptoa (f_page), &cur)
        && ZRAM_STATE (cur) == ZNONE
        && (ZRAM_FLAGS (cur) & (ZRAM_FLAG_INCOMP << 4)))
      return zram_write_disk_fallback (pager, addr, size, offset);
  }

  /* 2. Budget: over watermark, skip compression entirely.  One
   * arena-used read serves budget + wake + high-water below. */
  uint32_t arena_used = zram_arena_global
    ? zram_arena_used (zram_arena_global) : 0;
  if (!zram_accepting_used (arena_used) || zram_cfg.algo == ZALGO_NONE)
    {
      if (zram_arena_global)
        zram_maybe_wake_spill_used (arena_used);
      return zram_write_disk_fallback (pager, addr, size, offset);
    }

  /* 3. Compress with this thread's scratch. */
  unsigned char *scratch = zram_scratch ();
  if (!scratch)
    return zram_write_disk_fallback (pager, addr, size, offset);
  unsigned dstcap = ZRAM_PAGE_SIZE + (ZRAM_PAGE_SIZE / 4) + 64;
  int clen = zram_compress (zram_cfg.algo, addr, size, scratch, dstcap,
                            zram_ctx ());
  unsigned threshold = ZRAM_PAGE_SIZE - zram_cfg.min_saving;
  if (clen <= 0 || (unsigned) clen > threshold
      || zram_class_for_len ((uint16_t) clen) < 0)
    {
      __sync_fetch_and_add (&zram_st.incompressible_pages, 1);
      /* Remember hopeless content so repeat evictions go straight to
       * disk; cleared on overwrite by the retire in publish. */
      /* Retire to ZNONE|INCOMP in one transition, then disk-write:
       * the flag persists across the stock write (block map entry is
       * authoritative for presence; tier flag remembers hopelessness). */
      struct zram_entry ne;
      memset (&ne, 0, sizeof ne);
      ne.arena_offset = ZRAM_NO_SLOT;
      ne.state_flags = (uint8_t) (ZRAM_FLAG_INCOMP << 4);
      /* Generation from the same monotonic counter as publish, so
       * entry generations never alias across transition kinds. */
      ne.generation = (uint16_t) (__sync_fetch_and_add (&zram_gen_counter, 1) + 1);
      pthread_mutex_lock (&pager->lock);
      struct zram_entry *e = zram_map_entry (pager, f_page, 1);
      uint32_t old = ZRAM_NO_SLOT;
      if (e)
        old = zram_transition_locked (pager, f_page, &ne, 0, NULL);
      pthread_mutex_unlock (&pager->lock);
      if (old != ZRAM_NO_SLOT && old != (uint32_t) -1 && zram_arena_global)
        zram_arena_free (zram_arena_global, old);
      return default_write (pager, (vm_offset_t) addr, size, ptoa (f_page));
    }

  /* 4. Store: allocate slot, copy blob, publish.  On slot exhaust the
   * page falls back to disk (never fail page-out for the tier). */
  uint32_t off = zram_arena_alloc (zram_arena_global, (uint16_t) clen);
  if (off == ZRAM_NO_SLOT)
    {
      zram_maybe_wake_spill_used (arena_used);
      return zram_write_disk_fallback (pager, addr, size, offset);
    }
  struct zram_slot_header *h = zram_arena_header (zram_arena_global, off);
  uint32_t crc = zram_crc32 (addr, size);
  h->length = (uint16_t) clen;
  h->crc32 = crc;
  h->owner_pager = ds->pager;
  memcpy (zram_arena_payload (zram_arena_global, off), scratch, clen);

  {
    struct zram_entry ne;
    memset (&ne, 0, sizeof ne);
    ne.arena_offset = off;
    ne.length = (uint16_t) clen;
    ne.state_flags = (uint8_t) (ZCOMP | (evict_first ? 0x20u : 0u));
    ne.fill_or_algo = (uint8_t) zram_cfg.algo;
    ne.crc_tag = (uint16_t) (crc & 0xffff);
    struct zram_entry published;
    if (!zram_publish (pager, f_page, &ne, &published, h))
      {
        zram_arena_free (zram_arena_global, off);
        return zram_write_disk_fallback (pager, addr, size, offset);
      }
    (void) published;
  }
  zram_arena_lru_touch (zram_arena_global, off);
  __sync_fetch_and_add (&zram_st.orig_bytes, size);
  __sync_fetch_and_add (&zram_st.compr_bytes, (uint64_t) clen);
  {
    /* High-water from the step-2 snapshot (+this slot): exactness
     * here is advisory only. */
    uint32_t used = arena_used + zram_class_sizes[zram_class_for_len ((uint16_t) clen)];
    uint32_t cur = zram_st.arena_max;
    while (used > cur && __sync_val_compare_and_swap (&zram_st.arena_max, cur, used) != cur)
      cur = zram_st.arena_max;
  }
  zram_maybe_wake_spill_used (arena_used);
  return 0;
}

/* Read path: tier check before the disk lookup.  Decompress into the
 * thread buffer and supply with copy=FALSE by returning *out_addr ==
 * addr; an arena pointer must never be supplied (kernel steals the
 * page list).  Returns 1 handled-success, 0 not-tier (fall through),
 * -1 tier error (PAGER_ERROR). */
int
zram_default_read (struct dstruct *ds, unsigned char *addr,
                   unsigned size, uint64_t offset,
                   unsigned char **out_addr, int deallocate,
                   int external, void *thread_ctx)
{
  (void) thread_ctx;
  if (!zram_is_enabled)
    return 0;
  dpager_t pager = &ds->dpager;
  vm_size_t f_page = atop (offset);
  struct zram_entry snap;
  if (!zram_entry_snapshot (pager, (vm_offset_t) offset, &snap))
    return 0;
  enum zram_state st = (enum zram_state) ZRAM_STATE (snap);
  if (st == ZNONE || st == ZDRAW)
    return 0;

  if (st == ZSAME)
    {
      memset (addr, snap.fill_or_algo, vm_page_size);
      /* Verify triage tag against the filled page. */
      if ((uint16_t) (zram_crc32 (addr, vm_page_size) & 0xffff) != snap.crc_tag)
        {
          __sync_fetch_and_add (&zram_st.decompress_errors, 1);
          zram_log ("zram: ZSAME crc mismatch at offset %llu",
                    (unsigned long long) offset);
          return -1;
        }
      if (deallocate)
        {
          /* Conditional retire: only if still the same ZSAME epoch
           * we just supplied (a concurrent publish must win). */
          pthread_mutex_lock (&pager->lock);
          struct zram_entry *e = zram_map_entry (pager, f_page, 0);
          if (e && ZRAM_STATE (*e) == ZSAME && e->generation == snap.generation)
            (void) zram_transition_locked (pager, f_page, NULL, 0, NULL);
          pthread_mutex_unlock (&pager->lock);
        }
      *out_addr = addr;
      return 1;
    }

  /* ZCOMP: validate slot bounds before any codec call (the codec must
   * never see an unchecked length). */
  uint32_t off = snap.arena_offset;
  if (off == ZRAM_NO_SLOT || !zram_arena_global
      || off >= zram_arena_total (zram_arena_global))
    {
      __sync_fetch_and_add (&zram_st.decompress_errors, 1);
      zram_log ("zram: bad slot offset at offset %llu",
                (unsigned long long) offset);
      return -1;
    }
  struct zram_slot_header *h = zram_arena_header (zram_arena_global, off);
  if (h->magic != ZRAM_SLOT_MAGIC)
    { __sync_fetch_and_add (&zram_st.decompress_errors, 1); zram_log ("zram: slot magic mismatch"); return -1; }
  int ci = zram_class_for_len (snap.length);
  if (ci < 0 || (int) h->class_id < ci || (int) h->class_id >= ZRAM_NCLASSES
      || snap.length > zram_class_payload ((int) h->class_id)
      || h->length != snap.length)
    { __sync_fetch_and_add (&zram_st.decompress_errors, 1); zram_log ("zram: slot bounds mismatch"); return -1; }
  if (h->owner_pager != ds->pager)
    { __sync_fetch_and_add (&zram_st.decompress_errors, 1); return -1; }
  if ((uint16_t) (h->crc32 & 0xffff) != snap.crc_tag)
    { __sync_fetch_and_add (&zram_st.decompress_errors, 1); return -1; }

  zram_arena_ref (zram_arena_global, off);
  /* Re-validate after ref: generation/state may have changed.  The
   * slot header's u32 generation is authoritative (entry carries its
   * low half); requiring both defeats u16-wrap aliasing after slot
   * recycle.  Header gen is stable while refcounted except for a
   * concurrent publish-sync write, which changes it and correctly
   * aborts this acquire. */
  {
    uint32_t gen32 = h->generation;
    struct zram_entry now;
    if (!zram_entry_snapshot (pager, (vm_offset_t) offset, &now)
        || ZRAM_STATE (now) != ZCOMP || now.arena_offset != off
        || now.generation != snap.generation
        || (uint16_t) gen32 != snap.generation || gen32 == 0
        || h->generation != gen32)
      {
        zram_arena_unref (zram_arena_global, off);
        return 0; /* changed under us: caller re-reads via disk/absent */
      }
  }
  int algo = snap.fill_or_algo;
  const unsigned char *blob = zram_arena_payload (zram_arena_global, off);
  int dn = zram_decompress (algo, blob, snap.length, addr, ZRAM_PAGE_SIZE,
                            zram_ctx ());
  uint32_t crc = h->crc32;
  zram_arena_unref (zram_arena_global, off);
  if (dn != (int) ZRAM_PAGE_SIZE || zram_crc32 (addr, ZRAM_PAGE_SIZE) != crc)
    {
      __sync_fetch_and_add (&zram_st.decompress_errors, 1);
      zram_log ("zram: decompress/crc failure at offset %llu",
                (unsigned long long) offset);
      return -1;
    }
  if (deallocate)
    zram_release_offset (ds, offset);
  *out_addr = addr;
  (void) size; (void) external;
  return 1;
}


void
zram_release_offset (struct dstruct *ds, uint64_t offset)
{
  dpager_t pager = &ds->dpager;
  vm_size_t f_page = atop (offset);
  /* Precious release is a transition to ZNONE that also frees any
   * disk block: after this, the page is absent from both arrays, so
   * no stale copy can be supplied by a later fault (the stock
   * disk-only equivalent).  Works uniformly when there is no tier
   * entry at all (still frees a ZDRAW disk block if present). */
  pthread_mutex_lock (&pager->lock);
  uint32_t old = zram_transition_locked (pager, f_page, NULL, 1, NULL);
  pthread_mutex_unlock (&pager->lock);
  if (old != ZRAM_NO_SLOT && old != (uint32_t) -1 && zram_arena_global)
    zram_arena_free (zram_arena_global, old);
}

int
zram_has_page (struct dstruct *ds, uint64_t offset)
{
  struct zram_entry snap;
  if (zram_is_enabled
      && zram_entry_snapshot (&ds->dpager, (vm_offset_t) offset, &snap)
      && ZRAM_STATE (snap) != ZNONE && ZRAM_STATE (snap) != ZDRAW)
    return 1;
  /* ZDRAW is present only if its disk block still is: a precious
   * release frees the block, and reporting present then would make
   * data_initialize skip supplying fresh content. */
  if (zram_is_enabled && zram_entry_snapshot (&ds->dpager, (vm_offset_t) offset, &snap)
      && ZRAM_STATE (snap) == ZDRAW)
    {
      dpager_t pager = &ds->dpager;
      pthread_mutex_lock (&pager->lock);
      union dp_map *slot = zram_disk_slot_locked (pager, atop (offset));
      int present = slot && !no_block (*slot);
      pthread_mutex_unlock (&pager->lock);
      if (present)
        return 1;
    }
  /* ZDRAW with INCOMP flag: state was recorded as ZNONE+flag by the
   * incompressible path, so disk presence is the block map's word. */
  return !no_block (pager_read_offset (&ds->dpager, (vm_offset_t) offset));
}

/* Retire tier entries in [new_size, old_size).  Owns pager->lock per
 * page so ZCOMP slots can be freed to the arena (leaf lock) without
 * holding pager->lock across it.  Must run before the disk-map
 * surgery (and before the !map early return) so tier-only objects
 * free their slots. */
void
zram_truncate_prepass (struct dpager *pager_, unsigned new_size,
                       unsigned old_size)
{
  dpager_t pager = (dpager_t) pager_;
  if (!zram_is_enabled)
    return;
  for (vm_size_t fp = new_size; fp < old_size; fp++)
    {
      pthread_mutex_lock (&pager->lock);
      uint32_t off = zram_entry_retire_locked (pager, fp);
      pthread_mutex_unlock (&pager->lock);
      if (off != ZRAM_NO_SLOT && zram_arena_global)
        zram_arena_free (zram_arena_global, off);
    }
}

/* Truncate tail under pager->lock (pager->size already new_size):
 * shrink the top.  Entries in the truncated range were retired by
 * the pre-pass. */
void
zram_truncate_locked (struct dpager *pager_, unsigned old_size,
                      unsigned new_size)
{
  dpager_t pager = (dpager_t) pager_;
  if (!zram_is_enabled)
    return;
  (void) zram_map_resize (pager, old_size, new_size);
}


void
zram_object_terminate (struct dstruct *ds)
{
  if (!zram_is_enabled)
    return;
  /* Terminate keeps the pager port (object may re-init): slots stay
   * readable, only spill candidacy detaches implicitly because the
   * LRU victim path revalidates owner/generation at pin.  No slot
   * freeing here: freeing at terminate would corrupt a re-init read. */
  (void) ds;
}

void
zram_object_dealloc (struct dstruct *ds)
{
  if (!zram_is_enabled)
    return;
  dpager_t pager = &ds->dpager;
  /* Free tier slots and the map BEFORE the block-map early return in
   * pager_dealloc: a tier-only object can hold entries with map==NULL.
   * Slots are collected under pager->lock, freed after unlock (arena
   * lock is a leaf); blocks/top after that, since no reader can reach
   * them once zram_top is NULL. */
  uint32_t offs[256];
  unsigned noffs = 0;
  pthread_mutex_lock (&pager->lock);
  pager->zram_dying = 1;
  zram_blk_t *top = pager->zram_top;
  vm_size_t top_cap = pager->zram_top_cap;
  pager->zram_top = NULL;
  pager->zram_top_cap = 0;
  if (top)
    {
      struct { dpager_t pager; uint32_t *offs; unsigned noffs, cap; } c =
        { pager, offs, 0, sizeof offs / sizeof offs[0] };
      /* Collect ZCOMP slots (bounded walk; overflow frees inline
       * under the same unlock/relock discipline). */
      for (vm_size_t bi = 0; bi < top_cap; bi++)
        {
          zram_blk_t b = top[bi];
          if (!b)
            continue;
          for (int j = 0; j < PAGEMAP_ENTRIES; j++)
            {
              struct zram_entry *e = &b->e[j];
              if (ZRAM_STATE (*e) == ZCOMP && e->arena_offset != ZRAM_NO_SLOT)
                {
                  uint32_t off = e->arena_offset;
                  e->arena_offset = ZRAM_NO_SLOT;
                  e->generation++;
                  if (c.noffs < c.cap)
                    c.offs[c.noffs++] = off;
                  else
                    {
                      pthread_mutex_unlock (&pager->lock);
                      if (zram_arena_global)
                        zram_arena_free (zram_arena_global, off);
                      pthread_mutex_lock (&pager->lock);
                    }
                }
            }
        }
      noffs = c.noffs;
    }
  pthread_mutex_unlock (&pager->lock);
  if (zram_arena_global)
    for (unsigned i = 0; i < noffs; i++)
      zram_arena_free (zram_arena_global, offs[i]);
  if (top)
    {
      for (vm_size_t bi = 0; bi < top_cap; bi++)
        if (top[bi])
          zram_map_free (top[bi]);
      zram_map_free (top);
    }
}



/* Caller must hold pager->lock (enumeration paths already do;
 * re-locking a plain mutex would self-deadlock).  Present means
 * ZCOMP or ZSAME; compressed bytes sum ZCOMP lengths (ZSAME zero) so
 * swap-free deltas measure tier savings. */
struct zram_count_ctx { unsigned n; uint64_t cb; };

static int
zram_count_cb (void *ctx_, unsigned long long f_page, const struct zram_entry *e)
{
  struct zram_count_ctx *c = (struct zram_count_ctx *) ctx_;
  (void) f_page;
  c->n++;
  if (ZRAM_STATE (*e) == ZCOMP)
    c->cb += e->length;
  return 0;
}

unsigned
zram_count_present_locked (struct dstruct *ds, uint64_t *compr_bytes_out)
{
  struct zram_count_ctx c = { 0, 0 };
  unsigned n = zram_iterate_present_locked (ds, zram_count_cb, &c);
  if (compr_bytes_out)
    *compr_bytes_out = c.cb;
  return n;
}

struct zram_present_ctx {
  zram_present_cb cb;
  void *ctx;
  unsigned n;
};

static int
zram_present_bridge (void *ctx_, vm_size_t f_page, struct zram_entry *e)
{
  struct zram_present_ctx *c = (struct zram_present_ctx *) ctx_;
  if (ZRAM_STATE (*e) != ZCOMP && ZRAM_STATE (*e) != ZSAME)
    return 0;
  c->n++;
  struct zram_entry snap = *e;
  return c->cb (c->ctx, f_page, &snap);
}

/* Iterate present tier pages in offset order.  Caller holds
 * pager->lock.  The callback receives a snapshot copy, so it may
 * safely drop/re-take locks or free slots without invalidating its
 * argument. */
unsigned
zram_iterate_present_locked (struct dstruct *ds, zram_present_cb cb, void *ctx)
{
  dpager_t pager = &ds->dpager;
  struct zram_present_ctx c = { cb, ctx, 0 };
  (void) zram_map_foreach (pager, 0, pager->size, zram_present_bridge, &c);
  return c.n;
}


void
zram_fill_stats (uint64_t *counters, unsigned count)
{
  uint64_t vals[ZSTAT_NSTATS];
  memset (vals, 0, sizeof vals);
  vals[ZSTAT_ORIG_BYTES] = zram_st.orig_bytes;
  vals[ZSTAT_COMPR_BYTES] = zram_st.compr_bytes;
  vals[ZSTAT_ARENA_USED] = zram_arena_global
                            ? zram_arena_used (zram_arena_global) : 0;
  vals[ZSTAT_ARENA_MAX] = zram_st.arena_max;
  vals[ZSTAT_SAME_PAGES] = zram_st.same_pages;
  vals[ZSTAT_INCOMPRESSIBLE_PAGES] = zram_st.incompressible_pages;
  vals[ZSTAT_SPILLED_PAGES] = zram_st.spilled_pages;
  vals[ZSTAT_DECOMPRESS_ERRORS] = zram_st.decompress_errors;
  vals[ZSTAT_SPILL_ERRORS] = zram_st.spill_errors;
  vals[ZSTAT_TIER_STATE] = (uint64_t) zram_st.state;
  /* Tier-array bytes: map-pool bump high-water (pool is the only
   * tier-array allocator; freed blocks return to its freelist, so
   * bump offset is the committed footprint, not live bytes).
   * Stock block-map bytes stay 0: that map is malloc'd by stock code
   * and not tracked here. */
  vals[ZSTAT_MAP_BYTES] = 0;
  vals[ZSTAT_TIER_ARRAY_BYTES] =
    zram_map_pool ? (uint64_t) zram_map_pool_off : 0;
  unsigned n = count < ZSTAT_NSTATS ? count : ZSTAT_NSTATS;
  for (unsigned i = 0; i < n; i++)
    counters[i] = vals[i];
}

int
zram_init (uint32_t host_port)
{
  if (!zram_config_loaded)
    {
      zram_config_defaults (&zram_cfg);
      zram_stats_init (&zram_st);
    }
  /* Resolve percent size now that host_info is available. */
  resolve_percent_size (host_port);
  if (zram_cfg_raw_size[0])
    {
      uint64_t v = zram_cfg.size_bytes;
      if (strchr (zram_cfg_raw_size, '%'))
        {
          if (zram_parse_size (zram_cfg_raw_size, zram_ram_bytes, &v,
                               cfg_warn, NULL))
            zram_cfg.size_bytes = v;
        }
    }
  /* Failures degrade to tier-off; startup never aborts over the cache.
   * CHECKSUM combo refused in v1 (truncate cannot handle checksums). */
#if CHECKSUM
  if (zram_cfg.size_bytes > 0)
    {
      zram_log ("zram: CHECKSUM+tier refused in v1, tier disabled");
      zram_cfg.size_bytes = 0;
      zram_st.state = 1;
    }
#endif
  if (zram_cfg.size_bytes == 0)
    {
      zram_st.state = 0;
      zram_is_enabled = 0;
      return 0;
    }
  /* Startup-failure sentinel: a previous incarnation that failed
   * tier init after registration forces tier-off once.  Consume it
   * as soon as it is observed; otherwise the breaker would remain
   * stuck for every subsequent boot.  Best-effort IO: failure to
   * read/write/unlink never aborts startup. */
  {
    FILE *sf = fopen ("/var/run/mach-defpager.failed", "r");
    if (sf)
      {
        fclose (sf);
        unlink ("/var/run/mach-defpager.failed");
        zram_log ("zram: previous tier-init failure sentinel present, forcing tier off once");
        zram_st.state = 1;
        zram_is_enabled = 0;
        return 0;
      }
  }
  /* Round arena up to page granularity; refuse absurd sizes. */
  uint64_t want = zram_cfg.size_bytes;
  if (zram_ram_bytes && want > zram_ram_bytes / 4)
    {
      zram_log ("zram: arena >25% RAM clamped");
      want = zram_ram_bytes / 4;
    }
  want = zram_round_up_page (want);
  if (want == 0 || want > (uint64_t) UINT32_MAX)
    {
      zram_log ("zram: arena size out of range, tier disabled");
      goto init_fail;
    }
  vm_address_t addr = 0;
  kern_return_t kr = vm_allocate (mach_task_self (), &addr,
                                  (vm_size_t) want, TRUE);
  if (kr != KERN_SUCCESS)
    {
      zram_log ("zram: arena vm_allocate failed (%d), tier disabled", kr);
      goto init_fail;
    }
  zram_arena_base = (unsigned char *) addr;
  zram_arena_bytes = (uint32_t) want;
  zram_arena_global = zram_arena_create (zram_arena_base, zram_arena_bytes);
  if (!zram_arena_global)
    {
      zram_log ("zram: arena carve failed, tier disabled");
      goto init_fail;
    }
  if (!zram_ctx_pool_reserve ())
    {
      zram_log ("zram: codec ctx reserve failed, tier disabled");
      goto init_fail;
    }
  if (!zram_map_pool_reserve ())
    {
      zram_log ("zram: tier map pool reserve failed, tier disabled");
      goto init_fail;
    }
  {
    uint64_t total = zram_arena_bytes;
    unsigned low_pct = zram_cfg.accept_watermark > 20
      ? zram_cfg.accept_watermark - 20 : 50;
    zram_accept_bytes = total * zram_cfg.accept_watermark / 100;
    zram_low_bytes = total * low_pct / 100;
  }
  zram_is_enabled = 1;
  zram_st.state = 2;
  /* Clear any stale init-failure sentinel: it is a one-shot restart
   * breaker, not a permanent disable. */
  unlink ("/var/run/mach-defpager.failed");
  zram_log ("zram: tier on, arena %llu bytes algo %d watermark %u%%",
            (unsigned long long) want, zram_cfg.algo,
            zram_cfg.accept_watermark);
  return 1;

init_fail:
  /* One cleanup ladder for every post-allocation failure: release
   * reservations in reverse order, arm the one-shot sentinel, and
   * degrade to tier-off.  Startup itself never fails over the cache. */
  zram_st.state = 1;
  zram_is_enabled = 0;
  zram_map_pool_release ();
  zram_ctx_pool_release ();
  if (zram_arena_global)
    {
      zram_arena_destroy (zram_arena_global);
      zram_arena_global = NULL;
    }
  if (zram_arena_base)
    {
      vm_deallocate (mach_task_self (), (vm_address_t) zram_arena_base, want);
      zram_arena_base = NULL;
      zram_arena_bytes = 0;
    }
  {
    FILE *sf = fopen ("/var/run/mach-defpager.failed", "w");
    if (sf) { fputs ("zram tier init failed\n", sf); fclose (sf); }
  }
  return 0;
}
