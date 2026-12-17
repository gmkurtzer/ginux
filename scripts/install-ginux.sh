#!/bin/sh
# Install or remove Ginux directly on a Linux host without RPM tooling.
#
# The layout mirrors packaging/rpm/ginux.spec.in because the CLI and helper
# resolve their private programs through these canonical paths. Artifacts are
# built beforehand by `make install-build` as an unprivileged user; this script
# never invokes cargo so it can run under sudo.
set -eu

usage() {
    printf '%s\n' 'usage: install-ginux.sh install|uninstall' >&2
    exit 64
}

test $# -eq 1 || usage
action=$1

destdir=${DESTDIR:-}
x86_target=${GINUX_X86_TARGET:-x86_64-unknown-linux-gnu}
cli_target=${GINUX_CLI_TARGET:-x86_64-unknown-linux-musl}
target_dir=${CARGO_TARGET_DIR:-target}

cli=$target_dir/$cli_target/release/ginux-cli
runtime=$target_dir/$x86_target/release/ginux
image_tool=$target_dir/release/ginux-oci
allocator=$target_dir/release/libginux_allocator.so
helper=scripts/ginux-host-instance-helper.sh

bindir=$destdir/usr/bin
libexecdir=$destdir/usr/libexec/ginux
libdir=$destdir/usr/lib64/ginux
examplesdir=$destdir/etc/ginux/examples

require_root() {
    if test -z "$destdir" && test "$(id -u)" -ne 0; then
        printf '%s\n' "Ginux $action: must run as root (sudo make $action) or set DESTDIR" >&2
        exit 77
    fi
}

do_install() {
    missing=0
    for artifact in "$cli" "$runtime" "$image_tool" "$allocator"; do
        if test ! -f "$artifact"; then
            printf '%s\n' "Ginux install: missing $artifact" >&2
            missing=1
        fi
    done
    if test "$missing" -ne 0; then
        printf '%s\n' 'Ginux install: run `make install-build` as your user first' >&2
        exit 66
    fi
    require_root

    install -D -m 0755 "$cli" "$bindir/ginux"
    install -D -m 0755 "$image_tool" "$libexecdir/ginux-image"
    install -D -m 0755 "$runtime" "$libexecdir/ginux-runtime"
    install -D -m 0755 "$helper" "$libexecdir/ginux-helper"
    install -D -m 0755 "$allocator" "$libdir/libginux_allocator.so"
    install -d -m 0755 "$examplesdir"
    for example in config/examples/*.toml; do
        target=$examplesdir/$(basename "$example")
        # Preserve operator edits like the RPM's %config(noreplace).
        if test -e "$target" && ! cmp -s "$example" "$target"; then
            install -m 0644 "$example" "$target.new"
            printf '%s\n' "Ginux install: kept modified $target; new copy at $target.new"
        else
            install -m 0644 "$example" "$target"
        fi
    done

    printf '%s\n' "Ginux install: installed to ${destdir:-/}"
}

do_uninstall() {
    require_root

    rm -f "$bindir/ginux" \
        "$libexecdir/ginux-image" \
        "$libexecdir/ginux-runtime" \
        "$libexecdir/ginux-helper" \
        "$libdir/libginux_allocator.so"
    for example in config/examples/*.toml; do
        target=$examplesdir/$(basename "$example")
        # Like RPM removal, keep examples an operator changed.
        if test -e "$target" && ! cmp -s "$example" "$target"; then
            printf '%s\n' "Ginux uninstall: kept modified $target"
        else
            rm -f "$target"
        fi
    done
    rmdir "$libexecdir" "$libdir" "$examplesdir" "$destdir/etc/ginux" 2>/dev/null || true

    printf '%s\n' "Ginux uninstall: removed programs from ${destdir:-/}"
    printf '%s\n' 'Ginux uninstall: cached images and instances under /var/lib/ginux were preserved; remove them explicitly to purge'
}

case $action in
    install) do_install ;;
    uninstall) do_uninstall ;;
    *) usage ;;
esac
