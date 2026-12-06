# UML guest X11 client over slirp to Termux:X11 (Adreno-composited)

Goal: run an X11 client (xterm as acceptance target) inside the UML guest,
connecting over the slirp network to the Termux-side Termux:X11 server; the
picture is composited by the phone's Adreno.

Constraints: no root; guest already has vec0, 10.0.2.2 is the host gateway;
do not modify the UML kernel or add a virtual GPU.

Known-good env for X11 clients running *on the phone* (zink over Vulkan):

    export MESA_NO_ERROR=1
    export MESA_GL_VERSION_OVERRIDE=4.6
    export MESA_GLES_VERSION_OVERRIDE=3.2
    export GALLIUM_DRIVER=zink
    export MESA_LOADER_DRIVER_OVERRIDE=zink
    export ZINK_DESCRIPTORS=lazy
    export TU_DEBUG=noconform
    export MESA_VK_WSI_PRESENT_MODE=immediate

Test: MESA_LOADER_DRIVER_OVERRIDE=zink glxinfo -B | grep -i "renderer\|opengl version"

## Verified result (2026-12-03)

### Display chain: WORKS

guest xterm -> vec0(10.0.2.2) -> socat TCP:6000 -> Termux:X11 unix socket ->
phone screen (Adreno composite).

1. Host: start the server with access control off (the auth cookie file is
   inside the app's private dir, unreadable):
     setsid termux-x11 -ac </dev/null >~/x11-server.log 2>&1 &
   (socket: $TMPDIR/.X11-unix/X0; remove stale dead sockets first)
2. Host: bridge (keepalive: setsid + fork, one connection each):
     setsid socat TCP-LISTEN:6000,fork,reuseaddr UNIX-CONNECT:$TMPDIR/.X11-unix/X0 </dev/null >~/socat-6000.log 2>&1 &
3. Guest:
     export DISPLAY=10.0.2.2:0
     xterm
   Window appears on the phone screen; verified XTERM-OK.

### Guest-side GL via Adreno: NOT POSSIBLE

- Termux:X11 does not support indirect GLX: `glxinfo -i` -> `glXCreateContext
  failed` (BadValue).
- The server's own GLX renderer is llvmpipe (Mesa 22.0.5); Adreno is only
  reachable through Vulkan (freedreno ICD installed).
- The zink env vars above apply to X11 clients running *on the phone*
  (GL->Vulkan->Adreno). The guest has no Vulkan device; guest GL is
  software rendering (llvmpipe) only.
- Follow-up: Termux:X11 has a `+iglx` switch, but a server started with
  `+iglx` dies silently within minutes (control experiment: without it the
  server stays up). Indirect GLX in this build is broken; do not enable it.

Final architecture:
- guest: non-GL X11 clients (terminals, editors) — composited by the phone's
  Adreno, good experience;
- GL/browser apps: run natively on the phone (EGL+zink direct to Adreno), or
  accept software rendering inside the guest.

### Pitfalls hit

- Interrupted dpkg in the guest image (guest killed hard): run
  `dpkg --configure -a` before apt again.
- Debian's glxinfo lives in the mesa-utils-extra package.
- zsh has no /dev/tcp; test ports with bash.
- The X server process lives in the app's namespace; pgrep cannot see it;
  judge liveness by the socket timestamp.
