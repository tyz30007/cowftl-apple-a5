<p align="center">
  <img src="assets/CowFTL.png" alt="CowFTL Project Mascot" width="280">
</p>

# cowftl — Copy-on-Write Flash Translation Layer for the Apple A5 (iPad mini 1)

`cowftl` is an out-of-tree Linux kernel module (`cowftl.ko`) that turns raw NAND into a block device. It targets the **Apple A5 (S5L8942X / P105AP, iPad mini 1)** H2FMI PPN NAND under Cascadia Linux.
- It runs only on a dedicated raw MTD partition (`apple-nand-raw`), beside the UBIFS root, and exports `/dev/cowftl0`.
- It refuses the UBI and boot-slot partitions by name, and it won't format over a block that starts with a UBI header.

The repository also carries the companion kernel patches and the runtime tuning used on the author's iPad.

> **Status: experimental.** Read [Status and known limitations](#status-and-known-limitations) before you put anything on it that you can't replace.

## What's in it

- **Copy-on-write B-tree FTL** (`ftl_btree.c`, `ftl_meta.c`, `ftl_delta.c`). Recent mappings go to a delta log and are merged into a copy-on-write B-tree in sorted batches, with a ping-pong superblock. It is designed so that a power cut loses nothing that was flushed. For a live consistency check, read `/sys/kernel/debug/cowftl/check`.
- **Batched NAND I/O** (`patches/0001-apple-mtd-twin-bus-batch-io.patch`). The patch adds `apple_mtd_read_batch()` and `apple_mtd_prog_batch()` so that cowftl can issue 4-page batches. With `dualbus=1`, cowftl pairs blocks to spread a batch over the controller's two buses. Built against a kernel without the patch, cowftl falls back to page-at-a-time I/O.
- **Compression and parallel decode** (`ftl_io.c`, `ftl_blk.c`):
  - compressible sectors are packed with LZ4, through a small codec cascade (constant, zero-trimmed, LZ4, raw);
  - write bios are coalesced;
  - for reads of 16 or more sectors, LZ4 decode is split across both Cortex-A9 cores.
- **Kernel fixes** (`patches/0002-aic1-irq-eoi-affinity-and-i2c-flush.patch`):
  - adds a `wmb()` in `aic1_irq_eoi()`;
  - adds `.irq_set_affinity` to `aic1_chip`;
  - removes dead CPU0 `0x2004` reads and the boot-time `mdelay(50)`;
  - flushes posted APB writes in `i2c-s5l8940x`.
- **Device runtime** (`ipad/`, `tools/`, `patches/0003-p105-stage2-cowftl-and-tuning.patch`):
  - the `cowftl-boot` hook;
  - `ondemand` governor tuning (`io_is_busy=1`) and zram/VM sysctls;
  - `fq` + BBR networking;
  - `p105-prefetchd`, which pre-warms the page cache for common apps;
  - `p105-oomguard`.

---

## Measurements

All measurements are from one iPad mini 1 (S5L8942X, 2× Cortex-A9 at 1 GHz, kernel 6.12).
- "Cold" means the page cache, the slab caches and apple_mtd's read cache were emptied first (`fsbench cold`, `tests/fsbench.c`).
- The UBIFS root was mounted `compr=lzo,chk_data_crc,noatime`.

### cowftl against the UBIFS root

**17 Dec 2026: format v3, before batched I/O.** Both file systems ran in the same session, alternating which went first, with 5 repetitions. Tools: `tests/ipad-fsbench.sh` and `tests/ipad-appstart.sh`.

| | UBIFS root | ext4 on cowftl |
|---|---|---|
| cold app start (`waybar --version`, 99 libraries) | 1.67 s | 2.09 s |
| new 4 KiB file + fsync, median | 3.74 ms | 6.01 ms |
| 4 KiB append + fdatasync, median | 3.68 ms | 5.78 ms |
| cold read, 16 MiB that doesn't compress | 8.8 MiB/s | 9.2 MiB/s |
| cold read of 107 library files | 5.25 s | 6.25 s |

**19 Dec 2026: with batched I/O and the format v4–v6 features.** Same session, one run each. The cowftl copies were byte-identical to the UBIFS originals.

| | UBIFS root | ext4 on cowftl |
|---|---|---|
| cold full read, `libwebkit2gtk` (76 MiB) | 16.0 MiB/s | 25.0 MiB/s |
| cold full read, `libjavascriptcoregtk` (13.5 MiB) | 16.5 MiB/s | 26.3 MiB/s |
| cold full read, `libgallium` (17 MiB) | 25.0 MiB/s | 30.7 MiB/s |
| cold full read, `libgtk-3` (6.5 MiB) | 18.9 MiB/s | 19.1 MiB/s |
| cold launch: `foot` / `fuzzel` / `pcmanfm` | 147 / 275 / 361 ms | 146 / 276 / 392 ms |
| cold launch: `badwolf` (WebKit2GTK) | 1943 ms | 1920 ms |

The faster whole-file reads did not make cold launches faster. A launch faults in scattered pages of its libraries; it doesn't read them whole.

### Other results

- **cowftl alone, 19 Dec** (16 MiB `libgallium`, write + fsync, then a read; one run, no UBIFS run that session):
  - first pass: 14.3 MiB/s write, 25.8 MiB/s read;
  - second pass, with blocks already pre-erased: 16.8 MiB/s write, 31.0 MiB/s read.
- **Page-cache pre-warm** (`p105-prefetchd --warm`, 19 Dec). After the pre-warm, launches took:
  - `foot` 48 ms;
  - `fuzzel` 69 ms;
  - `pcmanfm` 99 ms;
  - `badwolf` 1375 ms.

  This gain comes from the page cache, not from where the files are stored: on 17 Dec, warm starts took the same time on both file systems (0.24 s).
- **AIC1 spurious `Err` interrupts at idle, per 5 s** (19–20 Dec, short idle samples): +41 to +52 before patch 0002, +1 after.
- **Boot attach of the 171 MiB volume:**
  - 0.74 s on 20 Dec (30,968 keys);
  - 0.88 s on 21 Dec (9,707 log entries replayed);
  - 0.53 s on 22 Dec after a clean detach at power-off (0 replayed; see `cowftl-guard` below).

> **Correction (22 Dec 2026).** Earlier versions of this README and of `assets/cowftl-benchmarks.svg` showed a 2.02× read gain, a 2.05× write gain and 3–4× "cold launch" gains. They were wrong for two reasons:
> - The read and write "before" figures came from an 18 Dec benchmark, and the "after" figures from a different run on 19 Dec.
> - The "after" launch times were measured after the page cache had been pre-warmed, so they weren't cold launches.
>
> The chart has been removed, and the tables above replace it.

---

## Status and known limitations

- **Format v6, experimental.** cowftl mounts v2–v6 volumes. It rewrites the superblock as v6 at the first commit, after which older modules refuse the volume.
- **Testing.**
  - `make test` runs 47 host tests, with 0 failures (ASan + UBSan, about 10 minutes), including `v6_batch_space` and `make fuzz` (`tests/fuzz_batch.c`).
  - The tests include crash sweeps that cut power at every NAND operation of the v2/v3 workloads (1,488–2,924 cut points), plus shorter sweeps for the v4–v6 features (48, 51 and 65 cut points).
  - Real power cuts on the iPad were run on formats v1 and v2 only. v3 had 20 power cuts under ext4 in KVM.
  - **v4–v6 have had no real or KVM power-cut testing.**
  - The lock-free read path (`mvcc`) and the parallel `morsel` jobs exist only in the kernel module and have no concurrency test.
- **Lost-writes bug in early v6 (fixed 23 Dec 2026).**
  - Earlier v6 commits could fail batched raw-data writes with `ENOSPC` once every flash block had been written (because `ftl_user_space_sid()` checked for 1 page free instead of the full 4-page batch), and `ftl_blk.c` unconditionally wrote `BLK_STS_OK` into `bio->bi_status` on chained split bios, silently hiding those write errors until ext4 went read-only.
  - Fixed in `ftl_io.c` (reserve space for the full staged batch) and `ftl_blk.c` (`cowftl_end_bio()` never overwrites an existing error status). Verified with `v6_batch_space`, the `batch-no-room` mutant, `make fuzz`, and multi-writer ext4 runs in KVM (`tests/vm-writers.sh`: 1,733 and 1,457 files, 0 wrong; the unfixed code lost writes and forced ext4 read-only). Sustained write bursts have been tested in KVM only, not on live iPad NAND.
- **Checksums.**
  - With `fast_cksum=1` (the default), log pages and compressed pages carry a 2-word additive checksum instead of CRC32.
  - Uncompressed data pages carry no checksum.
  - If you run `apple_ppn.read_if_ctrl` tighter than stock, a bus-capture error on those pages goes undetected.
- **Patches.**
  - Regenerated on 22 Dec 2026 with `git format-patch` from three commits on the author's Project-Cascadia branch `orchard-improvements`. They apply, in order, to its base `6acb8be`. That base isn't published yet, so on upstream Cascadia they still need rebasing.
  - Patch 0003 no longer remounts the UBIFS root with `no_chk_data_crc`. The NAND's ECC doesn't cover bus-capture errors, so the UBIFS data CRC is the check that catches them.
  - The author's iPad runs patches 0001 and 0002 since kernel `#57` (22 Dec 2026; currently `#63`), so cowftl uses batched twin-bus NAND I/O. `ipad/desktop-labwc` no longer waits for `/mnt/cowftl` or exports `MESA_SHADER_CACHE_DIR` (the deployed Mesa is built with `-Dshader-cache=disabled`).
- **Power-off.** PID 1 on the iPad (`/sbin/p105-stage2`) remounts only `/` read-only before it powers off. `ipad/cowftl-guard`, which `cowftl-boot` starts, unmounts the cowftl mounts and runs `rmmod cowftl` inside PID 1's 2-second window, and logs to `/var/log/cowftl-guard.log`. Without it, every power-off left ext4 needing journal recovery and cowftl replaying its log. Verified on 22 Dec: done in 250 ms, and at the next boot there was no ext4 recovery and 0 log entries replayed. Its on-device test is `tests/guard_test.sh`.
- **Hot-library bind mounts (deprecated).** If `/mnt/cowftl/hotlibs/manifest.txt` exists, `ipad/cowftl-boot` bind-mounts copies of the four largest desktop libraries from cowftl over `/usr/lib`. Don't create that manifest, for two reasons:
  - `rename()` onto a bind-mounted file fails with `EBUSY`, so `apk` can't upgrade those packages while the copies are mounted;
  - the measurements above show no cold-launch gain from the copies.

  The volume is meant for write-heavy data that can be replaced: the browser profile and cache, the Mesa shader cache, and prefetch state.

---

## Repository Layout

```text
├── ftl_*.c / ftl_*.h         # cowftl: B-tree, delta log, batched I/O, block driver
├── Kbuild / Makefile         # Kernel module + host userspace simulator & test builds
├── patches/
│   ├── 0001-apple-mtd-twin-bus-batch-io.patch      # apple_mtd_read_batch / prog_batch
│   ├── 0002-aic1-irq-eoi-affinity-and-i2c-flush.patch
│   └── 0003-p105-stage2-cowftl-and-tuning.patch
├── ipad/
│   ├── cowftl-boot           # Attaches cowftl, mounts /dev/cowftl0, binds /home/browser and prefetch state
│   ├── cowftl-guard          # Unmounts + detaches cowftl at power-off (started by cowftl-boot)
│   ├── desktop-labwc         # Wayland launcher (starts without waiting for cowftl)
│   ├── sysctl.conf           # VM/zram + fq/BBR TCP tuning
│   └── install-ipad.sh       # Installs the module, cowftl-boot and cowftl-guard
├── tools/                    # p105-prefetchd, p105-oomguard, badwolf-wrapper, p105-clock
├── tests/                    # Host unit/crash tests, power-loss harness, on-device benchmarks
├── user/                     # Userspace kernel-compat shim (kcompat.c / kcompat.h)
├── AGENTS.md                 # Notes for AI coding agents
└── CLAUDE.md                 # Symlink to AGENTS.md
```

---

## Building & Testing

### 1. Host userspace simulator and unit tests (no hardware needed)
```bash
make test
```

### 2. Cross-compiling `cowftl.ko` for ARMv7 (`P105AP` / kernel 6.12)
Apply `patches/0001-apple-mtd-twin-bus-batch-io.patch` and `patches/0002-aic1-irq-eoi-affinity-and-i2c-flush.patch` to your Cascadia A5 Linux tree (see [Status](#status-and-known-limitations): they apply to Project-Cascadia `6acb8be` and may need rebasing elsewhere). Build your kernel (`zImage`), then build the out-of-tree module against that kernel build tree:

```bash
make -C /path/to/linux-build M="$PWD" ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- modules
```

### 3. Deploying and verifying on the device
```bash
# Copy the module and stamp the kernel it was built for
scp -O cowftl.ko root@10.55.0.2:/lib/modules/$(ssh root@10.55.0.2 uname -r)/extra/cowftl.ko
ssh root@10.55.0.2 'uname -v > /lib/modules/$(uname -r)/extra/cowftl.kernel'

# Check the B-tree and block reference counts live
ssh root@10.55.0.2 'cat /sys/kernel/debug/cowftl/check'
# Expected: tree ok (0), <N> keys; counts ok (0)
```

> **Kernel updates on P105AP devices booted from the reserved NAND boot slot:**
> 1. Write the new kernel to the slot first, and leave `/boot` on the old kernel until the new one has cold-booted. The backup loader kexecs whatever `/boot` holds, so a bad kernel in both places leaves you with no fallback.
> 2. `/usr/local/bin/update-boot-slot` reads `/boot`, so run it with the new kernel set bind-mounted on `/boot`.
> 3. Once the new kernel has booted from the slot, copy it into `/boot`.

## AI Coding Agents

See [AGENTS.md](AGENTS.md) for hardware notes, MTD safety rules, build commands and known traps before you modify kernel or FTL code.

## License

GPL-2.0-only (see [LICENSE](LICENSE)).
