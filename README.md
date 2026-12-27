<p align="center">
  <img src="assets/CowFTL.png" alt="CowFTL Project Mascot" width="280">
</p>

# cowftl — Copy-on-Write Flash Translation Layer for the Apple A5 (iPad mini 1)

`cowftl` is an out-of-tree Linux kernel module (`cowftl.ko`) that turns raw NAND into a block device. It targets the **Apple A5 (S5L8942X / P105AP, iPad mini 1)** H2FMI PPN NAND under Cascadia Linux.
- It runs only on a dedicated raw MTD partition (`apple-nand-raw`) and exports `/dev/cowftl0`.
- Since 26 Dec 2026 the author's iPad has its root file system on it, with a second, complete system on UBIFS beside it as a spare: [docs/ROOT.md](docs/ROOT.md).
- It refuses the UBI and boot-slot partitions by name, and it won't format over a block that starts with a UBI header.

The repository also carries the companion kernel patches and the runtime tuning used on the author's iPad.

> **Status: experimental.** Read [Status and known limitations](#status-and-known-limitations) before you put anything on it that you can't replace.

## What's in it

- **Copy-on-write B-tree FTL** (`ftl_btree.c`, `ftl_meta.c`, `ftl_delta.c`). Recent mappings go to a delta log and are merged into a copy-on-write B-tree in sorted batches, with a ping-pong superblock. It is designed so that a power cut loses nothing that was flushed. For a live consistency check, read `/sys/kernel/debug/cowftl/check`.
- **Reads of everybody who waits, in one batch** (`gather` in `ftl_blk.c`). The flash pages of all waiting reads are fetched together, up to eight on each of the controller's two buses, and unpacked on the other core while the next batch is being read. `/sys/module/cowftl/parameters/gather` switches it, also while mounted.
- **Batched NAND I/O** (`patches/0001-apple-mtd-twin-bus-batch-io.patch`). The patch adds `apple_mtd_read_batch()` and `apple_mtd_prog_batch()`, with which cowftl reads up to 16 pages at once and writes up to 4. With `dualbus=1`, cowftl pairs blocks to spread a batch over the controller's two buses. Built against a kernel without the patch, cowftl falls back to page-at-a-time I/O.
- **Compression and parallel decode** (`ftl_io.c`, `ftl_blk.c`):
  - compressible sectors are packed with LZ4, through a small codec cascade (constant, zero-trimmed, LZ4, raw);
  - write bios are coalesced;
  - for reads of 16 or more sectors, LZ4 decode is split across both Cortex-A9 cores.
- **Kernel fixes** (`patches/0002-aic1-irq-eoi-affinity-and-i2c-flush.patch`):
  - adds a `wmb()` in `aic1_irq_eoi()`;
  - adds `.irq_set_affinity` to `aic1_chip`;
  - removes dead CPU0 `0x2004` reads and the boot-time `mdelay(50)`;
  - flushes posted APB writes in `i2c-s5l8940x`.
- **A root file system on cowftl** (`patches/0004-p105-stage1-root-on-cowftl.patch`, `ipad/`): the kernel's first stage mounts it and takes the spare root when it can't, `other-root` switches between the two, and `move-root.sh` is how the author's iPad got there. See [docs/ROOT.md](docs/ROOT.md).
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

### cowftl with `gather` against UBIFS, as a root file system (26 Dec 2026)

Fresh copies of the same 3,051 files, directories and links on both, written in the same order. Everything cold, medians of 3 rounds in one session, kernel `#64`.

| | UBIFS | ext4 on cowftl | cowftl takes |
|---|---|---|---|
| what a start of the iPad reads (46 MiB), each side read in its fastest way | 2.66 s | 2.37 s | 11% less |
| the same with two ordinary readers | 3.19 s | 3.50 s | 10% longer |
| loading `waybar` and its libraries | 1.05 s | 1.06 s | the same (the rounds overlap) |
| finding every `*.conf` | 0.32 s | 0.47 s | 47% longer |
| 50 small files, each synced (`dd`, started 50 times) | 0.38 s | 0.38 s | the same |

- **A small synced write by itself is slower on cowftl.** The last row hides that, because starting `dd` takes most of its time. One by one they took 6.01 ms against 3.74 ms ([17 Dec](#earlier-versions-as-a-data-volume-beside-the-ubifs-root), an older version), and they program almost twice as many flash pages ([docs/ROOT.md](docs/ROOT.md#what-it-costs)).
- Measured right after `gather` was added. What changed later that day (mounting, free space for writes) doesn't touch reading.
- The version before, published here on 25 Dec 2026, took 20% longer than UBIFS with two ordinary readers, and 9% longer for `waybar`.
- What "its fastest way" means, how long a whole start takes and what cowftl costs: [docs/ROOT.md](docs/ROOT.md#is-it-faster).
- Every round as it came: [with `gather`](docs/root-stage1b-20261226.txt), [the version before](docs/root-stage1-20261226.txt).

### Earlier versions, as a data volume beside the UBIFS root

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
- **AIC1 `Err` interrupts: no gain from patch 0002.** Until 25 Dec 2026 this README said that the patch cut them at idle from 41–52 to 1 per 5 s. That was probably the screen, not the patch: the count follows `autorotate`'s polling of the accelerometer, about 8 per second with the screen on and none in standby. Kernels with and without the patch average about the same while the iPad is in use (22 Dec).
- **Boot attach of the 171 MiB volume** (before the change of 26 Dec that made it read 46 pages plus the log at any size):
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
- **Testing.** The results without a date are those of this version, run from a fresh clone on 27 Dec 2026.
  - `make test` runs 60 host tests, with 0 failures (ASan + UBSan, about 22 minutes). `make fuzz` (`tests/fuzz_batch.c`) adds random loads of batched writes.
  - The tests include crash sweeps that cut power at every NAND operation of a workload: the v2/v3 workloads (1,488–2,924 cut points), the v4–v6 features (48, 51 and 65), commits that fall due inside GC (473), and batches in which a log page fails (255). `crash_big_tree` cuts 32 times while a write is making room.
  - Power cuts in KVM: 12 rounds under ext4 (`tests/vm-powerloss.sh`), 120 rounds of small synced writes to a nearly full volume (`tests/vm-syncwrites.sh`; in 40 of them commits fell due four times as often, in 40 a log page failed), and 21 with the scripts of the real cuts, on a data volume (`tests/vm-cuts.sh`) and on a running system (`tests/vm-rootcuts.sh`). Nothing that had been synced was lost.
  - `tests/vm-gather.sh` judges every sector that up to 48 readers get beside up to 16 writers, GC and commits: 26 checks, 0 failed. `tests/gather-breaks.sh` shows that it notices four modules with a mistake in that code.
  - **Real power cuts on the iPad with v6: 20 (25 and 26 Dec 2026), and nothing that had been synced was lost.** `tests/cut_drive.py` (PC) and `tests/ipad-cuts.py` (iPad) fill the volume, so that GC runs all the time, and write files and small overwrites until somebody cuts the power.
    - Five on a data volume, about 85% full, with the version of 25 Dec: 38 s to 9 min of writing before each cut, 111,767 synced writes in all. After each, about 27,000 sectors were compared with the record on the PC, `e2fsck -fn` was clean, and every sector of the volume could be read.
    - Fifteen of the running system, 90% full, with this version (the source here builds the iPad's module, by build ID): 137,237 synced writes, 7,658 blocks collected. The main root came up at the first try every time ([docs/ROOT.md](docs/ROOT.md#how-it-was-tested)).
    - Twenty cuts can't rule out a rare bug, and none of them hit a start. In KVM the same scripts catch a module whose flushes lie or whose replay forgets entries, but not the old module with the bugs of commits inside GC (below). `tests/vm-syncwrites.sh` is the test for those.
    - Formats v1 and v2 went through real cuts earlier. v3–v5 have had none.
  - GC on the iPad's own NAND (25 Dec 2026, `tests/ipad-gc.py`): 153 MB written in 49 s, 50 blocks collected, 449 sectors copied. All data was right, on the iPad and in a dump of the flash attached in KVM, and nothing else on the volume had changed (`tests/gc_diff.py`). It is one short run, not a soak test.
  - 42 of the 55 mutations in `tests/mutate.py` are caught. The other 13 do nothing any more, because v6 rewrote the code they patch. `make mutate` lists them as `STALE` and exits with an error. What they stood for (log sync on flush, GC's liveness checks, erase counts in replay) has no mutant in v6.
  - The lock-free read path (`mvcc`) and the parallel `morsel` jobs exist only in the kernel module and have no concurrency test. `tests/vm-gather.sh` doesn't reach `mvcc` either.
- **Writes that fail with "no space" while there is some (fixed 26 Dec 2026). Update if you run an older module.**
  - All versions up to `37bb81a` (25 Dec 2026) have this bug. A write could fail with `ENOSPC` although GC could have freed blocks for it.
  - The cause: a write looks for free blocks first, but the commit it may then have to make takes some itself. In a small volume that is less than a block, in one whose tree has thousands of leaves a dozen and more. It looks again now, right before it opens a block (`late gc` in `stats`).
  - Seen only in the simulator, with a tree that large. The crash tests had taken every failed write for the simulated power cut; with the power on, an error now fails them.
  - Tests: `big_tree` and `crash_big_tree` in `tests/ftl_test.c`, and the mutants `late-gc-raw` and `late-gc-comp`.
- **Needless block rewrites after a corrected page (fixed 26 Dec 2026).** One page with corrected bit flips had every block of its batch marked to be rewritten, up to four of them. Data was never at risk, and on the iPad no block has ever been marked. Test: `batch_flips`.
- **I/O errors when reading good data (fixed 25 Dec 2026). Update if you run an older module, and don't run `e2fsck -y` with one.**
  - All versions up to `cbad06a` (25 Dec 2026, 18:01) have this bug. A read of several sectors that runs from older compressed data into compressed sectors synced not long ago can fail with an I/O error. The data on the flash is fine, and the new module reads it.
  - Normal reads hide it, because the page cache retries a failed readahead one sector at a time. Direct I/O and `e2fsck` see the errors. cowftl itself logs nothing.
  - **`e2fsck -y` turns it into real damage:** it answers a read error by writing zeroes over the block. In KVM it did that to three good blocks of ext4 metadata.
  - The cause: a batch read collected compressed sectors without checking whether they were in a data page or in a log page, which is laid out differently (`ftl_read_sectors_sink()` in `ftl_io.c`).
  - Reproduced on the iPad: 8 of 8 direct reads of 128 KiB failed with the old module, none with the new one.
  - Tests: `batch_read_log` in `tests/ftl_test.c`, the mutant `batch-read-log`, and `make fuzz`. Its data never compressed before, so it could not see this.
- **Wrong data after a commit inside GC (fixed 25 Dec 2026). Update if you run an older module.**
  - All versions published here before 25 Dec 2026 have this bug. Data that was synced long ago could read back as zeroes or as another sector's contents, without an error. No power cut is needed.
  - It takes garbage collection, which starts when `reserve + 4` blocks are free (10 on the iPad). Until a volume has been down to that for the first time, only number 4 below can hit it, and that takes a NAND program failure.
  - **`/sys/kernel/debug/cowftl/check` doesn't see the damage.** It reported `tree ok` and `counts ok` on every damaged volume. Compare files you care about with another copy.
  - The new module uses the same on-flash format, so it opens an existing volume as it is. It can't repair data that is already wrong.
  - The cause: a commit can fall due while GC is copying a block, or while a flush is making room. It reuses a page buffer and empties lists that the interrupted code went on using.
    1. GC copied the rest of its page from a log page. It has a buffer of its own now (`ftl_meta.c`).
    2. A flush mapped sectors that the commit had already moved to zero padding. It counts them again now (`flush_inline()` in `ftl_io.c`).
    3. Pre-evacuation made the same mistake, but only with `write_batch` 1 or 2, or with `compress=0` on a volume that has compressed blocks.
    4. If a log page failed to program in the middle of a batch, the commit that replaces it could program pages twice, and GC could bring back old data. A log page that the batch might fill is now written before the batch (`ftl_log_make_room()` in `ftl_delta.c`).
  - In KVM, with small synced writes, default parameters and a power cut every round, the old module lost synced data in 3 of 30 rounds. The fixed one lost none in 60.
  - Tests: `nested_commit_*` and `log_fail*` in `tests/ftl_test.c`, nine mutants, two more seeds in `make fuzz`, and `tests/vm-syncwrites.sh`. ext4 rounds alone hardly ever reach this code.
- **Lost-writes bug in early v6 (fixed 23 Dec 2026).**
  - Earlier v6 commits could fail batched raw-data writes with `ENOSPC` once every flash block had been written (because `ftl_user_space_sid()` checked for 1 page free instead of the full 4-page batch), and `ftl_blk.c` unconditionally wrote `BLK_STS_OK` into `bio->bi_status` on chained split bios, silently hiding those write errors until ext4 went read-only.
  - Fixed in `ftl_io.c` (reserve space for the full staged batch) and `ftl_blk.c` (`cowftl_end_bio()` never overwrites an existing error status). Verified with `v6_batch_space`, the `batch-no-room` mutant, `make fuzz`, and multi-writer ext4 runs in KVM (`tests/vm-writers.sh`: 1,733 and 1,457 files, 0 wrong; the unfixed code lost writes and forced ext4 read-only). On the iPad's NAND, one burst of 153 MB has been tested (see Testing).
- **Checksums.**
  - With `fast_cksum=1` (the default), log pages and compressed pages carry a 2-word additive checksum instead of CRC32.
  - Uncompressed data pages carry no checksum.
  - If you run `apple_ppn.read_if_ctrl` tighter than stock, a bus-capture error on those pages goes undetected.
- **Patches.**
  - They go onto the author's public Project-Cascadia fork at [`78e4ea6`](https://github.com/tyz30007/Project-Cascadia/tree/78e4ea6): first the five in `patches/base/`, then 0001 to 0004 ([how](#3-the-kernel-and-cowftlko-for-the-ipad)). Upstream Cascadia doesn't have the NAND driver that they change.
  - `patches/base/` is what that version lacks:
    - 0001 repairs the build: `78e4ea6` can't be built from a clean kernel tree.
    - 0002 is the flash split that cowftl needs, `apple_ftl.mtd_raw=N`. [`apple_mtd-raw.patch`](https://github.com/tyz30007/ipad-mini1-linux/blob/main/patches/apple_mtd-raw.patch) in `ipad-mini1-linux` makes the same change, so take only one of the two.
    - 0003 starts `cowftl-boot`.
    - 0004 leaves out some 3,900 page reads while the two parts are being registered. They took 5.7 s of every start.
    - 0005 is an interrupt fix by Berkay Kösebay, from [OrchardLinux](https://github.com/OrchardLinux/linux/pull/318).
  - Before 27 Dec 2026, 0001 to 0003 needed a version that isn't public. 0001 also had two faults: Cascadia's installer didn't know its new header, so a clean build stopped there, and one of Cascadia's tests failed with it. And neither the command that stood here nor `make kmod-arm` could build `cowftl.ko` against a kernel of which only the `zImage` had been built.
  - Patch 0003 no longer remounts the UBIFS root with `no_chk_data_crc`. The NAND's ECC doesn't cover bus-capture errors, so the UBIFS data CRC is the check that catches them.
  - The author's iPad runs patches 0001 and 0002 since kernel `#57` (22 Dec 2026) and 0004 since `#65` (26 Dec; currently `#66`), so cowftl uses batched twin-bus NAND I/O. Its NAND driver and its `init` are newer than this base, and its starts are faster ([docs/ROOT.md](docs/ROOT.md#a-whole-start)).
  - **The set published here has run only in KVM** (27 Dec 2026, with a model of the NAND controller, on a PC's kernel): 173 starts from both roots, 34 of them cut off, one at each flash write of a start, and 40 more cuts under load (3,447 synced files, none lost); 43 checks, 0 failed. That covers the NAND driver, both stages and cowftl, but not `init`, and not the changes for interrupts and I2C (0002, and 0005 in `base/`).
  - The whole kernel builds with it from a clean Linux 6.12, by Cascadia's own script, and `cowftl.ko` against that. **Nobody has started that kernel on an iPad yet.**
  - `ipad/desktop-labwc` no longer waits for `/mnt/cowftl` or exports `MESA_SHADER_CACHE_DIR` (the deployed Mesa is built with `-Dshader-cache=disabled`).
- **Power-off, with cowftl as a data volume beside a UBIFS root.** PID 1 on the iPad (`/sbin/p105-stage2`) remounts only `/` read-only before it powers off. `ipad/cowftl-guard`, which `cowftl-boot` starts, unmounts the cowftl mounts and runs `rmmod cowftl` inside PID 1's 2-second window, and logs to `/var/log/cowftl-guard.log`. Without it, every power-off left ext4 needing journal recovery and cowftl replaying its log. Verified on 22 Dec: done in 250 ms, and at the next boot there was no ext4 recovery and 0 log entries replayed. Its on-device test is `tests/guard_test.sh`. With the root itself on cowftl there is nothing to detach: the root is made read-only, and the next start replays the log.
- **Hot-library bind mounts (deprecated).** If `/mnt/cowftl/hotlibs/manifest.txt` exists, `ipad/cowftl-boot` bind-mounts copies of the four largest desktop libraries from cowftl over `/usr/lib`. Don't create that manifest, for two reasons:
  - `rename()` onto a bind-mounted file fails with `EBUSY`, so `apk` can't upgrade those packages while the copies are mounted;
  - the measurements above show no cold-launch gain from the copies.

  Beside a UBIFS root the volume is meant for write-heavy data that can be replaced: the browser profile and cache, the Mesa shader cache, and prefetch state.

---

## Repository Layout

```text
├── ftl_*.c / ftl_*.h         # cowftl: B-tree, delta log, batched I/O, block driver
├── Kbuild / Makefile         # Kernel module + host userspace simulator & test builds
├── patches/
│   ├── base/                                       # What the public Project-Cascadia lacks; these go first
│   ├── 0001-apple-mtd-twin-bus-batch-io.patch      # apple_mtd_read_batch / prog_batch
│   ├── 0002-aic1-irq-eoi-affinity-and-i2c-flush.patch
│   ├── 0003-p105-stage2-cowftl-and-tuning.patch
│   └── 0004-p105-stage1-root-on-cowftl.patch       # the root on cowftl, the UBIFS one as spare
├── docs/
│   ├── ROOT.md               # The root file system on cowftl: how it works, figures, tests, the move
│   └── root-*.txt            # Raw output behind the figures
├── ipad/
│   ├── cowftl-boot           # Data volume: attaches cowftl, mounts it, binds /home/browser and prefetch state.
│   │                         # Root on cowftl: counts the start as good once the desktop is up
│   ├── cowftl-guard          # Unmounts + detaches cowftl at power-off (started by cowftl-boot)
│   ├── desktop-labwc         # Wayland launcher (starts without waiting for cowftl)
│   ├── sysctl.conf           # VM/zram + fq/BBR TCP tuning
│   ├── install-ipad.sh       # Installs the module, cowftl-boot and cowftl-guard
│   ├── other-root            # Which of the two systems runs, the other one's files, the next start
│   ├── move-root.sh, cowftl-move, roottar.py, ram-ssh.py, xattrs.c    # The move from UBIFS (PC and iPad)
│   ├── ubifs-grow            # The last step of the way back to UBIFS
│   └── cowftl-root           # The comparison with UBIFS (populate, compare)
├── tools/                    # p105-prefetchd, p105-oomguard, badwolf-wrapper, p105-clock
├── tests/                    # Host unit/crash tests, KVM tests (vm-*.sh), power cuts, on-device tests and benchmarks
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

### 2. Tests in KVM (a PC with KVM, no root needed)
```bash
make kmod                                                  # the module, for the running kernel
tests/vmtest.sh                                            # its basic tests
GUEST=vm-gather.sh tests/vmtest.sh 10                      # many readers and writers at once, every sector judged
GUEST=vm-syncwrites.sh SEED=1 tests/vmtest.sh 40           # power cuts under small synced writes
GUEST=vm-rootcuts.sh MEM=3000 SEED=1 tests/vmtest.sh 10    # power cuts of a running system
```
Each script says at its top what else it can do.

### 3. The kernel and `cowftl.ko` for the iPad
The kernel is the author's public Project-Cascadia with the nine patches from here, in this order (what they are, and what hasn't been tried: [Status](#status-and-known-limitations)). With both projects side by side:

```bash
git clone https://github.com/tyz30007/Project-Cascadia.git
cd Project-Cascadia
git checkout -b cowftl 78e4ea6
git am ../cowftl-apple-a5/patches/base/*.patch ../cowftl-apple-a5/patches/*.patch
```

Build the kernel as Cascadia's README says (`./cascadia a5 kernel`, `rootfs`, `build`). Then build the module against exactly that kernel. This uses Cascadia's Docker image, so the PC needs no cross-compiler:

```bash
cd ../cowftl-apple-a5
make kmod-arm ARMKDIR=$PWD/../Project-Cascadia/devices/a5/build/linux    # makes build/kmod-arm/cowftl.ko
```

### 4. Deploying and verifying on the device
```bash
# Copy the module and stamp the kernel it was built for.  (With the root on cowftl the module in use
# is the one in the kernel's RAM disk: docs/ROOT.md)
scp -O build/kmod-arm/cowftl.ko root@10.55.0.2:/lib/modules/$(ssh root@10.55.0.2 uname -r)/extra/cowftl.ko
ssh root@10.55.0.2 'uname -v > /lib/modules/$(uname -r)/extra/cowftl.kernel'

# Check the B-tree and block reference counts live
ssh root@10.55.0.2 'cat /sys/kernel/debug/cowftl/check'
# Expected: tree ok (0), <N> keys; counts ok (0)
```

> **Kernel updates on P105AP devices booted from the reserved NAND boot slot:**
> 1. Write the new kernel to the slot first, and leave `/boot` on the old kernel until the new one has cold-booted. The backup loader kexecs whatever `/boot` holds, so a bad kernel in both places leaves you with no fallback.
> 2. `/usr/local/bin/update-boot-slot` reads `/boot`, so run it with the new kernel set bind-mounted on `/boot`.
> 3. Once the new kernel has booted from the slot, copy it into `/boot`.
> 4. With the root on cowftl there are two `/boot`: `update-boot-slot` reads that of the system that runs, the backup loader starts that of the spare root. Keep a proven kernel there, and **never use a set that splits the flash differently** ([docs/ROOT.md](docs/ROOT.md#what-is-where)).

## AI Coding Agents

See [AGENTS.md](AGENTS.md) for hardware notes, MTD safety rules, build commands and known traps before you modify kernel or FTL code.

## License

GPL-2.0-only (see [LICENSE](LICENSE)).
