#!/bin/bash
# usage: add_aarch64_boost_libraries.sh OSV_BASE BINARY...
#
# Print the manifest lines for the boost libraries that the given aarch64
# binaries need, from the boost that the build downloaded for aarch64.
# A native build finds these libraries with ldd, but ldd can't inspect
# binaries of another architecture, so in a cross build read the libraries
# each binary needs with readelf, which works for any architecture, and
# then the libraries those libraries need.
set -e -o pipefail
OSV_BASE=$1
shift

BOOST_BASE="$OSV_BASE/build/downloaded_packages/aarch64/boost/install"
if [[ ! -d "$BOOST_BASE" ]]; then
    echo "$0: missing $BOOST_BASE" >&2
    exit 1
fi
BOOST_BASE=$(readlink -f "$BOOST_BASE")

needed_boost() {
    readelf -d "$@" | sed -n 's/.*(NEEDED).*\[\(libboost_[^]]*\)\]$/\1/p' | sort -u
}

declare -A seen
libs=$(needed_boost "$@")
direct=1
while [[ -n "$libs" ]]; do
    next=
    for lib in $libs; do
        [[ -n "${seen[$lib]}" ]] && continue
        seen[$lib]=1
        path=$(find "$BOOST_BASE" -name "$lib" \( -type f -o -type l \) -print -quit)
        if [[ -z "$path" ]]; then
            # A library that only another boost library needs can be
            # missing: the download lacks libboost_container, which
            # libboost_program_options lists but uses no symbol of, and
            # OSv's loader skips a needed library that it can't find.
            if [[ $direct == 1 ]]; then
                echo "$0: $lib not found in $BOOST_BASE" >&2
                exit 1
            fi
            continue
        fi
        echo "/usr/lib/$lib: $path"
        next+=" $(needed_boost "$path")"
    done
    libs=$next
    direct=0
done
