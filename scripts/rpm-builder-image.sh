#!/bin/sh
# Ensure the Docker Rocky Linux RPM builder image exists and print its tag.
# The tag is derived from the Containerfile and pinned base image, so editing
# either produces a fresh image while unchanged inputs reuse the cached one.
set -eu

root=$(git rev-parse --show-toplevel)
cd "$root"
. ./config/rocky-instance-image.env

containerfile=packaging/rpm/Containerfile
if command -v sha256sum >/dev/null 2>&1; then
    hash='sha256sum'
else
    hash='shasum -a 256'
fi
digest=$( { cat "$containerfile"; printf '%s\n' "$ROCKY_INSTANCE_HELPER_IMAGE"; } |
    $hash | cut -c1-16)
image=ginux-rpm-builder:$digest

if ! docker image inspect "$image" >/dev/null 2>&1; then
    printf 'Building Docker RPM builder image %s\n' "$image" >&2
    docker build --platform linux/amd64 \
        --build-arg "BASE_IMAGE=$ROCKY_INSTANCE_HELPER_IMAGE" \
        -t "$image" -f "$containerfile" packaging/rpm >&2
fi
printf '%s\n' "$image"
