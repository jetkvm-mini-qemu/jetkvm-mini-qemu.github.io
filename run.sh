#!/usr/bin/env bash
# Serve the page built by build.sh and print its URL. Any static web server
# does as well: the page works from any path, over https or on localhost
# (browsers give a service worker and SharedArrayBuffer only to those).
# It needs a recent Chrome, Edge or Firefox (WebAssembly memory64).
#
# env: PORT=8090  BIND=127.0.0.1  OUT=web (the folder to serve)
set -eu
top=$(cd "$(dirname "$0")" && pwd)
out=${OUT:-$top/web}
port=${PORT:-8090}
bind=${BIND:-127.0.0.1}
[ -f "$out/index.html" ] && [ -f "$out/qemu-system-riscv32.wasm" ] ||
    { echo "error: no page in $out: run ./build.sh first" >&2; exit 1; }
if (exec 3<>"/dev/tcp/127.0.0.1/$port") 2>/dev/null; then
    echo "error: port $port is in use (set PORT=)" >&2; exit 1
fi
host=$bind; [ "$host" = 0.0.0.0 ] && host=127.0.0.1
cat <<MSG
JetKVM Mini emulator (QEMU in WebAssembly)
  Open   http://$host:$port/
  Stop   Ctrl-C
MSG
exec python3 "$top/jetkvm/tools/serve.py" "$port" "$out" "$bind"
