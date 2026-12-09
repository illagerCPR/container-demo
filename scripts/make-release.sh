#!/bin/sh
# Build the distributable archives for the current version.
#
#   ./scripts/make-release.sh [version]
#
# The version defaults to $VERSION, then to the tag name, then to "dev".
# Produces, in dist/:
#   minictr-<version>-x86_64.tar.gz   runtime + tiny init image + docs
#   minictr-<version>-x86_64.tar.gz.sha256
set -eu

VERSION="${1:-${VERSION:-}}"
if [ -z "$VERSION" ]; then
	VERSION="$(git describe --tags --always --dirty 2>/dev/null || echo dev)"
fi
# A tag such as v0.1.0 is far more readable without the leading "v".
VERSION="${VERSION#v}"

NAME="minictr-${VERSION}-x86_64"
OUT="dist"
STAGE="$OUT/$NAME"

rm -rf "$STAGE"
mkdir -p "$STAGE"

# Binaries.
install -m 0755 build/minictr "$STAGE/minictr"
install -m 0755 build/init "$STAGE/init"

# The tiny self-built image, ready to run without any download.
mkdir -p "$STAGE/rootfs"
install -m 0755 build/init "$STAGE/rootfs/init"

# Documentation and licence.
for f in README.md LICENSE; do
	[ -f "$f" ] && cp "$f" "$STAGE/"
done
[ -d docs ] && cp -r docs "$STAGE/"

cat > "$STAGE/QUICKSTART.md" <<EOF
# minictr ${VERSION}

\`\`\`console
# Tiny built-in image
./minictr run --rootfs ./rootfs --hostname demo -- /init 0

# Exit status crosses the namespace boundary
./minictr run --rootfs ./rootfs -- /init 7 ; echo \$?

# A real Alpine: downloaded, verified and cached on first use
./minictr run --image alpine -- /bin/sh

# Pre-fetch only (useful in CI)
./minictr pull alpine:3.25.0
\`\`\`

Built from commit $(git rev-parse --short HEAD 2>/dev/null || echo unknown) on $(date -u '+%Y-%m-%dT%H:%M:%SZ').
EOF

tar -czf "$OUT/$NAME.tar.gz" -C "$OUT" "$NAME"
rm -rf "$STAGE"
# Write the digest with a bare filename so `sha256sum -c` works from wherever
# the two release assets are downloaded side by side.
(cd "$OUT" && sha256sum "$NAME.tar.gz" > "$NAME.tar.gz.sha256")

echo "built $OUT/$NAME.tar.gz"
cat "$OUT/$NAME.tar.gz.sha256"
