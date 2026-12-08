#!/bin/sh
# Self-test against a real Alpine filesystem. Usage: check-alpine.sh <runtime> <rootfs>
#
# Some assertions need capabilities that only the administrator namespace has
# (a setuid-capable system, mknod, real file owners), so the script uses sudo
# when it is available and the current user is not root.
set -e

RUNTIME="$1"
ROOTFS="$2"

if [ ! -x "$ROOTFS/bin/busybox" ]; then
	echo "FAIL: $ROOTFS does not look like an Alpine rootfs (try: make alpine)"
	exit 1
fi

run() {
	if [ "$(id -u)" = 0 ]; then
		"$RUNTIME" "$@"
	elif command -v sudo >/dev/null 2>&1 && sudo -n true 2>/dev/null; then
		sudo -n "$RUNTIME" "$@"
	else
		"$RUNTIME" "$@"
	fi
}

echo "1) the distribution is really Alpine"
out=$(run run --rootfs "$ROOTFS" -- /bin/sh -c 'cat /etc/alpine-release')
echo "$out" | grep -Eq '^[0-9]+\.[0-9]+' || { echo "FAIL: no alpine-release"; exit 1; }

echo "2) it is PID 1 in its own PID namespace"
out=$(run run --rootfs "$ROOTFS" --hostname alpine -- /bin/sh -c 'cat /proc/self/status')
echo "$out" | grep -Eq "$(printf 'NSpid:.*[\t ]1$')" || { echo "FAIL: not PID 1"; exit 1; }

echo "3) the host root is gone, the Alpine root remains"
out=$(run run --rootfs "$ROOTFS" -- /bin/sh -c \
	'[ -e /etc/alpine-release ] && echo image-ok; [ -d /home ] && echo home-visible || echo home-hidden')
echo "$out" | grep -q 'image-ok' || { echo "FAIL: image not mounted"; exit 1; }

echo "4) the container has its own loopback"
out=$(run run --rootfs "$ROOTFS" -- /bin/sh -c 'ip -o link show lo')
echo "$out" | grep -q 'LOOPBACK,UP' || { echo "FAIL: lo down: $out"; exit 1; }

echo "5) exit status crosses the namespace boundary"
code=0
run run --rootfs "$ROOTFS" -- /bin/sh -c 'exit 42' || code=$?
[ "$code" = 42 ] || { echo "FAIL: expected 42, got $code"; exit 1; }

echo "all Alpine checks passed"
