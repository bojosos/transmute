#!/usr/bin/env bash
# Stages a self-contained, zero-config Alchemy desktop & CLI distribution on Linux.
#
# Copies alchemy-fx, fx-cache-fold (if built), libm2v_capi.so (if present),
# Alchemy desktop launcher + install.sh/uninstall.sh + icons, every canonical
# artifacts/alchemy-*-arm64 guest runtime (preserving provenance.json verbatim),
# README.txt, and licenses into one relocatable directory.
#
# Usage:
#   scripts/package_alchemy.sh [--build-dir build-linux] [--output-dir dist/alchemy-linux-x64]
#                              [--version 0.1.0] [--tar] [--archive-path path.tar.gz]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
BUILD_DIR="$REPO_ROOT/build-linux"
ARTIFACTS_DIR="$REPO_ROOT/artifacts"
OUTPUT_DIR="$REPO_ROOT/dist/alchemy-linux-x64"
M2V_CAPI="${ALCHEMY_M2V_CAPI:-}"
MSL_CLANG="${ALCHEMY_MSL_CLANG_BUNDLE:-}"
VERSION="0.1.0"
ARCHIVE_PATH=""
MAKE_TAR=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --build-dir) BUILD_DIR="$2"; shift 2 ;;
        --artifacts-dir) ARTIFACTS_DIR="$2"; shift 2 ;;
        --output-dir) OUTPUT_DIR="$2"; shift 2 ;;
        --m2v-capi) M2V_CAPI="$2"; shift 2 ;;
        --msl-clang) MSL_CLANG="$2"; shift 2 ;;
        --version) VERSION="$2"; shift 2 ;;
        --archive-path) ARCHIVE_PATH="$2"; shift 2 ;;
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
mkdir -p "$OUTPUT_DIR/runtimes" "$OUTPUT_DIR/icons"

for exe in alchemy-fx alchemy fx-cache-fold; do
    if src="$(find_binary "$exe" || true)" && [[ -n "$src" ]]; then
        cp -f "$src" "$OUTPUT_DIR/$exe"
        chmod +x "$OUTPUT_DIR/$exe"
        echo "Staged binary: $exe"
    fi
done

# Desktop app launcher, icons, and user installer/uninstaller
for script in Alchemy install.sh uninstall.sh; do
    if [[ -f "$REPO_ROOT/packaging/linux/$script" ]]; then
        tr -d '\r' < "$REPO_ROOT/packaging/linux/$script" > "$OUTPUT_DIR/$script"
        chmod +x "$OUTPUT_DIR/$script"
        echo "Staged desktop helper: $script"
    fi
done
for icon in alchemy.svg alchemy.png; do
    if [[ -f "$REPO_ROOT/packaging/icons/$icon" ]]; then
        cp -f "$REPO_ROOT/packaging/icons/$icon" "$OUTPUT_DIR/icons/$icon"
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
                  "$fname" == SwiftUI || "$fname" == DeveloperToolsSupport || "$fname" == LICENSE* ]]; then
                cp -f "$f" "$dest/$fname"
            fi
        done
        staged_runtimes=$((staged_runtimes + 1))
        echo "Staged runtime: runtimes/$base"
    done
fi

# Optional bundled 7zz (standalone 7-Zip binary for zero-config .dmg extraction)
seven_zip_bin=""
for cand in "${ALCHEMY_7Z:-}" "$(command -v 7zz || true)" "$(command -v 7zzs || true)"; do
    if [[ -n "$cand" && -f "$cand" ]]; then
        seven_zip_bin="$cand"
        break
    fi
done
if [[ -n "$seven_zip_bin" ]]; then
    mkdir -p "$OUTPUT_DIR/tools"
    cp -f "$seven_zip_bin" "$OUTPUT_DIR/tools/7zz"
    chmod +x "$OUTPUT_DIR/tools/7zz"
    echo "Staged DMG extractor: tools/7zz"
fi

# Optional bundled minimal MSL clang (self-contained runtime newLibraryWithSource:)
for cand in "$MSL_CLANG" "$ARTIFACTS_DIR/alchemy-msl-clang-linux-x64/clang" "$ARTIFACTS_DIR/alchemy-msl-clang/clang"; do
    if [[ -n "$cand" && -f "$cand" ]]; then
        mkdir -p "$OUTPUT_DIR/toolchain/bin"
        cp -f "$cand" "$OUTPUT_DIR/toolchain/bin/clang"
        chmod +x "$OUTPUT_DIR/toolchain/bin/clang"
        if [[ -f "$(dirname "$cand")/LLVM-LICENSE.txt" ]]; then
            cp -f "$(dirname "$cand")/LLVM-LICENSE.txt" "$OUTPUT_DIR/toolchain/LLVM-LICENSE.txt"
        fi
        echo "Staged self-contained MSL compiler: toolchain/bin/clang"
        break
    fi
done

for doc in THIRD_PARTY_NOTICES.md LICENSE; do
    if [[ -f "$REPO_ROOT/$doc" ]]; then
        cp -f "$REPO_ROOT/$doc" "$OUTPUT_DIR/$doc"
    fi
done

cat > "$OUTPUT_DIR/README.txt" <<EOF
Alchemy $VERSION — ARM64 macOS Application Runner for Linux x64
===============================================================

Quick Start (Desktop App):
  1. Run ./Alchemy directly from this folder, OR run ./install.sh to add
     Alchemy to your desktop application menu and ~/.local/bin.
  2. Click "+ Install App" (or drag any ARM64 macOS .dmg, .zip, .pkg, or .app
     into the Install Package dropzone).
  3. Click Launch on any installed app!

Notes:
  - Installing .dmg disk images uses 7-Zip if installed (7zz / 7z on PATH, or
    placed in tools/7zz next to alchemy-fx).
  - .zip and .app bundles install with zero external tools.
  - Bundled guest runtimes in runtimes/ and libm2v_capi.so are discovered automatically.

Command Line:
  ./alchemy-fx ui
  ./alchemy-fx install <MyApp.dmg | MyApp.zip | MyApp.app>
  ./alchemy-fx list
  ./alchemy-fx run <AppName>
  ./alchemy-fx doctor <MyApp.app>
EOF

echo "Packaged Alchemy $VERSION distribution at $OUTPUT_DIR ($staged_runtimes guest runtime packs)"

if [[ "$MAKE_TAR" -eq 1 ]]; then
    out_tar="${ARCHIVE_PATH:-${OUTPUT_DIR}.tar.gz}"
    mkdir -p "$(dirname "$out_tar")"
    tar -C "$(dirname "$OUTPUT_DIR")" -czf "$out_tar" "$(basename "$OUTPUT_DIR")"
    echo "Created archive: $out_tar"
fi
