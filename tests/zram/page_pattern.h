/* Shared page-pattern helpers for the in-guest oracles
 * (zram_pressure.c, zram_cycle.c).  One definition so the two tests
 * cannot drift into checking different byte layouts.  Header carries
 * magic + index + generation tag; CRC32 covers the page with the CRC
 * field zeroed, so fill/verify are exact inverses. */
#ifndef ZRAM_PAGE_PATTERN_H
#define ZRAM_PAGE_PATTERN_H

#include <stdint.h>
#include <string.h>

#define ZRAM_TEST_PAGE 4096
#define ZRAM_TEST_MAGIC 0x5a52414du

struct zram_test_page_hdr {
  uint32_t magic;
  uint32_t idx;
  uint32_t gen;
  uint32_t crc;
};

static inline uint32_t
zram_test_crc32(const unsigned char *d, unsigned n)
{
  uint32_t c = 0xffffffffu;
  for (unsigned i = 0; i < n; i++)
    {
      c ^= d[i];
      for (int k = 0; k < 8; k++)
        c = (c & 1) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
    }
  return c ^ 0xffffffffu;
}

static inline void
zram_test_fill_page(unsigned char *p, uint32_t idx, uint32_t gen)
{
  struct zram_test_page_hdr *h = (struct zram_test_page_hdr *) p;
  h->magic = ZRAM_TEST_MAGIC;
  h->idx = idx;
  h->gen = gen;
  h->crc = 0;
  for (unsigned i = sizeof *h; i < ZRAM_TEST_PAGE; i++)
    p[i] = (unsigned char) (idx * 31 + i * 7 + gen * 101);
  h->crc = zram_test_crc32(p, ZRAM_TEST_PAGE);
}

static inline int
zram_test_verify_page(unsigned char *p, uint32_t idx, uint32_t gen)
{
  struct zram_test_page_hdr *h = (struct zram_test_page_hdr *) p;
  if (h->magic != ZRAM_TEST_MAGIC || h->idx != idx || h->gen != gen)
    return 0;
  uint32_t want = h->crc;
  h->crc = 0;
  uint32_t got = zram_test_crc32(p, ZRAM_TEST_PAGE);
  h->crc = want;
  return got == want;
}

#endif /* ZRAM_PAGE_PATTERN_H */
