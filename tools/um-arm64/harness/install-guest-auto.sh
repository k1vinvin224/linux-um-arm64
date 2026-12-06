#!/usr/bin/env bash
# Install umarm-auto (attach the USB adapter and associate wlan0 at boot) into
# a guest image. The image must not be in use: debugfs writes to it directly.
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
SRC=${SRC:-$HERE/../guest}
# This script is also installed into ~/.local/bin, where the relative path
# does not exist; fall back to the source tree when it is still around.
if [ ! -d "$SRC" ]; then
	SRC=$HOME/linux-um-arm64/tools/um-arm64/guest
fi
IMG=${IMG:-$HOME/uml/disk.img}

[ -f "$IMG" ] || { echo "install-guest-auto: no image at $IMG" >&2; exit 2; }
for f in umarm-auto umarm-auto.service; do
	[ -f "$SRC/$f" ] || { echo "install-guest-auto: missing $SRC/$f" >&2; exit 2; }
done

if pgrep -f "ubd0=$IMG" >/dev/null; then
	echo "install-guest-auto: $IMG is in use" >&2
	exit 1
fi

# debugfs writes into a filesystem that still has a dirty journal can produce
# truncated files, so repair before touching it.
e2fsck -fy "$IMG" >/dev/null 2>&1 || true

install_one() {
	local src=$1 dst=$2 mode=$3
	debugfs -w -R "rm $dst" "$IMG" >/dev/null 2>&1 || true
	debugfs -w -R "write $src $dst" "$IMG" >/dev/null
	debugfs -w -R "sif $dst mode $mode" "$IMG" >/dev/null
	debugfs -w -R "sif $dst uid 0" "$IMG" >/dev/null
	debugfs -w -R "sif $dst gid 0" "$IMG" >/dev/null
}

install_one "$SRC/umarm-auto" /usr/local/sbin/umarm-auto 0100755
install_one "$SRC/umarm-auto.service" /etc/systemd/system/umarm-auto.service 0100644
install_one "$SRC/uml-exit.sh" /etc/profile.d/uml-exit.sh 0100644

link=/etc/systemd/system/multi-user.target.wants/umarm-auto.service
if ! debugfs -R "stat $link" "$IMG" 2>/dev/null | grep -q 'Type: symlink'; then
	debugfs -w -R "symlink $link ../umarm-auto.service" "$IMG" >/dev/null
fi

e2fsck -fn "$IMG" >/dev/null 2>&1 || {
	echo "install-guest-auto: filesystem check failed" >&2
	exit 1
}
echo "installed into $IMG"
