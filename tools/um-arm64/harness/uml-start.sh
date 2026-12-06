#!/usr/bin/env bash
# uml-start -- boot the Debian UML guest with slirp networking and, when asked,
# export the USB WiFi adapter through podroid-usbipd first.
#
# The host side of the adapter is the part that needs privileges: termux-usb
# shows the permission dialog, hands usbipd an already-open usbfs descriptor,
# and usbipd listens on 127.0.0.1:$USB_PORT. The guest connects to that through
# slirp's 10.0.2.2 gateway and attaches it to vhci_hcd with usbip-attach.
set -euo pipefail

UML_DIR=${UML_DIR:-$HOME/uml}
KERNEL=${KERNEL:-$HOME/linux-um-arm64/linux}
NCPUS=${NCPUS:-8}
MEM=${MEM:-1024M}
USB_PORT=${USB_PORT:-3240}
USB_DEV=${USB_DEV:-}
USB_VID=${USB_VID:-}
USB_PID=${USB_PID:-}
IMAGE_OPT=${IMAGE:-}
INIT_ARG=
EXTRA=()
USE_USB=1
USE_WIFI=1
VERBOSE=0
KEEP_USB=0
FORCE=0
USB_TERM_PID=
USB_STARTED=0
USB_WRAP=
USB_LOG=
USB_REC=
USB_WATCH_PID=
SHARE=${SHARE:-$UML_DIR/share}
SSID=${SSID:-}
PSK=${PSK:-}

usage() {
	cat <<'EOF'
usage: uml-start [options] [-- extra-kernel-args...]

  -d, --dir DIR       runtime dir (default: ~/uml)
  -i, --image IMG     disk image (default: DIR/disk.img, else the known image)
  -k, --kernel BIN    kernel binary (default: ~/linux-um-arm64/linux)
  -n, --ncpus N       virtual CPUs (default: 8; "auto" lets the kernel decide)
  -m, --mem SIZE      guest memory (default: 1024M)
      --init PATH     guest init, e.g. /umarm-init to skip systemd
  -u, --usb-port N    host usbipd port (default: 3240)
  -U, --usb-dev PATH  usbfs path for termux-usb (default: first listed)
      --usb-id VID PID  request the device by id instead of path
      --no-usb        do not start usbipd
      --keep-usb      leave usbipd running when the guest exits
      --ssid NAME     Wi-Fi SSID to write into the shared credentials file
      --psk PASSWORD  Wi-Fi passphrase (used with --ssid)
      --share DIR     hostfs directory shared with the guest (default: DIR/share)
      --no-wifi       do not auto-attach/associate wlan0 at boot
      --verbose       show kernel/systemd boot messages (default: quiet)
      --force         boot even if another guest appears to use the image
  -h, --help          this text

Everything is also settable in the environment: UML_DIR, IMAGE, KERNEL,
NCPUS, MEM, USB_PORT, USB_DEV, USB_VID, USB_PID, SHARE, SSID, PSK.
EOF
}

say() { printf 'uml-start: %s\n' "$*" >&2; }
die() { say "$*"; exit 1; }

while [ $# -gt 0 ]; do
	case "$1" in
	-d|--dir) UML_DIR=${2:?}; shift 2 ;;
	-i|--image) IMAGE_OPT=${2:?}; shift 2 ;;
	-k|--kernel) KERNEL=${2:?}; shift 2 ;;
	-n|--ncpus) NCPUS=${2:?}; shift 2 ;;
	-m|--mem) MEM=${2:?}; shift 2 ;;
	--init) INIT_ARG=${2:?}; shift 2 ;;
	-u|--usb-port) USB_PORT=${2:?}; shift 2 ;;
	-U|--usb-dev) USB_DEV=${2:?}; shift 2 ;;
	--usb-id) USB_VID=${2:?}; USB_PID=${3:?}; shift 3 ;;
	--ssid) SSID=${2:?}; shift 2 ;;
	--psk) PSK=${2:?}; shift 2 ;;
	--share) SHARE=${2:?}; shift 2 ;;
	--no-usb) USE_USB=0; shift ;;
	--no-wifi) USE_WIFI=0; shift ;;
	--verbose) VERBOSE=1; shift ;;
	--keep-usb) KEEP_USB=1; shift ;;
	--force) FORCE=1; shift ;;
	-h|--help) usage; exit 0 ;;
	--) shift; EXTRA=("$@"); break ;;
	*) die "unknown option: $1 (try --help)" ;;
	esac
done

if [ -n "$IMAGE_OPT" ]; then
	IMAGE=$IMAGE_OPT
else
	IMAGE=$UML_DIR/disk.img
fi

UMSLIRP=${UMSLIRP:-$(command -v umslirp || true)}
[ -n "$UMSLIRP" ] || die "umslirp not found in PATH"
# A copy of this script may outlive the source tree; fall back to the kernel
# installed alongside the other tools.
if [ ! -x "$KERNEL" ]; then
	KERNEL=$(command -v linux || true)
fi
[ -x "$KERNEL" ] || die "kernel not executable: $KERNEL"
[ -f "$IMAGE" ] || die "disk image not found: $IMAGE"

mkdir -p "$UML_DIR/logs"

# Bash's /dev/tcp is unavailable in Termux bash, so probe with nc.
port_open() { nc -z -w1 127.0.0.1 "$1" >/dev/null 2>&1; }

image_in_use() {
	local real given
	real=$(readlink -f "$IMAGE")
	given=$IMAGE
	pgrep -f "ubd0=($real|$given)( |\$)" >/dev/null 2>&1
}

if image_in_use && [ "$FORCE" -eq 0 ]; then
	die "another guest appears to use $IMAGE; stop it or pass --force"
fi

# An emergency stop (kill/SIGTERM) leaves the journal dirty; repair before
# mounting it read-write again.
if ! image_in_use && command -v e2fsck >/dev/null 2>&1; then
	e2fsck -p "$IMAGE" >/dev/null 2>&1 ||
		e2fsck -fy "$IMAGE" >/dev/null 2>&1 || true
fi

start_usbipd() {
	local dev list cb log pid waited rec cur prev

	command -v podroid-usbipd >/dev/null || die "podroid-usbipd not in PATH"
	command -v termux-usb >/dev/null || die "termux-usb not in PATH"

	rec=$UML_DIR/logs/usbipd-$USB_PORT.dev

	if port_open "$USB_PORT"; then
		cur=$(termux-usb -l 2>/dev/null | tr -d '[]" ' | tr ',' '\n' |
			grep '^/dev/bus/usb/' | head -n 1 || true)
		prev=$(cat "$rec" 2>/dev/null || true)
		if [ -n "$cur" ] && [ -n "$prev" ] && [ "$cur" != "$prev" ]; then
			# The adapter re-enumerated (replug or reset); the listening
			# usbipd still holds the old fd and can never serve it.
			say "usbipd holds $prev but the device is now $cur; restarting"
			# The argv carries "127.0.0.1 3240" (the colon is not in
			# /proc/*/cmdline here), so match the exact process name.
			pkill -x podroid-usbipd 2>/dev/null || true
			pkill -f "uml/usbipd-wrap-$USB_PORT.sh" 2>/dev/null || true
			sleep 1
		else
			say "usbipd already listening on 127.0.0.1:$USB_PORT"
			return 0
		fi
	fi

	if [ -n "$USB_DEV" ]; then
		dev=$USB_DEV
	elif [ -n "$USB_VID" ] && [ -n "$USB_PID" ]; then
		dev=
	else
		list=$(termux-usb -l 2>/dev/null |
			tr -d '[]" ' | tr ',' '\n' |
			grep '^/dev/bus/usb/' || true)
		dev=$(printf '%s\n' "$list" | head -n 1)
	fi

	# termux-usb execs the callback directly, without a shell, so the fd
	# variable cannot be expanded in the -e string. Run a wrapper script
	# instead; with -E it receives TERMUX_USB_FD in its environment.
	local wrap=$UML_DIR/usbipd-wrap-$USB_PORT.sh
	{
		printf '#!/bin/sh\n'
		printf 'exec podroid-usbipd -f "$TERMUX_USB_FD" -l 127.0.0.1:%s\n' "$USB_PORT"
	} > "$wrap"
	chmod 700 "$wrap"
	cb=$wrap
	log=$UML_DIR/logs/usbipd-$USB_PORT.log
	USB_WRAP=$wrap
	USB_LOG=$log
	USB_REC=$rec

	if [ -n "$dev" ]; then
		printf '%s\n' "$dev" > "$rec"
		say "requesting $dev"
		termux-usb -r -E -e "$cb" "$dev" >"$log" 2>&1 &
	elif [ -n "$USB_VID" ] && [ -n "$USB_PID" ]; then
		say "requesting $USB_VID:$USB_PID"
		termux-usb -r -E -e "$cb" "$USB_VID" "$USB_PID" >"$log" 2>&1 &
	else
		say "no USB device found; booting without it"
		return 0
	fi
	USB_TERM_PID=$!

	waited=0
	while [ "$waited" -lt 60 ]; do
		if port_open "$USB_PORT"; then
			USB_STARTED=1
			say "usbipd ready on 127.0.0.1:$USB_PORT (log: $log)"
			return 0
		fi
		sleep 1
		waited=$((waited + 1))
	done

	say "timed out waiting for usbipd; see $log"
	return 0
}

# The adapter can re-enumerate (RF power spike, replug). The patched usbipd
# exits when its fd goes stale, which closes the port; re-request the device on
# the new node. Android revokes the per-device USB permission on re-enumeration,
# so this pops the system dialog again and waits for the user to accept.
watch_usbipd() {
	local dev
	while :; do
		kill -0 $$ 2>/dev/null || return 0	# launcher gone
		sleep 1
		if port_open "$USB_PORT"; then
			continue
		fi
		if pgrep -f "usbipd-wrap-$USB_PORT.sh" >/dev/null 2>&1; then
			continue
		fi
		dev=$(termux-usb -l 2>/dev/null | tr -d '[]" ' | tr ',' '\n' |
			grep '^/dev/bus/usb/' | head -n 1 || true)
		if [ -z "$dev" ]; then
			continue
		fi
		say "usbipd lost; requesting $dev again"
		printf '%s\n' "$dev" > "$USB_REC"
		termux-usb -r -E -e "$USB_WRAP" "$dev" >"$USB_LOG" 2>&1 &
		sleep 1
	done
}

cleanup() {
	if [ -n "$USB_WATCH_PID" ]; then
		kill "$USB_WATCH_PID" 2>/dev/null || true
	fi
	if [ "$USB_STARTED" -eq 1 ] && [ "$KEEP_USB" -eq 0 ]; then
		pkill -x podroid-usbipd 2>/dev/null || true
	fi
	if [ -n "$USB_TERM_PID" ]; then
		kill "$USB_TERM_PID" 2>/dev/null || true
	fi
}
trap cleanup EXIT INT TERM HUP

if [ "$USE_USB" -eq 1 ]; then
	start_usbipd
	if [ "$USB_STARTED" -eq 1 ]; then
		watch_usbipd &
		USB_WATCH_PID=$!
	fi
fi

kargs=("ubd0=$IMAGE" root=/dev/ubda rw "mem=$MEM"
       con0=fd:0,fd:1 console=tty0)
if [ "$VERBOSE" -eq 0 ]; then
	# Keep the console for the login shell and umarm-auto's own messages;
	# kernel and systemd status output is suppressed (journal still has it).
	kargs+=("quiet" "systemd.show_status=0" "systemd.log_target=journal")
fi
if [ "$NCPUS" != auto ]; then
	kargs+=("ncpus=$NCPUS")
fi
if [ -n "$INIT_ARG" ]; then
	kargs+=("init=$INIT_ARG")
fi

if [ "$USE_WIFI" -eq 1 ]; then
	mkdir -p "$SHARE"
	chmod 700 "$SHARE"

	if [ -n "$SSID" ] && [ -n "$PSK" ]; then
		esc() { printf '%s' "$1" | sed 's/\\/\\\\/g; s/"/\\"/g'; }
		umask 077
		{
			printf 'ctrl_interface=/run/wpa_supplicant\n'
			printf 'update_config=1\n\nnetwork={\n'
			printf '    ssid="%s"\n' "$(esc "$SSID")"
			if printf '%s' "$PSK" | grep -Eq '^[0-9a-fA-F]{64}$'; then
				printf '    psk=%s\n' "$PSK"
			else
				printf '    psk="%s"\n' "$(esc "$PSK")"
			fi
			printf '}\n'
		} > "$SHARE/wpa_supplicant.conf"
		say "wrote $SHARE/wpa_supplicant.conf"
	fi

	# The guest's umarm-auto.service mounts this with hostfs=, copies the
	# credentials if present, then attaches the adapter and associates wlan0.
	# net.ifnames=0 keeps udev from renaming wlan0 to wlx<mac>, which would
	# stop 20-wlan0.network from ever matching.
	kargs+=("hostfs=$SHARE" "umarm.wifi=1" "net.ifnames=0")
fi

kargs+=("${EXTRA[@]}")

say "kernel $KERNEL"
say "image  $IMAGE"
say "cpus   $NCPUS, memory $MEM"
if [ "$USE_WIFI" -eq 1 ]; then
	say "wifi   auto-attach on boot (share: $SHARE)"
fi

"$UMSLIRP" -- "$KERNEL" "${kargs[@]}"
