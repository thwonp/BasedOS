#!/bin/sh
# Developer install of BasedOS v0 next to stock, run ON the device under stock.
#   install-dev.sh <dir with rootfs.squashfs, initrd.uimg, boot.scr>
#                              (tools/wsl/build.sh's out/)
#   install-dev.sh revert      put stock's boot.scr back (stock boots again)
#
# A fresh setup (docs/plan.md, Architecture): adds /flash/basedos/ (p1) and
# /storage/basedos-data/ (p2), puts BasedOS's own boot.scr in place of stock's and keeps stock's
# copy beside it as /flash/boot.scr.stock. In basedos/: the initrd and the system layer
# (rootfs.squashfs). Stock's SYSTEM, Image, DTBs and /storage stay as they are; BasedOS
# boots stock's kernel and DTBs and mounts its SYSTEM read-only, in place (docs/plan.md,
# Architecture), so the system layer must be made for this stock build (its needs-stock).
# Copies stock's SSH host keys (same fingerprint) into basedos-data; they stay on the device.
# (BasedOS's own Wi-Fi reads stock's saved networks in place: basedos-config.)
set -eu
DATA=/storage/basedos-data
die() { echo "ERROR: $*" >&2; exit 1; }

[ "$(readlink -f /sys/block/mmcblk0 | grep -o 2a330000.mmc)" = 2a330000.mmc ] || die "mmcblk0 isn't the eMMC"
# eMMC p1 is /flash under stock and /boot under BasedOS.
P1=$(awk '$1 == "/dev/mmcblk0p1" { print $2; exit }' /proc/mounts)
[ -n "$P1" ] || die "eMMC p1 isn't mounted (running from the rescue card?)"

rw() { mount -o remount,rw $P1; }
ro() { sync; mount -o remount,ro $P1; }

# put <src> <dst>: replace dst so that a power cut at any point leaves either the old or the
# new file, never a short one: write dst.new, sync, re-read it from the card (not the page
# cache), then rename over dst and sync again.
put() {
	cp "$1" "$2.new" || die "copy to $2.new failed"
	sync
	echo 3 > /proc/sys/vm/drop_caches
	[ "$(md5sum < "$1")" = "$(md5sum < "$2.new")" ] || { rm -f "$2.new"; die "$2.new does not match $1"; }
	mv "$2.new" "$2" || die "rename to $2 failed"
	sync
}

if [ "${1:-}" = revert ]; then
	[ -f $P1/boot.scr.stock ] || die "no saved stock boot.scr"
	rw; put $P1/boot.scr.stock $P1/boot.scr; ro
	echo "stock boot.scr restored; reboot to boot stock"
	exit 0
fi

SRC=${1:?usage: $0 <dir> | revert}
[ -d /storage/.cache ] || die "install from stock (it reads stock's /storage)"
for f in rootfs.squashfs initrd.uimg boot.scr; do [ -s "$SRC/$f" ] || die "missing $SRC/$f"; done
# The stock build the system layer is made for (usr/share/basedos/needs-stock) against this one.
mkdir -p /tmp/.needs-stock
mount -t squashfs -o ro,loop "$SRC/rootfs.squashfs" /tmp/.needs-stock || die "$SRC/rootfs.squashfs does not mount"
NEED=$(cat /tmp/.needs-stock/usr/share/basedos/needs-stock 2>/dev/null || true)
umount /tmp/.needs-stock
HAVE=$(sed -n 's/^BUILD_ID="\{0,1\}\([0-9a-f]*\)"\{0,1\}$/\1/p' /etc/os-release)
[ -n "$NEED" ] || die "$SRC/rootfs.squashfs names no stock build (an older BasedOS, made for its own vendor set)"
[ "$NEED" = "$HAVE" ] || die "$SRC/rootfs.squashfs is made for stock build $NEED; this stock is ${HAVE:-unknown}"
[ "$(md5sum < $P1/boot.scr)" = "$(md5sum < $SRC/boot.scr)" ] && echo "(BasedOS boot.scr already installed)"

rw
trap ro EXIT
mkdir -p $P1/basedos
if [ ! -f $P1/boot.scr.stock ]; then
	# Never save BasedOS's own script as "stock": revert would then be a no-op.
	dd if=$P1/boot.scr bs=72 skip=1 2>/dev/null | grep -q "BasedOS" &&
		die "boot.scr is already BasedOS's and there is no saved stock copy"
	put $P1/boot.scr $P1/boot.scr.stock
fi
# The system layer and initrd first; boot.scr, which switches the device over, only once they
# verify.
put "$SRC/rootfs.squashfs" $P1/basedos/rootfs.squashfs
put "$SRC/initrd.uimg" $P1/basedos/initrd.uimg
put "$SRC/boot.scr" $P1/boot.scr
echo "p1: $(ls $P1/basedos | tr '\n' ' ')"

mkdir -p $DATA/ssh
chmod 700 $DATA/ssh
for k in /storage/.cache/ssh/ssh_host_ed25519_key /storage/.cache/ssh/ssh_host_rsa_key; do
	[ -f $k ] && [ ! -f $DATA/ssh/${k##*/} ] && cp $k $k.pub $DATA/ssh/ 2>/dev/null || true
done
chmod 600 $DATA/ssh/*_key 2>/dev/null || true

echo "p2: $(ls -A $DATA | tr '\n' ' ')"
echo "installed. Reboot to start BasedOS. To go back: $0 revert (from stock or BasedOS)."
