#!/usr/bin/env bash
# Build ARCH=um SUBARCH=arm64 on Termux/Android.
#
# Unlike the other harness scripts this assumes the build host is bionic, not
# glibc. bionic's headers lack the ELF_ST_* aliases and ARM relocation
# constants that scripts/mod uses, hide strchrnul/copy_file_range, and Android
# app-data filesystems refuse hardlink(2), which kbuild uses for vmlinux ->
# linux. Each workaround lives in a scratch shim directory, so nothing is
# patched in the tree.
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
TREE=${TREE:-$(cd "$HERE/../../.." && pwd)}
FWDIR=${FWDIR:-$TREE/tools/um-arm64/firmware}
PREFIX=${PREFIX:-/data/data/com.termux/files/usr}
API=${API:-30}
JOBS=${JOBS:-4}
OUT=${OUT:-${TMPDIR:-/tmp}/um-arm64-build}
SHIM=$OUT/shim
mkdir -p "$OUT" "$SHIM"

if [ -z "${NDK:-}" ]; then
	for c in "$PREFIX"/opt/android-ndk-* /opt/android-ndk-* \
	         "${HOME}"/Android/Sdk/ndk/*; do
		[ -x "$c/toolchains/llvm/prebuilt/linux-aarch64/bin/clang" ] && NDK=$c
	done
fi
TOOL=${NDK:-}/toolchains/llvm/prebuilt/linux-aarch64/bin
if [ ! -x "$TOOL/clang" ]; then
	echo "build-termux.sh: no NDK found; set NDK=/path/to/android-ndk" >&2
	exit 2
fi

cat > "$SHIM/clang" <<EOF
#!/bin/sh
exec "$TOOL/clang" "\$@" --target=aarch64-linux-android$API
EOF
cp "$SHIM/clang" "$SHIM/clang++"

cat > "$SHIM/ln" <<EOF
#!/bin/sh
if [ "\$1" = "-f" ] && [ "\$3" = "linux" ]; then
	exec cp -f "\$2" "\$3"
fi
exec "$PREFIX/bin/ln" "\$@"
EOF
chmod +x "$SHIM/clang" "$SHIM/clang++" "$SHIM/ln"

cat > "$SHIM/elf_compat.h" <<'EOF'
#pragma once
#ifndef UM_NO_ELF_COMPAT
#include <elf.h>

#if defined(__ANDROID__)
#include <sys/types.h>
#include <sys/syscall.h>
#include <unistd.h>
#if defined(__NR_copy_file_range)
static inline ssize_t copy_file_range(int fd_in, void *off_in, int fd_out,
				      void *off_out, size_t len,
				      unsigned int flags)
{
	return (ssize_t)syscall(__NR_copy_file_range, fd_in, off_in, fd_out,
				off_out, len, flags);
}
#endif
#endif

#undef ELF32_ST_BIND
#undef ELF32_ST_TYPE
#undef ELF64_ST_BIND
#undef ELF64_ST_TYPE
#define ELF32_ST_BIND(val) (((unsigned int) (val)) >> 4)
#define ELF32_ST_TYPE(val) ((val) & 0xf)
#define ELF64_ST_BIND(val) (((unsigned int) (val)) >> 4)
#define ELF64_ST_TYPE(val) ((val) & 0xf)

#ifndef R_ARM_NONE
#define R_ARM_NONE 0
#endif
#ifndef R_ARM_PC24
#define R_ARM_PC24 1
#endif
#ifndef R_ARM_ABS32
#define R_ARM_ABS32 2
#endif
#ifndef R_ARM_REL32
#define R_ARM_REL32 3
#endif
#ifndef R_ARM_THM_PC22
#define R_ARM_THM_PC22 10
#endif
#ifndef R_ARM_CALL
#define R_ARM_CALL 28
#endif
#ifndef R_ARM_JUMP24
#define R_ARM_JUMP24 29
#endif
#ifndef R_ARM_THM_JUMP24
#define R_ARM_THM_JUMP24 30
#endif
#ifndef R_ARM_MOVW_ABS_NC
#define R_ARM_MOVW_ABS_NC 43
#endif
#ifndef R_ARM_MOVT_ABS
#define R_ARM_MOVT_ABS 44
#endif
#ifndef R_ARM_THM_MOVW_ABS_NC
#define R_ARM_THM_MOVW_ABS_NC 47
#endif
#ifndef R_ARM_THM_MOVT_ABS
#define R_ARM_THM_MOVT_ABS 48
#endif
#ifndef R_ARM_THM_JUMP19
#define R_ARM_THM_JUMP19 51
#endif
#endif /* !UM_NO_ELF_COMPAT */
EOF

export PATH="$SHIM:$TOOL:$PATH"
export HOSTCC=$PREFIX/bin/clang
export HOSTCXX=$PREFIX/bin/clang++

ARGS=(-C "$TREE" ARCH=um SUBARCH=arm64 LLVM=1
      HOSTCC="$HOSTCC" HOSTCXX="$HOSTCXX"
      HOSTCFLAGS="-D_GNU_SOURCE -include $SHIM/elf_compat.h"
      "HOSTCFLAGS_asn1_compiler.o=-idirafter \$(srctree)/include -DUM_NO_ELF_COMPAT")

if [ ! -f "$TREE/.config" ]; then
	make "${ARGS[@]}" arm64_defconfig </dev/null
	# Layer on the fragments that make this a phone kernel: SMP (ncpus=),
	# 16 KB guest pages (Android 15+ hosts), and the USB-passthrough stack
	# (vhci-hcd + rtw88). arm64_defconfig alone has none of these, so a
	# fresh clone built without this step has no USB/IP and no WiFi.
	"$PREFIX/bin/bash" "$TREE/scripts/kconfig/merge_config.sh" -m -O "$TREE" \
		"$TREE/.config" \
		"$TREE/tools/um-arm64/config/smp.config" \
		"$TREE/tools/um-arm64/config/page16k.config" \
		"$TREE/tools/um-arm64/config/usb-wifi.config"
fi

# regulatory.db is embedded so cfg80211 can load it before the rootfs is
# mounted; otherwise the boot-time request fails (-2) and is never retried.
"$PREFIX/bin/bash" "$TREE/scripts/config" --file "$TREE/.config" \
	-e STATIC_LINK -e UML_NET_VECTOR \
	-e NEW_LEDS -e LEDS_CLASS \
	-e CFG80211_REQUIRE_SIGNED_REGDB \
	-e EXTRA_FIRMWARE \
	--set-str EXTRA_FIRMWARE 'regulatory.db regulatory.db.p7s' \
	--set-str EXTRA_FIRMWARE_DIR "$FWDIR"
make "${ARGS[@]}" olddefconfig </dev/null

make "${ARGS[@]}" -j"$JOBS"

echo "built: $TREE/linux"
