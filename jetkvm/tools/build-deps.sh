#!/usr/bin/env bash
# Build the libraries QEMU needs (zlib, libffi, glib, pixman, libgpg-error,
# libgcrypt) for wasm64 with Emscripten, as static libraries in PREFIX.
# Follows upstream QEMU's tests/docker/dockerfiles/emsdk-wasm64-cross.docker,
# plus libgcrypt, which the ESP32-P4 crypto accelerator models need.
#
# usage: build-deps.sh PREFIX WORKDIR      (emcc in PATH, emsdk 5.0.2)
set -euo pipefail
prefix=$1 work=$2
mkdir -p "$prefix/lib" "$work"
ZLIB_VERSION=1.3.2
GLIB_MINOR_VERSION=2.84
GLIB_VERSION=$GLIB_MINOR_VERSION.0
PIXMAN_VERSION=0.44.2
FFI_VERSION=3.5.2
GPGERR_VERSION=1.51
GCRYPT_VERSION=1.11.0
MESON_VERSION=1.5.0

export CPATH="$prefix/include"
export PKG_CONFIG_PATH="$prefix/lib/pkgconfig"
export PKG_CONFIG_LIBDIR="$prefix/lib/pkgconfig"   # never the build machine's
export EM_PKG_CONFIG_PATH="$PKG_CONFIG_PATH"
export CFLAGS="-O3 -pthread -DWASM_BIGINT -sMEMORY64=1"
export CXXFLAGS="$CFLAGS"
export LDFLAGS="-sWASM_BIGINT -sASYNCIFY=1 -sMEMORY64=1 -L$prefix/lib"
jobs=$(nproc)

# Third-party code: compile it without warnings (EMCC_CFLAGS goes on every
# emcc command line). Only the builds: configure and meson setup detect
# features with test programs that must fail on warnings made errors.
quiet() { EMCC_CFLAGS="-w${EMCC_CFLAGS:+ $EMCC_CFLAGS}" "$@"; }

if [ ! -x "$work/venv/bin/meson" ]; then
    python3 -m venv "$work/venv"
    "$work/venv/bin/pip" -q install meson==$MESON_VERSION tomli
fi
meson=$work/venv/bin/meson

fetch() {   # fetch URL DIR: unpack a tarball into DIR (once)
    [ -d "$2" ] && return
    rm -rf "$2.tmp" && mkdir -p "$2.tmp"
    curl -fLs "$1" -o "$2.tar"
    tar xf "$2.tar" -C "$2.tmp" --strip-components=1
    rm -f "$2.tar"
    mv "$2.tmp" "$2"
}
done_mark() { [ -f "$prefix/.done-$1" ]; }
mark() { touch "$prefix/.done-$1"; }

cross() {   # meson cross file, with extra C flags
    cat <<EOT
[host_machine]
system = 'emscripten'
cpu_family = 'wasm64'
cpu = 'wasm64'
endian = 'little'

[binaries]
c = 'emcc'
cpp = 'em++'
ar = 'emar'
ranlib = 'emranlib'
pkgconfig = ['pkg-config', '--static']

[built-in options]
c_args = [$(printf "'%s', " $CFLAGS $1 | sed 's/, $//')]
cpp_args = [$(printf "'%s', " $CFLAGS | sed 's/, $//')]
c_link_args = [$(printf "'%s', " $LDFLAGS | sed 's/, $//')]
cpp_link_args = [$(printf "'%s', " $LDFLAGS | sed 's/, $//')]
EOT
}

if ! done_mark zlib; then
    fetch https://zlib.net/fossils/zlib-$ZLIB_VERSION.tar.gz "$work/zlib"
    (cd "$work/zlib" && emconfigure ./configure --prefix="$prefix" --static &&
     quiet emmake make install -j"$jobs")
    mark zlib
fi

if ! done_mark libffi; then
    fetch https://github.com/libffi/libffi/releases/download/v$FFI_VERSION/libffi-$FFI_VERSION.tar.gz "$work/libffi"
    (cd "$work/libffi" &&
     emconfigure ./configure --host=wasm64-unknown-linux \
        --prefix="$prefix" --enable-static \
        --disable-shared --disable-dependency-tracking \
        --disable-builddir --disable-multi-os-directory \
        --disable-raw-api --disable-docs &&
     quiet emmake make install SUBDIRS='include' -j"$jobs")
    mark libffi
fi

if ! done_mark pixman; then
    fetch https://cairographics.org/releases/pixman-$PIXMAN_VERSION.tar.gz "$work/pixman"
    cross "" > "$work/pixman.cross"
    (cd "$work/pixman" && rm -rf _build &&
     "$meson" setup _build --prefix="$prefix" --cross-file="$work/pixman.cross" \
        --default-library=static --buildtype=release \
        -Dtests=disabled -Ddemos=disabled -Dgtk=disabled -Dlibpng=disabled &&
     quiet "$meson" install -C _build)
    mark pixman
fi

if ! done_mark glib; then
    # glib wants res_query (libresolv), which Emscripten lacks
    printf '%s\n' '#include <netdb.h>' \
        'int res_query(const char *name, int class, int type,' \
        '              unsigned char *dest, int len)' \
        '{ h_errno = HOST_NOT_FOUND; return -1; }' > "$work/res_query.c"
    quiet emcc $CFLAGS -c "$work/res_query.c" -fPIC -o "$work/libresolv.o"
    emar rcs "$prefix/lib/libresolv.a" "$work/libresolv.o"
    fetch https://download.gnome.org/sources/glib/$GLIB_MINOR_VERSION/glib-$GLIB_VERSION.tar.xz "$work/glib"
    cross "-Wno-incompatible-function-pointer-types" > "$work/glib.cross"
    (cd "$work/glib" && rm -rf _build &&
     "$meson" setup _build --prefix="$prefix" --cross-file="$work/glib.cross" \
        --default-library=static --buildtype=release --force-fallback-for=pcre2 \
        -Dselinux=disabled -Dxattr=false -Dlibmount=disabled -Dnls=disabled \
        -Dtests=false -Doss_fuzz=disabled -Dsysprof=disabled -Dintrospection=disabled \
        -Dglib_debug=disabled -Dglib_assert=false -Dglib_checks=false &&
     # Emscripten lacks these pthread functions in the final link, which
     # meson setup does not detect
     sed -i -E "/#define HAVE_POSIX_SPAWN 1/d; /#define HAVE_PTHREAD_GETNAME_NP 1/d" _build/config.h &&
     # parallel links can race on emcc's symbol list cache: retry serially
     { quiet "$meson" compile -C _build || quiet "$meson" compile -C _build -j 1; } &&
     quiet "$meson" install -C _build)
    mark glib
fi

if ! done_mark libgpg-error; then
    fetch https://gnupg.org/ftp/gcrypt/libgpg-error/libgpg-error-$GPGERR_VERSION.tar.bz2 "$work/libgpg-error"
    (cd "$work/libgpg-error" &&
     CC_FOR_BUILD=cc emconfigure ./configure --host=wasm64-unknown-emscripten \
        --prefix="$prefix" --enable-static --disable-shared --disable-nls \
        --disable-doc --disable-tests --disable-languages --disable-threads &&
     quiet emmake make -j"$jobs" install)
    mark libgpg-error
fi

if ! done_mark libgcrypt; then
    fetch https://gnupg.org/ftp/gcrypt/libgcrypt/libgcrypt-$GCRYPT_VERSION.tar.bz2 "$work/libgcrypt"
    # Emscripten has getentropy but no getrandom (used only in FIPS mode)
    sed -i 's/getrandom (buffer, nbytes, GRND_RANDOM)/getentropy (buffer, nbytes)/' \
        "$work/libgcrypt/random/rndgetentropy.c"
    (cd "$work/libgcrypt" &&
     CC_FOR_BUILD=cc emconfigure ./configure --host=wasm64-unknown-emscripten \
        --prefix="$prefix" --enable-static --disable-shared --disable-asm \
        --disable-doc --disable-jent-support --disable-padlock-support \
        --with-libgpg-error-prefix="$prefix" &&
     quiet emmake make -j"$jobs" -C cipher && quiet emmake make -j"$jobs" -C random &&
     quiet emmake make -j"$jobs" -C mpi && quiet emmake make -j"$jobs" -C compat &&
     quiet emmake make -j"$jobs" -C src libgcrypt.la &&
     quiet emmake make -C src install-libLTLIBRARIES install-nodist_includeHEADERS \
        install-pkgconfigDATA install-binSCRIPTS)
    mark libgcrypt
fi
echo "build-deps.sh: done ($prefix)"
