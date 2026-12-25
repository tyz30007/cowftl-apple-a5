#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# ipad/install-ipad.sh - install cowftl into the iPad's root; it loads at boot.
#
#   ipad/install-ipad.sh [install]   from the PC, over ssh (default root@10.55.0.2)
#   ipad/install-ipad.sh uninstall   remove the module and the boot script
#
# install, each step checked before the next:
#   1. the target kernel is the one the module was built for (vermagic = uname -r,
#      build number = the kernel tree's .version), with the apple_ftl.mtd_raw
#      split (apple-nand-raw in /proc/mtd);
#   2. copies, each to FILE.new, sha256-compared, then renamed (the previous
#      file is kept in /root/predeploy-cowftl-DATE/ first):
#        /lib/modules/$(uname -r)/extra/cowftl.ko  (+ cowftl.kernel = the target
#                                                   uname -v, which cowftl-boot checks)
#        /usr/local/sbin/cowftl-boot
#        /etc/cascadia/cowftl.conf                 (only if missing)
#      and runs depmod, so `modprobe cowftl mtd=apple-nand-raw` works too;
#   3. reports whether this boot's stage2 starts cowftl-boot. The hook is part of
#      the kernel image (ipad/p105-stage2-cowftl-hook.patch in the initramfs
#      stage2, kernel #50 on): stage 1 copies its own stage2 over the root's at
#      every boot, so an edit to the root's copy would not survive a reboot;
#   4. loads it now with cowftl-boot, as the boot will.
# FOR_KERNEL="#N SMP PREEMPT ..." installs for the kernel the NEXT boot will run
# (same uname -r; KTREE/.version = N; the string is that tree's UTS_VERSION in
# include/generated/utsversion.h): nothing is loaded now, cowftl-boot loads it
# at that kernel's first boot and refuses under any other.
# Environment: SSH (default "ssh -o BatchMode=yes root@10.55.0.2"),
#              KO (default build/kmod-arm/cowftl.ko), KTREE (default ../stage4/real-slim).
set -euo pipefail
cd "$(dirname "$0")/.."
read -r -a SSHC <<< "${SSH:-ssh -o BatchMode=yes root@10.55.0.2}"
KO=${KO:-build/kmod-arm/cowftl.ko}
KTREE=${KTREE:-../stage4/real-slim}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/cowftl-install.XXXXXX")
trap 'rm -rf "$TMP"' EXIT
on() { "${SSHC[@]}" "$@"; }
die() { echo "install-ipad: $*" >&2; exit 1; }
BK=/root/predeploy-cowftl-$(date +%Y%m%d-%H%M%S)

# put SRC DST MODE: atomic, hash-checked, previous copy kept in $BK
put() {
    local src=$1 dst=$2 mode=$3 want got
    want=$(sha256sum "$src" | cut -d' ' -f1)
    got=$(on "mkdir -p '$BK' '$(dirname "$dst")' && { [ ! -e '$dst' ] || cp -p '$dst' '$BK/'; } &&
              cat > '$dst.new' && chmod $mode '$dst.new' && sha256sum '$dst.new' | cut -d' ' -f1" < "$src")
    [ "$got" = "$want" ] || { on "rm -f '$dst.new'"; die "$dst: copied $got, expected $want"; }
    on "mv -f '$dst.new' '$dst'"
    echo "installed $dst (${want:0:16})"
}

uninstall() {
    on 'set -e; if grep -q "^cowftl " /proc/modules; then
            grep -q "^/dev/cowftl0 " /proc/mounts && { echo "cowftl0 is mounted: umount it first"; exit 1; }
            rmmod cowftl; echo "unloaded"; fi
        k=/lib/modules/$(uname -r); rm -f $k/extra/cowftl.ko $k/extra/cowftl.kernel /usr/local/sbin/cowftl-boot /usr/local/sbin/cowftl-guard
        touch $k/modules.builtin; depmod
        echo "removed the module, /usr/local/sbin/cowftl-boot and cowftl-guard (the image hook does nothing without them)"'
}

[ "${1:-install}" = uninstall ] && { uninstall; exit 0; }
[ "${1:-install}" = install ] || die "usage: $0 [install|uninstall]"

# 1. the right kernel
[ -f "$KO" ] || die "$KO missing: make kmod-arm"
vm=$(modinfo -F vermagic "$KO" | cut -d' ' -f1)
krel=$(on 'uname -r'); running=$(on 'uname -v')
kver=${FOR_KERNEL:-$running}
[ "$vm" = "$krel" ] || die "module vermagic $vm, iPad runs $krel"
[ -f "$KTREE/.version" ] || die "$KTREE/.version missing: set KTREE to the tree the module was built against"
[ "${kver%% *}" = "#$(cat "$KTREE/.version")" ] ||
    die "the module was built against kernel build #$(cat "$KTREE/.version"), installing for '$kver'"
on 'grep -q "\"apple-nand-raw\"$" /proc/mtd' || die "no apple-nand-raw on the iPad (kernel command line without apple_ftl.mtd_raw=N)"
# busybox depmod takes every file with .ko in its name for a module: an old copy beside it becomes "cowftl"
old=$(on "ls /lib/modules/$krel/extra 2>/dev/null | grep '^cowftl[.]ko.' || true")
[ -z "$old" ] || die "old copies beside the module, move them away first: $(echo $old)"
echo "kernel: $krel; running '$running'; installing for '$kver'; apple-nand-raw present"

# 2. the files
put "$KO" "/lib/modules/$krel/extra/cowftl.ko" 0644
printf '%s\n' "$kver" > "$TMP/cowftl.kernel"
put "$TMP/cowftl.kernel" "/lib/modules/$krel/extra/cowftl.kernel" 0644
put ipad/cowftl-boot /usr/local/sbin/cowftl-boot 0755
put ipad/cowftl-guard /usr/local/sbin/cowftl-guard 0755
if ! on '[ -e /etc/cascadia/cowftl.conf ]'; then
    printf '# module parameters for cowftl-boot (insmod cowftl.ko $OPTS)\nOPTS="mtd=apple-nand-raw"\n' > "$TMP/cowftl.conf"
    put "$TMP/cowftl.conf" /etc/cascadia/cowftl.conf 0644
fi
# busybox depmod wants modules.builtin, which a kernel with no modules lacks
on "touch /lib/modules/$krel/modules.builtin && depmod $krel && grep -q '^extra/cowftl.ko:' /lib/modules/$krel/modules.dep" ||
    die "depmod failed"
echo "depmod: cowftl in modules.dep"

# 3. the boot hook (kernel image)
if on 'grep -q "/usr/local/sbin/cowftl-boot" /sbin/p105-stage2'; then
    echo "this boot's stage2 starts cowftl-boot"
else
    echo "NOTE: this boot's stage2 has no cowftl hook: cowftl loads at boot only under a kernel whose initramfs"
    echo "      stage2 has ipad/p105-stage2-cowftl-hook.patch (#50 on); modprobe works meanwhile"
fi

# 4. load it now, the way the boot will (not when installing for the next kernel)
if [ "$kver" = "$running" ]; then
    on '/usr/local/sbin/cowftl-boot; ls -l /dev/cowftl0'
else
    echo "installed for '$kver': cowftl-boot loads it at that kernel's first boot (it refuses under '$running')"
fi
echo "backups of replaced files: $BK"
