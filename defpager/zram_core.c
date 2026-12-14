/*
 * zpager tier core: wired arena, size-class freelists, LRU, codec
 * glue, config parsing, and counters.  Host-testable: no Mach headers
 * anywhere in this file, and tests call the production functions
 * below directly.  Mach integration lives in zram_mach.c.
 *
 * Design constraints that shape the code (see zram.h for the ABI):
 * tier failure always degrades to the disk path, the arena is never
 * grown after init, decompression output is verified against the
 * stored CRC32 before supply, and no arena pointer is ever handed to
 * the kernel (supply steals the page list into the target object).
 */
#include "zram.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <stdio.h>
#include <stdint.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>

#include "../zlib/zlib.h"
#include "../lz4/lz4.h"

/* ------------------------------------------------------------------ */
/* CRC32 (IEEE, table generated once)                                   */
/* ------------------------------------------------------------------ */

static uint32_t crc_tab[256];
static pthread_once_t crc_tab_once = PTHREAD_ONCE_INIT;

/* Table built once at startup (config load / first host-test use is
 * single-threaded there); no lazy flag to race on the fault path. */
static void crc32_init_table(void)
{
  for (uint32_t n = 0; n < 256; n++)
    {
      uint32_t c = n;
      for (int k = 0; k < 8; k++)
        c = (c & 1) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
      crc_tab[n] = c;
    }
}

uint32_t
zram_crc32(const unsigned char *data, unsigned len)
{
  uint32_t c = 0xffffffffu;
  pthread_once (&crc_tab_once, crc32_init_table);
  for (unsigned i = 0; i < len; i++)
    c = crc_tab[(c ^ data[i]) & 0xff] ^ (c >> 8);
  return c ^ 0xffffffffu;
}

/* ------------------------------------------------------------------ */
/* Uniform-page check                                                  */
/* ------------------------------------------------------------------ */

int
zram_page_uniform(const unsigned char *page, unsigned len,
                  unsigned char *byte)
{
  if (len == 0)
    return 0;
  unsigned char v = page[0];
  /* Word-wise compare against the replicated fill word: the common
   * non-uniform case still exits on the first word differing, while
   * a truly uniform 4 KiB page costs len/8 iterations, not len. */
  uint64_t word;
  memset(&word, v, sizeof word);
  unsigned i = 0;
  for (; i + sizeof word <= len; i += sizeof word)
    {
      uint64_t w;
      memcpy(&w, page + i, sizeof w);
      if (w != word)
        return 0;
    }
  for (; i < len; i++)
    if (page[i] != v)
      return 0;
  if (byte)
    *byte = v;
  return 1;
}

/* ------------------------------------------------------------------ */
/* Codec glue                                                          */
/* ------------------------------------------------------------------ */

/* Per-thread codec scratch.  LZ4 needs LZ4_MEM_COMPRESS of workmem;
 * zlib needs a z_stream.  Allocated by the caller (pager thread) from
 * the wired reserve, never malloc on the fault path. */
struct zram_codec_ctx {
  unsigned char lz4_workmem[LZ4_MEM_COMPRESS];
  z_stream zstrm;
  int zstrm_inited;
};

unsigned
zram_codec_ctx_size(void)
{
  return (unsigned) sizeof (struct zram_codec_ctx);
}

int
zram_compress(int algo, const unsigned char *src, unsigned srclen,
              unsigned char *dst, unsigned dstcap, void *ctx_)
{
  struct zram_codec_ctx *ctx = (struct zram_codec_ctx *) ctx_;
  if (algo == ZALGO_LZ4)
    {
      int n = LZ4_compress_default((const char *) src, (char *) dst,
                                   (int) srclen, (int) dstcap,
                                   ctx ? ctx->lz4_workmem : NULL);
      return n > 0 ? n : 0;
    }
  if (algo == ZALGO_ZLIB)
    {
      struct zram_codec_ctx local;
      struct zram_codec_ctx *c = ctx ? ctx : &local;
      z_stream *s = &c->zstrm;
      if (!c->zstrm_inited)
        {
          memset(s, 0, sizeof *s);
          /* Raw deflate (windowBits -15): the tier stores its own
           * length and CRC, so the zlib wrapper's adler bytes would
           * only cost payload without adding integrity. */
          if (deflateInit2(s, 1, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY)
              != Z_OK)
            return 0;
          c->zstrm_inited = 1;
        }
      else if (deflateReset(s) != Z_OK)
        return 0;
      s->next_in = (Bytef *) src;
      s->avail_in = srclen;
      s->next_out = dst;
      s->avail_out = dstcap;
      int rc = deflate(s, Z_FINISH);
      if (rc != Z_STREAM_END)
        return 0;
      return (int) (dstcap - s->avail_out);
    }
  return 0;
}

int
zram_decompress(int algo, const unsigned char *src, unsigned srclen,
                unsigned char *dst, unsigned dstcap, void *ctx_)
{
  (void) ctx_;
  if (algo == ZALGO_LZ4)
    {
      int n = LZ4_decompress_safe((const char *) src, (char *) dst,
                                  (int) srclen, (int) dstcap);
      return n > 0 ? n : 0;
    }
  if (algo == ZALGO_ZLIB)
    {
      z_stream s;
      memset(&s, 0, sizeof s);
      if (inflateInit2(&s, -15) != Z_OK)
        return 0;
      s.next_in = (Bytef *) src;
      s.avail_in = srclen;
      s.next_out = dst;
      s.avail_out = dstcap;
      int rc = inflate(&s, Z_FINISH);
      unsigned produced = dstcap - s.avail_out;
      inflateEnd(&s);
      if (rc != Z_STREAM_END && rc != Z_OK)
        return 0;
      /* Raw inflate of a complete block ends in Z_STREAM_END; Z_OK with
       * a full output buffer means truncation, which the caller treats
       * as corruption (length mismatch). */
      if (rc == Z_OK && produced != dstcap)
        return 0;
      return (int) produced;
    }
  return 0;
}

/* ------------------------------------------------------------------ */
/* Size classes                                                        */
/* ------------------------------------------------------------------ */

const uint16_t zram_class_sizes[ZRAM_NCLASSES] =
  { 64, 128, 256, 512, 1024, 2048, 4096 };

int
zram_class_for_len(uint16_t len)
{
  uint32_t need = (uint32_t) len + sizeof(struct zram_slot_header);
  for (int i = 0; i < ZRAM_NCLASSES; i++)
    if (need <= zram_class_sizes[i])
      return i;
  return -1;
}

uint32_t
zram_class_payload(int class_id)
{
  if (class_id < 0 || class_id >= ZRAM_NCLASSES)
    return 0;
  return (uint32_t) zram_class_sizes[class_id]
         - (uint32_t) sizeof(struct zram_slot_header);
}

/* ------------------------------------------------------------------ */
/* Arena                                                               */
/* ------------------------------------------------------------------ */

struct zram_arena {
  unsigned char *base;
  uint32_t total_bytes;
  uint32_t used_bytes;
  volatile uint32_t used_atomic; /* lock-free mirror for hot paths */
  /* Freelist heads per class, as arena offsets.  Free links reuse
   * lru_prev_off so no separate freelist storage is needed. */
  uint32_t free_head[ZRAM_NCLASSES];
  uint32_t free_count[ZRAM_NCLASSES];
  /* Global LRU of live ZCOMP slots (head = MRU). */
  uint32_t lru_head;
  uint32_t lru_tail;
  pthread_mutex_t lock;
};

/* The arena mutex is a leaf: held only for freelist/link pointer work,
 * never across IPC, disk IO, or codec calls, so fault-path latency
 * stays bounded by a few pointer swaps. */
/* pthread.h included at top (arena leaf lock, crc once-init) */

static struct zram_slot_header *
slot_at(struct zram_arena *a, uint32_t off)
{
  return (struct zram_slot_header *) (a->base + off);
}

struct zram_arena *
zram_arena_create(unsigned char *base, uint32_t bytes)
{
  if (!base || bytes < 4096)
    return NULL;
  struct zram_arena *a = (struct zram_arena *) calloc(1, sizeof *a);
  if (!a)
    return NULL;
  a->base = base;
  a->total_bytes = bytes & ~3u;
  a->lru_head = ZRAM_SLOT_OFF_NONE;
  a->lru_tail = ZRAM_SLOT_OFF_NONE;
  pthread_mutex_init(&a->lock, NULL);
  for (int i = 0; i < ZRAM_NCLASSES; i++)
    a->free_head[i] = ZRAM_SLOT_OFF_NONE;

  /* Carve sequentially: each class gets slots first-come from the
   * remaining arena.  Large classes are carved first so a small arena
   * still holds useful page slots instead of fragmentation dust. */
  uint32_t off = 0;
  static const int order[ZRAM_NCLASSES] = { 6, 5, 4, 3, 2, 1, 0 };
  /* Give the 4 KiB class at least half the arena; the rest shares. */
  for (int oi = 0; oi < ZRAM_NCLASSES; oi++)
    {
      int ci = order[oi];
      uint32_t sz = zram_class_sizes[ci];
      uint32_t alloc_bytes;
      if (ci == 6)
        alloc_bytes = (a->total_bytes / 2) & ~(sz - 1);
      else
        {
          uint32_t remain = a->total_bytes - off;
          uint32_t share = (oi == ZRAM_NCLASSES - 1) ? remain : remain / 3;
          alloc_bytes = share & ~(sz - 1);
          if (alloc_bytes > remain)
            alloc_bytes = remain & ~(sz - 1);
        }
      while (alloc_bytes >= sz && off + sz <= a->total_bytes)
        {
          struct zram_slot_header *h = slot_at(a, off);
          memset(h, 0, sizeof *h);
          h->magic = ZRAM_SLOT_MAGIC;
          h->class_id = (uint16_t) ci;
          h->lru_prev_off = a->free_head[ci]; /* freelist via prev */
          h->lru_next_off = ZRAM_SLOT_OFF_NONE;
          a->free_head[ci] = off;
          a->free_count[ci]++;
          off += sz;
          alloc_bytes -= sz;
        }
    }
  return a;
}

void
zram_arena_destroy(struct zram_arena *a)
{
  if (!a)
    return;
  pthread_mutex_destroy(&a->lock);
  free(a);
}

uint32_t
zram_arena_alloc(struct zram_arena *a, uint16_t len)
{
  int ci0 = zram_class_for_len(len);
  if (ci0 < 0)
    return ZRAM_NO_SLOT;
  pthread_mutex_lock(&a->lock);
  /* Exact class first, then larger classes: a too-small blob in a
   * big slot wastes space but beats a disk round-trip when the
   * exact class is exhausted.  Readers validate payload capacity
   * by class_id, not by the originally requested class. */
  uint32_t off = ZRAM_SLOT_OFF_NONE;
  int ci = ci0;
  for (; ci < ZRAM_NCLASSES; ci++)
    {
      off = a->free_head[ci];
      if (off != ZRAM_SLOT_OFF_NONE)
        break;
    }
  if (off == ZRAM_SLOT_OFF_NONE)
    {
      pthread_mutex_unlock(&a->lock);
      return ZRAM_NO_SLOT; /* all fitting classes exhaust: disk */
    }
  struct zram_slot_header *h = slot_at(a, off);
  a->free_head[ci] = h->lru_prev_off;
  a->free_count[ci]--;
  a->used_bytes += zram_class_sizes[ci];
  (void) __sync_fetch_and_add(&a->used_atomic, zram_class_sizes[ci]);
  memset(h, 0, sizeof *h);
  h->magic = ZRAM_SLOT_MAGIC;
  h->class_id = (uint16_t) ci;
  h->in_use = 1;
  h->lru_prev_off = ZRAM_SLOT_OFF_NONE;
  h->lru_next_off = ZRAM_SLOT_OFF_NONE;
  pthread_mutex_unlock(&a->lock);
  return off;
}

/* Unlink a slot from the LRU.  Caller holds the arena lock. */
static void
lru_unlink(struct zram_arena *a, uint32_t off)
{
  struct zram_slot_header *h = slot_at(a, off);
  uint32_t p = h->lru_prev_off, n = h->lru_next_off;
  /* Unlinked slot (never touched, or already removed): prev/next are
   * NONE and it is neither head nor tail.  Unlinking it would clobber
   * head/tail to NONE and silently drop the whole LRU. */
  if (p == ZRAM_SLOT_OFF_NONE && n == ZRAM_SLOT_OFF_NONE
      && a->lru_head != off && a->lru_tail != off)
    return;
  if (p != ZRAM_SLOT_OFF_NONE)
    slot_at(a, p)->lru_next_off = n;
  else
    a->lru_head = n;
  if (n != ZRAM_SLOT_OFF_NONE)
    slot_at(a, n)->lru_prev_off = p;
  else
    a->lru_tail = p;
  h->lru_prev_off = ZRAM_SLOT_OFF_NONE;
  h->lru_next_off = ZRAM_SLOT_OFF_NONE;
}

static void
lru_push_head(struct zram_arena *a, uint32_t off)
{
  struct zram_slot_header *h = slot_at(a, off);
  h->lru_prev_off = ZRAM_SLOT_OFF_NONE;
  h->lru_next_off = a->lru_head;
  if (a->lru_head != ZRAM_SLOT_OFF_NONE)
    slot_at(a, a->lru_head)->lru_prev_off = off;
  a->lru_head = off;
  if (a->lru_tail == ZRAM_SLOT_OFF_NONE)
    a->lru_tail = off;
}

void
zram_arena_lru_touch(struct zram_arena *a, uint32_t off)
{
  pthread_mutex_lock(&a->lock);
  struct zram_slot_header *h = slot_at(a, off);
  if (h->magic != ZRAM_SLOT_MAGIC || h->retired)
    {
      pthread_mutex_unlock(&a->lock);
      return;
    }
  /* Already linked?  Unlink then re-push to keep MRU at head. */
  if (h->lru_prev_off != ZRAM_SLOT_OFF_NONE
      || h->lru_next_off != ZRAM_SLOT_OFF_NONE
      || a->lru_head == off || a->lru_tail == off)
    lru_unlink(a, off);
  lru_push_head(a, off);
  pthread_mutex_unlock(&a->lock);
}

uint32_t
zram_arena_victim(struct zram_arena *a)
{
  return zram_arena_victim_next(a, ZRAM_SLOT_OFF_NONE);
}

/* Next spill candidate at/older than after_off (tail when NONE),
 * skipping refcounted/retired/dead slots which stay linked. */
uint32_t
zram_arena_victim_next(struct zram_arena *a, uint32_t after_off)
{
  pthread_mutex_lock(&a->lock);
  uint32_t off;
  if (after_off == ZRAM_SLOT_OFF_NONE)
    off = a->lru_tail;
  else
    {
      if (after_off >= a->total_bytes)
        { pthread_mutex_unlock(&a->lock); return ZRAM_SLOT_OFF_NONE; }
      off = slot_at(a, after_off)->lru_prev_off; /* strictly older */
    }
  /* Evict-first marking lives in the map entry flags, not the slot, so
   * the slot LRU alone cannot order by it.  Spill selects with entry
   * knowledge (see zram_spill_once); this returns the plain tail for
   * the host-test and fallback paths.  Refcounted slots are skipped:
   * they stay linked and the next victim is considered. */
  while (off != ZRAM_SLOT_OFF_NONE)
    {
      struct zram_slot_header *h = slot_at(a, off);
      if (h->magic != ZRAM_SLOT_MAGIC || h->retired || h->refcount > 0)
        {
          off = h->lru_prev_off;
          continue;
        }
      break;
    }
  pthread_mutex_unlock(&a->lock);
  return off;
}

static void
arena_recycle_locked(struct zram_arena *a, uint32_t off)
{
  struct zram_slot_header *h = slot_at(a, off);
  int ci = (int) h->class_id;
  lru_unlink(a, off);
  h->magic = ZRAM_SLOT_MAGIC;
  h->in_use = 0;
  h->retired = 0;
  h->refcount = 0;
  h->owner_pager = 0;
  h->length = 0;
  h->crc32 = 0;
  h->generation = 0;
  h->lru_next_off = ZRAM_SLOT_OFF_NONE;
  h->lru_prev_off = a->free_head[ci];
  a->free_head[ci] = off;
  a->free_count[ci]++;
  a->used_bytes -= zram_class_sizes[ci];
  __sync_fetch_and_sub(&a->used_atomic, zram_class_sizes[ci]);
}

void
zram_arena_free(struct zram_arena *a, uint32_t off)
{
  if (off == ZRAM_NO_SLOT)
    return;
  pthread_mutex_lock(&a->lock);
  struct zram_slot_header *h = slot_at(a, off);
  if (h->magic != ZRAM_SLOT_MAGIC || !h->in_use)
    {
      /* Double-free / free-list slot: harmless no-op.  Without this
       * guard a second free would corrupt the freelist and used
       * accounting (the slot is already linked for reuse). */
      pthread_mutex_unlock(&a->lock);
      return;
    }
  if (h->refcount > 0)
    {
      /* Deferred-free: a reader/spiller may still be decompressing
       * from this slot.  Mark retired; last unref recycles it. */
      h->retired = 1;
      pthread_mutex_unlock(&a->lock);
      return;
    }
  arena_recycle_locked(a, off);
  pthread_mutex_unlock(&a->lock);
}

void
zram_arena_retire(struct zram_arena *a, uint32_t off)
{
  zram_arena_free(a, off);
}

void
zram_arena_ref(struct zram_arena *a, uint32_t off)
{
  pthread_mutex_lock(&a->lock);
  slot_at(a, off)->refcount++;
  pthread_mutex_unlock(&a->lock);
}

uint32_t
zram_arena_unref(struct zram_arena *a, uint32_t off)
{
  pthread_mutex_lock(&a->lock);
  struct zram_slot_header *h = slot_at(a, off);
  if (h->refcount > 0)
    h->refcount--;
  uint32_t recycled = 0;
  if (h->retired && h->refcount == 0)
    {
      arena_recycle_locked(a, off);
      recycled = 1;
    }
  pthread_mutex_unlock(&a->lock);
  return recycled;
}

struct zram_slot_header *
zram_arena_header(struct zram_arena *a, uint32_t off)
{
  return slot_at(a, off);
}

unsigned char *
zram_arena_payload(struct zram_arena *a, uint32_t off)
{
  return a->base + off + sizeof(struct zram_slot_header);
}

uint32_t
zram_arena_used(const struct zram_arena *a_)
{
  /* Lock-free mirror: updated under the arena lock at alloc/recycle,
   * read without it on hot paths (accepting/wake/stats).  Exact
   * value is the locked used_bytes; the mirror trails it only by
   * in-flight lock holders, which is immaterial for watermarks. */
  return ((const struct zram_arena *) a_)->used_atomic;
}

uint32_t
zram_arena_total(const struct zram_arena *a)
{
  return a->total_bytes;
}

/* ------------------------------------------------------------------ */
/* Stats                                                               */
/* ------------------------------------------------------------------ */

void
zram_stats_init(struct zram_stats *s)
{
  memset(s, 0, sizeof *s);
  s->state = 0;
}

/* ------------------------------------------------------------------ */
/* Config                                                              */
/* ------------------------------------------------------------------ */

void
zram_config_defaults(struct zram_config *cfg)
{
  memset(cfg, 0, sizeof *cfg);
  cfg->size_bytes = 0; /* off until measured: safe default */
  cfg->algo = ZALGO_LZ4;
  cfg->min_saving = 64;
  cfg->accept_watermark = 90;
  cfg->spill_rate = 100;
  cfg->spill_burst = 200;
}

static void
trim_ws(char *s)
{
  /* Trim leading/trailing whitespace in place (config values only). */
  char *p = s;
  while (*p && isspace((unsigned char) *p))
    p++;
  if (p != s)
    memmove(s, p, strlen(p) + 1);
  size_t n = strlen(s);
  while (n > 0 && isspace((unsigned char) s[n - 1]))
    s[--n] = 0;
}

uint64_t
zram_round_up_page(uint64_t bytes)
{
  const uint64_t page = (uint64_t) ZRAM_PAGE_SIZE;
  if (bytes > UINT64_MAX - (page - 1))
    return 0;
  return (bytes + page - 1) & ~(page - 1);
}

int
zram_parse_size(const char *tok, uint64_t ram_bytes, uint64_t *out,
                void (*warn)(const char *msg, void *ctx), void *ctx)
{
  if (!tok || !*tok)
    return 0;
  char buf[64];
  snprintf(buf, sizeof buf, "%s", tok);
  trim_ws(buf);
  size_t n = strlen(buf);
  if (n == 0)
    return 0;
  if (buf[n - 1] == '%')
    {
      buf[--n] = 0;
      char *end;
      errno = 0;
      long pct = strtol(buf, &end, 10);
      if (errno == ERANGE || *end || end == buf || pct < 0)
        {
          if (warn) warn("zram: bad percent size, keeping previous", ctx);
          return 0;
        }
      if (pct == 0)
        {
          *out = 0;
          return 1;
        }
      if (pct > 25)
        {
          if (warn) warn("zram: percent size >25% clamped to 25%", ctx);
          pct = 25;
        }
      if (ram_bytes == 0)
        {
          /* Sizing needs host_info; without it a percent size cannot
           * resolve, so fall back to a conservative absolute default
           * rather than applied-verbatim guesswork. */
          *out = 32ull << 20;
          return 1;
        }
      *out = ram_bytes * (uint64_t) pct / 100;
      return 1;
    }
  uint64_t mult = 1;
  char last = buf[n - 1];
  if (last == 'K' || last == 'k') { mult = 1024ull; buf[--n] = 0; }
  else if (last == 'M' || last == 'm') { mult = 1024ull << 10; buf[--n] = 0; }
  else if (last == 'G' || last == 'g') { mult = 1024ull << 20; buf[--n] = 0; }
  char *end;
  errno = 0;
  unsigned long long v = strtoull(buf, &end, 0);
  if (errno == ERANGE || *end || end == buf || v > UINT64_MAX / mult)
    {
      if (warn) warn("zram: bad size value, keeping previous", ctx);
      return 0;
    }
  *out = v * mult;
  return 1;
}

int
zram_config_parse_line(struct zram_config *cfg, const char *line,
                       void (*warn)(const char *msg, void *ctx), void *ctx)
{
  char buf[128];
  snprintf(buf, sizeof buf, "%s", line ? line : "");
  /* Strip comments and trailing newline. */
  char *hash = strchr(buf, '#');
  if (hash)
    *hash = 0;
  trim_ws(buf);
  if (!*buf)
    return 1; /* blank/comment: consumed */
  char *eq = strchr(buf, '=');
  if (!eq)
    {
      if (warn) warn("zram: malformed config line skipped", ctx);
      return 0;
    }
  *eq = 0;
  char *key = buf, *val = eq + 1;
  trim_ws(key);
  trim_ws(val);
  if (!strcmp(key, "zram_size"))
    {
      /* Percent needs RAM bytes known only after host_info; the
       * caller resolves %% at load time by passing ram via a wrapper.
       * Here a bare % without RAM falls back inside parse_size. */
      uint64_t v = cfg->size_bytes;
      /* Percent token handling needs ram; Mach load path rewrites. */
      if (zram_parse_size(val, 0, &v, warn, ctx))
        cfg->size_bytes = v;
      return 1;
    }
  if (!strcmp(key, "zram_algo"))
    {
      if (!strcmp(val, "lz4")) cfg->algo = ZALGO_LZ4;
      else if (!strcmp(val, "zlib")) cfg->algo = ZALGO_ZLIB;
      else if (!strcmp(val, "none")) cfg->algo = ZALGO_NONE;
      else if (warn) warn("zram: unknown algo, keeping previous", ctx);
      return 1;
    }
  if (!strcmp(key, "zram_min_saving"))
    {
      char *end; long v = strtol(val, &end, 10);
      if (*end || end == val) { if (warn) warn("zram: bad zram_min_saving", ctx); return 1; }
      if (v < 0) v = 0;
      if (v > 4095) v = 4095;
      cfg->min_saving = (unsigned) v;
      return 1;
    }
  if (!strcmp(key, "zram_accept_watermark"))
    {
      char *end; long v = strtol(val, &end, 10);
      if (*end || end == val) { if (warn) warn("zram: bad zram_accept_watermark", ctx); return 1; }
      if (v < 50) v = 50;
      if (v > 99) v = 99;
      cfg->accept_watermark = (unsigned) v;
      return 1;
    }
  if (!strcmp(key, "zram_spill_rate"))
    {
      char *end; long v = strtol(val, &end, 10);
      if (*end || end == val || v < 0) { if (warn) warn("zram: bad zram_spill_rate", ctx); return 1; }
      cfg->spill_rate = (unsigned) v;
      return 1;
    }
  if (!strcmp(key, "zram_spill_burst"))
    {
      char *end; long v = strtol(val, &end, 10);
      if (*end || end == val || v < 0) { if (warn) warn("zram: bad zram_spill_burst", ctx); return 1; }
      cfg->spill_burst = (unsigned) v;
      return 1;
    }
  if (warn)
    {
      char msg[160];
      snprintf(msg, sizeof msg, "zram: unknown config key '%s' skipped", key);
      warn(msg, ctx);
    }
  return 0;
}
