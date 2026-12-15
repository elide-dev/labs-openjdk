#!/usr/bin/env bash
#
# Build the static JDK archives used by GraalVM Native Image with --libc=cosmo.
# Requires Linux, a boot JDK matching this checkout, and the Elide toolchain
# with its Cosmopolitan add-on. Use separate build and output directories.
# Pass the output directory to mx as COSMO_STATIC_JDK_LIBS.
set -euo pipefail

if [[ $# != 4 ]]; then
    echo "usage: $0 <boot-jdk> <toolchain-home> <build-dir> <out-dir>" >&2
    exit 2
fi

src=$(cd "$(dirname "$0")/../.." && pwd)
boot=$(cd "$1" && pwd)
tools=$(cd "$2/libexec/cosmocc/bin" && pwd)
mkdir -p "$3" "$4"
build=$(cd "$3" && pwd)
out=$(cd "$4" && pwd)
arch=$(uname -m)
case "$(uname -s)-$arch" in
    Linux-x86_64|Linux-aarch64) ;;
    *) echo "Build on Linux x86_64 or aarch64" >&2; exit 1 ;;
esac

cc=$tools/$arch-unknown-cosmo-cc
cxx=$tools/$arch-unknown-cosmo-c++
binutils=$tools/$arch-linux-cosmo
flags="-D_LARGEFILE64_SOURCE -mstack-protector-guard=global"

# Build only the native libraries needed by the headless Native Image target.
# A full JDK build would pull in platform-specific HotSpot and desktop code.
modules=(java.base java.instrument java.management java.prefs java.rmi
         jdk.attach jdk.management jdk.management.agent jdk.net)
if [[ $arch == x86_64 ]]; then
    modules+=(jdk.incubator.vector)
fi
cd "$build"
bash "$src/configure" --with-boot-jdk="$boot" --enable-headless-only \
    --with-zlib=bundled --with-libpng=bundled --with-native-debug-symbols=none \
    --disable-warnings-as-errors --disable-precompiled-headers --disable-dtrace \
    --with-extra-cflags="$flags" --with-extra-cxxflags="$flags" \
    CC="$cc" CXX="$cxx" AR="$binutils-ar" STRIP="$binutils-strip" OBJCOPY="$binutils-objcopy"
grep -q '^COSMO_STATIC_LIBS := true$' spec.gmk
make JOBS="${JOBS:-$(nproc)}" "${modules[@]/%/-static-libs}"

for module in "${modules[@]}"; do
    cp "support/native/$module"/*/static/*.a "$out/"
done

# Native Image also links -lz. Cosmo's own zlib symbols use private names,
# so expose the JDK's bundled zlib objects under the regular library name.
objects=()
for source in "$src"/src/java.base/share/native/libzip/zlib/*.c; do
    name=$(basename "$source" .c)
    objects+=("support/native/java.base/libzip/static/$name.o")
done
"$binutils-ar" rcs "$out/libz.a" "${objects[@]}"

# Verify the linked archives, including guard initialization and failure,
# without relying on a glibc guard in the platform's thread-local storage.
cat > check-cosmo.c <<'C'
#include <stdint.h>
extern volatile uintptr_t __stack_chk_guard;
extern const char *zlibVersion(void);

int main(int argc, char **argv) {
    volatile char buffer[16];
    buffer[0] = zlibVersion()[0];
    if (!__stack_chk_guard || !buffer[0]) {
        return 1;
    }
    if (argc == 2) {
        __stack_chk_guard ^= 0x100;
    }
    return 0;
}
C
"$cc" -O2 -fstack-protector -mstack-protector-guard=global \
    -o check-cosmo check-cosmo.c -L"$out" -lz -ljava
./check-cosmo
status=0
./check-cosmo change-guard || status=$?
if [[ $status != 127 ]]; then
    echo "Expected the stack guard check to terminate the process, got $status" >&2
    exit 1
fi
