#!/bin/sh
# Build the RPM and SRPM inside the Rocky Linux Docker builder, offline.
set -eu

root=$(git rev-parse --show-toplevel)
cd "$root"
topdir=$root/build/rpm
image=$(./scripts/rpm-builder-image.sh)

docker run --rm --platform linux/amd64 --network none \
    --user "$(id -u):$(id -g)" -e HOME=/tmp \
    -v "$topdir:/rpmbuild" -w /rpmbuild \
    "$image" sh -euc '
        rpmbuild --define "_topdir /rpmbuild" --ba SPECS/ginux.spec
        rpmlint -r SOURCES/ginux.rpmlintrc \
            SRPMS/ginux-*.src.rpm RPMS/x86_64/ginux-*.x86_64.rpm
    '
printf '%s\n' 'Docker Rocky Linux RPM build: PASS'
