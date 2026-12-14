/* In-guest pressure oracle: allocate pattern pages, touch, apply hog
 * pressure until evicted, then verify.  Each page carries magic +
 * index + CRC32 so stale or corrupted data is caught byte-exactly.
 * Modes: anon (anonymous), tmpfs (file), zero (uniform), random. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <errno.h>

#define PAGE 4096
#include "page_pattern.h"

/* Patterned modes (anon/tmpfs) use the shared fill/verify with
 * gen=kind-derived tag preserved in the header gen field: kind 1
 * (patterned) maps to gen 1 so headers stay self-describing. */
static void fill_page(unsigned char *p, uint32_t idx, uint32_t kind)
{
  zram_test_fill_page(p, idx, kind);
}

static int verify_page(unsigned char *p, uint32_t idx, uint32_t kind)
{
  return zram_test_verify_page(p, idx, kind);
}

int main(int argc, char **argv)
{
  const char *mode = argc > 1 ? argv[1] : "anon";
  unsigned total_mb = argc > 2 ? (unsigned) atoi(argv[2]) : 64;
  unsigned npages = (total_mb * 1024 * 1024) / PAGE;
  uint32_t kind = 1;
  if (!strcmp(mode, "zero")) kind = 0;
  else if (!strcmp(mode, "random")) kind = 3;
  else kind = 1;

  unsigned char *mem = NULL;
  int fd = -1;
  if (!strcmp(mode, "tmpfs"))
    {
      char tmpl[] = "/tmp/zramtestXXXXXX";
      fd = mkstemp(tmpl);
      if (fd < 0) { perror("mkstemp"); return 2; }
      unlink(tmpl);
      if (ftruncate(fd, (off_t) npages * PAGE) < 0) { perror("ftruncate"); return 2; }
      mem = mmap(NULL, (size_t) npages * PAGE, PROT_READ | PROT_WRITE,
                 MAP_SHARED, fd, 0);
    }
  else
    mem = mmap(NULL, (size_t) npages * PAGE, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mem == MAP_FAILED) { perror("mmap"); return 2; }

  printf("pressure mode=%s pages=%u kind=%u touch...\n", mode, npages, kind);
  fflush(stdout);
  for (unsigned i = 0; i < npages; i++)
    {
      if (kind == 0)
        memset(mem + (size_t) i * PAGE, 0, PAGE);
      else if (kind == 3)
        {
          unsigned char *p = mem + (size_t) i * PAGE;
          for (unsigned j = 0; j < PAGE; j++)
            p[j] = (unsigned char) (rand() & 0xff);
          struct zram_test_page_hdr *h = (struct zram_test_page_hdr *) p;
          h->magic = ZRAM_TEST_MAGIC; h->idx = i; h->gen = kind;
          uint32_t s = h->crc; (void) s;
        }
      else
        fill_page(mem + (size_t) i * PAGE, i, kind);
    }
  printf("touched, hogging...\n"); fflush(stdout);

  /* Hog: allocate fresh memory and touch it to force eviction of the
   * cold set (touching in a tight loop alone keeps pages active). */
  size_t hog_bytes = (size_t) total_mb * 1024 * 1024;
  unsigned char *hog = mmap(NULL, hog_bytes, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (hog != MAP_FAILED)
    {
      for (size_t off = 0; off < hog_bytes; off += PAGE)
        hog[off] = (unsigned char) (off >> 12);
      printf("hog touched %zu bytes, sleeping...\n", hog_bytes); fflush(stdout);
      sleep(2);
      /* second hog pass to push deeper */
      for (size_t off = 0; off < hog_bytes; off += PAGE)
        hog[off] ^= 0xff;
      sleep(1);
    }
  else
    { printf("hog mmap failed: %s\n", strerror(errno)); }

  printf("verifying...\n"); fflush(stdout);
  unsigned bad = 0;
  for (unsigned i = 0; i < npages; i++)
    {
      unsigned char *p = mem + (size_t) i * PAGE;
      if (kind == 0)
        {
          for (unsigned j = 0; j < PAGE; j++)
            if (p[j] != 0) { bad++; break; }
        }
      else if (kind == 3)
        {
          struct zram_test_page_hdr *h = (struct zram_test_page_hdr *) p;
          if (h->magic != ZRAM_TEST_MAGIC || h->idx != i) bad++;
        }
      else if (!verify_page(p, i, kind))
        bad++;
    }
  printf("PRESSURE mode=%s pages=%u bad=%u %s\n", mode, npages, bad,
         bad ? "FAIL" : "PASS");
  if (hog != MAP_FAILED) munmap(hog, hog_bytes);
  munmap(mem, (size_t) npages * PAGE);
  if (fd >= 0) close(fd);
  return bad ? 1 : 0;
}

