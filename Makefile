# SPDX-License-Identifier: GPL-2.0
#
# cowftl - batched delta-logged copy-on-write B-tree FTL
#
#   make test        userspace harness, x86-64, ASan + UBSan (incl. alignment)
#   make test-arm    same harness built for ARMv7-A (armhf, static) in the
#                    cascadia-build container, run under qemu-arm
#   make bench       write amplification / RAM / recovery numbers (not a test)
#   make kmod        kernel modules for the running host kernel
#   make kmod-arm    kernel modules for the iPad kernel tree, ARMKDIR=DIR,
#                    cross-built in the cascadia-build container. The tree is
#                    mounted read-only; its Module.symvers may predate the
#                    zImage, so vmlinux.symvers (same build) is mounted over it.
#   make vmtest      boot the host kernel in KVM and test the modules there
#   make callgraph   ARM call graph from GCC: no recursion, worst-case stack
#   make mutate      re-introduce known bugs; the tests must catch each one
#
# Kernel modules: cowftl.ko (FTL + blk-mq disk over any MTD device) and
# cowftl_simmtd.ko (simulated NAND exposed as an MTD device, with power-cut
# injection), see Kbuild.

SHELL := /bin/bash

ifneq ($(KERNELRELEASE),)
include $(src)/Kbuild
else

CORE   := ftl_delta.c ftl_btree.c ftl_meta.c ftl_io.c
SIM    := ftl_sim.c
USER   := user/kcompat.c tests/ftl_test.c
HDRS   := ftl_core.h ftl_compat.h ftl_sim.h user/kcompat.h
WARN   := -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wshadow \
          -Wcast-align=strict -Wpointer-arith -Wstrict-prototypes -Wvla
CFLAGS ?= -O1 -g
SAN    := -fsanitize=address,undefined,alignment -fno-sanitize-recover=all \
          -fno-omit-frame-pointer
BUILD  := build

KDIR   ?= /lib/modules/$(shell uname -r)/build
ARMKDIR ?= $(HOME)/ipad-mini1/stage4/real-slim
IMAGE  ?= cascadia-build

.PHONY: all test test-arm fsbench-arm bench fuzz kmod kmod-arm vmtest callgraph mutate test-harness mtd-utils clean

all: $(BUILD)/ftl_test

$(BUILD)/ftl_test: $(CORE) $(SIM) $(USER) $(HDRS)
	@mkdir -p $(BUILD)
	$(CC) -std=gnu11 $(CFLAGS) $(WARN) $(SAN) -I. -o $@ $(CORE) $(SIM) $(USER)

test: $(BUILD)/ftl_test
	$(BUILD)/ftl_test $(TESTS)

# long batched writes on a volume that goes round its flash: SEED OPS [...]
# (3 and 42 at 70% live: a commit inside GC, see "Commits inside GC" in the README)
fuzz: $(BUILD)/fuzz_batch
	for i in 1 2 3; do $(BUILD)/fuzz_batch $$i 3000 || exit 1; done
	for i in 3 42; do $(BUILD)/fuzz_batch $$i 3000 128 128 4 70 || exit 1; done

$(BUILD)/fuzz_batch: $(CORE) $(SIM) user/kcompat.c tests/fuzz_batch.c $(HDRS)
	@mkdir -p $(BUILD)
	$(CC) -std=gnu11 -O2 -g $(WARN) -I. -o $@ $(CORE) $(SIM) user/kcompat.c tests/fuzz_batch.c

# 32-bit ARMv7-A, hard float, the iPad's userland ABI. -mno-unaligned-access
# makes the compiler emit only aligned accesses, so any wide load from a byte
# pointer that slipped past the helpers would fault under qemu's alignment
# checking instead of passing silently.
$(BUILD)/ftl_test.armv7: $(CORE) $(SIM) $(USER) $(HDRS)
	@mkdir -p $(BUILD)
	docker run --rm --user $$(id -u):$$(id -g) -v $(CURDIR):/src -w /src $(IMAGE) \
	  arm-linux-gnueabihf-gcc -std=gnu11 -O2 -g -march=armv7-a -mtune=cortex-a9 \
	    -mfpu=neon -mfloat-abi=hard -mno-unaligned-access $(WARN) -static -I. \
	    -o $@ $(CORE) $(SIM) $(USER)

test-arm: $(BUILD)/ftl_test.armv7
	qemu-arm -cpu cortex-a9 $(BUILD)/ftl_test.armv7 $(TESTS)

# File-system timings on the iPad (tests/ipad-fsbench.sh, tests/ipad-appstart.sh).
fsbench-arm: $(BUILD)/fsbench.armv7
$(BUILD)/fsbench.armv7: tests/fsbench.c
	@mkdir -p $(BUILD)
	docker run --rm --user $$(id -u):$$(id -g) -v $(CURDIR):/src -w /src $(IMAGE) \
	  arm-linux-gnueabihf-gcc -std=gnu11 -O2 -march=armv7-a -mtune=cortex-a9 \
	    -mfpu=neon -mfloat-abi=hard $(WARN) -static -o $@ tests/fsbench.c

# Write amplification, RAM and recovery cost on an iPad-shaped volume.
$(BUILD)/ftl_bench: $(CORE) $(SIM) user/kcompat.c tests/ftl_bench.c $(HDRS)
	@mkdir -p $(BUILD)
	$(CC) -std=gnu11 -O2 -g $(WARN) -I. -o $@ $(CORE) $(SIM) user/kcompat.c tests/ftl_bench.c

bench: $(BUILD)/ftl_bench
	$(BUILD)/ftl_bench $(BENCH_ARGS)

# Each kernel target builds in its own copy so x86 and ARM objects never mix.
KSRC   := Kbuild $(CORE) ftl_blk.c ftl_sim.c ftl_simmtd.c ftl_core.h ftl_compat.h ftl_sim.h

kmod:
	@mkdir -p $(BUILD)/kmod-host
	cp -u $(KSRC) $(BUILD)/kmod-host/
	$(MAKE) -C $(KDIR) M=$(CURDIR)/$(BUILD)/kmod-host W=1 modules

# A tree where only zImage was built lacks two things that a module needs.  They are made once; a tree that has them isn't touched
ARMREADY := $(ARMKDIR)/scripts/module.lds $(ARMKDIR)/Module.symvers
$(ARMKDIR)/scripts/module.lds:
	docker run --rm --user $$(id -u):$$(id -g) -v $(ARMKDIR):/kernel $(IMAGE) \
	  make -C /kernel ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- modules_prepare
$(ARMKDIR)/Module.symvers:
	cp $(ARMKDIR)/vmlinux.symvers $@

kmod-arm: $(ARMREADY)
	@mkdir -p $(BUILD)/kmod-arm
	cp -u $(KSRC) $(BUILD)/kmod-arm/
	docker run --rm --user $$(id -u):$$(id -g) \
	  -v $(ARMKDIR):/kernel:ro \
	  -v $(ARMKDIR)/vmlinux.symvers:/kernel/Module.symvers:ro \
	  -v $(CURDIR)/$(BUILD)/kmod-arm:/src -w /src $(IMAGE) \
	  make -C /kernel M=/src ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- W=1 modules

vmtest: kmod
	./tests/vmtest.sh

# Arch's mtd-utils for the VM's runbook rehearsal, no root and no install: the
# package signature is checked with gpg against the Arch keyring file.
MTDU_PKG := mtd-utils-2.3.1-2-x86_64.pkg.tar.zst
MTDU_URL := https://geo.mirror.pkgbuild.com/extra/os/x86_64/$(MTDU_PKG)
mtd-utils:
	@mkdir -p $(BUILD)/mtd-utils/gnupg && chmod 700 $(BUILD)/mtd-utils/gnupg
	cd $(BUILD)/mtd-utils && curl -fsSLO $(MTDU_URL) && curl -fsSLO $(MTDU_URL).sig && \
	  GNUPGHOME=$$PWD/gnupg gpg -q --import /usr/share/pacman/keyrings/archlinux.gpg && \
	  GNUPGHOME=$$PWD/gnupg gpg --verify $(MTDU_PKG).sig $(MTDU_PKG) && \
	  tar --zstd -xf $(MTDU_PKG) usr/bin

# Compiler call graph of the ARM modules: no recursion, worst-case stack.
callgraph: $(ARMREADY)
	@mkdir -p $(BUILD)/kmod-cg
	cp -u $(KSRC) $(BUILD)/kmod-cg/
	docker run --rm --user $$(id -u):$$(id -g) \
	  -v $(ARMKDIR):/kernel:ro \
	  -v $(ARMKDIR)/vmlinux.symvers:/kernel/Module.symvers:ro \
	  -v $(CURDIR)/$(BUILD)/kmod-cg:/src -w /src $(IMAGE) \
	  make -C /kernel M=/src ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- \
	    KCFLAGS=-fcallgraph-info=su modules >/dev/null
	./tests/callgraph.py --selftest $(BUILD)/kmod-cg/ftl_{delta,btree,meta,io,blk}.ci | tail -1
	./tests/callgraph.py $(BUILD)/kmod-cg/ftl_{delta,btree,meta,io,blk}.ci

# Re-introduce known bugs one at a time; the suite must catch every one.
mutate:
	./tests/mutate.py

# The power-loss harness's own refusals and the boot hook's decisions (PC only, no iPad).
test-harness:
	./tests/pl_harness_test.sh
	./tests/boot_hook_test.sh
	./tests/other_root_test.sh

clean:
	rm -rf $(BUILD)

endif
