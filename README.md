# zpager: a compressed RAM tier for GNU/Hurd mach-defpager

An out-of-tree compressed-RAM tier (zpager) inside the userspace
default pager, in the spirit of Linux zram/zswap: pages the kernel
returns dirty or precious are kept compressed in a bounded wired
arena in front of the disk paging partitions, so memory pressure is
absorbed by RAM instead of swap. Disk remains the backstop — every
tier failure (arena full,
codec unavailable, map pool exhausted) degrades that page to today's
disk path, and page-out never fails because the tier is full. The tier
is volatile by design: it lives in the pager, and pager death is system
death exactly as before.

This repo vendors a copy of `mach-defpager` (from the pinned Hurd tree
this workspace builds against) plus zlib and LZ4 sources, and adds the
tier in two new files. Stock behavior with the tier off (`zram_size=0`,
the default) is intended to be byte-identical to upstream, including
upstream's quirks.

Naming: **zpager** is the project name (a compressed tier *inside*
the existing pager, not a standalone pager or block device).
`zram_*` identifiers, the `zram_size`/`zram_algo` config keys, file
names, and the `default_pager_zram_info` RPC keep their established
names; they describe the mechanism, not the project.

## Layout

- `defpager/` — vendored `mach-defpager` sources with tier hooks.
  All new logic is in `defpager/zram_core.c` (host-testable arena,
  codecs, config), `defpager/zram_mach.c` (pager glue, transitions,
  spill), and `defpager/zram.h`; changes to stock files are call sites
  and lifecycle hooks only.
- `zlib/`, `lz4/` — vendored codec sources (no `-lz` link dependency;
  the cross sysroot has no libz).
- `tests/zram/` — host unit tests (`zram_unit.c`, production `zram_core.c`
  compiled with host gcc), in-guest pressure oracle (`zram_pressure.c`),
  rewrite-cycle canary (`zram_cycle.c`), stats probe (`zram_probe.c`).
- `scripts/zram_test.sh` — end-to-end in-guest validation.
- `stuff/zram_plan.md` — the design plan this implements.

## How it works

Per paging object, a tier map (always two-level: top array + 64-entry
blocks from a pre-touched pool) sits beside the stock block map.
Entry states:

- `ZNONE` — absent from the tier (never written, or freed).
- `ZSAME` — kernel returned a uniform page: store the fill byte, no
  arena, no disk, no codec.
- `ZCOMP` — compressed blob in an arena slot (7 size classes, 48-byte
  slot header with full-page CRC32; the map entry carries a 16-bit
  triage tag). Reads validate bounds/magic/owner/CRC before and after
  decompression and never supply an arena pointer to the kernel.
- `ZDRAW` — uncompressed page on disk (today's path), possibly marked
  incompressible after a failed shrink so it is not recompressed on
  every eviction.

The dual-array invariant — *acceptable tier state ⇔ NO_BLOCK in the
block map* — is maintained by a single transition function
(`zram_transition_locked`): every publish, disk fallback, precious
release, spill flip, and truncate retire goes through it, so disk
slots and tier slots can never disagree about which copy is
authoritative. A spill thread moves cold compressed pages to disk
(LRU victim, rate-limited token bucket, object pinned by send right +
writer count) and publishes them as `ZDRAW` atomically with the disk
slot install.

All arena/map/codec memory is `vm_allocate`d and touched at startup,
before the server loop and before wiring: a pager worker thread that
touched a fresh page would fault back into this same pager. Lazy
allocation on the fault path therefore never happens; exhaustion
degrades pages to disk.

Clean kernel-retained copies of external objects (double-paged pages)
are stored marked *evict-first*: the kernel may still hold the
authoritative copy, so spill reclaims those slots first.

## Build

Against the hurdkit cross toolchain:

```sh
make CC=$HOME/opt/x86_64-gnu/bin/x86_64-gnu-gcc \
     CPATH=$HOME/opt/x86_64-gnu/include
# -> build/mach-defpager
```

`HURD_PREFIX` (default `~/opt/x86_64-gnu`) and `HURD_SRC` (default
`../hurdkit/3p/hurd`) locate headers, MIG, and the stock `.defs` files;
MIG servers are generated from the vendored defs so routine ids stay
consistent between client and server.

Host unit tests (production `zram_core.c`, host gcc; must not include
Mach headers):

```sh
make -C tests/zram unit    # 180 checks
```

## Install

Stage the binary over the system pager and write the config, then
reboot (the pager autostarts at swapon/tmpfs; a running pager is not
restarted by replacing the file):

```sh
cp build/mach-defpager /hurd/mach-defpager
printf 'zram_size=20%%\nzram_algo=lz4\n' > /etc/mach-defpager.conf
reboot
```

Rollback is `zram_size=0` in the config plus reboot, or restoring the
stock binary plus reboot.

## Configuration

`/etc/mach-defpager.conf` (`key=value` lines, `#` comments), overridden
by `--key=value` flags at manual start. Malformed lines warn and are
skipped; config problems never prevent pager startup. Arena size is
init-only (restart to change).

| Key | Default | Meaning |
|---|---|---|
| `zram_size` | `0` (off) | Arena bytes: bare bytes or `K`/`M`/`G` suffix (1024-based), or `N%` of RAM clamped to 25%. `0`/`0%` disables. |
| `zram_algo` | `lz4` | `lz4`, `zlib` (raw deflate level 1), or `none` (ZSAME + disk only). |
| `zram_min_saving` | 64 | Store only if compressed length ≤ page − this. |
| `zram_accept_watermark` | 90 | Percent; stop accepting new compressed pages at/over, wake spill. |
| `zram_spill_rate` | 100 | Spill victims/sec token refill. |
| `zram_spill_burst` | 200 | Spill token bucket capacity. `0` disables spill entirely. |

Tuning guidance: if your workload's compression ratio is below ~1.3,
the tier buys little and its wired arena costs RAM — leave it off.
Start at 20-25% of RAM for compressible anonymous pressure; watch
`swap free` in `vmstat` and the stats below.

## Observability

`vmstat` swap accounting already reflects tier savings (`pager_allocated`
counts compressed lengths, `pager_pages` enumerates tier pages).
The new `default_pager_zram_info` RPC (see `tests/zram/zram_probe.c`)
returns 12 counters; index names are normative in `defpager/zram.h`:

| Index | Counter |
|---|---|
| 0 | original bytes stored |
| 1 | compressed bytes stored |
| 2 | arena bytes in use |
| 3 | arena high-water |
| 4 | uniform (ZSAME) pages |
| 5 | incompressible pages (sent to disk) |
| 6 | spilled pages |
| 7 | decompress/CRC errors |
| 8 | block-map bytes (0: stock malloc map, untracked) |
| 9 | tier-array bytes (map-pool committed footprint) |
| 10 | spill errors |
| 11 | tier state: 0 off, 1 degraded, 2 on |

## Testing

```sh
make zram-test     # full in-guest run: boots a throwaway hurdkit
                   # overlay, installs this pager, runs the pressure
                   # matrix + cycle canary + probe, scans the serial
                   # log for essential-pager deaths. Env knobs:
                   # SIZE=32M ALGO=lz4 RAM_MB=512 SSH_PORT=2026 MODE=full
```

(`make zram-test` is the historical target name; the script is
`scripts/zram_test.sh` and the test programs are `zram_pressure`,
`zram_cycle`, and `zram_probe`.)

The cycle canary (`zram_cycle`) is the key regression test: it fills,
evicts, verifies, then *refills with a new generation* and verifies
again — catching stale-generation supplies that write-once oracles
miss. Keep it green.

## Limitations

- No proactive harvesting: pages enter the tier only when the kernel
  returns them (page-out / precious read).
- Spill victim choice is LRU-by-store-time, preferring evict-first
  entries within a bounded tail walk (16 candidates).
- `map_bytes` reports 0 (stock block map is malloc'd, untracked);
  `tier_array_bytes` reports the map-pool committed footprint.
- Tier size is init-only and capped at 25% of RAM.
- One arena, no per-object accounting or limits.

## hurdkit integration notes

This repo deliberately does not patch `3p/hurd/mach-defpager`. Two
integration options, in order of preference:

1. **Standalone overlay staging (virtio pattern):** hurdkit builds
   this repo like the virtio drivers (`CC`/`CPATH`/`LIBS` passed by the
   toolchain) and stages `build/mach-defpager` over `/hurd/mach-defpager`
   in the guest overlay, with `/etc/mach-defpager.conf` written by the
   same overlay step. No hurdkit source changes; rollback is removing
   the staged binary (stock pager from the base image returns).

2. **In-tree build:** add `mach-defpager` to both `HURD_SERVERS_SUBDIRS`
   lists (top `Makefile` and `toolchain/Makefile`) with the vendored
   codec objects in `SRCS`, generated MIG from the local defs, and the
   toolchain link gate relaxed for this server (`-lpthread
   -lshouldbeinlibc -lihash -lhurduser -lmachuser`, no `-lz`). This
   makes the tier part of the base image; `zram_size=0` remains the
   default so stock behavior is unchanged until configured.

Note on routine ids: `default_pager_zram_info` is appended at the end
of the vendored defs (id 2285/2286 depending on arch's deprecated-storage
slot). Client and server must be generated from the same defs — the
probe does this, and any in-tree client must too. Existing routines
keep their ids, so unmodified `swapon` keeps working against a tier
pager and vice versa.
