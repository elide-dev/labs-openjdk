#!/usr/bin/env bash
# Build mimalloc for Linux AMD64 Native Image links. A musl
# toolchain can already have an allocator in libc and must not use this archive.
set -euo pipefail

: "${ELIDE_TOOLCHAIN_HOME:?Set ELIDE_TOOLCHAIN_HOME to the installed Elide toolchain}"
: "${ELIDE_TOOLCHAIN_SRC:?Set ELIDE_TOOLCHAIN_SRC to the elide-dev/toolchain checkout}"
out=${1:?Pass an empty output directory}
case "${2-standalone}" in
    standalone) override=ON ;;
    external) override=OFF ;;
    *) echo "Usage: $0 OUTPUT_DIR [standalone|external]" >&2; exit 2 ;;
esac
ref=${ELIDE_TOOLCHAIN_REF:-HEAD}
repo=${MIMALLOC_REPO:-$ELIDE_TOOLCHAIN_SRC/mimalloc}
triple=x86_64-unknown-linux-gnu
bin=$ELIDE_TOOLCHAIN_HOME/bin
tc=(git -C "$ELIDE_TOOLCHAIN_SRC")
ref=$("${tc[@]}" rev-parse --verify "$ref^{commit}")
mkdir -p "$out"
out=$(cd "$out" && pwd)
mkdir "$out/source"
"${tc[@]}" show "$ref:versions.env" > "$out/versions.env"
pin() {
    sed -n "s/^$1=//p" "$out/versions.env"
}

rev=$("${tc[@]}" rev-parse "$ref:mimalloc")
if [[ $rev != "$(pin MIMALLOC_REV)" || $("${tc[@]}" rev-parse "$ref:llvm") != "$(pin LLVM_REV)" ]]; then
    echo "The toolchain gitlinks and versions.env disagree" >&2
    exit 1
fi
"$bin/clang" --version | grep -F "clang version $(pin LLVM_VERSION) "
"$bin/ld.lld" --version | grep -F "LLD $(pin LLVM_VERSION)"
echo "Building mimalloc $(pin MIMALLOC_VERSION) ($rev) from elide-dev/toolchain $ref"
git -C "$repo" archive "$rev" | tar -x -C "$out/source"
cmp "$out/source/include/mimalloc.h" "$ELIDE_TOOLCHAIN_HOME/sysroot/$triple/usr/include/mimalloc.h"

# Reuse the selected toolchain revision's glibc settings.
"${tc[@]}" show "$ref:scripts/stages/35-mimalloc.sh" > "$out/35-mimalloc.sh"
# shellcheck source=/dev/null
source "$out/35-mimalloc.sh"
MIMALLOC_SECURE=OFF MIMALLOC_GUARDED=OFF mimalloc_args "$override" > "$out/cmake-options"
mapfile -t options < "$out/cmake-options"
flags="-march=$(pin MARCH_AMD64) -mtune=$(pin MTUNE_AMD64) -fcf-protection=full"
if [[ $override == OFF ]]; then
    # The embedder owns malloc and new/delete. Make only the public mimalloc
    # API available to its aliases despite the archive's hidden visibility.
    options+=(-DMI_OVERRIDE_CXX=OFF)
    flags+=" '-Dmi_decl_export=__attribute__((visibility(\"default\")))'"
fi
cmake -G Ninja -S "$out/source" -B "$out/build" \
    -DCMAKE_TOOLCHAIN_FILE="$ELIDE_TOOLCHAIN_HOME/share/elide-toolchain/cmake/$triple.cmake" \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
    -DCMAKE_C_FLAGS_RELEASE="-O3 -DNDEBUG -g" \
    -DCMAKE_C_FLAGS="$flags -ffunction-sections -fdata-sections -flto=thin -ffat-lto-objects -fPIC" \
    "${options[@]}" -DMI_BUILD_OBJECT=OFF
cmake --build "$out/build" --target mimalloc-static
archive=$out/build/libmimalloc.a
"$bin/llvm-readelf" -S "$archive" | grep -F ' .llvm.lto '
echo "$archive"
