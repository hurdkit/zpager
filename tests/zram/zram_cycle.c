/* Cycle canary: repeatedly fill -> evict (hog) -> verify -> refill
 * with a new generation pattern -> evict -> verify.  Unlike the
 * write-once oracle, every round re-faults pages through the pager,
 * rewrites them (publish over tier/disk/precious state), and forces
 * the previous generation through every read path again.  A stale
 * or foreign page supplied by the pager shows up as a CRC mismatch
 * here long before it hits a long-lived daemon. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/mman.h>

#include "page_pattern.h"

#define PAGE ZRAM_TEST_PAGE

static unsigned char *hog_mem;
static size_t hog_bytes;

static void hog(void)
{
  for (size_t off = 0; off < hog_bytes; off += PAGE)
    hog_mem[off] = (unsigned char) (off >> 12);
  sleep(1);
  for (size_t off = 0; off < hog_bytes; off += PAGE)
    hog_mem[off] ^= 0xff;
  sleep(1);
}

int main(int argc, char **argv)
{
  unsigned total_mb = argc > 1 ? (unsigned) atoi(argv[1]) : 48;
  unsigned rounds = argc > 2 ? (unsigned) atoi(argv[2]) : 6;
  unsigned npages = (total_mb * 1024 * 1024) / PAGE;

  unsigned char *mem = mmap(NULL, (size_t) npages * PAGE,
                            PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mem == MAP_FAILED) { perror("mmap"); return 2; }
  hog_bytes = (size_t) total_mb * 1024 * 1024;
  hog_mem = mmap(NULL, hog_bytes, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (hog_mem == MAP_FAILED) { perror("hog mmap"); return 2; }

  unsigned total_bad = 0;
  for (unsigned gen = 1; gen <= rounds; gen++)
    {
      printf("cycle gen=%u fill...\n", gen); fflush(stdout);
      for (unsigned i = 0; i < npages; i++)
        zram_test_fill_page(mem + (size_t) i * PAGE, i, gen);
      hog();
      printf("cycle gen=%u verify...\n", gen); fflush(stdout);
      unsigned bad = 0;
      for (unsigned i = 0; i < npages; i++)
        if (!zram_test_verify_page(mem + (size_t) i * PAGE, i, gen))
          {
            bad++;
            if (bad <= 3)
              {
                struct zram_test_page_hdr *h =
                  (struct zram_test_page_hdr *) (mem + (size_t) i * PAGE);
                printf("  BAD page %u magic=%x idx=%u gen=%u\n",
                       i, h->magic, h->idx, h->gen);
              }
          }
      printf("CYCLE gen=%u bad=%u %s\n", gen, bad, bad ? "FAIL" : "PASS");
      fflush(stdout);
      total_bad += bad;
      if (bad)
        break;
    }
  printf("CYCLE-DONE total_bad=%u %s\n", total_bad,
         total_bad ? "FAIL" : "PASS");
  return total_bad != 0;
}
