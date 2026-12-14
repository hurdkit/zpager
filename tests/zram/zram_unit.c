/* Host unit tests for the production zpager tier core (zram_core.c).
 * These call the same functions the Mach pager calls, so a failure
 * here is a failure of the shipped code, not of a test double. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "../../defpager/zram.h"
#include "../../zlib/zlib.h"
#include "../../lz4/lz4.h"

static int failures, checks;
#define CHECK(cond, msg) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg); } } while (0)

static void fill_pattern(unsigned char *p, unsigned n, int kind)
{
  for (unsigned i = 0; i < n; i++)
    {
      switch (kind)
        {
        case 0: p[i] = 0; break;
        case 1: p[i] = 0xAA; break;
        case 2: p[i] = (unsigned char) (i * 7 + 3); break;
        case 3: p[i] = (unsigned char) (rand() & 0xff); break;
        case 4: p[i] = (unsigned char) ("the quick brown fox jumps over the lazy dog "[i % 44]); break;
        default: p[i] = (i < n / 2) ? 0x11 : 0x22; break;
        }
    }
}

struct ctx_holder { struct { unsigned char lz4[LZ4_MEM_COMPRESS]; z_stream zs; int inited; } c; };

int main(void)
{
  srand(12345);

  /* U1: codec round-trip, all corpora, both algos. */
  static struct { const char *name; int kind; } corpora[] = {
    {"zero",0},{"uniform-AA",1},{"sawtooth",2},{"random",3},{"text",4},{"halves",5}
  };
  unsigned char src[4096], dst[8192], out[4096];
  /* Production ctx layout (lz4 workmem + z_stream) is opaque here;
   * a zeroed oversized buffer satisfies both codecs. */
  static unsigned char ctxbuf[65536];
  memset(ctxbuf, 0, sizeof ctxbuf);

  for (unsigned ci = 0; ci < sizeof corpora / sizeof corpora[0]; ci++)
    {
      fill_pattern(src, sizeof src, corpora[ci].kind);
      for (int algo = ZALGO_LZ4; algo <= ZALGO_ZLIB; algo++)
        {
          memset(ctxbuf, 0, sizeof ctxbuf);
          int n = zram_compress(algo, src, sizeof src, dst, sizeof dst, ctxbuf);
          if (corpora[ci].kind == 3 && algo == ZALGO_LZ4)
            {
              /* incompressible: either 0 (fallback) or >= page-ish; both ok if round-trip when present */
            }
          if (n > 0)
            {
              int m = zram_decompress(algo, dst, n, out, sizeof out, ctxbuf);
              char msg[128];
              snprintf(msg, sizeof msg, "roundtrip %s algo %d len %d->%d", corpora[ci].name, algo, (int)sizeof src, m);
              CHECK(m == (int)sizeof src && !memcmp(src, out, sizeof src), msg);
              if (corpora[ci].kind == 0 || corpora[ci].kind == 4 || corpora[ci].kind == 1)
                CHECK((unsigned)n < sizeof src, "compressible corpus shrinks");
            }
          else if (corpora[ci].kind != 3)
            {
              char msg[128];
              snprintf(msg, sizeof msg, "compressible corpus must compress %s algo %d", corpora[ci].name, algo);
              CHECK(0, msg);
            }
        }
    }
  /* Empty-ish / tiny inputs via codec directly (pages are always 4K in
   * production, but round-trip must not crash on small buffers). */
  {
    unsigned char tiny_in[1] = { 0x5a }, tiny_out[8], tiny_dst[16];
    memset(ctxbuf, 0, sizeof ctxbuf);
    int n = zram_compress(ZALGO_LZ4, tiny_in, 1, tiny_dst, sizeof tiny_dst, ctxbuf);
    CHECK(n > 0, "tiny lz4 compresses");
    if (n > 0)
      {
        int m = zram_decompress(ZALGO_LZ4, tiny_dst, n, tiny_out, sizeof tiny_out, ctxbuf);
        CHECK(m == 1 && tiny_out[0] == 0x5a, "tiny lz4 roundtrip");
      }
  }

  /* U2: uniform detection edges. */
  {
    unsigned char b = 0;
    fill_pattern(src, sizeof src, 0);
    CHECK(zram_page_uniform(src, sizeof src, &b) && b == 0, "all-zero uniform");
    fill_pattern(src, sizeof src, 1);
    CHECK(zram_page_uniform(src, sizeof src, &b) && b == 0xAA, "all-AA uniform");
    src[sizeof src - 1] = 0xAB;
    CHECK(!zram_page_uniform(src, sizeof src, &b), "differ-at-last-byte rejected");
    src[0] = 0xAC;
    CHECK(!zram_page_uniform(src, sizeof src, &b), "differ-at-first-byte rejected");
  }

  /* U3/U5: arena classes, double-free safety, exhaust fallback, deferred free. */
  {
    static unsigned char arena_mem[256 * 1024];
    memset(arena_mem, 0, sizeof arena_mem);
    struct zram_arena *a = zram_arena_create(arena_mem, sizeof arena_mem);
    CHECK(a != NULL, "arena creates");
    CHECK(zram_class_for_len(4048) >= 0, "4048 fits 4K class");
    CHECK(zram_class_for_len(4049) < 0, "4049 never fits (48B header cap)");
    CHECK(zram_class_payload(zram_class_for_len(4048)) >= 4048, "payload cap honors header");

    uint32_t offs[64]; int noffs = 0;
    for (int i = 0; i < 64; i++)
      {
        unsigned char page[1024];
        fill_pattern(page, sizeof page, 4);
        int n = zram_compress(ZALGO_LZ4, page, sizeof page, dst, sizeof dst, ctxbuf);
        CHECK(n > 0 && n < 1024, "arena test page compresses");
        uint32_t off = zram_arena_alloc(a, (uint16_t) n);
        if (off == ZRAM_NO_SLOT) break;
        struct zram_slot_header *h = zram_arena_header(a, off);
        CHECK(h->magic == ZRAM_SLOT_MAGIC, "slot magic set");
        h->length = (uint16_t) n;
        h->crc32 = zram_crc32(page, sizeof page);
        h->owner_pager = 1000 + i;
        memcpy(zram_arena_payload(a, off), dst, n);
        zram_arena_lru_touch(a, off);
        offs[noffs++] = off;
      }
    CHECK(noffs > 0, "arena allocated slots");
    CHECK(zram_arena_used(a) > 0, "arena used > 0");

    /* Deferred free: ref, retire, must not recycle until unref. */
    uint32_t victim = offs[0];
    zram_arena_ref(a, victim);
    zram_arena_free(a, victim); /* retired, not recycled */
    struct zram_slot_header *vh = zram_arena_header(a, victim);
    CHECK(vh->retired == 1, "refcounted free marks retired");
    uint32_t reused_try = zram_arena_alloc(a, vh->length ? vh->length : 10);
    /* A new alloc must not hand back the retired slot. */
    CHECK(reused_try != victim, "retired slot never handed to writer");
    if (reused_try != ZRAM_NO_SLOT) zram_arena_free(a, reused_try);
    CHECK(zram_arena_unref(a, victim) == 1, "last unref recycles retired slot");
    vh = zram_arena_header(a, victim);
    CHECK(vh->retired == 0 && vh->owner_pager == 0, "recycled slot cleared");

    /* Free the rest; counters must drain to zero (double-free safe). */
    for (int i = 1; i < noffs; i++)
      zram_arena_free(a, offs[i]);
    zram_arena_free(a, offs[1]); /* double free: must be harmless */
    CHECK(zram_arena_used(a) == 0, "arena drains to zero after frees");

    /* Exhaust: tiny arena, fill 4K class, next alloc falls back. */
    static unsigned char tiny_mem[8192];
    struct zram_arena *t = zram_arena_create(tiny_mem, sizeof tiny_mem);
    CHECK(t != NULL, "tiny arena creates");
    int got = 0;
    for (;;)
      {
        uint32_t o = zram_arena_alloc(t, 3000);
        if (o == ZRAM_NO_SLOT) break;
        got++;
        if (got > 100) break;
      }
    CHECK(got >= 1, "tiny arena allocates at least one");
    CHECK(zram_arena_alloc(t, 3000) == ZRAM_NO_SLOT, "exhaust returns NO_SLOT (fallback)");
    zram_arena_destroy(t);
    zram_arena_destroy(a);
  }

  /* Victim iterator: next-older walk skips refcounted/retired. */
  {
    static unsigned char varena_mem[256 * 1024];
    memset(varena_mem, 0, sizeof varena_mem);
    struct zram_arena *va = zram_arena_create(varena_mem, sizeof varena_mem);
    CHECK(va != NULL, "victim arena creates");
    uint32_t voffs[8]; int vn = 0;
    for (int i = 0; i < 8; i++)
      {
        uint32_t o = zram_arena_alloc(va, 100);
        if (o == ZRAM_NO_SLOT) break;
        zram_arena_lru_touch(va, o);
        voffs[vn++] = o;
      }
    CHECK(vn == 8, "victim arena allocated 8");
    /* LRU head = last touched; tail = first touched. */
    uint32_t v0 = zram_arena_victim(va);
    CHECK(v0 == voffs[0], "victim is LRU tail");
    uint32_t v1 = zram_arena_victim_next(va, v0);
    CHECK(v1 == voffs[1], "victim_next walks older-to-newer from tail");
    /* Refcounted tail is skipped. */
    zram_arena_ref(va, voffs[0]);
    uint32_t v2 = zram_arena_victim(va);
    CHECK(v2 == voffs[1], "refcounted tail skipped");
    zram_arena_unref(va, voffs[0]);
    for (int i = 0; i < vn; i++)
      zram_arena_free(va, voffs[i]);
    CHECK(zram_arena_used(va) == 0, "victim arena drains");
    zram_arena_destroy(va);
  }

  /* Larger-class fallback: exact class exhausted, bigger slot used;
   * class_id records the slot actually taken. */
  {
    static unsigned char fb_mem[64 * 1024];
    memset(fb_mem, 0, sizeof fb_mem);
    struct zram_arena *fa = zram_arena_create(fb_mem, sizeof fb_mem);
    CHECK(fa != NULL, "fallback arena creates");
    /* Drain the 128-byte class (payload 80): alloc len 80 repeatedly
     * until class changes (larger slot handed out). */
    int saw_larger = 0, total = 0;
    uint32_t foffs[512];
    for (;;)
      {
        uint32_t o = zram_arena_alloc(fa, 80);
        if (o == ZRAM_NO_SLOT) break;
        struct zram_slot_header *h = zram_arena_header(fa, o);
        if ((int)h->class_id > zram_class_for_len(80)) saw_larger = 1;
        if (total < 512) foffs[total] = o;
        total++;
        if (total > 400) break;
      }
    CHECK(saw_larger, "larger class used after exact exhaust");
    for (int i = 0; i < total && i < 512; i++)
      zram_arena_free(fa, foffs[i]);
    zram_arena_destroy(fa);
  }

  /* U4: config parsing + size resolution. */
  {
    struct zram_config cfg; zram_config_defaults(&cfg);
    CHECK(cfg.size_bytes == 0 && cfg.algo == ZALGO_LZ4, "defaults off/lz4");
    uint64_t v = 0;
    CHECK(zram_parse_size("32M", 0, &v, NULL, NULL) && v == (32ull<<20), "32M parses");
    CHECK(zram_parse_size("134217728", 0, &v, NULL, NULL) && v == 134217728ull, "bare bytes parse");
    CHECK(zram_parse_size("999", 0, &v, NULL, NULL) && v == 999, "unaligned size kept");
    CHECK(zram_parse_size("20%", 512ull<<20, &v, NULL, NULL) && v == ((512ull<<20)*20/100), "20% of RAM");
    CHECK(zram_parse_size("90%", 512ull<<20, &v, NULL, NULL) && v == ((512ull<<20)*25/100), ">25% clamps to 25%");
    CHECK(zram_parse_size("0%", 512ull<<20, &v, NULL, NULL) && v == 0, "0% disables");
    v = 777;
    CHECK(!zram_parse_size("99999999999999999999999999", 0, &v, NULL, NULL) && v == 777,
          "decimal overflow rejected without output change");
    CHECK(!zram_parse_size("18446744073709551615G", 0, &v, NULL, NULL) && v == 777,
          "suffix multiplication overflow rejected");
    CHECK(zram_parse_size("999999999", 0, &v, NULL, NULL) &&
          zram_round_up_page(v) == ((v + 4095) & ~4095ull),
          "round-up uses shared page helper");
    CHECK(zram_round_up_page(0) == 0, "round-up zero");
    CHECK(zram_round_up_page(4096) == 4096, "round-up exact page");
    CHECK(zram_round_up_page(UINT64_MAX) == 0, "round-up overflow rejected");
    struct zram_config c2; zram_config_defaults(&c2);
    CHECK(zram_config_parse_line(&c2, "zram_algo=zlib\n", NULL, NULL) && c2.algo == ZALGO_ZLIB, "algo parse");
    CHECK(zram_config_parse_line(&c2, "# comment\n", NULL, NULL), "comment consumed");
    CHECK(zram_config_parse_line(&c2, "bogus_key=1\n", NULL, NULL) == 0, "unknown key rejected (warn path)");
    CHECK(zram_config_parse_line(&c2, "zram_min_saving=99999\n", NULL, NULL) && c2.min_saving == 4095, "min_saving clamps");
    CHECK(zram_config_parse_line(&c2, "garbage line no equals\n", NULL, NULL) == 0, "malformed line rejected");
  }

  /* CRC sanity. */
  CHECK(zram_crc32((const unsigned char *)"", 0) == 0, "crc empty");
  CHECK(zram_crc32((const unsigned char *)"123456789", 9) == 0xcbf43926u, "crc known vector");

  printf("zram_unit: %d checks, %d failures\n", checks, failures);
  printf("%s\n", failures ? "FAIL" : "PASS");
  return failures != 0;
}
