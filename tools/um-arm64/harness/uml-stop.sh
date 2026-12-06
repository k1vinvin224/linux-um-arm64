#!/usr/bin/env bash
# uml-stop -- emergency stop for the UML guest using an image.
#
# The only graceful exit is `poweroff -f` inside the guest. SIGINT and SIGTERM
# are UML's fatal handlers (arch/um/os-Linux/main.c), so they bring the kernel
# down without a clean shutdown, and SIGKILL leaves the ptrace-stopped
# [uml-userspace] stubs behind. This does the emergency path and then removes
# orphans, but only once no UML kernel at all is left.
set -u

IMG=${IMAGE:-$HOME/uml/disk.img}
pat="ubd0=$IMG"

pids=$(pgrep -f "$pat" 2>/dev/null || true)
if [ -n "$pids" ]; then
	echo "uml-stop: SIGTERM $pids"
	kill $pids 2>/dev/null || true
	i=0
	while [ "$i" -lt 10 ]; do
		sleep 1
		pgrep -f "$pat" >/dev/null 2>&1 || break
		i=$((i + 1))
	done
	pids=$(pgrep -f "$pat" 2>/dev/null || true)
	if [ -n "$pids" ]; then
		echo "uml-stop: SIGKILL $pids"
		kill -9 $pids 2>/dev/null || true
	fi
else
	echo "uml-stop: no guest using $IMG"
fi

sleep 1
if pgrep -f 'ubd0=' >/dev/null 2>&1; then
	echo "uml-stop: another UML instance is still running; leaving stubs alone"
else
	pkill -9 -x uml-userspace 2>/dev/null || true
fi
echo "uml-stop: done"
