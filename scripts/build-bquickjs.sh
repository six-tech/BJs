#!/usr/bin/env bash
# Build prebuilt bquickjs_shim native libraries (Linux/macOS) using Clang -O3.
# Automatically includes bquickjs/c/bquickjs_tier2.c when present on disk.
# Usage: ./scripts/build-bquickjs.sh
set -euo pipefail

cd "$(dirname "$0")/.."

CC="${BLOOD_CC:-clang}"
AR="${AR:-ar}"
OUT_DIR="bquickjs/native/out"
OBJ_DIR="${OUT_DIR}/.obj"

mkdir -p "${OUT_DIR}" "${OBJ_DIR}"
cleanup() {
  rm -rf "${OBJ_DIR}"
}
trap cleanup EXIT

SOURCES=(
  "bquickjs/c/bquickjs_shim.c"
)
if [ -f "bquickjs/c/bquickjs_tier2.c" ]; then
  SOURCES+=("bquickjs/c/bquickjs_tier2.c")
fi
if [ -f "bquickjs/c/bquickjs_rx.c" ]; then
  SOURCES+=("bquickjs/c/bquickjs_rx.c")
fi
if [ -f "bquickjs/c/bquickjs_ops.c" ]; then
  SOURCES+=("bquickjs/c/bquickjs_ops.c")
fi
SOURCES+=(
  "bquickjs/c/vendor/quickjs.c"
  "bquickjs/c/vendor/dtoa.c"
  "bquickjs/c/vendor/libregexp.c"
  "bquickjs/c/vendor/libunicode.c"
)

CFLAGS=(-O3 -DNDEBUG -fno-math-errno -fPIC -D_GNU_SOURCE -Ibquickjs/c -Ibquickjs/c/vendor)
OBJS=()
for src in "${SOURCES[@]}"; do
  base="$(basename "${src}" .c)"
  obj="${OBJ_DIR}/${base}.o"
  "${CC}" "${CFLAGS[@]}" -c "${src}" -o "${obj}"
  OBJS+=("${obj}")
done

"${AR}" rcs "${OUT_DIR}/libbquickjs_shim.a" "${OBJS[@]}"

OS_NAME="$(uname -s)"
case "${OS_NAME}" in
  Linux)
    "${CC}" -shared -o "${OUT_DIR}/libbquickjs_shim.so" "${OBJS[@]}" -lm -lpthread
    ;;
  Darwin)
    "${CC}" -dynamiclib -install_name "@rpath/libbquickjs_shim.dylib" \
      -o "${OUT_DIR}/libbquickjs_shim.dylib" "${OBJS[@]}" -lm -lpthread
    ;;
  *)
    echo "Unsupported Unix host OS: ${OS_NAME}" >&2
    exit 1
    ;;
esac

cp -f "bquickjs/c/bquickjs_shim.h" "${OUT_DIR}/bquickjs_shim.h"
if [ -f "bquickjs/c/bquickjs_tier2.h" ]; then
  cp -f "bquickjs/c/bquickjs_tier2.h" "${OUT_DIR}/bquickjs_tier2.h"
fi

echo "Built bquickjs_shim (${#SOURCES[@]} C units) into bquickjs/native/out/."
