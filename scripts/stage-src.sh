#!/bin/sh
# Stage the tree an image carries in /src: the files selfhost/Makefile
# builds, laid out as that makefile names them.
#
#   stage-src.sh DEST [BOARD]
#
#   DEST/Makefile          the build
#   DEST/board.<board>     an empty file naming the board, where one is
#                          given: the kernel a build on that machine makes
#                          is the board's
#   DEST/bin/*.c           the programs
#   DEST/lib/*             the C library and the start of a program
#   DEST/include/*.h       the headers of the system's interface, and of lib
#   DEST/include/malix/*.h
#   DEST/kernel/**         the kernel, with its headers and the layout of its link
#   DEST/etc/*             the files of /etc
#
# The top-level Makefile stages the tree from here twice: under the
# image's root file system, for the default image to carry, and under
# build-selfhost/src, for the host's build of it with make selfhost.  One
# list of files, so that the two trees cannot differ.
#
# Runs inside the build container, from the root of the repository.

dest=$1
board=$2
here=$(dirname "$0")
sh "$here/stage-tree.sh" "$dest/kernel" kernel
sh "$here/stage-tree.sh" "$dest/bin" user/bin/*.c
sh "$here/stage-tree.sh" "$dest/lib" user/lib/crt0.S user/lib/syscall.S \
    user/lib/ulibc.c user/lib/gui.c user/lib/font8x16.c
sh "$here/stage-tree.sh" "$dest/include" sysroot/include/*.h \
    user/lib/ulibc.h user/lib/gui.h
sh "$here/stage-tree.sh" "$dest/include/malix" include/malix/*.h
sh "$here/stage-tree.sh" "$dest/etc" rootfs/etc/motd rootfs/etc/hostname
sh "$here/stage-tree.sh" "$dest" selfhost/Makefile
rm -f "$dest"/board.*
if [ -n "$board" ]; then
    : > "$dest/board.$board"
fi
