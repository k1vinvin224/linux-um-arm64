#!/usr/bin/env bash
# Build the minimal Debian 12 + systemd + USB-passthrough guest image.
#
# The host is aarch64, so debootstrap runs NATIVELY (no UML slowdown); the
# rootfs is packed into the ext4 image with `mke2fs -d` (userspace, no root,
# no loop mount, no UML guest, and no dependency on any existing image).
#
# Usage: mk-minimal-image.sh [output.img]   (default ~/uml/disk-minimal.img)
#
# What the image ends up with (USB passthrough + systemd management):
#   systemd as PID 1, uml-console-getty (autologin root on tty0),
#   umarm-auto.service (USB attach + wlan0 watchdog, enabled),
#   systemd-networkd (vec0 + wlan0 DHCP), systemd-resolved (DNS),
#   wpa_supplicant + iw + rtw88 firmware + upstream regulatory.db,
#   static /usr/local/sbin/usbip-attach, uml-exit.sh, TUNA apt sources,
#   zh_CN.UTF-8 locale.
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
TREE=${TREE:-$(cd "$HERE/../../.." && pwd)}
GUEST=$TREE/tools/um-arm64/guest
OUT=${1:-$HOME/uml/disk-minimal.img}
WORK=${WORK:-$(cd "$HERE" && pwd)/../rootfs-min}
MIRROR=${MIRROR:-http://mirrors.tuna.tsinghua.edu.cn/debian}
REGDB=${REGDB:-$GUEST}
ATTACH=${ATTACH:-$HOME/.local/bin/usbip-attach-guest}
BUILD=${BUILD:-$TREE/tools/um-arm64/build}

for f in umarm-auto umarm-auto.service uml-exit.sh uml-console-getty.service \
	10-vec0.network 20-wlan0.network rtw8812a_fw.bin \
	regulatory.db regulatory.db.p7s; do
	[ -f "$GUEST/$f" ] || { echo "mk-minimal-image: missing $GUEST/$f" >&2; exit 1; }
done

# usbip-attach is a static guest binary; build it from the vendored source
# when a prebuilt copy is not supplied. This keeps the image reproducible from
# the repository alone (no ~/Podroid checkout, no leftover ~/.local/bin).
if [ ! -x "$ATTACH" ]; then
	if [ -z "${NDK:-}" ]; then
		for c in /data/data/com.termux/files/usr/opt/android-ndk-* \
		         /opt/android-ndk-* "${HOME}"/Android/Sdk/ndk/*; do
			[ -x "$c/toolchains/llvm/prebuilt/linux-aarch64/bin/clang" ] && NDK=$c
		done
	fi
	CLANG=${NDK:-}/toolchains/llvm/prebuilt/linux-aarch64/bin/clang
	[ -x "$CLANG" ] || {
		echo "mk-minimal-image: usbip-attach not supplied and no NDK found; set ATTACH= or NDK=" >&2
		exit 1
	}
	mkdir -p "$BUILD"
	ATTACH=$BUILD/usbip-attach-guest
	echo "mk-minimal-image: building usbip-attach from usb/usbip-attach.c..."
	"$CLANG" --target=aarch64-linux-android30 -static -O2 \
		-o "$ATTACH" "$TREE/tools/um-arm64/usb/usbip-attach.c"
fi
command -v debootstrap proot mke2fs >/dev/null || {
	echo "mk-minimal-image: apt install debootstrap proot e2fsprogs first" >&2; exit 1; }

echo "mk-minimal-image: debootstrapping $WORK (native, this is the slow part)..."
if [ ! -f "$WORK/bin/bash" ]; then
	rm -rf "$WORK"; mkdir -p "$WORK"
	debootstrap --arch=arm64 --variant=minbase \
		--include=systemd,systemd-sysv,systemd-resolved,dbus,\
wpasupplicant,iw,iproute2,procps,locales,wireless-regdb \
		bookworm "$WORK" "$MIRROR"
else
	echo "mk-minimal-image: reusing existing $WORK"
fi

echo "mk-minimal-image: injecting customizations..."
mkdir -p "$WORK/usr/local/sbin" "$WORK/etc/systemd/system" \
	"$WORK/etc/systemd/system/multi-user.target.wants" \
	"$WORK/etc/profile.d" "$WORK/etc/systemd/network" \
	"$WORK/usr/lib/firmware/rtw88" "$WORK/etc/wpa_supplicant" \
	"$WORK/host" "$WORK/run"

# USB passthrough: watchdog + attach binary + firmware + regdb.
install -m 755 "$GUEST/umarm-auto" "$WORK/usr/local/sbin/umarm-auto"
install -m 755 "$ATTACH" "$WORK/usr/local/sbin/usbip-attach"
install -m 644 "$GUEST/rtw8812a_fw.bin" "$WORK/usr/lib/firmware/rtw88/"
# The kernel was built with CONFIG_CFG80211_REQUIRE_SIGNED_REGDB=y and the
# upstream signing key; the Debian variant does not verify. These are the
# upstream files vendored in guest/, copied out of linux-firmware/regdb.
install -m 644 "$REGDB/regulatory.db" "$WORK/usr/lib/firmware/regulatory.db"
install -m 644 "$REGDB/regulatory.db.p7s" "$WORK/usr/lib/firmware/regulatory.db.p7s"

# systemd units and enablement.
install -m 644 "$GUEST/umarm-auto.service" "$WORK/etc/systemd/system/"
install -m 644 "$GUEST/uml-console-getty.service" "$WORK/etc/systemd/system/"
WANTS=$WORK/etc/systemd/system/multi-user.target.wants
ln -sf ../umarm-auto.service "$WANTS/umarm-auto.service"
ln -sf ../uml-console-getty.service "$WANTS/uml-console-getty.service"
ln -sf /lib/systemd/system/systemd-networkd.service "$WANTS/systemd-networkd.service"
ln -sf /lib/systemd/system/systemd-resolved.service "$WANTS/systemd-resolved.service"
# UML has no tty1 device behind con0; the default getty@tty1 would restart-loop.
ln -sf /dev/null "$WORK/etc/systemd/system/getty@tty1.service"

# Networking + shell environment.
install -m 644 "$GUEST/10-vec0.network" "$WORK/etc/systemd/network/"
install -m 644 "$GUEST/20-wlan0.network" "$WORK/etc/systemd/network/"
install -m 644 "$GUEST/uml-exit.sh" "$WORK/etc/profile.d/uml-exit.sh"
ln -sf /run/systemd/resolve/stub-resolv.conf "$WORK/etc/resolv.conf"
printf 'zh_CN.UTF-8 UTF-8\n' > "$WORK/etc/locale.gen"
printf 'LANG=zh_CN.UTF-8\n' > "$WORK/etc/default/locale"
printf 'LANG=zh_CN.UTF-8\n' > "$WORK/etc/environment"

cat > "$WORK/etc/apt/sources.list" <<'SRCEOF'
deb http://mirrors.tuna.tsinghua.edu.cn/debian bookworm main contrib
deb http://mirrors.tuna.tsinghua.edu.cn/debian bookworm-updates main contrib
deb http://mirrors.tuna.tsinghua.edu.cn/debian-security bookworm-security main contrib
SRCEOF

echo "mk-minimal-image: generating zh_CN.UTF-8 locale via proot..."
# locale-gen wants to build the big locale-archive, which proot cannot
# create here; the directory form (-i/-f --no-archive) works and is
# fully supported by glibc setlocale().
proot -w / -r "$WORK" /usr/bin/env PATH=/usr/sbin:/usr/bin:/sbin:/bin LC_ALL=C \
	/usr/bin/localedef -i zh_CN -f UTF-8 --no-archive zh_CN.UTF-8 >/dev/null
[ -d "$WORK/usr/lib/locale/zh_CN.utf8" ] || {
	echo "mk-minimal-image: locale generation failed" >&2; exit 1; }

rm -f "$WORK/populate.sh"

echo "mk-minimal-image: packing $OUT with mke2fs -d (no root, no guest)..."
rm -f "$OUT"
mke2fs -q -F -t ext4 -b 4096 -d "$WORK" "$OUT" 700M
e2fsck -fn "$OUT" || { echo "mk-minimal-image: fs check failed" >&2; exit 1; }
echo "mk-minimal-image: done -> $OUT"
