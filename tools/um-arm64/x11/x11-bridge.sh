#!/usr/bin/env bash
# Bridge Termux:X11 (unix socket) to TCP:6000 so UML guests can connect.
#
# Guest side:
#   export DISPLAY=10.0.2.2:0
#   xterm            # any non-GL X11 client
#
# Keepalive: both processes are setsid-detached; socat forks per connection.
# GLX (indirect) clients do NOT work through Termux:X11; see x11-work.md.
set -euo pipefail

SOCK=${X11SOCK:-$TMPDIR/.X11-unix/X0}
PORT=${X11PORT:-6000}

if [ ! -S "$SOCK" ]; then
	echo "x11-bridge: no X server socket at $SOCK; start Termux:X11 first" >&2
	exit 1
fi

pkill -f "socat TCP-LISTEN:$PORT" 2>/dev/null || true

setsid socat TCP-LISTEN:"$PORT",fork,reuseaddr UNIX-CONNECT:"$SOCK" \
	</dev/null >~/socat-"$PORT".log 2>&1 &
sleep 1
echo "x11-bridge: TCP:$PORT -> $SOCK (guest: export DISPLAY=10.0.2.2:0)"
