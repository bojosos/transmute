#!/usr/bin/env bash
# Builds external/m2v-capi (LGPL-3.0-or-later, a C ABI over metal2vulkan) into libm2v_capi.so.
#
# alchemy-fx loads the shared library at run time to translate precompiled Metal libraries
# (newLibraryWithData:); without it they fail as before. Nothing of it is linked into Alchemy.
#
# Usage: scripts/m2v/build_capi.sh [--out <dir>] [--jobs N] [--debug]
#   --out   where libm2v_capi.so lands; default <repo>/artifacts/m2v-capi
#   --jobs  cargo -j (default: 4)
# Needs Rust 1.98.1 (rustup reads external/m2v-capi/rust-toolchain.toml). Cargo's own output
# (target/) stays under <out>/target.
set -euo pipefail

repo="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
crate="$repo/external/m2v-capi"
out="$repo/artifacts/m2v-capi"
jobs=4
debug=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --out) out="$2"; shift 2 ;;
        --jobs) jobs="$2"; shift 2 ;;
        --debug) debug=1; shift ;;
        *) echo "usage: $0 [--out <dir>] [--jobs N] [--debug]" >&2; exit 2 ;;
    esac
done

command -v cargo >/dev/null 2>&1 || {
    echo "cargo not found: install rustup (Rust 1.98.1 is selected by rust-toolchain.toml)" >&2
    exit 1
}

mkdir -p "$out"
out="$(cd "$out" && pwd)"

profile=release
args=(build --manifest-path "$crate/Cargo.toml" --target-dir "$out/target" --locked -j "$jobs")
if [[ $debug -eq 1 ]]; then
    profile=debug
else
    args+=(--release)
fi

(cd "$crate" && cargo "${args[@]}")
cp -f "$out/target/$profile/libm2v_capi.so" "$out/libm2v_capi.so"
echo "libm2v_capi.so -> $out/libm2v_capi.so"
