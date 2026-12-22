#!/usr/bin/env bash
# Build reproducible Weft SDK tarball and Debian .deb from the existing
# build/libweft.so, build/libweft-engine.so and build/weft-exec.
#
# Usage:
#   packaging/build_package.sh [--sdk-only | --deb-only]
#
# Environment:
#   WEFT_BUILD_DIR     Build directory containing libweft*.so (default <repo>/build)
#   WEFT_PACKAGE_DIR   Output directory (default <build>/packaging)
#   WEFT_VERSION       Override version (default parsed from CMakeLists.txt)
#   WEFT_DEB_ARCH      Override dpkg architecture (default `dpkg --print-architecture`)
#   SOURCE_DATE_EPOCH  Fixed timestamp for reproducible archives/control idempotency
#                      (default 1765929600)
#
# The script never rebuilds box64, never modifies system libraries, and keeps
# all temporary staging under a mktemp directory cleaned on exit. Output files
# are replaced atomically per run; no source files are modified.

set -euo pipefail
LC_ALL=C
export LC_ALL

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
BUILD_DIR="${WEFT_BUILD_DIR:-$REPO_ROOT/build}"
OUT_DIR="${WEFT_PACKAGE_DIR:-$BUILD_DIR/packaging}"

MODE="all"
while [ "$#" -gt 0 ]; do
    case "$1" in
        --sdk-only)
            [ "$MODE" = "deb" ] && { echo "[FAIL] build_package: conflicting options" >&2; exit 2; }
            MODE="sdk"
            ;;
        --deb-only)
            [ "$MODE" = "sdk" ] && { echo "[FAIL] build_package: conflicting options" >&2; exit 2; }
            MODE="deb"
            ;;
        -h|--help)
            sed -n '2,26p' "$0" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *)
            echo "[FAIL] build_package: unknown argument: $1" >&2
            exit 2
            ;;
    esac
    shift
done

die() {
    echo "[FAIL] build_package: $*" >&2
    exit 1
}

VERSION="${WEFT_VERSION:-}"
if [ -z "$VERSION" ]; then
    VERSION="$(sed -n 's/^project(weft VERSION \([^ )]*\).*/\1/p' "$REPO_ROOT/CMakeLists.txt" | head -n 1)"
fi
[ -n "$VERSION" ] || die "cannot determine Weft version from CMakeLists.txt; set WEFT_VERSION"

ARCH_TAR="${WEFT_TAR_ARCH:-$(uname -m)}"
if [ "$ARCH_TAR" = "loong64" ]; then
    ARCH_TAR="loongarch64"
fi
if command -v dpkg >/dev/null 2>&1; then
    DEB_ARCH="${WEFT_DEB_ARCH:-$(dpkg --print-architecture)}"
else
    DEB_ARCH="${WEFT_DEB_ARCH:-loong64}"
fi

EPOCH="${SOURCE_DATE_EPOCH:-1765929600}"
export SOURCE_DATE_EPOCH="$EPOCH"

LIBWEFT="$BUILD_DIR/libweft.so"
LIBENGINE="$BUILD_DIR/libweft-engine.so"
WEFTEXEC="$BUILD_DIR/weft-exec"
for f in "$LIBWEFT" "$LIBENGINE" "$WEFTEXEC"; do
    if [ ! -f "$f" ]; then
        die "missing build artifact: $f
Build first with:
  cmake -S \"$REPO_ROOT\" -B \"$BUILD_DIR\" -DCMAKE_BUILD_TYPE=RelWithDebInfo
  cmake --build \"$BUILD_DIR\" -j
The packaging script does not rebuild third_party/box64 or touch the system."
    fi
done

for f in \
    "$REPO_ROOT/include/weft.h" \
    "$REPO_ROOT/include/weft_types.h" \
    "$REPO_ROOT/include/weft_engine.h" \
    "$REPO_ROOT/THIRD-PARTY-NOTICES.txt" \
    "$REPO_ROOT/third_party/box64/LICENSE" \
    "$REPO_ROOT/packaging/Weft-NOTICE.txt" \
    "$REPO_ROOT/README.md" \
    "$REPO_ROOT/docs/packaging.md" \
    "$REPO_ROOT/docs/nbl-migration.md"; do
    [ -f "$f" ] || die "required packaging input missing: $f"
done

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/weft-packaging.XXXXXX")"
cleanup() {
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT INT TERM

mkdir -p "$OUT_DIR"
STAGE="$TMP_DIR/stage"
DOCDIR="$STAGE/usr/local/share/doc/weft"
mkdir -p "$STAGE/usr/local/lib" "$STAGE/usr/local/include" "$DOCDIR"

install -m 0755 "$LIBWEFT" "$STAGE/usr/local/lib/libweft.so"
install -m 0755 "$LIBENGINE" "$STAGE/usr/local/lib/libweft-engine.so"
install -m 0755 "$WEFTEXEC" "$STAGE/usr/local/lib/weft-exec"

# Ship deterministic stripped runtime binaries (keep build/ artifacts untouched
# for debugging). strip operates on fixed inputs in a fixed order and the
# output is still covered by the double-build reproducibility check.
STRIP_BIN="${STRIP:-strip}"
command -v "$STRIP_BIN" >/dev/null 2>&1 || die "strip tool not found: $STRIP_BIN"
"$STRIP_BIN" --strip-unneeded \
    "$STAGE/usr/local/lib/libweft.so" \
    "$STAGE/usr/local/lib/libweft-engine.so"
"$STRIP_BIN" --strip-all "$STAGE/usr/local/lib/weft-exec"
install -m 0644 \
    "$REPO_ROOT/include/weft.h" \
    "$REPO_ROOT/include/weft_types.h" \
    "$REPO_ROOT/include/weft_engine.h" \
    "$STAGE/usr/local/include/"
install -m 0644 "$REPO_ROOT/THIRD-PARTY-NOTICES.txt" "$DOCDIR/THIRD-PARTY-NOTICES.txt"
install -m 0644 "$REPO_ROOT/third_party/box64/LICENSE" "$DOCDIR/LICENSE.box64.txt"
install -m 0644 "$REPO_ROOT/packaging/Weft-NOTICE.txt" "$DOCDIR/WEFT-NOTICE.txt"
install -m 0644 "$REPO_ROOT/README.md" "$DOCDIR/README.md"
install -m 0644 "$REPO_ROOT/docs/packaging.md" "$DOCDIR/packaging.md"
install -m 0644 "$REPO_ROOT/docs/nbl-migration.md" "$DOCDIR/nbl-migration.md"

# Normalize writable modes and timestamps inside the payload.
find "$STAGE" -type d -exec chmod 0755 {} +
find "$STAGE" -type f -exec touch -h -d "@$EPOCH" {} +

SDK_OUT=""
DEB_OUT=""

if [ "$MODE" = "all" ] || [ "$MODE" = "sdk" ]; then
    SDK_NAME="weft-sdk-${VERSION}-${ARCH_TAR}"
    SDK_PARENT="$TMP_DIR/sdk"
    SDK_ROOT="$SDK_PARENT/$SDK_NAME"
    mkdir -p "$SDK_ROOT"
    cp -a "$STAGE/usr" "$SDK_ROOT/usr"
    (
        cd "$SDK_ROOT"
        find usr -type f -print0 | sort -z | xargs -0 sha256sum > MANIFEST.sha256
    )
    touch -d "@$EPOCH" "$SDK_ROOT/MANIFEST.sha256"
    SDK_OUT="$OUT_DIR/${SDK_NAME}.tar.gz"
    rm -f "$SDK_OUT"
    tar -C "$SDK_PARENT" \
        --sort=name --mtime="@$EPOCH" --owner=0 --group=0 --numeric-owner \
        -cf - "$SDK_NAME" | gzip -n -6 > "$SDK_OUT"
fi

if [ "$MODE" = "all" ] || [ "$MODE" = "deb" ]; then
    DEB_ROOT="$TMP_DIR/debroot"
    mkdir -p "$DEB_ROOT/DEBIAN"
    cp -a "$STAGE/usr" "$DEB_ROOT/usr"
    INSTALL_SIZE="$(du -sk "$STAGE/usr" | awk '{print $1}')"

    cat > "$DEB_ROOT/DEBIAN/control" <<EOF
Package: weft
Version: ${VERSION}
Section: libs
Priority: optional
Architecture: ${DEB_ARCH}
Depends: libc6 (>= 2.38), libffi8
Maintainer: Weft Maintainers <weft@localhost>
Installed-Size: ${INSTALL_SIZE}
Description: Native LoongArch64 x86_64 dynamic loader runtime (Weft)
 Weft provides libweft.so (public weft_* C API), libweft-engine.so and weft-exec
 (embedded box64-based x86_64 translation engine) for LoongArch64 Linux.
 It is an independent runtime with no dependency on Longson NBL binaries
 (libnbl.so / libbox64-shared.so) or on a standalone libbox64.so.
EOF

    cat > "$DEB_ROOT/DEBIAN/postinst" <<'EOF'
#!/bin/sh
set -e
if [ "$1" = "configure" ] && command -v ldconfig >/dev/null 2>&1; then
    ldconfig || true
fi
exit 0
EOF

    cat > "$DEB_ROOT/DEBIAN/postrm" <<'EOF'
#!/bin/sh
set -e
if [ "$1" = "remove" ] || [ "$1" = "purge" ]; then
    if command -v ldconfig >/dev/null 2>&1; then
        ldconfig || true
    fi
fi
exit 0
EOF
    chmod 0644 "$DEB_ROOT/DEBIAN/control"
    chmod 0755 "$DEB_ROOT/DEBIAN/postinst" "$DEB_ROOT/DEBIAN/postrm"
    find "$DEB_ROOT/DEBIAN" -type f -exec touch -d "@$EPOCH" {} +

    DEB_OUT="$OUT_DIR/weft_${VERSION}_${DEB_ARCH}.deb"
    rm -f "$DEB_OUT"
    if command -v dpkg-deb >/dev/null 2>&1; then
        dpkg-deb --root-owner-group --build "$DEB_ROOT" "$DEB_OUT" >/dev/null
    else
        # Fallback: construct the Debian package manually with ar + tar.
        PARTS="$TMP_DIR/debparts"
        mkdir -p "$PARTS"
        printf '2.0\n' > "$PARTS/debian-binary"
        tar -C "$DEB_ROOT/DEBIAN" \
            --sort=name --mtime="@$EPOCH" --owner=0 --group=0 --numeric-owner \
            -cf - . | gzip -n -9 > "$PARTS/control.tar.gz"
        tar -C "$DEB_ROOT" --exclude='./DEBIAN' \
            --sort=name --mtime="@$EPOCH" --owner=0 --group=0 --numeric-owner \
            -cf - ./usr | gzip -n -9 > "$PARTS/data.tar.gz"
        (
            cd "$PARTS"
            rm -f "$DEB_OUT"
            ar rcsD "$DEB_OUT" debian-binary control.tar.gz data.tar.gz
        )
    fi
fi

if [ -n "$SDK_OUT" ] && [ -f "$SDK_OUT" ]; then
    echo "[PASS] build_package: sdk=$SDK_OUT size=$(stat -c '%s' "$SDK_OUT") sha256=$(sha256sum "$SDK_OUT" | awk '{print $1}')"
fi
if [ -n "$DEB_OUT" ] && [ -f "$DEB_OUT" ]; then
    echo "[PASS] build_package: deb=$DEB_OUT size=$(stat -c '%s' "$DEB_OUT") sha256=$(sha256sum "$DEB_OUT" | awk '{print $1}')"
fi
exit 0
