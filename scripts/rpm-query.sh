#!/bin/sh
# Run `rpm` with the given arguments, using the Docker Rocky Linux builder when
# the host has no rpm tool. Paths must be relative to the repository root.
set -eu

root=$(git rev-parse --show-toplevel)
cd "$root"
if command -v rpm >/dev/null 2>&1; then
    exec rpm "$@"
fi
image=$(./scripts/rpm-builder-image.sh)
exec docker run --rm --platform linux/amd64 --network none \
    --user "$(id -u):$(id -g)" -v "$root:/work:ro" -w /work \
    "$image" rpm "$@"
