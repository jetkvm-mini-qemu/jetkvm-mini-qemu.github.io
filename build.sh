#!/usr/bin/env bash
# Build the JetKVM Mini emulator for the web: this QEMU compiled to
# WebAssembly with Emscripten, and the page that runs it (jetkvm/page/).
#
# Output: web/ (or OUT=dir), a self-contained static folder:
#   index.html                     the page (its scripts and styles inline)
#   sw.js                          its service worker
#   qemu-system-riscv32.{js,wasm}  QEMU
#   esp32p4-rom.pack.gz            the chip ROM
# The firmware is not in it: the page downloads the release asked for from
# JetKVM's update server (or uses an image of your own). Serve the folder
# from any web server, at any path, over https or http://localhost
# (./run.sh does that).
#
# It builds in a podman container (container.sh, made from the Dockerfile
# on first use: Emscripten and the wasm libraries), so the host needs only
# podman. The QEMU build is kept in build/wasm.
#
# env: OUT=dir   output folder (default: web; under this folder or the
#                current one, which the container sees)
set -euo pipefail
top=$(cd "$(dirname "$0")" && pwd)

# outside the build container: run in it
if [ -z "${JETKVM_BUILD_CONTAINER:-}" ]; then
    exec "$top/container.sh" "$top/build.sh" "$@"
fi

out=${OUT:-$top/web}
case $out in /*) ;; *) out=$PWD/$out ;; esac
build=$top/build/wasm

# Emscripten and the libraries QEMU needs, for wasm64 (in the image)
# shellcheck disable=SC1091
source "$EMSDK/emsdk_env.sh" >/dev/null 2>&1
emcc --version | head -1
deps=$WASM_DEPS
export PKG_CONFIG_PATH=$deps/lib/pkgconfig PKG_CONFIG_LIBDIR=$deps/lib/pkgconfig
export EM_PKG_CONFIG_PATH=$deps/lib/pkgconfig CPATH=$deps/include

# QEMU, with the wasm64 TCG backend
if [ -f "$build/build.ninja" ] &&
   ! grep -q "\"source\": \"$top\"" "$build/meson-info/meson-info.json" 2>/dev/null; then
    echo "build.sh: $build was configured elsewhere; reconfiguring" >&2
    rm -rf "$build"
fi
if [ ! -f "$build/build.ninja" ]; then
    mkdir -p "$build"
    (cd "$build" && emconfigure "$top/configure" --static --cpu=wasm64 \
        --enable-wasm64-32bit-address-limit --target-list=riscv32-softmmu \
        --without-default-features --enable-gcrypt --disable-tools \
        --disable-user --disable-docs --disable-werror)
    # The link flags of configs/meson/emscripten.txt, plus: the wasm memory
    # for the page (HEAPU8), 4 MB thread stacks (the default 64 kB
    # overflows in the vCPU threads), and function names in stack traces.
    (cd "$build" && pyvenv/bin/meson configure . -Dc_link_args="-pthread \
        -sASYNCIFY=1 -sPROXY_TO_PTHREAD=1 -sFORCE_FILESYSTEM -sALLOW_TABLE_GROWTH \
        -sTOTAL_MEMORY=2GB -sWASM_BIGINT -sEXPORT_ES6=1 \
        -sASYNCIFY_IMPORTS=ffi_call_js \
        -sEXPORTED_RUNTIME_METHODS=addFunction,removeFunction,TTY,FS,HEAPU8 \
        -sSTACK_SIZE=4MB -sDEFAULT_PTHREAD_STACK_SIZE=4MB --profiling-funcs \
        -L$deps/lib" >/dev/null)
fi
ninja -C "$build" qemu-system-riscv32.js

# the page
python3 "$top/jetkvm/tools/make-page.py" "$out" "$build" "$top/pc-bios/esp32p4-rom.bin"
echo "build.sh: done, the page is in $out"
