/* Stats probe: call default_pager_zram_info on the running pager and
 * check the Phase-2 counters are coherent.  Tier state 0 (off) is a
 * valid answer for a tier-off pager; the probe only asserts shape:
 * 12 counters, arena accounting consistent, compressed <= original
 * when anything was stored.  Run in-guest after pressure. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <hurd.h>
#include <hurd/paths.h>
#include <mach.h>

#include "../../defpager/zram.h"
#include "../../build/mig/default_pager_U.h"

int main(void)
{
  mach_port_t pager = MACH_PORT_NULL;
  mach_port_t host = MACH_PORT_NULL;
  error_t err = get_privileged_ports(&host, NULL);
  if (err == 0)
    {
      err = vm_set_default_memory_manager(host, &pager);
      mach_port_deallocate(mach_task_self(), host);
    }
  if (err != 0 || pager == MACH_PORT_NULL)
    {
      /* vmstat's fallback: unprivileged lookup of the servers file. */
      pager = file_name_lookup(_SERVERS_DEFPAGER, O_READ, 0);
      if (pager == MACH_PORT_NULL)
        {
          printf("probe: cannot obtain default pager port: %s\n",
                 strerror(errno));
          return 2;
        }
    }

  /* CountInOut contract: the stub copies the reply into our buffer,
   * so supply real storage (passing NULL faults in the stub). */
  vm_size_t storage[64];
  vm_size_array_t counters = storage;
  mach_msg_type_number_t count = 64;
  kern_return_t kr = default_pager_zram_info(pager, &counters, &count);
  if (kr != KERN_SUCCESS)
    {
      printf("probe: zram_info rpc failed: %d\n", kr);
      return 1;
    }
  printf("probe: count=%u\n", count);
  unsigned fails = 0;
  if (count != ZSTAT_NSTATS)
    {
      printf("FAIL count %u != %d\n", count, ZSTAT_NSTATS);
      fails++;
    }
  static const char *names[ZSTAT_NSTATS] = {
    "orig_bytes", "compr_bytes", "arena_used", "arena_max",
    "same_pages", "incompressible", "spilled", "decompress_errors",
    "map_bytes", "tier_array_bytes", "spill_errors", "tier_state"
  };
  for (unsigned i = 0; i < count && i < ZSTAT_NSTATS; i++)
    printf("  %-18s %llu\n", names[i],
           (unsigned long long) counters[i]);
  if (count == ZSTAT_NSTATS)
    {
      unsigned long long state = counters[ZSTAT_TIER_STATE];
      if (state > 2)
        {
          printf("FAIL tier_state %llu > 2\n", state);
          fails++;
        }
      if (counters[ZSTAT_ARENA_USED] > counters[ZSTAT_ARENA_MAX] &&
          counters[ZSTAT_ARENA_MAX] != 0)
        {
          printf("FAIL arena_used > arena_max\n");
          fails++;
        }
      if (counters[ZSTAT_COMPR_BYTES] > counters[ZSTAT_ORIG_BYTES] &&
          counters[ZSTAT_ORIG_BYTES] != 0)
        {
          printf("FAIL compr > orig\n");
          fails++;
        }
      if (state == 2 && counters[ZSTAT_ARENA_MAX] == 0 &&
          counters[ZSTAT_ORIG_BYTES] == 0)
        printf("note: tier on but no stores observed yet\n");
    }
  printf("probe: %s\n", fails ? "FAIL" : "PASS");
  return fails != 0;
}
