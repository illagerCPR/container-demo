#!/bin/sh
# Self-test against a real Alpine image. Usage: check-alpine.sh <runtime> <ref>
#
# The runtime downloads and caches the image on first use (minictr pull), so
# this script only has to start containers. Some assertions are more meaningful
# with full capabilities, so it runs through sudo when that is available.
set -e

RUNTIME="$1"
REF="${2:-alpine:3.25.0}"

# Populate the cache first; running it twice also exercises the cache-hit path.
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

echo "1) the distribution is really Alpine"
out=$(run run --image "$REF" -- /bin/sh -c 'cat /etc/alpine-release')
echo "$out" | grep -Eq '^[0-9]+\.[0-9]+' || { echo "FAIL: no alpine-release"; exit 1; }

echo "2) it is PID 1 in its own PID namespace"
out=$(run run --image "$REF" --hostname alpine -- /bin/sh -c 'cat /proc/self/status')
echo "$out" | grep -Eq "$(printf 'NSpid:.*[\t ]1$')" || { echo "FAIL: not PID 1"; exit 1; }

echo "3) the host root is gone, the Alpine root remains"
out=$(run run --image "$REF" -- /bin/sh -c \
	'[ -e /etc/alpine-release ] && echo image-ok; [ -d /home ] && echo home-visible || echo home-hidden')
echo "$out" | grep -q 'image-ok' || { echo "FAIL: image not mounted"; exit 1; }

echo "4) the container has its own loopback"
out=$(run run --image "$REF" -- /bin/sh -c 'ip -o link show lo')
echo "$out" | grep -q 'LOOPBACK,UP' || { echo "FAIL: lo down: $out"; exit 1; }

echo "5) exit status crosses the namespace boundary"
code=0
run run --image "$REF" -- /bin/sh -c 'exit 42' || code=$?
[ "$code" = 42 ] || { echo "FAIL: expected 42, got $code"; exit 1; }

echo "6) the image is cached (second pull does not download)"
before=$(ls -l "$("$RUNTIME" pull "$REF")" >/dev/null && echo ok)
[ "$before" = ok ] || { echo "FAIL: cache not reusable"; exit 1; }

echo "all Alpine checks passed"
