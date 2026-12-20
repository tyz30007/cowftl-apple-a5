<p align="center">
  <img src="assets/CowFTL.png" alt="CowFTL Project Mascot" width="280">
</p>

# cowftl — Copy-on-Write Flash Translation Layer & Apple A5 Performance Stack

`cowftl` is an out-of-tree Linux kernel block device (`cowftl.ko`) and companion runtime optimization suite built for **Apple A5 (S5L8942X / P105AP — iPad mini 1)** dual-bus H2FMI PPN SLC NAND flash, designed to coexist safely alongside UBIFS on Cascadia Linux.

<p align="center">
  <img src="assets/cowftl-benchmarks.svg" alt="CowFTL Apple A5 Performance Overview" width="100%">
</p>

## Key Capabilities

- **Copy-on-Write B-Tree FTL (`ftl_btree.c`, `ftl_meta.c`, `ftl_delta.c`):** Crash-safe, power-loss-tested CoW B-tree with write-ahead memdelta buffering, superblock sequence checkpointing, and live integrity verification (`/sys/kernel/debug/cowftl/check`).
- **True H2FMI Twin-Bus Scatter-Gather I/O (`patches/0001-apple-mtd-twin-bus-batch-io.patch`):** Exports `apple_mtd_read_batch()` and `apple_mtd_prog_batch()` so `cowftl` overlaps 4-page batched `FTL_CST_USER` reads and writes across both NAND buses simultaneously.
- **Dual-Core Parallel LZ4 Decode & Write Coalescing (`ftl_blk.c`, `ftl_io.c`):** Queued write-bio coalescing and dual-core Cortex-A9 parallel LZ4 decompression (`k >= 16` pages) for compressed extent reads.
- **Fail-Safe Hot-Library Offload (`ipad/cowftl-boot`):** Read-only bind-mounts the largest desktop shared libraries (`libwebkit2gtk`, `libgallium`, `libjavascriptcoregtk`, `libgtk-3` — `113.2 MiB`) off twin-bus `cowftl0` with strict byte-size verification before falling back safely to UBIFS.
- **AIC1 IRQ & I2C Kernel Fixes (`patches/0002-aic1-irq-eoi-affinity-and-i2c-flush.patch`):** Adds `wmb()` in `aic1_irq_eoi()`, implements `.irq_set_affinity` on `aic1_chip` for dual-core IRQ balancing, removes dead CPU0 `0x2004` MMIO reads and boot `mdelay(50)`, and flushes posted APB writes in `i2c-s5l8940x`.
- **Runtime & Network Stack (`ipad/sysctl.conf`, `ipad/desktop-labwc`, `patches/0003-p105-stage2-cowftl-and-tuning.patch`):** `ondemand` CPU governor (`io_is_busy=1`), UBIFS `no_chk_data_crc`, zram/VM tuning, `fq` + BBR TCP congestion control, persistent Mesa SGX543 shader cache on `/mnt/cowftl/mesa-cache`, and early pre-Wayland `cowftl-boot`.

---

## Verified Benchmarks (Apple iPad mini 1, S5L8942X 2× Cortex-A9 @ 1 GHz, Kernel 6.12)

| Metric | Before | After (Twin-Bus + `#30`) | Gain |
|---|---|---|---|
| Cold compressed sequential read (`cowftl0`) | `15.3 MiB/s` | **`30.97 MiB/s`** | **2.02×** |
| Compressed sequential write (`cowftl0`) | `8.2 MiB/s` | **`16.81 MiB/s`** | **2.05×** |
| Cold launch: `foot` | `147 ms` | **`48 ms`** | **3.06×** |
| Cold launch: `fuzzel` | `275 ms` | **`69 ms`** | **3.99×** |
| Cold launch: `pcmanfm` | `361 ms` | **`99 ms`** | **3.65×** |
| Cold launch: `badwolf` (WebKit2GTK) | `1943 ms` | **`1375 ms`** | **1.41×** |
| Idle AIC1 spurious `Err` IRQs (per 5s) | `+41..52` | **`+1`** | **~98% reduction** |
| `cowftl0` boot attach & replay | — | **`0.74 s`** (`tree ok (0), 30,968 keys`) | Cold-boot verified |

---

## Repository Layout

```text
├── ftl_*.c / ftl_*.h         # Core cowftl B-tree, delta log, twin-bus I/O, block driver
├── Kbuild / Makefile         # Kernel module + host userspace simulator & test builds
├── patches/
│   ├── 0001-apple-mtd-twin-bus-batch-io.patch      # apple_mtd_read_batch / prog_batch
│   ├── 0002-aic1-irq-eoi-affinity-and-i2c-flush.patch
│   └── 0003-p105-stage2-cowftl-and-tuning.patch
├── ipad/
│   ├── cowftl-boot           # Mounts /dev/cowftl0, bind-mounts hotlibs & /home/browser
│   ├── desktop-labwc         # Wayland launcher with hotlibs wait + persistent Mesa cache
│   ├── sysctl.conf           # VM/zram + fq/BBR TCP tuning
│   └── install-ipad.sh       # Deployment helper
├── tools/                    # p105-prefetchd, p105-oomguard, badwolf-wrapper, p105-clock
├── tests/                    # Host unit/power-loss tests & on-device benchmark suite
├── user/                     # Userspace kernel-compat shim (kcompat.c / kcompat.h)
├── AGENTS.md                 # Instructions & safety invariants for AI coding agents
└── CLAUDE.md                 # Symlink to AGENTS.md
```

---

## Building & Testing

### 1. Host Userspace Simulator & Unit Tests (No Hardware Needed)
```bash
make test
```

### 2. Cross-Compiling `cowftl.ko` for ARMv7 (`P105AP` / Kernel 6.12)
Apply `patches/0001-apple-mtd-twin-bus-batch-io.patch` and `patches/0002-aic1-irq-eoi-affinity-and-i2c-flush.patch` to your Cascadia A5 Linux tree, build your kernel (`zImage`), then build the out-of-tree module against that kernel build tree:

```bash
make -C /path/to/linux-build M="$PWD" ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- modules
```

### 3. Deploying & Verifying on Device
```bash
# Copy module and stamp matching kernel version
scp -O cowftl.ko root@10.55.0.2:/lib/modules/$(ssh root@10.55.0.2 uname -r)/extra/cowftl.ko
ssh root@10.55.0.2 'uname -v > /lib/modules/$(uname -r)/extra/cowftl.kernel'

# Verify B-tree & block reference counts live
ssh root@10.55.0.2 'cat /sys/kernel/debug/cowftl/check'
# Expected: tree ok (0), <N> keys; counts ok (0)
```

> **Note:** On Apple A5 / P105AP devices booted via Pico + iBoot reserved MTD boot slot, always run `/usr/local/bin/update-boot-slot` on the iPad after updating `/boot/zImage` so the reserved SLC boot partition stays in sync.

## AI Coding Agents

See [AGENTS.md](AGENTS.md) for strict hardware invariants, MTD safety rules, build commands, and known traps before modifying kernel or FTL code.

## License

GPL-2.0-only (see [LICENSE](LICENSE)).
