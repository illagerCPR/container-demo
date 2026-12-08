#!/bin/sh
# Self-test for the minictr demo. Usage: check.sh <runtime> <rootfs>
set -e
RUNTIME="$1"
ROOTFS="$2"

echo "1) exit status propagation"
code=0
"$RUNTIME" run --rootfs "$ROOTFS" -- /init 7 >/dev/null || code=$?
[ "$code" = 7 ] || { echo "FAIL: expected 7, got $code"; exit 1; }

echo "2) PID namespace"
out=$("$RUNTIME" run --rootfs "$ROOTFS" -- /init)
echo "$out" | grep -q 'PID  *: 1$' || { echo "FAIL: not PID 1"; exit 1; }

echo "3) hostname isolation"
out=$("$RUNTIME" run --rootfs "$ROOTFS" --hostname isolated -- /init)
echo "$out" | grep -q 'hostname       : isolated' || { echo "FAIL: hostname"; exit 1; }

echo "4) host filesystem not visible"
echo "$out" | grep -q 'host /home     : not visible' || { echo "FAIL: /home"; exit 1; }

echo "5) loopback is up"
out=$("$RUNTIME" run --rootfs "$ROOTFS" -- /init)
echo "$out" | grep -q 'loopback       : UP' || { echo "FAIL: loopback"; exit 1; }

echo "all checks passed"
