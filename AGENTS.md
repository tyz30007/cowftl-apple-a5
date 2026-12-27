# AGENTS.md — Engineering & Safety Playbook for `cowftl` (Apple A5 / P105AP)

Read this file completely before editing any kernel source, FTL code, boot script, or patch in this repository.

## 1. Target Hardware & Invariants

- **SoC:** Apple S5L8942X (A5): dual-core ARMv7 Cortex-A9 at `500/1000 MHz`, `CONFIG_HIGHMEM`, 32-bit `phys_addr_t`.
- **RAM:** `477 MiB` usable, plus `256 MiB` zram swap (`swappiness=100`, `page-cluster=0`). Keep kernel allocations lean, and free large buffers on every error path.
- **Storage:** dual-bus H2FMI PPN SLC NAND. MTD **numbers** depend on the kernel command line, so always identify partitions by **name** in `/proc/mtd`:

  | Name | What it is | Number with a split (`apple_ftl.mtd_raw=N`) |
  |---|---|---|
  | `apple-nand` | UBI: the spare root since 26 Dec 2026, before that the only one | mtd0 |
  | `apple-nand-raw` | cowftl's part: the main root since 26 Dec 2026 (3,584 blocks), before that a data volume (128) | mtd1 |
  | `apple-nand-reserved` | SLC boot slot. It is attached only while `update-boot-slot` runs (`apple_ftl.mtd_reserved=1`). | mtd2, or mtd1 without the split |

- **Boot flow:** the kernel boots from the reserved boot slot. If that fails, a backup loader kexecs whatever `/boot` **on the UBIFS root** holds. That is the fallback kernel, and it must stay on a known-good one while a new one is being tried.
- **Two roots:** the kernel's stage 1 mounts the main root, ext4 on cowftl, and takes the spare one on UBIFS when it can't. `docs/ROOT.md` has the rules; `other-root` on the iPad says which one runs and why. The spare root's `/boot` is what the backup loader starts, not that of the running system.
- **PID 1 is `/bin/sh /sbin/p105-stage2`, not BusyBox init.** `/etc/inittab` is unused. Stage 1 copies stage2 from the kernel image over the root's copy at every boot, so edits to the root's copy are lost.
  - Its power-off path (`p105_down`) sends TERM to every process, waits 2 s, sends KILL, syncs, remounts **only `/`** read-only and powers off.
  - When cowftl is a data volume, `ipad/cowftl-guard` (started by `cowftl-boot`) unmounts it and detaches it inside that 2 s. Keep it working whenever you change the mounts. A root on cowftl can't be detached; the next start replays its log.

## 2. Non-Negotiable Safety Rules

1. **`cowftl` attaches ONLY to the MTD partition named `apple-nand-raw`.**
   - Never erase, write or attach anything to `apple-nand` (UBI, the spare root) or `apple-nand-reserved` (boot slot). Look partitions up by name, never by `/dev/mtdN`.
   - **Never start or install a kernel set whose `apple_ftl.mtd_raw=` isn't the split the flash has.** UBI takes blocks without its own header for free ones and erases them. With too small a number those are cowftl's, and the main root is gone. Look at the set's `cmdline` before anything else.
   - Never run `e2fsck -y` on a cowftl volume: it answers a read error by writing zeroes over the block. `e2fsck -fn` and `other-root check` only look.
   - `cowftl` refuses those two partitions by name (`ftl_blk.c`), and it never formats over a block whose page 0 starts with `UBI#`. Keep both checks.
2. **Kernel updates go slot-first. Never replace the kernel in the slot and in `/boot` together.**
   1. Keep a rollback copy of the current slot. Run `/usr/local/bin/update-boot-slot`, which reads `/boot`, with the **new** kernel set bind-mounted on `/boot`. Start it detached (`setsid`) so that a dropped ssh session can't stop it between the erase and the write.
   2. Afterwards, check that `/boot/zImage` still hashes as the **old** kernel.
   3. Cold-boot the new kernel from the slot. Only after it has booted and passed its checks, copy it into `/boot`. With two roots that is the main root's; the spare root's keeps the kernel that is known to work.
   4. Rebuild `cowftl.ko` against the exact new kernel build tree, and install it with `ipad/install-ipad.sh`. The script stamps `/lib/modules/<krel>/extra/cowftl.kernel` with that tree's `uname -v` (`UTS_VERSION`), and it can stage the module before the new kernel boots. `cowftl-boot` refuses to load a module stamped for a different kernel. The volume then simply stays unattached, which is safe. For a root on cowftl the module goes into the kernel's RAM disk as `/lib/cowftl.ko`, and stage 1 loads that one.
   5. Every build must get a new `#N`. Never reset the kernel tree's `.version` counter: `install-ipad.sh` checks `#N` against it, and boot-set records identify kernels by it.
3. **Run integrity checks after any FTL or I/O change:**
   - Host unit tests: `make test`. It takes about 20 minutes under ASan + UBSan.
   - On the device: `cat /sys/kernel/debug/cowftl/check` must report `tree ok (0), <N> keys; counts ok (0)`. That covers the tree and the block counts, **not the data**: it reported `ok` on volumes with wrong data. Only reading data back and comparing it shows that.
   - After a change to GC, commit, the log or the write streams, also run `make fuzz`, and `GUEST=vm-syncwrites.sh tests/vmtest.sh 40` once as it is, once with `KAPPEND="KOPTS=memdelta_max=4160"` and once with `KAPPEND="FILL=80 LOGFAIL=1"`. ext4 rounds alone hardly ever reach a commit inside GC.
   - After a change to the read path, run `make fuzz`, `GUEST=vm-gather.sh tests/vmtest.sh 10` and `tests/gather-breaks.sh`, and read the volume with direct I/O in long pieces. The page cache hides a failed long read by retrying it sector by sector.
   - A test counts only once it has failed on the broken code. Run the same test, with the same seed, on the module before the fix.
4. **On-flash format and recovery changes need crash evidence:**
   - Any change to the format or to replay/commit/GC needs a host crash sweep that cuts power at **every** NAND operation of its workload (see `crash_sweep_small`), plus mutants in `tests/mutate.py` that the tests catch.
   - Run real power-cut rounds before the volume holds anything that can't be replaced: `tests/cut_drive.py`, which needs a hand only for the cut. Rehearse them first with `GUEST=vm-cuts.sh tests/vmtest.sh 10`, on a new volume and on a dump of the iPad's (`KAPPEND="IMG=..."`). For a root on cowftl it is `ROOT=/`, and `GUEST=vm-rootcuts.sh` for the rehearsal. `tests/ipad-powerloss.sh` with `pl_drive.py` is the older way, for rounds of a set length.
   - Status: format v4–v6 have had sweeps of their features and power cuts in KVM. v6 has had 20 real power cuts (README, Testing), v3–v5 none.
5. **Don't reintroduce hot-library bind mounts.** Bind-mounting copies of `/usr/lib` libraries from cowftl was tried and retired, for two reasons:
   - `rename()` onto a bind-mounted file fails with `EBUSY`, and copying onto a read-only bind fails with `EROFS`, so `apk upgrade` of those packages breaks;
   - cold launches were no faster (see README).

   Beside a UBIFS root the cowftl volume holds write-heavy data that can be replaced: `/home/browser`, the Mesa shader cache and `/var/lib/p105-prefetch`.
6. **Never carry state across a call that can commit, and patch `ftl_blk.c` with unique context:**
   - `ftl_commit()` calls `ftl_evacuate_log_data()`, which moves inline log-resident sectors to new data-block PPAs. Any caller (such as `ftl_trim()`) that caches `cur = ftl->l2p[lba]` or `e->ppa` MUST look `cur` up again after `ftl_commit()`, before calling `ftl_map_update_known()`.
   - `ftl_stream_add()`, `ftl_cstream_add_raw()`, `ftl_user_space_sid()` and `ftl_ensure_free()` can commit too, directly or through GC. A commit overwrites `pg_b` and `comp_tmp`, sorts and resets memdelta, and writes out the user stream's staged slots. Nothing taken from any of these before such a call is valid after it: no pointer, no memdelta entry, no slot count. Three of the four bugs fixed on 25 Dec 2026 came from this (README, Status), the fourth from the next point.
   - A commit takes free blocks itself, with a large tree a dozen and more. Free blocks that were counted before it may be gone after it: look again right before a block is opened (`user_space_again()` in `ftl_io.c`), or a write fails with `ENOSPC` for nothing.
   - A log page that fails to program is replaced by a commit. Call `ftl_log_make_room()` before programming a batch whose mappings go to the log, and look a mapping up again if `ftl->stats.commits` has moved.
   - `mutex_lock(&dev->ftl->lock);` appears several times in `ftl_blk.c`. Include unique surrounding context in every edit so that a lock is never doubled or dropped.
7. **Performance claims need a same-session baseline:**
   - Compare against the other file system, or the previous build, measured in the same session with the same tool and file.
   - State whether reads were cold (`fsbench cold`: page cache, slab and apple_mtd read caches dropped) or warm, and give the number of runs.
   - Never compare one day's "before" with another day's "after", and never call a launch after a page-cache pre-warm a cold launch.
   - Every number in README and in `docs/ROOT.md` must point to its log. Those of 26 Dec 2026 are in `docs/root-*.txt`. Bad results are published like good ones.

## 3. Architecture Map

| File | Responsibility |
|---|---|
| `ftl_core.h` | On-flash formats (page header, log, node, superblock, compressed pages, codecs) and in-memory structs |
| `ftl_btree.c` | Copy-on-write B-tree: search, split, merge, and the `check` verifier |
| `ftl_delta.c` | Delta log (memdelta) and its replay |
| `ftl_meta.c` | Block allocation, wear levelling, GC, superblock commit, attach/replay, checksums |
| `ftl_io.c` | Sector I/O: write streams, LZ4 packing and codec cascade, 4-page batch NAND I/O, parallel LZ4 decode |
| `ftl_blk.c` | **bio-based** block device `/dev/cowftl0` (`.submit_bio`, not blk-mq: a `REQ_PREFLUSH \| REQ_FUA` write arrives whole and costs one FTL flush). One ordered worker does all FTL work under `ftl->lock`; it also does bio coalescing, module parameters and debugfs. `gather` reads the flash pages of all waiting requests in one batch and unpacks them on the other core. |
| `ftl_sim.c` / `ftl_simmtd.c` | NAND simulator: userspace for host tests, and an MTD module for KVM power-loss runs |
| `patches/base/*.patch` | What the public Project-Cascadia `78e4ea6` lacks; these go before 0001 to 0004. A build repair, the flash split, the `cowftl-boot` hook, no page reads while the split registers, and an AIC1 fix by another author: keep his name on it |
| `patches/0001-*.patch` | `apple_mtd.c` + `apple_mtd.h`: `apple_mtd_read_batch()` / `apple_mtd_prog_batch()` exports |
| `patches/0002-*.patch` | `irq-apple-aic1.c` (`wmb()` in EOI, `.irq_set_affinity`) + `i2c-s5l8940x.c` APB write flush |
| `patches/0003-*.patch` | `p105-stage2`: early `cowftl-boot`, governor and sysctl tuning, deferred `fbkeyboard`. It does not remount `/` with `no_chk_data_crc`; don't add that back (see README). |
| `patches/0004-*.patch` | `p105-nand-root` (stage 1): the root on cowftl, the spare one on UBIFS, and when it takes which. Its test runs on a PC: `devices/a5/tests/test-p105-nand-root.sh` in the patched tree |
| `docs/ROOT.md` | The root on cowftl: layout, start, figures, tests, what is not known, the move and the way back |
| `ipad/move-root.sh`, `ipad/cowftl-move` | The move. **It erases the flash.** Written for the author's iPad and PC; never run it to try it out |

## 4. Coding & Kernel Conventions

- **ARMv7 32-bit / HIGHMEM:**
  - Use `kmap_local_page()` / `kunmap_local()` for bio pages; never assume the lowmem linear mapping.
  - Use `div_u64()` / `do_div()` for 64-bit division, so that `__aeabi_uldivmod` link errors never occur.
  - Read and write on-flash fields only through `get/put_unaligned_le*`.
- **Concurrency & Locking:**
  - Never sleep while holding a spinlock, and do NAND I/O and LZ4 work outside IRQ-disabled sections.
  - A batch has at most 4 pages when writing (`write_batch`) and 16 when reading (`AMTD_MAX_BATCH` in the driver's `apple_mtd.c`, `COWFTL_GATHER_PGS` in `ftl_blk.c`).
  - `gather` unpacks a batch on the other core without `ftl->lock`, from a buffer of its own. `flush_work()` has to come before that buffer is used again; `tests/gather-breaks.sh reuse` shows what happens otherwise.
  - Two paths read FTL state without `ftl->lock`: the `mvcc` RAM reads taken when `mutex_trylock` fails during a commit, and the `morsel` jobs on the second core. Their safety rests on invariants written only in comments. A change near them needs a KVM run with lockdep and KCSAN.
- **POSIX Shell (`ipad/*`, `tools/*.sh`):** the device runs **BusyBox `ash`**, NOT GNU `bash`.
  - Validate shell scripts with `/bin/sh -n <script>`.
  - Avoid bashisms (`[[`, arrays, `local` quirks).
  - Use `scp -O` (the legacy protocol) when copying files to Dropbear SSH on the device.
- **OOM Protection on `477 MiB` RAM:** launch user-facing apps at `oom_score_adj >= 200`, so that the OOM killer never reaps the compositor or the storage and session daemons first.

## 5. Verification Checklist Before Committing

1. `make test` passes cleanly on the host under ASan + UBSan + LSan: 0 failures, 0 warnings, 0 leaks.
2. The kernel module compiles with zero new warnings for `ARCH=arm`.
3. Every modified shell script passes `/bin/sh -n`.
4. After a live deploy and a cold reboot on P105AP:
   - `cat /sys/kernel/debug/cowftl/check` shows `tree ok (0), ...; counts ok (0)`.
   - Root on cowftl: `/proc/mounts` has `/dev/cowftl0 / ext4`, `other-root` says that the main system runs, `/etc/cascadia/root.tries` is gone once the desktop is up, and `/sys/fs/ext4/cowftl0/errors_count` is 0. The points about the last power-off below don't apply; `replayed` may be any number.
   - Data volume: `grep cowftl /proc/mounts` shows `/mnt/cowftl`, `/home/browser` and `/var/lib/p105-prefetch`, and nothing under `/usr`.
   - `free -m` shows no runaway slab or RSS growth.
   - `/tmp/cowftl-boot.log` shows a clean attach, with `0` scrub and `0` bad blocks.
   - The last power-off was clean:
     - `/var/log/cowftl-guard.log` ends that shutdown with `detached`;
     - dmesg has no `EXT4-fs (cowftl0): recovery complete`;
     - `/sys/kernel/debug/cowftl/stats` shows `replayed 0`.
5. After any change to `ipad/cowftl-guard`, run `tests/guard_test.sh` on the iPad. It works on a scratch tmpfs and doesn't touch cowftl.
6. Before a new module goes onto a volume with data on it, open a dump of that volume with it in KVM (`GUEST=vm-image.sh`, or `GUEST=vm-gc.sh` to make GC run over it). `tests/ipad-gc.py` runs the same GC test on the device. It fills the volume and leaves its files for you to delete.
7. After any change to `patches/`: apply all nine to a fresh clone at `78e4ea6`, run `test-apple-mtd-*.py` and `test-p105-nand-root.sh` in its `devices/a5/tests/`, and build the kernel from a clean Linux 6.12 tree, then `make kmod-arm ARMKDIR=` that tree. A tree that has been built in before hides files that Cascadia's installer doesn't list, patches that no longer fit, and what a `zImage` build leaves out (`Module.symvers`, `scripts/module.lds`).
