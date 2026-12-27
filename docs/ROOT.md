# A root file system on cowftl

Since 26 Dec 2026 the author's iPad mini 1 runs from cowftl: its root is ext4 on `/dev/cowftl0`. A second, complete system on UBIFS stays beside it as a spare. This page says how that works, whether it is faster, how it was tested, and how the root got there.

> **One iPad, for one day so far** (27 Dec 2026). Don't try this with data you have no other copy of. The scripts for the move were written for this one iPad and the folders on its owner's PC.

- [What is where](#what-is-where)
- [How it starts](#how-it-starts)
- [Is it faster?](#is-it-faster)
- [How it was tested](#how-it-was-tested)
- [What is not known yet](#what-is-not-known-yet)
- [How the root was moved](#how-the-root-was-moved)
- [The way back](#the-way-back)

## What is where

| Part of the flash | Blocks of 2 MiB | Holds |
|---|---|---|
| `apple-nand` | 629 | UBIFS: the spare root. Its `/boot` is what the backup loader starts |
| `apple-nand-raw` | 3,584 | cowftl: the main root, ext4, 6.0 GiB |
| `apple-nand-reserved` | 6 | the boot slot: the kernel, with `cowftl.ko` in its RAM disk |

`apple_ftl.mtd_raw=3584` on the kernel's command line makes the split.

> **Never start a kernel with a smaller `apple_ftl.mtd_raw=` on a flash that is split like this, not even from the backup loader.** UBI takes every block without a header of its own for a free one and erases it. With too small a number it gets cowftl's blocks as well, and the main root is gone. That is why no old kernel set is left on the iPad, neither in `/boot` nor anywhere else on the two roots.

Three things stand in the way of that mistake. They are a net, not a permission:

- The NAND driver looks at a sample of the blocks and refuses to write when one of them holds data that isn't UBI's (`apple_ftl.mtd_confirm=ubi-fast`).
- For the opposite case, a new kernel on a flash that is still split the old way, stage 1 looks for UBI's blocks at the start of cowftl's part and attaches nothing if it finds one.
- [`update-boot-slot`](https://github.com/tyz30007/ipad-mini1-linux/blob/main/m1n1-stage1/update-boot-slot.sh) from `ipad-mini1-linux` refuses a kernel set that splits the flash differently from the running kernel. **Older copies don't:** one that does has the word `P105_ALLOW_OTHER_SPLIT` in it. It compares only the number in the set's `cmdline`, so it can't tell whether the set's kernel can split the flash at all.

## How it starts

1. Stage 1 (`p105-nand-root` in the RAM disk, [patch 0004](../patches/0004-p105-stage1-root-on-cowftl.patch)) loads `/lib/cowftl.ko` and mounts `/dev/cowftl0`. UBI isn't touched.
2. It takes the spare root instead, in the same start, when
   - cowftl finds no volume, ext4 can't be mounted, or there is no `/sbin/p105-nand-init` in it;
   - ext4 has noted errors (such an error also makes the running root read-only at once);
   - three starts in a row didn't reach the desktop. Every start leaves a line in `/etc/cascadia/root.tries`, and `cowftl-boot` deletes the file once the desktop is up;
   - somebody asked for it, for one start: `other-root spare`.
3. If neither root can be had, it stays in the RAM disk, with a console on the USB cable.

`other-root` says which of the two runs and why, shows the other one's files, and looks the main one over without repairing anything. The spare system is for getting in and repairing. It is not a copy: what has changed on the main root since the move is not in it.

**At power-off** the root is only made read-only, because a mounted root can't be detached. The next start replays cowftl's log, so `replayed` in `/sys/kernel/debug/cowftl/stats` is seldom 0. That is normal here.

**What the kernel needs:**

- Project-Cascadia with all nine patches from here ([how](../README.md#3-the-kernel-and-cowftlko-for-the-ipad)). Its configuration has what cowftl needs: `CONFIG_EXT4_FS=y`, `CONFIG_LZ4_COMPRESS=y`, `CONFIG_LZ4_DECOMPRESS=y`, `CONFIG_MODULES=y`.
- `cowftl.ko`, built against exactly that kernel, as `/lib/cowftl.ko` in the RAM disk.
- `root=/dev/cowftl0` and `apple_ftl.mtd_raw=3584` on the command line. The set the backup loader starts, in the spare root's `/boot`, has the same split and `root=ubi0:rootfs`.

## Is it faster?

Reading files is about as fast as from UBIFS; which of the two is ahead depends on how the reader asks. Going through many directories takes longer, and so does a small synced write. The desktop does come up sooner than it used to, but other things have changed as well, so that isn't the file system's doing alone.

### The same files on both

Both sides are fresh copies of the same 3,051 files, directories and links, written in the same order. Before each measurement the page cache, the slab caches and the NAND driver's cache were emptied. Medians of 3 rounds on 26 Dec 2026, kernel #64, both cores on, screen off. Who goes first changes every round. "What a start reads" is a recorded list of 46 MiB. The scripts call the two runs stage 1 and stage 1b.

| | UBIFS | ext4 on cowftl | cowftl takes |
|---|---|---|---|
| **cowftl as published on 25 Dec** (stage 1) | | | |
| what a start of the iPad reads, two readers | 3.13 s | 3.75 s | 20% longer |
| loading `waybar` and its libraries | 1.07 s | 1.17 s | 9% longer |
| finding every `*.conf` | 0.33 s | 0.42 s | 27% longer |
| 50 small files, each synced | 0.37 s | 0.38 s | 3% longer |
| **with `gather`** (stage 1b) | | | |
| what a start of the iPad reads, two readers | 3.19 s | 3.50 s | 10% longer |
| the same files, each side read in its fastest way | 2.66 s | 2.37 s | **11% less** |
| loading `waybar` and its libraries | 1.05 s | 1.06 s | the same: the rounds overlap |
| finding every `*.conf` | 0.32 s | 0.47 s | **47% longer** |
| 50 small files, each synced | 0.38 s | 0.38 s | the same |

- **The fastest way** is four readers for UBIFS. For cowftl it is two readers that ask for 512 KiB more than they need right now (`posix_fadvise(WILLNEED)`), so that `gather` always finds requests waiting. UBIFS has no read-ahead that could be asked for.
- The module with `gather` was the first of 26 Dec. What changed later that day (mounting, free space for writes) doesn't touch reading.
- With `gather` switched off, two ordinary readers need 3.73 s instead of 3.50 s.
- cowftl needs less CPU time: 1.74 s against 2.64 s for a start's files, each side in its fastest way.
- "50 small files" is `dd conv=fsync`, started 50 times. Starting `dd` is a good part of it.
- The goal, set before anything was measured, was at least 10% less time for a start's files *and* `waybar` not slower. Stage 1 missed both, stage 1b only the second, by 0.01 s. The author moved the root all the same.

Every round, as it came: [stage 1](root-stage1-20261226.txt), [stage 1b](root-stage1b-20261226.txt). The tools: `ipad/cowftl-root compare`, `tests/rdtool.c`, `tests/stage1-run.sh`, `tests/stage1-why.sh`, `tests/stage1b-drive.sh`. (`cowftl-root arm`, a trial start from a root on the volume, was never used on the iPad, and the `p105-nand-init` it needs isn't here.)

### A whole start

Seconds after the kernel's start, one start each, both shut down properly before:

| | UBIFS root, kernel #63, 24 Dec | cowftl root, kernel #65, 26 Dec |
|---|---|---|
| root mounted | 1.30 | 1.05 |
| compositor (`labwc`) ready | 4.06 | 3.53 |
| wallpaper drawn | 5.34 | 4.33 |
| dock drawn | 6.33 | 5.40 |
| bar drawn, the last part of the desktop | 6.60 | 5.44 |

How soon the root is there depends on how much of cowftl's log has to be replayed. In the four ordinary starts that were recorded it was mounted after 0.90, 0.95, 1.05 and 1.26 s, with 0, 0, 5,107 and 16,067 entries.

**With the patches published here a start takes longer than this, from either root.** Both starts in the table used a newer `init` of the author's, which isn't published yet. The `init` in the patches' base connects USB anew before it looks for a root. A comment in the newer one puts that at 0.9 to 2.0 s; it has not been measured for this page.

**This doesn't compare two file systems.** The kernels differ, and so does `boot-preload`, a program that reads a start's files ahead (it isn't part of this repository). It matters a lot:

- At first the desktop did *not* come sooner from cowftl. `labwc`'s icon library opens some 700 directories, most of them empty. On UBIFS they are entries of an index that is in memory. On ext4 each is a block of its own, read one after the other. `labwc` took about 3 s to get ready instead of 1.7.
- Since the evening of 26 Dec `boot-preload` reads the file system's own blocks (directories, inodes, block maps) ahead as well, and `labwc` takes about 1.6 s.

What reading them ahead gains, in starts after real power cuts. Medians, seconds after the root is mounted, lowest and highest in brackets:

| | files only (4 starts) | the file system's own blocks as well (6 starts) |
|---|---|---|
| compositor ready | 4.16 (3.97 to 4.25) | 2.76 (2.65 to 2.97) |
| wallpaper drawn | 4.87 (4.57 to 4.96) | 3.48 (3.22 to 3.78) |
| dock drawn | 5.82 (5.62 to 5.85) | 4.68 (4.40 to 5.13) |
| bar drawn | 5.81 (5.54 to 5.91) | 4.74 (4.49 to 5.04) |

Every start, also those that are in no median: [root-starts-20261226.txt](root-starts-20261226.txt).

### What it costs

- **More flash writes for small synced writes:** 1,497 pages against UBIFS's 812 for 400 of them. Counted in KVM, with the iPad's NAND driver and a copy of its root: [root-kvm-20261226.txt](root-kvm-20261226.txt).
- **More time for them as well:** 6.01 ms against 3.74 ms for a new 4 KiB file, on the iPad on 17 Dec with an older version ([README](../README.md#earlier-versions-as-a-data-volume-beside-the-ubifs-root)). They haven't been timed one by one on the iPad since. The KVM run of 26 Dec has 5.47 against 3.49 ms, but those are a model's times.
- **RAM:** the map and two small tables take 4.4 bytes for every 4 KiB of the volume, 6.7 MiB at this size. The buffers come on top.

## How it was tested

Most of this needs the author's test bench: the iPad's NAND driver on a model of its controller, kernel sets, a backup of the root. That bench is not in this repository. The two tests with a name in the first table are; they run on a PC with KVM.

**Without the iPad**

| What | Result |
|---|---|
| Every kind of start in KVM: 173 starts, with the reasons for the spare root, a power cut at each of the 34 flash writes of a start, and 40 cuts under load | 42 checks, 0 failed. After every cut the main root, with every synced file |
| The move in KVM with 36 power cuts in it, the backup loader's start and the way back: 75 starts | after every cut the RAM disk (23) or the whole main root (13), never a half-filled one. 73 checks passed; one failed, because it counted UBI's own warning about a fastmap made for another size. It leaves that out now |
| The move at full size, with the iPad's real root and little memory | 16 checks, 0 failed |
| The iPad's real kernels and programs in QEMU: the main root, every reason for the spare one, no root at all, the backup loader | 0 failed |
| Too little memory in KVM, for 300 s, while files are written, synced and compared | 11 checks, 0 failed |
| Power cuts of a running system in KVM (`tests/vm-rootcuts.sh`); seven kinds of damage it has to notice (`tests/rootcuts-breaks.sh`) | nothing lost; all seven noticed |

**On the iPad, 26 Dec 2026**

| What | Result |
|---|---|
| The move: both roots read back from the flash and compared with the backup | identical: 19,037 and 19,038 entries |
| Starts: the main root, the spare root when asked for, the spare root through the backup loader | all came up |
| **15 real power cuts of the running system** (`tests/cut_drive.py` with `ROOT=/`), the flash 90% full, garbage collection all the while | **nothing that had been synced was lost** in 137,237 synced writes |
| Too little memory for 180 s (`tests/ipad-lowmem.sh`): 1.8 GiB to zram and 1.7 GiB back | 7 checks, 0 failed |
| 15 minutes of sleep off the cable, while a file was written and synced every second (`tests/ipad-sleep.sh`) | 8 checks, 0 failed |

About the power cuts:

- After each one the main root came up at the first try, `tree ok` and `counts ok`, `e2fsck -fn` clean. Each time the test compared what the last round had written, a tenth of its older files and a third of the system's. At the end it read everything: all test files, all files of the system, every sector of the volume.
- One cut took the PC down as well, and with it the last 5 s of the record. `tests/cut_replay.py` computes from the random seed what the writer did in them. All of it was there; the contents of the 53 files from those seconds were not compared.
- 14 cuts hit the writer and one the check after a start. None hit a start.
- **15 cuts are few.** A fault that strikes in one cut of ten gets past them with a probability of 21%.

## What is not known yet

- How it does over weeks. On the iPad garbage collection has hardly run except in the power cuts (7,658 blocks).
- A real power cut during a start. Only KVM has seen those.
- What the spare root does when the main one really can't be had. On the iPad it has only been asked for.
- More than one sleep, and longer ones.

## How the root was moved

`ipad/move-root.sh` runs on the PC and drives `ipad/cowftl-move` on the iPad. Called without a step it explains itself. "DFU" stands for the way this iPad is started: the buttons, and a Raspberry Pi Pico on the cable that sends it the loader.

| Step | Writes on the iPad | Way back |
|---|---|---|
| `check` | nothing | |
| `prepare` | the new kernel set, to a folder in `/root` | delete it |
| `slot` | **the boot slot** | `slot-back` |
| `off`, then DFU | nothing: the new kernel finds the old split and waits in its RAM disk | the backup loader starts the old system, then `slot-back` |
| `ram`, `backup` | nothing on the flash: the old root goes to the PC, read-only, and every file is compared | the same |
| `move erase-the-old-root` | **everything but the boot slot** | the backup |
| `off`, then DFU, `after` | what every start writes | [the way back](#the-way-back) |

- Both new roots are made on the PC, out of the backup (`ipad/roottar.py`).
- `/sbin/p105-nand-init` comes last, after every file has been read back from the flash and compared. Stage 1 passes a root without it by, so a half-filled one never starts.
- After a power cut or a broken connection: DFU, `ram`, `move` again.

What `move-root.sh` expects beside this repository on the PC (each has a variable at the top of the script):

- `stage4/realslim-65`, `-64spare` and `-64`: the new kernel set, the spare root's and the one that runs. Each has `zImage`, `p105.dtb`, `overlay.cpio`, `cmdline`, `SHA256SUMS` and `cowftl.kernel`, the new one also `cowftl.ko`;
- `stage4/slot-check.sh` and the new kernel's RAM disk, unpacked;
- `update-boot-slot.sh` (`UPDATER`) and `boot-preload` (`PRELOAD`);
- a backup of the iPad's root, `backups/ubi-rootfs-*.tar.zst`, for the tools the RAM disk lacks, and a Docker image `cascadia-build` with an ARM compiler.

## The way back

Tried in KVM only. From the main system: `other-root spare`, restart. Then in the spare system:

1. `other-root mount`, copy over what has changed, `other-root umount`.
2. Put a kernel set with the old split into `/boot` and, with `P105_ALLOW_OTHER_SPLIT=1`, into the boot slot.
3. Erase cowftl's part: `flash_erase` on the device that `/proc/mtd` calls `apple-nand-raw`, `0 0`. **The main root is gone from here on.** Without this step the driver refuses to write to a flash with the old split.
4. Switch off, start again.
5. `ipad/ubifs-grow` gives the UBIFS root the blocks that were cowftl's. A mounted UBI volume can't grow, so it copies the root into a second volume, compares every file and swaps the names. After the next start `ubifs-grow clean` removes the old volume; `ubifs-grow undo` takes the swap back.
