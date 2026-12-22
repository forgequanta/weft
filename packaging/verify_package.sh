#!/usr/bin/env bash
# Verify Weft packaging artifacts: allowed contents, licenses, no NBL/box64
# binary dependencies, symbol whitelist, reproducible rebuild, and clean
# out-of-system install smoke (no root, no /usr/local writes).
#
# Usage:
#   packaging/verify_package.sh
#   packaging/verify_package.sh --check-artifacts <libweft.so> <libweft-engine.so>
#
# --check-artifacts runs only the exact dependency/symbol whitelist checks
# against the two given libraries (no package build or smoke). The default
# mode runs the full package/smoke audit.
#
# Environment:
#   WEFT_BUILD_DIR    Build directory (default <repo>/build)
#   WEFT_PACKAGE_DIR  Artifact output directory (default <build>/packaging)
#   WEFT_VERSION      Override version (default parsed from CMakeLists.txt)
#
# Exit status: 0 on PASS, non-zero on FAIL. All staging/extraction/smoke
# binaries live in a mktemp directory that is removed on exit.

set -euo pipefail
LC_ALL=C
export LC_ALL

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
BUILD_DIR="${WEFT_BUILD_DIR:-$REPO_ROOT/build}"
OUT_DIR="${WEFT_PACKAGE_DIR:-$BUILD_DIR/packaging}"
BUILD_SCRIPT="$REPO_ROOT/packaging/build_package.sh"

PASS_COUNT=0
pass() {
    echo "[PASS] $*"
    PASS_COUNT=$((PASS_COUNT + 1))
}
fail() {
    echo "[FAIL] $*" >&2
    exit 1
}
info() {
    echo "[INFO] $*"
}

# ---------------------------------------------------------------------------
# Exact dynamic-symbol / dependency verification helpers.
#
# libweft.so public ABI: exactly 16 weft_* exports (see weft.map).
# libweft-engine.so internal ABI: exports are governed by an explicit allowlist
# (no hardcoded export count, so the private protocol can evolve by updating
# the list and docs). Required exports must all be present; every other
# GLOBAL/WEAK symbol is rejected. Only explicitly listed LOCAL glue symbols
# (box64 guestalloc/libdl glue, current set calloc/dlopen/dlsym/free) are
# accepted; any other LOCAL symbol and any my_*/my32_* symbol is rejected.
# ---------------------------------------------------------------------------
WEFT_EXPORTS="weft_load weft_unload weft_dlopen weft_dlclose weft_dlsym \
weft_dlsym_with_signature weft_method_stub weft_dlinfo weft_dlerror \
weft_register_hostfunc weft_register_hostfunc_with_callback \
weft_register_hostfunc_with_callback_arg \
weft_register_hostfunc_with_vaargs_policy weft_register_hostdata \
weft_unregister_hostfunc weft_handle_signal"
# Required internal engine exports. Keep ENGINE_ALLOWED_EXPORTS equal to the
# required set today; future optional protocol exports can be added to the
# allowed list (and documented) without imposing an exact count check.
ENGINE_REQUIRED_EXPORTS="weft_engine_init weft_engine_cleanup weft_engine_dlopen \
weft_engine_dlsym weft_engine_dlclose weft_engine_dlinfo \
weft_engine_dlerror weft_engine_call weft_engine_make_callback_bridge \
weft_engine_set_symbol_resolver weft_engine_handle_signal \
weft_engine_set_callback_dispatcher weft_engine_invalidate_callback_bridge \
weft_engine_exec_main"
ENGINE_ALLOWED_EXPORTS="$ENGINE_REQUIRED_EXPORTS"
ENGINE_ALLOWED_LOCAL_GLUE="calloc dlopen dlsym free"
FORBIDDEN_DEP_PATTERN='libbox64|libbox64-shared|libnbl|libpython3'

WEFT_PROOF=""
ENGINE_PROOF=""
ARTIFACT_PROOF=""

list_dyn_defined() {
    local lib="$1"
    nm -D --defined-only --format=posix "$lib" \
        | awk 'NF >= 2 {print $2" "$1}' | sort
}

is_forbidden_internal() {
    case "$1" in
        my_*|my32_*) return 0 ;;
        *) return 1 ;;
    esac
}

reject_forbidden_internal() {
    local label="$1" listing="$2" type name
    while IFS=' ' read -r type name; do
        [ -n "$name" ] || continue
        if is_forbidden_internal "$name"; then
            printf '%s\n' "$listing" >&2
            fail "$label: forbidden internal symbol '$name' in dynamic symbol table"
        fi
    done <<< "$listing"
}

check_libweft_symbols() {
    local lib="$1" label="$2"
    local listing count type name sym names
    listing="$(list_dyn_defined "$lib")"
    count="$(printf '%s\n' "$listing" | grep -c . || true)"
    reject_forbidden_internal "$label" "$listing"
    while IFS=' ' read -r type name; do
        [ -n "$name" ] || continue
        case " $WEFT_EXPORTS " in
            *" $name "*) ;;
            *)
                printf '%s\n' "$listing" >&2
                fail "$label: libweft.so has unauthorized defined dynamic symbol '$name' (type $type)"
                ;;
        esac
        case "$type" in
            T|W) ;;
            *)
                printf '%s\n' "$listing" >&2
                fail "$label: libweft.so symbol '$name' has unexpected binding/type '$type'"
                ;;
        esac
    done <<< "$listing"
    for sym in $WEFT_EXPORTS; do
        printf '%s\n' "$listing" | grep -qE "^[TW] ${sym}$" \
            || fail "$label: libweft.so missing expected export $sym"
    done
    [ "$count" -eq 16 ] || {
        printf '%s\n' "$listing" >&2
        fail "$label: libweft.so exports $count defined dynamic symbols, expected 16"
    }
    names="$(printf '%s\n' "$listing" | awk '{print $2}' | paste -sd' ' -)"
    WEFT_PROOF="libweft.so exports(16): $names"
}

check_engine_symbols() {
    local lib="$1" label="$2"
    local listing type name sym globals locals global_count
    listing="$(list_dyn_defined "$lib")"
    reject_forbidden_internal "$label" "$listing"
    while IFS=' ' read -r type name; do
        [ -n "$name" ] || continue
        case "$type" in
            [A-Z])
                case " $ENGINE_ALLOWED_EXPORTS " in
                    *" $name "*) ;;
                    *)
                        printf '%s\n' "$listing" >&2
                        fail "$label: libweft-engine.so exports unauthorized symbol '$name' (type $type)"
                        ;;
                esac
                case "$type" in
                    T|W) ;;
                    *)
                        printf '%s\n' "$listing" >&2
                        fail "$label: libweft-engine.so export '$name' has unexpected binding/type '$type'"
                        ;;
                esac
                ;;
            [a-z])
                case " $ENGINE_ALLOWED_LOCAL_GLUE " in
                    *" $name "*) ;;
                    *)
                        printf '%s\n' "$listing" >&2
                        fail "$label: libweft-engine.so has unauthorized LOCAL symbol '$name' (type $type)"
                        ;;
                esac
                [ "$type" = "t" ] || {
                    printf '%s\n' "$listing" >&2
                    fail "$label: libweft-engine.so allowed LOCAL glue '$name' has unexpected type '$type'"
                }
                ;;
            *)
                printf '%s\n' "$listing" >&2
                fail "$label: libweft-engine.so has unsupported symbol type '$type' for '$name'"
                ;;
        esac
    done <<< "$listing"
    for sym in $ENGINE_REQUIRED_EXPORTS; do
        printf '%s\n' "$listing" | grep -qE "^[TW] ${sym}$" \
            || fail "$label: libweft-engine.so missing expected export $sym"
    done
    globals="$(printf '%s\n' "$listing" | awk '$1 ~ /^[A-Z]$/ {print $2}')"
    locals="$(printf '%s\n' "$listing" | awk '$1 ~ /^[a-z]$/ {print $2}')"
    global_count="$(printf '%s\n' "$globals" | grep -c . || true)"
    local dup
    dup="$(printf '%s\n' "$listing" | awk '{print $2}' | sort | uniq -d)"
    [ -z "$dup" ] || {
        printf '%s\n' "$listing" >&2
        fail "$label: libweft-engine.so has duplicate dynamic symbol(s): $(printf '%s' "$dup" | paste -sd' ' -)"
    }
    local local_summary
    if [ -n "$locals" ]; then
        local_summary="$(printf '%s\n' "$locals" | paste -sd' ' -)"
    else
        local_summary="none"
    fi
    ENGINE_PROOF="libweft-engine.so allowed exports($global_count): $(printf '%s\n' "$globals" | paste -sd' ' -); allowed LOCAL glue: $local_summary"
}

check_weft_exec() {
    local exe="$1" label="$2"
    local ftype dyn needed bad rpaths rpath_line rpath_entry rpath_bad rpath_count
    [ -f "$exe" ] || fail "$label: missing weft-exec at $exe"
    [ -x "$exe" ] || fail "$label: weft-exec is not executable"
    ftype="$(file -b "$exe")" || fail "$label: file(1) failed for weft-exec"
    printf '%s' "$ftype" | grep -q 'ELF' || fail "$label: weft-exec is not an ELF binary"
    printf '%s' "$ftype" | grep -q 'executable' || fail "$label: weft-exec is not an ELF executable"
    dyn="$(readelf -d "$exe")" || fail "$label: readelf -d failed for weft-exec"
    needed="$(printf '%s\n' "$dyn" | sed -n 's/.*(NEEDED).*\[\(.*\)\].*/\1/p')"
    bad="$(printf '%s\n' "$needed" | grep -vE '^(libc\.so\.[0-9]+|libweft-engine\.so)$' || true)"
    if [ -n "$bad" ]; then
        printf '%s\n' "$needed" >&2
        fail "$label: weft-exec has unexpected DT_NEEDED entries: $(printf '%s' "$bad" | paste -sd' ' -)"
    fi
    printf '%s\n' "$needed" | grep -qx 'libweft-engine.so' \
        || fail "$label: weft-exec does not depend on libweft-engine.so"
    printf '%s\n' "$needed" | grep -qE '^libc\.so\.[0-9]+$' \
        || fail "$label: weft-exec does not depend on host libc"
    if printf '%s\n' "$dyn" | grep -q '(RUNPATH)'; then
        printf '%s\n' "$dyn" | grep -E '\(RUNPATH\)' >&2
        fail "$label: weft-exec uses DT_RUNPATH; it must use DT_RPATH so \$ORIGIN takes precedence over LD_LIBRARY_PATH"
    fi
    rpath_count=0
    rpath_bad=0
    if printf '%s\n' "$dyn" | grep -q '(RPATH)'; then
        rpaths="$(printf '%s\n' "$dyn" \
            | sed -n 's/.*(RPATH).*\[\(.*\)\].*/\1/p')"
        while IFS= read -r rpath_line; do
            [ -n "$rpath_line" ] || continue
            while IFS= read -r rpath_entry; do
                rpath_count=$((rpath_count + 1))
                if [ "$rpath_entry" != '$ORIGIN' ]; then
                    rpath_bad=1
                fi
            done < <(printf '%s\n' "$rpath_line" | tr ':' '\n')
        done <<< "$rpaths"
    fi
    if [ "$rpath_bad" -ne 0 ]; then
        printf '%s\n' "$dyn" | grep -E '\(RPATH\)' >&2
        fail "$label: weft-exec has RPATH entry not exactly \$ORIGIN"
    fi
    if [ "$rpath_count" -eq 0 ]; then
        fail "$label: weft-exec is missing \$ORIGIN DT_RPATH"
    fi
}

check_artifact_deps_and_symbols() {
    local libweft="$1" engine="$2" label="$3" weft_exec="${4:-}"
    local lib base dyn needed needed_forbidden ldd_out weft_needed engine_needed
    local rpaths rpath_line rpath_entry rpath_bad
    weft_needed=""
    engine_needed=""
    for lib in "$libweft" "$engine"; do
        [ -f "$lib" ] || fail "$label: missing library $lib"
        base="$(basename "$lib")"
        dyn="$(readelf -d "$lib")" || fail "$label: readelf -d failed for $lib"
        needed="$(printf '%s\n' "$dyn" | sed -n 's/.*(NEEDED).*\[\(.*\)\].*/\1/p')"
        needed_forbidden="$(printf '%s\n' "$needed" | grep -E "$FORBIDDEN_DEP_PATTERN" || true)"
        if [ -n "$needed_forbidden" ]; then
            printf '%s\n' "$needed" >&2
            fail "$label: $base DT_NEEDED references forbidden library: $(printf '%s' "$needed_forbidden" | paste -sd' ' -)"
        fi
        if printf '%s\n' "$dyn" | grep -qE '\((RPATH|RUNPATH)\)'; then
            rpaths="$(printf '%s\n' "$dyn" \
                | sed -n 's/.*(RPATH).*\[\(.*\)\].*/\1/p; s/.*(RUNPATH).*\[\(.*\)\].*/\1/p')"
            rpath_bad=0
            while IFS= read -r rpath_line; do
                while IFS= read -r rpath_entry; do
                    if [ "$rpath_entry" != '$ORIGIN' ]; then
                        rpath_bad=1
                    fi
                done < <(printf '%s\n' "$rpath_line" | tr ':' '\n')
            done <<< "$rpaths"
            if [ "$rpath_bad" -ne 0 ]; then
                printf '%s\n' "$dyn" | grep -E '\((RPATH|RUNPATH)\)' >&2
                fail "$label: $base has RPATH/RUNPATH entry not exactly \$ORIGIN"
            fi
        fi
        ldd_out="$(ldd "$lib" 2>&1 || true)"
        needed_forbidden="$(printf '%s\n' "$ldd_out" | grep -E "$FORBIDDEN_DEP_PATTERN" || true)"
        if [ -n "$needed_forbidden" ]; then
            printf '%s\n' "$ldd_out" >&2
            fail "$label: ldd $base references forbidden library: $(printf '%s' "$needed_forbidden" | paste -sd' ' -)"
        fi
        if [ "$base" = "libweft.so" ] || [ "$lib" = "$libweft" ]; then
            weft_needed="$(printf '%s\n' "$needed" | paste -sd' ' -)"
        fi
        if [ "$base" = "libweft-engine.so" ] || [ "$lib" = "$engine" ]; then
            engine_needed="$(printf '%s\n' "$needed" | paste -sd' ' -)"
        fi
    done
    check_libweft_symbols "$libweft" "$label"
    check_engine_symbols "$engine" "$label"
    ARTIFACT_PROOF="$WEFT_PROOF; $ENGINE_PROOF; NEEDED libweft.so=[$weft_needed] libweft-engine.so=[$engine_needed]"
    if [ -n "$weft_exec" ]; then
        check_weft_exec "$weft_exec" "$label"
        ARTIFACT_PROOF="$ARTIFACT_PROOF; weft-exec NEEDED/RPATH=ok"
    fi
}

if [ "$#" -gt 0 ]; then
    case "$1" in
        --check-artifacts)
            [ "$#" -eq 3 ] || [ "$#" -eq 4 ] || fail "usage: $0 --check-artifacts <libweft.so> <libweft-engine.so> [weft-exec]"
            check_artifact_deps_and_symbols "$2" "$3" "artifacts" "${4:-}"
            pass "artifacts deps/symbols: $ARTIFACT_PROOF"
            exit 0
            ;;
        *)
            fail "unknown argument: $1"
            ;;
    esac
fi

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/weft-verify.XXXXXX")"
cleanup() {
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT INT TERM

VERSION="${WEFT_VERSION:-}"
if [ -z "$VERSION" ]; then
    VERSION="$(sed -n 's/^project(weft VERSION \([^ )]*\).*/\1/p' "$REPO_ROOT/CMakeLists.txt" | head -n 1)"
fi
[ -n "$VERSION" ] || fail "cannot determine Weft version"
ARCH_TAR="${WEFT_TAR_ARCH:-$(uname -m)}"
[ "$ARCH_TAR" = "loong64" ] && ARCH_TAR="loongarch64"
if command -v dpkg >/dev/null 2>&1; then
    DEB_ARCH="${WEFT_DEB_ARCH:-$(dpkg --print-architecture)}"
else
    DEB_ARCH="${WEFT_DEB_ARCH:-loong64}"
fi

SDK_NAME="weft-sdk-${VERSION}-${ARCH_TAR}"
SDK_FILE="${SDK_NAME}.tar.gz"
DEB_FILE="weft_${VERSION}_${DEB_ARCH}.deb"

[ -x "$BUILD_SCRIPT" ] || fail "build script not executable: $BUILD_SCRIPT"
for f in "$BUILD_DIR/libweft.so" "$BUILD_DIR/libweft-engine.so" "$BUILD_DIR/weft-exec"; do
    [ -f "$f" ] || fail "missing build artifact: $f (build with cmake first)"
done

# ---------------------------------------------------------------------------
# 0. Packaging-input license/NBL audit (before building)
# ---------------------------------------------------------------------------
info "auditing packaging inputs..."
[ -f "$REPO_ROOT/THIRD-PARTY-NOTICES.txt" ] || fail "missing THIRD-PARTY-NOTICES.txt"
[ -f "$REPO_ROOT/third_party/box64/LICENSE" ] || fail "missing third_party/box64/LICENSE"
[ -f "$REPO_ROOT/packaging/Weft-NOTICE.txt" ] || fail "missing packaging/Weft-NOTICE.txt"
grep -q 'Permission is hereby granted, free of charge' "$REPO_ROOT/THIRD-PARTY-NOTICES.txt" \
    || fail "THIRD-PARTY-NOTICES.txt missing MIT permission text"
grep -q 'THE SOFTWARE IS PROVIDED "AS IS"' "$REPO_ROOT/THIRD-PARTY-NOTICES.txt" \
    || fail "THIRD-PARTY-NOTICES.txt missing MIT warranty disclaimer"
grep -q 'Copyright (c) 2020 ptitSeb' "$REPO_ROOT/THIRD-PARTY-NOTICES.txt" \
    || fail "THIRD-PARTY-NOTICES.txt missing box64 copyright"
grep -q 'NBL disclaimer' "$REPO_ROOT/THIRD-PARTY-NOTICES.txt" \
    || fail "THIRD-PARTY-NOTICES.txt missing NBL disclaimer"
grep -q 'libnbl.so / libbox64-shared.so' "$REPO_ROOT/THIRD-PARTY-NOTICES.txt" \
    || fail "THIRD-PARTY-NOTICES.txt missing NBL binary disclaimer"
grep -q 'Permission is hereby granted, free of charge' "$REPO_ROOT/third_party/box64/LICENSE" \
    || fail "box64 LICENSE missing MIT permission text"
grep -q 'THE SOFTWARE IS PROVIDED "AS IS"' "$REPO_ROOT/third_party/box64/LICENSE" \
    || fail "box64 LICENSE missing MIT warranty disclaimer"

while IFS= read -r f; do
    if file -b "$f" | grep -q 'ELF'; then
        fail "packaging input unexpectedly contains an ELF binary: $f"
    fi
done < <(find "$REPO_ROOT/packaging" -type f | sort)
if find "$REPO_ROOT/packaging" -type f \( -name 'libnbl*' -o -name 'libbox64*' \) | grep -q .; then
    fail "packaging inputs contain forbidden NBL/box64 binary names"
fi
pass "license/input audit: notices complete, no NBL/box64 binaries in packaging inputs"

# ---------------------------------------------------------------------------
# 1. Reproducible rebuild (run packaging script twice)
# ---------------------------------------------------------------------------
info "building packages twice to verify repeatability..."
rm -rf "$OUT_DIR"
if ! "$BUILD_SCRIPT" > "$TMP_DIR/build1.log" 2>&1; then
    cat "$TMP_DIR/build1.log" >&2
    fail "build_package.sh run 1 failed"
fi
HASH1="$(cd "$OUT_DIR" && sha256sum * | sort)"
if ! "$BUILD_SCRIPT" > "$TMP_DIR/build2.log" 2>&1; then
    cat "$TMP_DIR/build2.log" >&2
    fail "build_package.sh run 2 failed"
fi
HASH2="$(cd "$OUT_DIR" && sha256sum * | sort)"
if [ "$HASH1" != "$HASH2" ]; then
    echo "run 1:" >&2
    echo "$HASH1" >&2
    echo "run 2:" >&2
    echo "$HASH2" >&2
    fail "packaging is not reproducible: artifact hashes differ between runs"
fi
pass "reproducibility: two clean builds produced identical sha256 hashes"

OUT_LIST="$(find "$OUT_DIR" -mindepth 1 -maxdepth 1 -printf '%f\n' | sort)"
EXPECTED_OUT="$(printf '%s\n%s\n' "$DEB_FILE" "$SDK_FILE" | sort)"
if [ "$OUT_LIST" != "$EXPECTED_OUT" ]; then
    echo "expected:" >&2
    echo "$EXPECTED_OUT" >&2
    echo "actual:" >&2
    echo "$OUT_LIST" >&2
    fail "unexpected files in output directory $OUT_DIR"
fi
SDK_PATH="$OUT_DIR/$SDK_FILE"
DEB_PATH="$OUT_DIR/$DEB_FILE"
[ -f "$SDK_PATH" ] || fail "missing SDK tarball: $SDK_PATH"
[ -f "$DEB_PATH" ] || fail "missing Debian package: $DEB_PATH"
pass "artifacts: $SDK_FILE ($(stat -c '%s' "$SDK_PATH") bytes), $DEB_FILE ($(stat -c '%s' "$DEB_PATH") bytes)"

# ---------------------------------------------------------------------------
# 2. Extract SDK tarball and .deb into temporary roots
# ---------------------------------------------------------------------------
SDK_EXTRACT="$TMP_DIR/sdk-extract"
DEB_ROOT="$TMP_DIR/deb-root"
DEB_CTRL="$TMP_DIR/deb-control"
mkdir -p "$SDK_EXTRACT" "$DEB_ROOT" "$DEB_CTRL"

if ! tar -xzf "$SDK_PATH" -C "$SDK_EXTRACT"; then
    fail "SDK tarball is not a readable gzip tar archive"
fi
SDK_TOP_COUNT="$(find "$SDK_EXTRACT" -mindepth 1 -maxdepth 1 -type d | wc -l)"
[ "$SDK_TOP_COUNT" -eq 1 ] || fail "SDK tarball must contain exactly one top-level directory"
SDK_TOP="$(find "$SDK_EXTRACT" -mindepth 1 -maxdepth 1 -type d)"
[ "$(basename "$SDK_TOP")" = "$SDK_NAME" ] || fail "SDK top directory name mismatch: $(basename "$SDK_TOP")"
SDK_PREFIX="$SDK_TOP/usr/local"
[ -d "$SDK_PREFIX/lib" ] || fail "SDK missing usr/local/lib"

if command -v dpkg-deb >/dev/null 2>&1; then
    dpkg-deb -I "$DEB_PATH" >/dev/null || fail "dpkg-deb -I cannot read $DEB_PATH"
    dpkg-deb -c "$DEB_PATH" >/dev/null || fail "dpkg-deb -c cannot read $DEB_PATH"
    dpkg-deb -x "$DEB_PATH" "$DEB_ROOT" || fail "dpkg-deb -x failed"
    dpkg-deb -e "$DEB_PATH" "$DEB_CTRL" || fail "dpkg-deb -e failed"
    grep -qx "Package: weft" "$DEB_CTRL/control" || fail "deb control Package mismatch"
    grep -qx "Version: ${VERSION}" "$DEB_CTRL/control" || fail "deb control Version mismatch"
    grep -qx "Architecture: ${DEB_ARCH}" "$DEB_CTRL/control" || fail "deb control Architecture mismatch"
    grep -q '^Depends: .*libc6' "$DEB_CTRL/control" || fail "deb control missing libc6 dependency"
    grep -q '^Depends: .*libffi8' "$DEB_CTRL/control" || fail "deb control missing libffi8 dependency"
    grep -q '^Maintainer: ' "$DEB_CTRL/control" || fail "deb control missing Maintainer"
    grep -q '^Description: ' "$DEB_CTRL/control" || fail "deb control missing Description"
    [ -x "$DEB_CTRL/postinst" ] || fail "deb postinst missing or not executable"
    [ -x "$DEB_CTRL/postrm" ] || fail "deb postrm missing or not executable"
    pass "deb metadata: dpkg-deb readable, Package=weft Version=$VERSION Architecture=$DEB_ARCH"
else
    # Manual ar/tar fallback for systems without dpkg-deb.
    AR_DIR="$TMP_DIR/deb-ar"
    mkdir -p "$AR_DIR"
    ( cd "$AR_DIR" && ar x "$DEB_PATH" ) || fail "ar cannot extract $DEB_PATH"
    [ "$(cat "$AR_DIR/debian-binary")" = "2.0" ] || fail "deb debian-binary marker mismatch"
    DATA_TAR="$(find "$AR_DIR" -maxdepth 1 -name 'data.tar.*' | head -n 1)"
    CTRL_TAR="$(find "$AR_DIR" -maxdepth 1 -name 'control.tar.*' | head -n 1)"
    [ -n "$DATA_TAR" ] || fail "deb missing data.tar.*"
    [ -n "$CTRL_TAR" ] || fail "deb missing control.tar.*"
    tar -xf "$DATA_TAR" -C "$DEB_ROOT" || fail "cannot extract deb data archive"
    tar -xf "$CTRL_TAR" -C "$DEB_CTRL" || fail "cannot extract deb control archive"
    grep -qx "Package: weft" "$DEB_CTRL/control" || fail "deb control Package mismatch"
    grep -qx "Version: ${VERSION}" "$DEB_CTRL/control" || fail "deb control Version mismatch"
    grep -qx "Architecture: ${DEB_ARCH}" "$DEB_CTRL/control" || fail "deb control Architecture mismatch"
    pass "deb metadata: ar/tar fallback readable, Package=weft Version=$VERSION Architecture=$DEB_ARCH"
fi
DEB_PREFIX="$DEB_ROOT/usr/local"
[ -d "$DEB_PREFIX/lib" ] || fail "deb missing usr/local/lib"

# ---------------------------------------------------------------------------
# 3. Validate exact allowed file sets and scan for forbidden content
# ---------------------------------------------------------------------------
ALLOWED_FILES="$(cat <<'EOF'
usr/local/include/weft.h
usr/local/include/weft_engine.h
usr/local/include/weft_types.h
usr/local/lib/libweft-engine.so
usr/local/lib/libweft.so
usr/local/lib/weft-exec
usr/local/share/doc/weft/LICENSE.box64.txt
usr/local/share/doc/weft/README.md
usr/local/share/doc/weft/THIRD-PARTY-NOTICES.txt
usr/local/share/doc/weft/WEFT-NOTICE.txt
usr/local/share/doc/weft/nbl-migration.md
usr/local/share/doc/weft/packaging.md
EOF
)"

list_files() {
    local root="$1"
    ( cd "$root" && find . \( -type f -o -type l \) | sed 's|^\./||' | sort )
}

scan_forbidden_names() {
    local label="$1" listing="$2"
    if printf '%s\n' "$listing" | grep -E '(^|/)(libnbl|libbox64|libbox64-shared)\.so|third_party/box64|openspec/|(^|/)tests/' >/dev/null; then
        printf '%s\n' "$listing" | grep -E '(^|/)(libnbl|libbox64|libbox64-shared)\.so|third_party/box64|openspec/|(^|/)tests/' >&2
        fail "$label contains forbidden NBL/box64 source/binary path"
    fi
}

SDK_LIST="$(list_files "$SDK_TOP")"
SDK_EXPECTED="$(printf '%s\n%s\n' "$ALLOWED_FILES" "MANIFEST.sha256" | sort)"
if [ "$SDK_LIST" != "$SDK_EXPECTED" ]; then
    echo "expected:" >&2
    echo "$SDK_EXPECTED" >&2
    echo "actual:" >&2
    echo "$SDK_LIST" >&2
    fail "SDK file list differs from allowed manifest"
fi
scan_forbidden_names "SDK" "$SDK_LIST"
# Verify MANIFEST.sha256 matches the actual extracted payload.
( cd "$SDK_TOP" && sha256sum -c --quiet MANIFEST.sha256 ) || fail "SDK MANIFEST.sha256 verification failed"

DEB_LIST="$(list_files "$DEB_ROOT")"
if [ "$DEB_LIST" != "$ALLOWED_FILES" ]; then
    echo "expected:" >&2
    echo "$ALLOWED_FILES" >&2
    echo "actual:" >&2
    echo "$DEB_LIST" >&2
    fail "deb data file list differs from allowed manifest"
fi
scan_forbidden_names "deb" "$DEB_LIST"
pass "contents: SDK and deb contain only the allowed 12 payload files (+ SDK manifest)"

# Build deterministic stripped reference copies; payload binaries must be
# byte-identical to these and must not retain debug/symtab sections.
STRIP_BIN="${STRIP:-strip}"
command -v "$STRIP_BIN" >/dev/null 2>&1 || fail "strip tool not found: $STRIP_BIN"
STRIPPED_REF="$TMP_DIR/stripped-ref"
mkdir -p "$STRIPPED_REF"
cp "$BUILD_DIR/libweft.so" "$STRIPPED_REF/libweft.so"
cp "$BUILD_DIR/libweft-engine.so" "$STRIPPED_REF/libweft-engine.so"
cp "$BUILD_DIR/weft-exec" "$STRIPPED_REF/weft-exec"
"$STRIP_BIN" --strip-unneeded \
    "$STRIPPED_REF/libweft.so" "$STRIPPED_REF/libweft-engine.so"
"$STRIP_BIN" --strip-all "$STRIPPED_REF/weft-exec"

# Scan every extracted file for ELF type and hash-check binaries against the
# deterministic stripped references.
for label_prefix in "sdk:$SDK_TOP" "deb:$DEB_ROOT"; do
    label="${label_prefix%%:*}"
    root="${label_prefix#*:}"
    while IFS= read -r rel; do
        f="$root/$rel"
        ftype="$(file -b "$f")"
        case "$rel" in
            usr/local/lib/libweft.so|usr/local/lib/libweft-engine.so)
                printf '%s' "$ftype" | grep -q 'ELF' || fail "$label: $rel is not an ELF shared object"
                printf '%s' "$ftype" | grep -q 'shared object' || fail "$label: $rel is not a shared object"
                ;;
            usr/local/lib/weft-exec)
                printf '%s' "$ftype" | grep -q 'ELF' || fail "$label: $rel is not an ELF executable"
                ;;
            *)
                if printf '%s' "$ftype" | grep -q 'ELF'; then
                    fail "$label: unexpected ELF binary in payload: $rel"
                fi
                ;;
        esac
    done < <(list_files "$root")
    for rel in usr/local/lib/libweft.so usr/local/lib/libweft-engine.so usr/local/lib/weft-exec; do
        if file -b "$root/$rel" | grep -q 'not stripped'; then
            fail "$label: $rel is not stripped"
        fi
        if readelf -S "$root/$rel" 2>/dev/null | grep -qE '\.(symtab|debug_info)\b'; then
            fail "$label: $rel retains .symtab/.debug_info sections"
        fi
    done
    cmp -s "$root/usr/local/lib/libweft.so" "$STRIPPED_REF/libweft.so" \
        || fail "$label: libweft.so differs from deterministic stripped build artifact (possible non-Weft binary)"
    cmp -s "$root/usr/local/lib/libweft-engine.so" "$STRIPPED_REF/libweft-engine.so" \
        || fail "$label: libweft-engine.so differs from deterministic stripped build artifact (possible NBL/box64 binary)"
    cmp -s "$root/usr/local/lib/weft-exec" "$STRIPPED_REF/weft-exec" \
        || fail "$label: weft-exec differs from deterministic stripped build artifact"
    check_weft_exec "$root/usr/local/lib/weft-exec" "$label"
done
check_weft_exec "$BUILD_DIR/weft-exec" "build"
pass "binary audit: only expected ELF shared objects/executable; stripped and byte-identical to deterministic stripped build artifacts; weft-exec RPATH=\$ORIGIN"

# Control archive member check (for dpkg-deb path; fallback already extracted).
if command -v dpkg-deb >/dev/null 2>&1; then
    CTRL_LIST="$(list_files "$DEB_CTRL")"
    CTRL_EXPECTED="$(printf '%s\n' control postinst postrm | sort)"
    if [ "$CTRL_LIST" != "$CTRL_EXPECTED" ]; then
        echo "expected control files:" >&2
        echo "$CTRL_EXPECTED" >&2
        echo "actual:" >&2
        echo "$CTRL_LIST" >&2
        fail "deb control archive contains unexpected files"
    fi
fi
pass "deb control archive: only control, postinst, postrm"

# ---------------------------------------------------------------------------
# 4. License completeness in both artifacts
# ---------------------------------------------------------------------------
for label_prefix in "sdk:$SDK_TOP" "deb:$DEB_ROOT"; do
    label="${label_prefix%%:*}"
    root="${label_prefix#*:}"
    docdir="$root/usr/local/share/doc/weft"
    cmp -s "$docdir/THIRD-PARTY-NOTICES.txt" "$REPO_ROOT/THIRD-PARTY-NOTICES.txt" \
        || fail "$label: THIRD-PARTY-NOTICES.txt differs from repository original"
    cmp -s "$docdir/LICENSE.box64.txt" "$REPO_ROOT/third_party/box64/LICENSE" \
        || fail "$label: LICENSE.box64.txt differs from box64 LICENSE"
    cmp -s "$docdir/WEFT-NOTICE.txt" "$REPO_ROOT/packaging/Weft-NOTICE.txt" \
        || fail "$label: WEFT-NOTICE.txt differs from packaging original"
    for text in "$docdir/THIRD-PARTY-NOTICES.txt" "$docdir/LICENSE.box64.txt"; do
        grep -q 'Copyright (c) 2020 ptitSeb' "$text" || fail "$label: missing box64 copyright in $text"
        grep -q 'Permission is hereby granted, free of charge' "$text" \
            || fail "$label: missing MIT permission grant in $text"
        grep -q 'The above copyright notice and this permission notice shall be included' "$text" \
            || fail "$label: missing MIT notice condition in $text"
        grep -q 'THE SOFTWARE IS PROVIDED "AS IS"' "$text" \
            || fail "$label: missing MIT warranty disclaimer in $text"
        grep -q 'IN NO EVENT SHALL THE' "$text" || fail "$label: missing MIT liability clause in $text"
    done
    grep -q 'NBL disclaimer' "$docdir/THIRD-PARTY-NOTICES.txt" \
        || fail "$label: missing NBL disclaimer"
    grep -q 'libnbl.so / libbox64-shared.so' "$docdir/THIRD-PARTY-NOTICES.txt" \
        || fail "$label: missing NBL binary non-inclusion statement"
    grep -q 'libffi' "$docdir/THIRD-PARTY-NOTICES.txt" \
        || fail "$label: missing libffi system dependency notice"
done
pass "license audit: THIRD-PARTY-NOTICES, box64 MIT LICENSE, Weft notice complete in SDK+deb"

# ---------------------------------------------------------------------------
# 5. Dynamic dependencies and symbol whitelist
# ---------------------------------------------------------------------------
for label_prefix in "sdk:$SDK_PREFIX" "deb:$DEB_PREFIX"; do
    label="${label_prefix%%:*}"
    prefix="${label_prefix#*:}"
    libweft="$prefix/lib/libweft.so"
    engine="$prefix/lib/libweft-engine.so"

    check_artifact_deps_and_symbols "$libweft" "$engine" "$label"
    pass "$label deps/symbols: $ARTIFACT_PROOF"
done

# ---------------------------------------------------------------------------
# 6. Clean staged smoke for both SDK and deb (no root, no system install)
# ---------------------------------------------------------------------------
GUEST_SO="$TMP_DIR/guest_basic.so"
"$REPO_ROOT/tests/initial/build_guest.sh" \
    "$REPO_ROOT/tests/initial/guest_basic.c" "$GUEST_SO" \
    || fail "failed to compile x86_64 guest fixture with zig"
pass "smoke guest: tests/initial/guest_basic.c compiled with zig"

SMOKE_SRC="$TMP_DIR/smoke_host.c"
cat > "$SMOKE_SRC" <<'EOF'
#define _GNU_SOURCE
#include <dlfcn.h>
#include <link.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "weft.h"

static const char *expect_libweft;
static const char *expect_engine;
static int found_libweft;
static int found_engine;

static int check_maps(struct dl_phdr_info *info, size_t size, void *data)
{
    char resolved[PATH_MAX];
    const char *name = info->dlpi_name;

    (void)size;
    (void)data;
    if (name == NULL || name[0] == '\0') {
        return 0;
    }
    if (realpath(name, resolved) == NULL) {
        return 0;
    }
    if (strcmp(resolved, expect_libweft) == 0) {
        found_libweft = 1;
    }
    if (strcmp(resolved, expect_engine) == 0) {
        found_engine = 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    weft_ctx *w;
    void *h;
    void *sym;
    int (*add_fn)(int, int);
    int result;
    const char *err;

    if (argc != 4) {
        fprintf(stderr, "usage: smoke <guest.so> <expected libweft.so> <expected libweft-engine.so>\n");
        return 2;
    }
    expect_libweft = argv[2];
    expect_engine = argv[3];

    w = weft_load(NULL);
    if (w == NULL) {
        err = weft_dlerror(NULL);
        fprintf(stderr, "weft_load failed: %s\n", err ? err : "(no error)");
        return 1;
    }
    h = weft_dlopen(w, argv[1], RTLD_NOW);
    if (h == NULL) {
        err = weft_dlerror(w);
        fprintf(stderr, "weft_dlopen failed: %s\n", err ? err : "(no error)");
        weft_unload(w);
        return 1;
    }
    sym = weft_dlsym_with_signature(w, h, "add", "iFii");
    if (sym == NULL) {
        err = weft_dlerror(w);
        fprintf(stderr, "weft_dlsym_with_signature(add) failed: %s\n", err ? err : "(no error)");
        weft_dlclose(w, h);
        weft_unload(w);
        return 1;
    }
    if (sizeof(add_fn) != sizeof(sym)) {
        fprintf(stderr, "function pointer size mismatch\n");
        weft_dlclose(w, h);
        weft_unload(w);
        return 1;
    }
    memcpy(&add_fn, &sym, sizeof(add_fn));
    result = add_fn(3, 4);
    if (result != 7) {
        fprintf(stderr, "add(3,4) returned %d, expected 7\n", result);
        weft_dlclose(w, h);
        weft_unload(w);
        return 1;
    }
    dl_iterate_phdr(check_maps, NULL);
    if (!found_libweft || !found_engine) {
        fprintf(stderr, "staged load check failed: libweft=%d engine=%d\n",
                found_libweft, found_engine);
        weft_dlclose(w, h);
        weft_unload(w);
        return 1;
    }
    if (weft_dlclose(w, h) != WEFT_OK) {
        fprintf(stderr, "weft_dlclose failed\n");
        weft_unload(w);
        return 1;
    }
    if (weft_unload(w) != WEFT_OK) {
        fprintf(stderr, "weft_unload failed\n");
        return 1;
    }
    printf("[PASS] smoke: add(3,4)=7, staged libweft/engine loaded from prefix, unload ok\n");
    return 0;
}
EOF

run_smoke() {
    local label="$1" prefix="$2"
    local prefix_real bin
    prefix_real="$(cd "$prefix" && pwd -P)"
    bin="$TMP_DIR/smoke-$label"
    if ! cc -std=c11 -O2 -Wall -Wextra \
        -I"$prefix_real/include" "$SMOKE_SRC" \
        -L"$prefix_real/lib" -Wl,-rpath,"$prefix_real/lib" \
        -Wl,--no-as-needed -lweft -ldl \
        -o "$bin"; then
        fail "$label smoke: failed to compile/link host against staged libweft.so"
    fi
    ldd "$bin" | grep -q "libweft.so => $prefix_real/lib/libweft.so" \
        || { ldd "$bin" >&2; fail "$label smoke: host did not link staged libweft.so"; }
    if ! env -u LD_PRELOAD -u LD_LIBRARY_PATH \
        "$bin" "$GUEST_SO" "$prefix_real/lib/libweft.so" "$prefix_real/lib/libweft-engine.so" \
        > "$TMP_DIR/smoke-$label.log" 2>&1; then
        cat "$TMP_DIR/smoke-$label.log" >&2
        fail "$label smoke: host smoke failed"
    fi
    cat "$TMP_DIR/smoke-$label.log"
    pass "$label smoke: clean staged install compiled/linked/ran add(3,4)=7 and loaded \$ORIGIN engine"
}

run_smoke "sdk" "$SDK_PREFIX"
run_smoke "deb" "$DEB_PREFIX"

# ---------------------------------------------------------------------------
# Summary
# ---------------------------------------------------------------------------
echo "PASS: weft packaging verification complete ($PASS_COUNT checks)"
exit 0
