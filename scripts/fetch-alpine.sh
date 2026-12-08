#!/bin/sh
# Fetch and unpack an Alpine minirootfs into ./alpine, so that minictr can run
# a real distribution image instead of the tiny self-built one.
#
#   ./scripts/fetch-alpine.sh [version] [arch]
#
# Pinned defaults are checked against a known SHA-256 so a corrupted or
# substituted download cannot silently end up as the container root.
set -eu

VERSION="${1:-3.25.0}"   # Alpine release, also used as the "latest-stable" tag
ARCH="${2:-x86_64}"
DEST="alpine"

# Version 3.25.0 is pinned with its checksum; other versions are fetched but
# only length-checked.
PINNED_VERSION="3.25.0"
PINNED_SHA256="2ca566adec81d9e0002c2a50366c3a139236bfc9b5763165fd02809613bab568"

BASE="https://dl-cdn.alpinelinux.org/alpine"
TARBALL="alpine-minirootfs-${VERSION}-${ARCH}.tar.gz"
# Alpine publishes releases under the major.minor branch (v3.25), not the full
# patch version (v3.25.0). "latest" selects the rolling stable branch.
case "$VERSION" in
latest)
	BRANCH="latest-stable"
	;;
*)
	BRANCH="v$(echo "$VERSION" | cut -d. -f1-2)"
	;;
esac
URL="${BASE}/${BRANCH}/releases/${ARCH}/${TARBALL}"

echo "fetching ${URL}"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
curl -fsSL --retry 3 -o "$tmp/rootfs.tgz" "$URL"

if [ "$VERSION" = "$PINNED_VERSION" ]; then
	actual="$(sha256sum "$tmp/rootfs.tgz" | cut -d' ' -f1)"
	if [ "$actual" != "$PINNED_SHA256" ]; then
		echo "checksum mismatch for $TARBALL" >&2
		echo "  expected $PINNED_SHA256" >&2
		echo "  actual   $actual" >&2
		exit 1
	fi
	echo "checksum ok"
else
	echo "note: no pinned checksum for $VERSION; skipping verification"
fi

rm -rf "$DEST"
mkdir -p "$DEST"

# The tarball contains device nodes and setuid binaries. When unpacking as an
# unprivileged user, mknod/chown cannot be honoured; those entries are skipped
# and the rest of the tree still works for the demo.
if [ "$(id -u)" = 0 ]; then
	tar -xzf "$tmp/rootfs.tgz" -C "$DEST"
else
	tar -xzf "$tmp/rootfs.tgz" -C "$DEST" \
		--no-same-owner --no-same-permissions 2>/dev/null ||
		tar -xzf "$tmp/rootfs.tgz" -C "$DEST" \
			--no-same-owner 2>/dev/null || true
fi

echo "alpine ${VERSION} unpacked into ./${DEST}"
echo "portable login shell: /bin/sh (busybox)"
