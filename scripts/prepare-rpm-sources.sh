#!/bin/sh
set -eu

root=$(git rev-parse --show-toplevel)
cd "$root"
version=$(sed -n 's/^version = "\([^"]*\)"$/\1/p' crates/ginux-cli/Cargo.toml)
test -n "$version" || { printf '%s\n' 'unable to determine Ginux version' >&2; exit 1; }
tree=HEAD
if test "$(git status --porcelain)" != ''; then
    if test "${GINUX_RPM_REQUIRE_CLEAN:-0}" = 1; then
        printf '%s\n' 'commit changes before creating RPM sources' >&2
        exit 1
    fi
    # Snapshot the working tree (tracked and untracked, non-ignored files)
    # through a temporary index so the developer's index is left untouched.
    index=$(mktemp "${TMPDIR:-/tmp}/ginux-rpm-index.XXXXXX")
    trap 'rm -f "$index"' 0 HUP INT TERM
    GIT_INDEX_FILE=$index git read-tree HEAD
    GIT_INDEX_FILE=$index git add -A
    tree=$(GIT_INDEX_FILE=$index git write-tree)
    printf '%s\n' 'warning: packaging uncommitted working tree changes' >&2
fi

output=$root/build/rpm
sources=$output/SOURCES
specs=$output/SPECS
work=$output/work
rm -rf "$output"
install -d -m 755 "$sources" "$specs" "$work"

git archive --format=tar --prefix="ginux-$version/" "$tree" | gzip -n > \
    "$sources/ginux-$version.tar.gz"
cargo vendor --quiet --locked "$work/vendor" >/dev/null
COPYFILE_DISABLE=1 tar --no-xattrs -C "$work" -cf - vendor | gzip -n > \
    "$sources/ginux-$version-vendor.tar.gz"
sed "s/@VERSION@/$version/g" packaging/rpm/ginux.spec.in > \
    "$specs/ginux.spec"
install -m 644 packaging/rpm/ginux.tmpfiles "$sources/ginux.tmpfiles"
install -m 644 packaging/rpm/ginux.rpmlintrc "$sources/ginux.rpmlintrc"
(
    cd "$sources"
    sha256sum * >SHA256SUMS
)
rm -rf "$work"
printf 'RPM sources ready: %s\n' "$output"
