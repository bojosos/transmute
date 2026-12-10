#!/usr/bin/env bash
# Builds a minimal, backend-less standalone clang binary from pinned LLVM 19.1.5
# for Alchemy's self-contained runtime MSL shader compiler (newLibraryWithSource:).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
SOURCE_DIR="$REPO_ROOT/artifacts/alchemy-msl-llvm-source"
BUILD_DIR="$REPO_ROOT/artifacts/alchemy-msl-clang-build"
OUTPUT_DIR="$REPO_ROOT/artifacts/alchemy-msl-clang-linux-x64"
JOBS="$(nproc 2>/dev/null || echo 4)"
FETCH=0

LLVM_TAG="llvmorg-19.1.5"
LLVM_COMMIT="ab4b5a2db582958af1ee308a790cfdb42bd24720"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --source-dir) SOURCE_DIR="$2"; shift 2 ;;
        --build-dir) BUILD_DIR="$2"; shift 2 ;;
        --output-dir) OUTPUT_DIR="$2"; shift 2 ;;
        --jobs) JOBS="$2"; shift 2 ;;
        --fetch) FETCH=1; shift ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
done

if [[ ! -f "$SOURCE_DIR/llvm/CMakeLists.txt" ]]; then
    if [[ "$FETCH" -ne 1 ]]; then
        echo "LLVM source missing at $SOURCE_DIR. Pass --fetch to clone pinned $LLVM_TAG." >&2
        exit 1
    fi
    git clone --filter=blob:none --sparse --depth 1 --branch "$LLVM_TAG" \
        https://github.com/llvm/llvm-project.git "$SOURCE_DIR"
    git -C "$SOURCE_DIR" sparse-checkout set llvm clang cmake third-party
fi

actual="$(git -C "$SOURCE_DIR" rev-parse HEAD)"
if [[ "$actual" != "$LLVM_COMMIT" ]]; then
    echo "Expected LLVM $LLVM_TAG commit $LLVM_COMMIT; found $actual" >&2
    exit 1
fi

cmake -S "$SOURCE_DIR/llvm" -B "$BUILD_DIR" -G Ninja \
    -DCMAKE_BUILD_TYPE=MinSizeRel \
    -DLLVM_ENABLE_PROJECTS=clang \
    -DLLVM_TARGETS_TO_BUILD="" \
    -DLLVM_INCLUDE_BENCHMARKS=OFF \
    -DLLVM_INCLUDE_EXAMPLES=OFF \
    -DLLVM_INCLUDE_TESTS=OFF \
    -DLLVM_INCLUDE_DOCS=OFF \
    -DLLVM_INCLUDE_UTILS=OFF \
    -DLLVM_BUILD_TOOLS=OFF \
    -DLLVM_ENABLE_ZLIB=OFF \
    -DLLVM_ENABLE_ZSTD=OFF \
    -DLLVM_ENABLE_LIBXML2=OFF \
    -DLLVM_ENABLE_TERMINFO=OFF \
    -DLLVM_ENABLE_BINDINGS=OFF \
    -DLLVM_ENABLE_OCAMLDOC=OFF \
    -DCLANG_ENABLE_ARCMT=OFF \
    -DCLANG_ENABLE_STATIC_ANALYZER=OFF \
    -DCLANG_INCLUDE_TESTS=OFF \
    -DCLANG_INCLUDE_DOCS=OFF \
    -DCLANG_BUILD_TOOLS=ON

cmake --build "$BUILD_DIR" --target clang -j "$JOBS"

mkdir -p "$OUTPUT_DIR"
cp -L "$BUILD_DIR/bin/clang" "$OUTPUT_DIR/clang"
chmod +x "$OUTPUT_DIR/clang"
strip --strip-unneeded "$OUTPUT_DIR/clang" 2>/dev/null || true

for lic in "$SOURCE_DIR/clang/LICENSE.TXT" "$SOURCE_DIR/llvm/LICENSE.TXT"; do
    if [[ -f "$lic" ]]; then
        cp -f "$lic" "$OUTPUT_DIR/LLVM-LICENSE.txt"
        break
    fi
done

sha="$(sha256sum "$OUTPUT_DIR/clang" | awk '{print $1}')"
sz="$(stat -c%s "$OUTPUT_DIR/clang")"
cat > "$OUTPUT_DIR/provenance.json" <<EOF
{
  "source": "https://github.com/llvm/llvm-project.git",
  "tag": "$LLVM_TAG",
  "commit": "$LLVM_COMMIT",
  "license": "Apache-2.0 WITH LLVM-exception",
  "targets": "",
  "binary": "clang",
  "sha256": "$sha",
  "bytes": $sz
}
EOF
echo "Built minimal MSL clang at $OUTPUT_DIR/clang ($((sz / 1048576)) MiB)"
