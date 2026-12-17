#!/usr/bin/env bash
# Task 2.1 spike: build the box64 libbox64 baseline, verify a minimal x86_64
# guest shared library can be loaded and called through libbox64, and verify
# libffi closures / ffi_call on LoongArch64.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

BOX64_BUILD="$ROOT/build/box64"
LIBBOX64="$BOX64_BUILD/libbox64.so"
SPIKE_BUILD="$ROOT/build/spikes/baseline"
FFI_BIN="$ROOT/build/spikes/ffi_closure"

mkdir -p "$SPIKE_BUILD"

echo "== [1/4] box64 libbox64 baseline build =="
if [ ! -f "$LIBBOX64" ] || [ ! -s "$LIBBOX64" ]; then
    # Out-of-source build. -DNOGIT=ON avoids relying on git metadata (box64's
    # CMake still generates src/git_head.h in its source tree, which is ignored
    # by the submodule's .gitignore). No box64 source files are modified.
    cmake -S third_party/box64 -B build/box64 \
        -DLIBBOX64=ON \
        -DLARCH64=ON \
        -DLARCH64_DYNAREC=ON \
        -DNOBOX64=ON \
        -DNOGIT=ON
    cmake --build build/box64 -j"$(nproc)"
else
    echo "[skip] reusing existing $LIBBOX64"
fi
if [ ! -s "$LIBBOX64" ]; then
    echo "[FAIL] $LIBBOX64 was not produced" >&2
    exit 1
fi
echo "[ok] $LIBBOX64"

echo
echo "== [2/4] libffi closure / ffi_call spike =="
gcc -std=c11 -O2 -Wall -Wextra \
    -o "$FFI_BIN" tests/spikes/ffi_closure.c -lffi
"$FFI_BIN"

echo
echo "== [3/4] build minimal x86_64 guest library with zig =="
cat > "$SPIKE_BUILD/guest_baseline.c" <<'EOF'
int add(int a, int b)
{
    return a + b;
}

int hello(void)
{
    return 42;
}

const char *greet(void)
{
    return "hello from x86_64";
}

double scale(double x, double y)
{
    return x * y + 1.25;
}

static int counter = 0;

int bump(int n)
{
    counter += n;
    return counter;
}
EOF
zig cc -target x86_64-linux-gnu -shared -fPIC -O2 \
    -o "$SPIKE_BUILD/libguest_baseline.so" \
    "$SPIKE_BUILD/guest_baseline.c"
file "$SPIKE_BUILD/libguest_baseline.so" || true

echo
echo "== [4/4] host runner via libbox64 public API =="
cat > "$SPIKE_BUILD/baseline_host.c" <<'EOF'
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "libbox64.h"

static int failures = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (cond)                                                             \
            printf("[PASS] %s\n", (msg));                                     \
        else {                                                                \
            printf("[FAIL] %s\n", (msg));                                     \
            ++failures;                                                       \
        }                                                                     \
    } while (0)

static uint64_t dbl_bits(double d)
{
    uint64_t u;
    memcpy(&u, &d, sizeof(u));
    return u;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <guest.so>\n", argv[0]);
        return 2;
    }

    int rc = libbox64_init();
    if (rc != LIBBOX64_OK) {
        printf("[FAIL] libbox64_init()=%d: %s\n", rc, libbox64_error());
        return 1;
    }
    CHECK(libbox64_is_init(), "libbox64_init() succeeded");

    void *h = libbox64_dlopen(argv[1], 2 | 0x100 /* RTLD_NOW|RTLD_GLOBAL */);
    if (!h) {
        printf("[FAIL] libbox64_dlopen: %s\n", libbox64_error());
        return 1;
    }
    CHECK(1, "libbox64_dlopen() loaded guest .so");

    void *add = libbox64_dlsym(h, "add");
    void *hello = libbox64_dlsym(h, "hello");
    void *greet = libbox64_dlsym(h, "greet");
    void *scale = libbox64_dlsym(h, "scale");
    void *bump = libbox64_dlsym(h, "bump");
    CHECK(add && hello && greet && scale && bump,
          "libbox64_dlsym() resolved add/hello/greet/scale/bump");

    uint64_t ret = 0;
    double dret = 0.0;

    {
        uint64_t args[] = {3, 4};
        rc = libbox64_call(add, "iii", args, &ret, &dret);
        CHECK(rc == LIBBOX64_OK && (int)ret == 7,
              "libbox64_call add(3,4) == 7");
    }
    {
        rc = libbox64_call(hello, "i", NULL, &ret, &dret);
        CHECK(rc == LIBBOX64_OK && (int)ret == 42,
              "libbox64_call hello() == 42");
    }
    {
        rc = libbox64_call(greet, "p", NULL, &ret, &dret);
        const char *s = (const char *)(uintptr_t)ret;
        CHECK(rc == LIBBOX64_OK && s && strcmp(s, "hello from x86_64") == 0,
              "libbox64_call greet() == \"hello from x86_64\"");
    }
    {
        uint64_t args[] = {dbl_bits(2.5), dbl_bits(4.0)};
        rc = libbox64_call(scale, "ddd", args, &ret, &dret);
        CHECK(rc == LIBBOX64_OK && dret == 11.25,
              "libbox64_call scale(2.5,4.0) == 11.25");
    }
    {
        uint64_t args[] = {5};
        rc = libbox64_call(bump, "ii", args, &ret, &dret);
        int first = (int)ret;
        args[0] = 7;
        rc = libbox64_call(bump, "ii", args, &ret, &dret);
        CHECK(rc == LIBBOX64_OK && first == 5 && (int)ret == 12,
              "libbox64_call bump() preserves guest static state (5 then 12)");
    }

    CHECK(libbox64_is_guest_address(add),
          "libbox64_is_guest_address(add) == true");
    CHECK(!libbox64_is_guest_address((const void *)&main),
          "libbox64_is_guest_address(host main) == false");

    rc = libbox64_dlclose(h);
    CHECK(rc == LIBBOX64_OK, "libbox64_dlclose() succeeded");

    libbox64_fini();
    printf("baseline_host: %s (%d failure(s))\n",
           failures ? "FAIL" : "ALL PASS", failures);
    return failures ? 1 : 0;
}
EOF

gcc -std=c11 -O2 -Wall -Wextra \
    -I"$ROOT/third_party/box64/libbox64/include" \
    -o "$SPIKE_BUILD/baseline_host" "$SPIKE_BUILD/baseline_host.c" \
    -L"$BOX64_BUILD" -lbox64 -Wl,-rpath,"$BOX64_BUILD"

BOX64_LOG="${BOX64_LOG:-0}" "$SPIKE_BUILD/baseline_host" \
    "$SPIKE_BUILD/libguest_baseline.so"

echo
echo "run_baseline: PASS"
