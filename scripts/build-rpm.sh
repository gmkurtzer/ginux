#!/bin/sh
# Build the Ginux RPM with the first available backend:
#   native  rpmbuild on a Rocky Linux host
#   docker  Rocky Linux builder container (any Linux or macOS with Docker)
#   vm      Rocky Linux QEMU builder
# Set GINUX_RPM_BUILDER=native|docker|vm to force a backend.
set -eu

root=$(git rev-parse --show-toplevel)
cd "$root"
topdir=$root/build/rpm
test -r "$topdir/SPECS/ginux.spec" || {
    printf '%s\n' 'run make rpm-source first' >&2
    exit 1
}

builder=${GINUX_RPM_BUILDER:-auto}
if test "$builder" = auto; then
    if test "$(uname -s)" = Linux && test -r /etc/rocky-release &&
        command -v rpmbuild >/dev/null 2>&1; then
        builder=native
    elif command -v docker >/dev/null 2>&1 && docker info >/dev/null 2>&1; then
        builder=docker
    else
        builder=vm
    fi
fi

printf 'RPM build backend: %s\n' "$builder"
case $builder in
    native)
        command -v rpmbuild >/dev/null 2>&1 || {
            printf '%s\n' 'rpmbuild is required' >&2
            exit 69
        }
        rpmbuild --define "_topdir $topdir" --ba "$topdir/SPECS/ginux.spec"
        ;;
    docker)
        ./scripts/build-rpm-docker.sh
        ;;
    vm)
        rpm_ssh_port=${GINUX_RPM_SSH_PORT:-22426}
        ROCKY_NETWORK_RESTRICT=off \
            ROCKY_SSH_PORT="$rpm_ssh_port" \
            ROCKY_PID_FILE=build/rocky-rpm-build.pid \
            ROCKY_SERIAL_LOG=build/rocky-rpm-build-serial.log \
            ROCKY_OVERLAY_DISK=build/rocky-rpm-build-overlay.qcow2 \
            ROCKY_VCPUS=4 ROCKY_MEMORY_MIB=4096 \
            ./scripts/with-rocky-host.sh ./scripts/build-rpm-rocky.sh
        ;;
    *)
        printf 'unknown GINUX_RPM_BUILDER: %s (expected native, docker, or vm)\n' "$builder" >&2
        exit 64
        ;;
esac
