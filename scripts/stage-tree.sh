#!/bin/sh
# Copy sources into the staged tree, the tree an image carries in /src.
#
#   stage-tree.sh DEST SRC...
#
# A file of SRC goes to DEST under its own name; a directory goes to DEST
# with everything below it, and a file that is in DEST and no longer in
# the directory is taken out of the tree.  A file is copied only when
# DEST does not have it already, byte for byte: what is the same keeps the
# time it had there, so that the build in the tree goes on from what it
# made last time, and what differs is copied with the time of now, later
# than anything made from what it replaces.  (Keeping the source's own
# time instead would not do on a bind mount that drops the fraction of a
# second from it.)
#
# Runs inside the build container.

dest=$1
shift

copy_if_changed() {
    if [ -f "$2" ] && cmp -s "$1" "$2"; then
        return 0
    fi
    mkdir -p "$(dirname "$2")"
    cp "$1" "$2"
}

for src in "$@"; do
    if [ -d "$src" ]; then
        (cd "$src" && find . -type f) | while IFS= read -r f; do
            copy_if_changed "$src/$f" "$dest/$f"
        done
        if [ -d "$dest" ]; then
            (cd "$dest" && find . -type f) | while IFS= read -r f; do
                [ -f "$src/$f" ] || rm -f "$dest/$f"
            done
            (cd "$dest" && find . -mindepth 1 -type d -empty -delete)
        fi
    else
        copy_if_changed "$src" "$dest/$(basename "$src")"
    fi
done
