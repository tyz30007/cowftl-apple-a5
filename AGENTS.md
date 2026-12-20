# AGENTS.md — Engineering & Safety Playbook for `cowftl` (Apple A5 / P105AP)

Read this file completely before editing any kernel source, FTL code, boot script, or patch in this repository.

## 1. Target Hardware & Invariants

- **SoC:** Apple S5L8942X (A5, dual-core ARMv7 Cortex-A9 @ `500/1000 MHz`, `CONFIG_HIGHMEM` / 32-bit `phys_addr_t`).
- **RAM:** `477 MiB` usable + `256 MiB` zram swap (`swappiness=100`, `page-cluster=0`). Keep kernel allocations lean and never hold large contiguous buffers without freeing on error paths.
- **Storage:** Dual-bus H2FMI PPN SLC NAND (`apple-nand-raw` MTD partition for `cowftl0`; separate MTD partition for UBIFS `/`).
- **Boot Flow:** Pico checkm8/iBoot boots `/boot/zImage` synced into reserved SLC `/dev/mtd2` via `/usr/local/bin/update-boot-slot`.

## 2. Non-Negotiable Safety Rules

1. **NEVER erase, write, or attach `cowftl` to UBIFS or bootloader MTD partitions (`/dev/mtd0`, `/dev/mtd1`, `/dev/mtd2`).** `cowftl` ONLY targets the dedicated `apple-nand-raw` MTD partition.
2. **NEVER deploy a new `zImage` without ALSO:**
   - Running `/usr/local/bin/update-boot-slot` on the device (or the next cold boot silently runs the old kernel!).
   - Rebuilding `cowftl.ko` against the exact new kernel build tree AND writing `uname -v` into `/lib/modules/<krel>/extra/cowftl.kernel`.
3. **ALWAYS run integrity verification after any FTL/I/O change:**
   - Host unit tests: `make test`
   - On-device live check: `cat /sys/kernel/debug/cowftl/check` must report `tree ok (0), <N> keys; counts ok (0)`.
4. **Hot-library bind mounts must stay fail-safe:**
   - `ipad/cowftl-boot` verifies exact byte-size match between `/mnt/cowftl/hotlibs/<lib>` and `/usr/lib/<lib>` before bind-mounting read-only (`mount -o bind,ro`), so an `apk upgrade` on `/` never loads a mismatched `.so`.
5. **Never rely on unguarded edits in `ftl_blk.c`, and never reuse pre-commit PPAs across `ftl_commit()`:**
   - `mutex_lock(&dev->ftl->lock);` appears multiple times in `ftl_blk.c`. Always include unique surrounding context when patching so locks are never accidentally double-locked or dropped.
   - `ftl_commit()` calls `ftl_evacuate_log_data()`, moving inline log-resident sectors to new data-block PPAs. Any caller (such as `ftl_trim()`) that caches `cur = ftl->l2p[lba]` or `e->ppa` MUST re-lookup `cur` after `ftl_commit()` before calling `ftl_map_update_known()`.

## 3. Architecture Map

| File | Responsibility |
|---|---|
| `ftl_core.h` | On-disk & in-memory structs (`FTL_CST_USER`, extents, superblock, B-tree node layouts) |
| `ftl_btree.c` | Copy-on-write B-tree search, split, merge, and `check` verifier |
| `ftl_delta.c` | Write-ahead memdelta buffer and checkpoint flush |
| `ftl_meta.c` | Block allocation, wear-leveling, GC, superblock commit, attach/replay |
| `ftl_io.c` | Twin-bus 4-page batch NAND I/O (`apple_mtd_read_batch` / `apple_mtd_prog_batch`), scatter-gather reads, parallel LZ4 decode |
| `ftl_blk.c` | Linux `blk-mq` block device (`/dev/cowftl0`), bio coalescing, debugfs hooks |
| `ftl_sim.c` / `ftl_simmtd.c` | Host userspace NAND simulator for deterministic unit & power-loss testing |
| `patches/0001-*.patch` | `apple_mtd.c` + `apple_mtd.h` twin-bus batch I/O exports |
| `patches/0002-*.patch` | `irq-apple-aic1.c` (`wmb()` EOI, `.irq_set_affinity`) + `i2c-s5l8940x.c` APB flush |
| `patches/0003-*.patch` | `p105-stage2` early `cowftl-boot`, governor, UBIFS `no_chk_data_crc`, deferred `fbkeyboard` |

## 4. Coding & Kernel Conventions

- **ARMv7 32-bit / HIGHMEM:** Use `kmap_local_page()` / `kunmap_local()` for bio pages (never assume lowmem linear mapping). Use `div_u64()` / `do_div()` for 64-bit division so `__aeabi_uldivmod` link errors never occur.
- **Concurrency & Locking:** Never sleep while holding spinlocks; perform NAND I/O and LZ4 work outside IRQ-disabled sections. Keep twin-bus batch calls bounded to `<= 4` pages per H2FMI transfer batch.
- **POSIX Shell (`ipad/*`, `tools/*.sh`):** Target device runs **BusyBox `ash`**, NOT GNU `bash`.
  - Always validate shell scripts with `/bin/sh -n <script>`.
  - Avoid bashisms (`[[`, arrays, `local` quirks, `scp` without `-O` against Dropbear).
  - Use `scp -O` (legacy protocol) when copying files to Dropbear SSH on the device.
- **OOM Protection on `477 MiB` RAM:** Launch user-facing apps at `oom_score_adj >= 200` so the kernel OOM killer never reaps the compositor or storage/session daemons first.

## 5. Verification Checklist Before Committing

1. `make test` passes 100% cleanly on the host under ASan + UBSan + LSan (0 failures, 0 warnings, 0 leaks).
2. Kernel module compiles with zero new warnings for `ARCH=arm`.
3. Every modified shell script passes `/bin/sh -n`.
4. After live deploy + cold reboot on P105AP:
   - `cat /sys/kernel/debug/cowftl/check` → `tree ok (0), ...; counts ok (0)`
   - `grep cowftl /proc/mounts` confirms `/mnt/cowftl`, `/home/browser`, `/var/lib/p105-prefetch`, and hotlibs
   - `free -m` confirms zero runaway slab/RSS leaks
   - `/tmp/cowftl-boot.log` shows clean attach and `0` scrub/bad blocks
