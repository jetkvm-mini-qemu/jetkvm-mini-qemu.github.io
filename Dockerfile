# Everything build.sh needs: the host tools, Emscripten, and the libraries
# QEMU needs, built for wasm64. Use it through ./container.sh.
FROM docker.io/debian:trixie

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential ca-certificates curl git xz-utils bzip2 \
    python3 python3-venv \
    make autoconf automake libtool pkg-config ninja-build \
    && rm -rf /var/lib/apt/lists/*

# Emscripten, the version upstream QEMU's emsdk-wasm64-cross container uses
ENV EMSDK_VERSION=5.0.2
RUN git clone -q --depth 1 https://github.com/emscripten-core/emsdk.git /opt/emsdk && \
    /opt/emsdk/emsdk install $EMSDK_VERSION && \
    /opt/emsdk/emsdk activate $EMSDK_VERSION && \
    rm -rf /opt/emsdk/downloads
ENV EMSDK=/opt/emsdk

# zlib, libffi, glib, pixman, libgpg-error, libgcrypt for wasm64
COPY jetkvm/tools/build-deps.sh /opt/build-deps.sh
RUN bash -c 'source /opt/emsdk/emsdk_env.sh && \
    /opt/build-deps.sh /opt/wasm-deps /tmp/deps-work && rm -rf /tmp/deps-work'
ENV WASM_DEPS=/opt/wasm-deps

# Emscripten builds its system libraries on first use: build the ones the
# QEMU link needs now, rather than in every (throwaway) container
RUN printf '#include <pthread.h>\n#include <stdio.h>\nint main(void){puts("ok");return 0;}\n' > /tmp/t.c && \
    bash -c 'source /opt/emsdk/emsdk_env.sh && cd /tmp && \
    emcc -O2 -sMEMORY64=1 -pthread t.c -o t.js -sASYNCIFY=1 -sPROXY_TO_PTHREAD=1 \
        -sFORCE_FILESYSTEM -sALLOW_TABLE_GROWTH -sTOTAL_MEMORY=2GB -sWASM_BIGINT \
        -sEXPORT_ES6=1 -sASYNCIFY_IMPORTS=ffi_call_js' && \
    rm -f /tmp/t.* && chmod -R a+rwX /opt/emsdk/upstream/emscripten/cache

ENV LANG=C.UTF-8
ENV JETKVM_BUILD_CONTAINER=1
