#!/bin/bash
# hacer_gcc.sh OUT: builds, on Linux, the C compiler for the 3DS that goes inside PSP-Recomp-3DS.exe: a GCC that runs on Windows.
# Official sources from gnu.org with devkitPro's published patches, so that it makes the same code as devkitARM. Only C, no LTO.
# Needs: g++ make patch wget curl bzip2 xz-utils file bison flex texinfo g++-mingw-w64-x86-64, and devkitARM of the same version in PATH
set -euo pipefail
OUT=$(realpath -m "$1"); HERE=$(dirname "$(realpath "$0")"); WORK=${WORK:-$HERE/../build/gcc}; mkdir -p "$WORK"; cd "$WORK"
GCC=16.1.0 BIN=2.46.0 PATCHES=https://raw.githubusercontent.com/devkitPro/buildscripts/610b2a0848ed02be8868b0791e1a4650ba71fd2c/patches
get() { [ -f "$2" ] || curl -fsSL --retry 3 -o "$2" "$1"; echo "$3  $2" | sha256sum -c; }
get https://ftp.gnu.org/gnu/gcc/gcc-$GCC/gcc-$GCC.tar.xz gcc.tar.xz 50efb4d94c3397aff3b0d61a5abd748b4dd31d9d3f2ab7be05b171d36a510f79
get https://ftp.gnu.org/gnu/binutils/binutils-$BIN.tar.xz binutils.tar.xz d75a94f4d73e7a4086f7513e67e439e8fcdcbb726ffe63f4661744e6256b2cf2
get $PATCHES/gcc-$GCC-1.patch gcc.patch 7b39aeadf373327bf6671e1bc3596c864eeb38a92a0e3dd553ddd7f385869981
get $PATCHES/binutils-$BIN-1.patch binutils.patch be0eda5c7b3b8c7c303cec645e3771acfff46fb48271e8c980b38e50e33433fd
for p in gcc binutils; do
  rm -rf $p; mkdir $p; tar xf $p.tar.xz -C $p --strip-components=1; patch -d $p -p1 -s < $p.patch
done
(cd gcc; ./contrib/download_prerequisites)  # GMP, MPFR and MPC, checked by GCC's own list
COMMON="--build=x86_64-linux-gnu --host=x86_64-w64-mingw32 --target=arm-none-eabi --prefix=$OUT --disable-nls --disable-werror"
export CC_FOR_BUILD=gcc CXX_FOR_BUILD=g++ CC=x86_64-w64-mingw32-gcc-posix CXX=x86_64-w64-mingw32-g++-posix  # (GCC wants std::mutex)
export CFLAGS="-O2" CXXFLAGS="-O2" LDFLAGS="-static -s"
rm -rf "$OUT" b1 b2; mkdir b1 b2
(cd b1; ../binutils/configure $COMMON --disable-shared --disable-plugins --disable-gdb --disable-gprofng --disable-gprof --enable-poison-system-directories >log 2>&1 || { tail -40 log; exit 1; }
  make -j"$(nproc)" all-gas all-ld MAKEINFO=true >log2 2>&1 || { tail -40 log2; exit 1; }
  # (linked once more, by libtool's own name for it: it drops -static, and then these two ask for a .dll that Windows does not have)
  rm -f gas/as-new.exe ld/ld-new.exe; make -C gas as-new.exe LDFLAGS="-all-static -s" >>log2 2>&1 && make -C ld ld-new.exe LDFLAGS="-all-static -s" >>log2 2>&1 || { tail -40 log2; exit 1; }
  make install-gas install-ld MAKEINFO=true >>log2 2>&1 || { tail -40 log2; exit 1; })
(cd b2; ../gcc/configure $COMMON --enable-languages=c --with-gnu-as --with-gnu-ld --with-march=armv4t --enable-multilib --enable-interwork \
    --enable-threads=posix --disable-win32-registry --disable-libssp --disable-libgomp --disable-shared --disable-lto --disable-plugin --disable-libcc1 \
    --with-newlib --with-native-system-header-dir=/include --with-sysroot="$OUT/arm-none-eabi" --disable-tm-clone-registry --disable-__cxa_atexit \
    --enable-poison-system-directories --with-pkgversion="PSP Recomp 3DS, as devkitARM" >log 2>&1 || { tail -40 log; exit 1; }
  make -j"$(nproc)" all-gcc MAKEINFO=true >log2 2>&1 && make install-gcc MAKEINFO=true >>log2 2>&1 || { grep -nE "error:|undefined reference|\*\*\*|not found" log2 | tail -n 40 || true; tail -n 30 log2; exit 1; })
cd "$OUT"; mkdir -p licencias; cp "$WORK"/gcc/COPYING3 "$WORK"/gcc/COPYING.RUNTIME licencias/
# what compiling C does not use
rm -rf share include libexec/gcc/arm-none-eabi/$GCC/install-tools lib/gcc/arm-none-eabi/$GCC/{install-tools,plugin}
find bin -type f ! -name arm-none-eabi-gcc.exe -delete; find arm-none-eabi/bin -type f ! -name as.exe ! -name ld.exe -delete
# every .dll they ask for must be one of Windows's own
find . -type f -name '*.exe' | while read -r f; do echo "$f: $(x86_64-w64-mingw32-objdump -p "$f" | sed -n 's/.*DLL Name: //p' | tr '\n' ' ')"; done | tee "$WORK/dlls"
if grep -iE 'lib[a-z0-9_+-]*\.dll' "$WORK/dlls" >/dev/null; then echo "a program needs a .dll that is not there"; exit 1; fi
find . -type f -name '*.exe' -exec ls -l {} +; du -sh .
