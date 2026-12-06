# USB passthrough (USB/IP) for the UML guest

Passes a physical USB WiFi adapter (Realtek RTL8812AU, `0bda:8812`) plugged
into the phone's OTG port into the UML guest as a `wlan0`, driven by the
in-tree `rtw88_8812au` driver. Full operation manual:
`doc/110-boot-and-usb-wifi.md`; design notes: `doc/100-usb.md`;
progress: `doc/120-progress-summary.md`.

## Files here

| file | role |
| --- | --- |
| `podroid-usbipd.c` | host side: USB/IP server. Speaks usbfs on an fd obtained via UsbManager permission, serves URBs to the guest over TCP. Carries the throughput fixes (single IN data send, poll()-based reaper, TCP_NODELAY, exit-on-device-loss for the host watchdog). |
| `usbip-attach.c` | guest side: connects to the host usbipd over vec0 (10.0.2.2:3240) and attaches the device to vhci-hcd. Static, TCP_NODELAY. |

## Build

    NDK=/data/data/com.termux/files/usr/opt/android-ndk-r29
    CLANG=$NDK/toolchains/llvm/prebuilt/linux-aarch64/bin/clang
    $CLANG --target=aarch64-linux-android30 -O2 -pthread -D_GNU_SOURCE \
        -o podroid-usbipd podroid-usbipd.c
    $CLANG --target=aarch64-linux-android30 -static -O2 \
        -o usbip-attach usbip-attach.c

usbip-attach goes into the guest image at /usr/local/sbin/usbip-attach
(0755, root) via debugfs; see `harness/install-guest-auto.sh` and
`doc/130-handoff.md` for the image-writing procedure.

## Kernel config

`../config/usb-wifi.config` (13 symbols incl. USBIP_VHCI_HCD, RTW88_8812AU,
UML_IOMEM_EMULATION, UML_DMA_EMULATION), applied on top of
`make ARCH=um SUBARCH=arm64 defconfig`.

## Firmware

`rtw88/rtw8812a_fw.bin` must be in the guest image at
/usr/lib/firmware/rtw88/ (Debian bookworm's firmware-realtek predates it;
trixie's has it, or extract from linux-firmware.git).

## Known issues

- The device occasionally re-enumerates on the phone (even idle); host and
  guest watchdogs recover it, but Android revokes the per-device grant on
  re-enumeration, so one permission tap is required.
- Podroid's bundled libpodroid-usbipd.so does NOT carry the fixes; only the
  Termux path (this file) is the fixed build.
