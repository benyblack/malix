# Where the scripts of this directory run.  On Malix the toolchain is on the
# disk with the sources beside it, and /bin/sh is Malix's own shell, which
# make cannot run a recipe with: make is given Debian's sh (MK), and where a
# configure runs make itself, to find what it can do, it is given it as
# configure's MAKE (MKMAKE).  The guest has three CPUs, so MKJ builds three
# jobs at a time for the compile step; MK stays serial for tests and installs
# whose logs are compared line for line against the host.  On the build host
# the tools are where Debian has them, and OUT says where what is made goes.
# A script says which package it is (PKG) and which release tarball (TARBALL)
# before it reads this.
if [ -d /disk/src ]; then
    ON_MALIX=1
    TARBALL_PATH=/disk/src/$TARBALL
    OUT=/disk/out/$PKG
    MK="make SHELL=/disk/bin/sh"
    MKJ="make -j3 SHELL=/disk/bin/sh"
    MKMAKE="make SHELL=/disk/bin/sh"
else
    ON_MALIX=
    TARBALL_PATH=${SOURCES:-/malix-sources}/$PKG/$TARBALL
    OUT=${OUT:?set OUT to the directory where what is made goes}
    MK=make
    MKJ=make
    MKMAKE=make
fi
export OUT
