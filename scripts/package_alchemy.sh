#!/usr/bin/env bash
# Stages a self-contained, zero-config Alchemy distribution directory on Linux.
#
# Copies alchemy-fx (and alchemy, fx-cache-fold if built), libm2v_capi.so (if
# present), every canonical artifacts/alchemy-*-arm64 guest runtime (preserving
# each directory's provenance.json verbatim), and THIRD_PARTY_NOTICES.md into
# one relocatable directory.
#
# Usage:
#   scripts/package_alchemy.sh [--build-dir build-linux] [--output-dir dist/alchemy-linux-x64] [--tar]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
BUILD_DIR="$REPO_ROOT/build-linux"
ARTIFACTS_DIR="$REPO_ROOT/artifacts"
OUTPUT_DIR="$REPO_ROOT/dist/alchemy-linux-x64"
M2V_CAPI="${ALCHEMY_M2V_CAPI:-}"
MAKE_TAR=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --build-dir) BUILD_DIR="$2"; shift 2 ;;
        --artifacts-dir) ARTIFACTS_DIR="$2"; shift 2 ;;
        --output-dir) OUTPUT_DIR="$2"; shift 2 ;;
        --m2v-capi) M2V_CAPI="$2"; shift 2 ;;
        --tar) MAKE_TAR=1; shift ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
done

find_binary() {
    local name="$1"
    for candidate in "$BUILD_DIR/Release/$name" "$BUILD_DIR/$name"; do
        if [[ -f "$candidate" ]]; then
            printf '%s\n' "$candidate"
            return 0
        fi
    done
    return 1
}

ALCHEMY_FX="$(find_binary alchemy-fx || true)"
if [[ -z "$ALCHEMY_FX" ]]; then
    echo "alchemy-fx not found under $BUILD_DIR" >&2
    exit 1
fi

rm -rf "$OUTPUT_DIR"
mkdir -p "$OUTPUT_DIR/runtimes"

for exe in alchemy-fx alchemy fx-cache-fold; do
    if src="$(find_binary "$exe" || true)" && [[ -n "$src" ]]; then
        cp -f "$src" "$OUTPUT_DIR/$exe"
        chmod +x "$OUTPUT_DIR/$exe"
        echo "Staged binary: $exe"
    fi
done

staged_m2v=0
for candidate in "$M2V_CAPI" "$BUILD_DIR/Release/libm2v_capi.so" "$BUILD_DIR/libm2v_capi.so" \
                 "$ARTIFACTS_DIR/m2v-capi/libm2v_capi.so" "$ARTIFACTS_DIR/m2v-capi/lib/libm2v_capi.so"; do
    if [[ -n "$candidate" && -f "$candidate" ]]; then
        cp -f "$candidate" "$OUTPUT_DIR/libm2v_capi.so"
        echo "Staged AIR translator: libm2v_capi.so"
        for lgpl_doc in COPYING COPYING.LESSER; do
            if [[ -f "$REPO_ROOT/external/m2v-capi/$lgpl_doc" ]]; then
                cp -f "$REPO_ROOT/external/m2v-capi/$lgpl_doc" "$OUTPUT_DIR/$lgpl_doc"
                echo "Staged AIR translator license: $lgpl_doc"
            fi
        done
        staged_m2v=1
        break
    fi
done
if [[ "$staged_m2v" -eq 0 ]]; then
    echo "Note: libm2v_capi.so not found; precompiled .metallib translation will be unavailable until built"
fi

staged_runtimes=0
if [[ -d "$ARTIFACTS_DIR" ]]; then
    for dir in "$ARTIFACTS_DIR"/alchemy-*-arm64; do
        [[ -d "$dir" ]] || continue
        base="$(basename "$dir")"
        [[ "$base" =~ ^alchemy-[a-z0-9]+-arm64$ ]] || continue
        [[ -f "$dir/provenance.json" ]] || continue
        dest="$OUTPUT_DIR/runtimes/$base"
        mkdir -p "$dest"
        cp -f "$dir/provenance.json" "$dest/provenance.json"
        for f in "$dir"/*; do
            [[ -f "$f" ]] || continue
            fname="$(basename "$f")"
            if [[ "$fname" == *.dylib || "$fname" == Combine || "$fname" == CryptoKit || \
                  "$fname" == SwiftUI || "$fname" == DeveloperToolsSupport ]]; then
                cp -f "$f" "$dest/$fname"
            fi
        done
        staged_runtimes=$((staged_runtimes + 1))
        echo "Staged runtime: runtimes/$base"
    done
fi

for doc in THIRD_PARTY_NOTICES.md LICENSE; do
    if [[ -f "$REPO_ROOT/$doc" ]]; then
        cp -f "$REPO_ROOT/$doc" "$OUTPUT_DIR/$doc"
    fi
done

echo "Packaged Alchemy distribution at $OUTPUT_DIR ($staged_runtimes guest runtime packs)"

if [[ "$MAKE_TAR" -eq 1 ]]; then
    tar -C "$(dirname "$OUTPUT_DIR")" -czf "${OUTPUT_DIR}.tar.gz" "$(basename "$OUTPUT_DIR")"
    echo "Created archive: ${OUTPUT_DIR}.tar.gz"
fi
