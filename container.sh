#!/usr/bin/env bash
# Run a command in the build container (podman), made from ./Dockerfile on
# first use: Emscripten and the wasm libraries, nothing needed on the host.
# build.sh runs itself in it; ./container.sh COMMAND runs anything else.
# ./container.sh --image-name prints the image's name (its content's hash).
set -euo pipefail

script_dir=$(dirname "$(readlink -f "$0")")

context_hash=$(cat "$script_dir/Dockerfile" "$script_dir/jetkvm/tools/build-deps.sh" | sha1sum | cut -f 1 -d ' ')
image=build-jetkvm-web-$context_hash
if [ "${1:-}" = --image-name ]; then
    echo "$image"
    exit 0
fi
if ! podman image exists "$image"; then
    podman build -t "$image" -f "$script_dir/Dockerfile" "$script_dir"
fi
podman tag "$image" build-jetkvm-web

tty=-t
{ [ -v CONTAINER_NO_TTY ] || [ ! -t 0 ]; } && tty=
exec podman run \
    -i $tty --rm \
    -v "$script_dir:$script_dir" \
    -v "$(pwd):$(pwd)" \
    -w "$(pwd)" \
    --init \
    --network host \
    -e PORT -e BIND -e OUT \
    build-jetkvm-web \
    "$@"
