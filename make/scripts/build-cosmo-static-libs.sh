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

fail() { echo "build-cosmo-static-libs: $*" >&2; exit 1; }
release_value() { sed -n "s/^$1=\"\(.*\)\"\$/\1/p" "$boot/release"; }

src=$(cd "$(dirname "$0")/../.." && pwd)
boot=$(cd "$1" && pwd)
tools=$(cd "$2/libexec/cosmocc/bin" && pwd)
arch=$(uname -m)
case "$(uname -s)-$arch" in
    Linux-x86_64|Linux-aarch64) ;;
    *) echo "Build on Linux x86_64 or aarch64" >&2; exit 1 ;;
esac

# Match the release LabsJDK even in a shallow checkout of this fork. The
# release file records an abbreviated git hash, sometimes followed by "+".
base=33f051ac3543db8c617500b09f27566380af9a2e # graalvm/labs-openjdk jvmci-25.7-b28
runtime=$(release_value JAVA_RUNTIME_VERSION)
revision=$(release_value SOURCE | sed -n 's/^\.:git:\([0-9a-f]*\).*/\1/p')
[[ $runtime == *-jvmci-25.7-b28 && $revision =~ ^[0-9a-f]{12,40}$ && $base == "$revision"* ]] ||
    fail "expected LabsJDK jvmci-25.7-b28 from $base, got $runtime from $revision"
[[ $(release_value OS_NAME) == Linux && $(release_value OS_ARCH) == "$arch" ]] ||
    fail "expected a Linux $arch boot JDK"

mkdir -p "$3" "$4"
build=$(cd "$3" && pwd -P)
out=$(cd "$4" && pwd -P)
[[ $build != "$out" ]] || fail "the build and archive directories must be separate"

cc=$tools/$arch-unknown-cosmo-cc
cxx=$tools/$arch-unknown-cosmo-c++
binutils=$tools/$arch-linux-cosmo
for tool in "$cc" "$cxx" "$binutils-ar" "$binutils-nm" "$binutils-strip" "$binutils-objcopy"; do
    [[ -x $tool ]] || fail "missing tool $tool in the Cosmopolitan add-on"
done
flags="-D_LARGEFILE64_SOURCE -mstack-protector-guard=global"

# Build only the native libraries needed by the headless Native Image target.
# A full JDK build would pull in platform-specific HotSpot and desktop code.
modules=(java.base java.instrument java.management java.prefs java.rmi
         jdk.attach jdk.management jdk.management.agent jdk.net)
libraries=(attach extnet instrument java jimage jli jsig management management_agent
           management_ext net nio prefs rmi syslookup verify zip)
if [[ $arch == x86_64 ]]; then
    modules+=(jdk.incubator.vector)
    libraries+=(jsvml simdsort)
    # Match the release GC's compiler setting for C and C++ objects. The
    # Cosmo runtime itself does not support Native Image hardware CFI.
    flags+=" -fcf-protection=return"
fi
cd "$build"
bash "$src/configure" --with-boot-jdk="$boot" --enable-headless-only \
    --with-version-string="$runtime" --with-version-date="$(release_value JAVA_VERSION_DATE)" \
    --with-vendor-name="$(release_value IMPLEMENTOR)" --with-debug-level=release \
    --with-native-debug-symbols=none --with-freetype=bundled --with-zlib=bundled --with-libpng=bundled \
    --disable-warnings-as-errors --disable-precompiled-headers --disable-dtrace \
    --with-extra-cflags="$flags" --with-extra-cxxflags="$flags" \
    CC="$cc" CXX="$cxx" AR="$binutils-ar" STRIP="$binutils-strip" OBJCOPY="$binutils-objcopy"
grep -q '^COSMO_STATIC_LIBS := true$' spec.gmk || fail "configure did not select Cosmopolitan"
make JOBS="${JOBS:-$(nproc)}" "${modules[@]/%/-static-libs}"

# Check the complete archive set before it can be cached or packaged by mx.
stage=$(mktemp -d "$build/.cosmo-static.XXXXXXXX")
trap 'rm -rf "$stage"' EXIT
for lib in "${libraries[@]}"; do
    cp support/native/*/"lib$lib/static/lib$lib.a" "$stage/"
done

# Native Image also links -lz. Cosmo's own zlib symbols use private names,
# so expose the JDK's bundled zlib objects under the regular library name.
objects=()
for source in "$src"/src/java.base/share/native/libzip/zlib/*.c; do
    name=$(basename "$source" .c)
    objects+=("support/native/java.base/libzip/static/$name.o")
done
"$binutils-ar" rcs "$stage/libz.a" "${objects[@]}"
for archive in "$out"/lib*.a; do
    [[ ! -e $archive || -f "$stage/${archive##*/}" ]] || fail "unexpected existing archive $archive"
done

# Check that libjava itself uses the global guard, independently of the
# test program's compiler flags.
"$binutils-nm" -u "$stage/libjava.a" > check-cosmo.symbols
for symbol in __stack_chk_guard __stack_chk_fail; do
    grep -q " U $symbol$" check-cosmo.symbols || fail "libjava.a has no reference to $symbol"
done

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
    -o check-cosmo check-cosmo.c -L"$stage" -lz -ljava
./check-cosmo
status=0
./check-cosmo change-guard || status=$?
if [[ $status != 127 ]]; then
    echo "Expected the stack guard check to terminate the process, got $status" >&2
    exit 1
fi
mv "$stage"/lib*.a "$out/"
