# Weft packaging scripts

Scripts in this directory build and audit the Weft distribution packages
without modifying system libraries, rebuilding box64, or requiring root.
Detailed documentation (contents, install/uninstall, rollback, license audit,
known limitations) lives in `docs/packaging.md`.

## Usage

From the repository root, after building `build/libweft.so` and
`build/libweft-engine.so` via the standard CMake build:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -j

packaging/build_package.sh                 # SDK tarball + Debian .deb
packaging/build_package.sh --sdk-only
packaging/build_package.sh --deb-only
packaging/verify_package.sh                # full audit + clean smoke, prints PASS
```

Artifacts are written to `build/packaging/` (git-ignored):

- `weft-sdk-<version>-loongarch64.tar.gz`
- `weft_<version>_<dpkg-arch>.deb` (on this machine `loong64`)

## Environment overrides

| Variable | Default | Purpose |
| --- | --- | --- |
| `WEFT_BUILD_DIR` | `<repo>/build` | Directory containing `libweft.so` / `libweft-engine.so` |
| `WEFT_PACKAGE_DIR` | `<build>/packaging` | Output directory for artifacts |
| `WEFT_VERSION` | parsed from `CMakeLists.txt` (`0.1.0`) | Package version |
| `WEFT_DEB_ARCH` | `dpkg --print-architecture` (`loong64`) | Debian architecture field |
| `WEFT_TAR_ARCH` | `uname -m` normalized (`loongarch64`) | SDK tarball architecture |
| `SOURCE_DATE_EPOCH` | `1765929600` | Fixed mtime for reproducible archives |

The scripts use `set -euo pipefail`, stage under `mktemp -d` with a cleanup
trap, and produce byte-identical artifacts on repeated runs. `verify_package.sh`
removes `build/packaging/` and rebuilds twice to check reproducibility, but
never touches `build/libweft*.so`, `third_party/box64`, or the system.
