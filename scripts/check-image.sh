#!/bin/sh
# Self-test against a real image. Usage: check-image.sh <runtime> <ref> [release-file]
#
# The runtime downloads and caches the image on first use, so this script only
# has to start containers. Some assertions are more meaningful with full
# capabilities, so it runs through sudo when that is available.
set -e

RUNTIME="$1"
REF="${2:-alpine:3.25.0}"
RELEASE_FILE="${3:-}"

# Populate the cache first; calling it twice also exercises the cache-hit path.
"$RUNTIME" pull "$REF" >/dev/null

run() {
	if [ "$(id -u)" = 0 ]; then
		"$RUNTIME" "$@"
	elif command -v sudo >/dev/null 2>&1 && sudo -n true 2>/dev/null; then
		sudo -n --preserve-env=MINICTR_IMAGE_DIR,XDG_CACHE_HOME \
			"$RUNTIME" "$@"
	else
		"$RUNTIME" "$@"
	fi
}

echo "1) the image boots its own userland"
out=$(run run --image "$REF" -- /bin/sh -c 'cat /etc/os-release 2>/dev/null || cat /etc/alpine-release')
echo "$out" | grep -Eq 'PRETTY_NAME|^[0-9]+\.[0-9]+' || { echo "FAIL: no release info"; exit 1; }

if [ -n "$RELEASE_FILE" ]; then
	echo "2) the release file is readable"
	out=$(run run --image "$REF" -- /bin/sh -c "cat $RELEASE_FILE")
	[ -n "$out" ] || { echo "FAIL: $RELEASE_FILE is empty"; exit 1; }
fi

# $$ is the shell's own PID. A shell builtin never execs, so the value printed
# is the container's PID 1 -- unlike /proc/self/status of a child process.
echo "3) it is PID 1 in its own PID namespace"
out=$(run run --image "$REF" --hostname minictr -- /bin/sh -c 'echo $$')
[ "$out" = 1 ] || { echo "FAIL: expected PID 1, got '$out'"; exit 1; }

echo "4) the host filesystem is not visible"
marker="/tmp/minictr-host-marker.$$"
: > "$marker"
trap 'rm -f "$marker"' EXIT
out=$(run run --image "$REF" -- /bin/sh -c "[ -e $marker ] && echo visible || echo hidden")
echo "$out" | grep -q hidden || { echo "FAIL: host /tmp leaked into the container"; exit 1; }

echo "5) the container has its own loopback"
out=$(run run --image "$REF" -- /bin/sh -c \
	'if command -v ip >/dev/null 2>&1; then ip -o link show lo; else grep -c "lo:" /proc/net/dev; fi')
if echo "$out" | grep -q LOOPBACK; then
	echo "$out" | grep -q 'LOOPBACK,UP' || { echo "FAIL: lo down"; exit 1; }
else
	echo "$out" | grep -q '^[1-9]' || { echo "FAIL: no loopback device"; exit 1; }
fi

echo "6) exit status crosses the namespace boundary"
code=0
run run --image "$REF" -- /bin/sh -c 'exit 42' || code=$?
[ "$code" = 42 ] || { echo "FAIL: expected 42, got $code"; exit 1; }

echo "7) the image is cached (second pull does not download)"
dir1=$("$RUNTIME" pull "$REF")
dir2=$("$RUNTIME" pull "$REF")
[ "$dir1" = "$dir2" ] || { echo "FAIL: cache not reusable"; exit 1; }

echo "all image checks passed ($REF)"
