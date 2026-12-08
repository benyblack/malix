# dash: configure from autoconf and the Makefile from automake, both run with
# Debian's sh, and what it built running a script of what a shell does
PKG=dash
TARBALL=dash-0.5.12.tar.gz
. "$(dirname "$0")/where.sh"
set -e
WORK=/tmp/software/$PKG
rm -rf "$WORK" && mkdir -p "$WORK" && cd "$WORK"
tar xf "$TARBALL_PATH"
cp "$(dirname "$0")/dash-test.sh" /tmp/dash-test.sh
cd dash-0.5.12
echo "== configure"
if [ -n "$ON_MALIX" ]; then
    # /bin/sh on Malix is Malix's own shell: autoconf's script is told which
    # shell to be, or it goes looking for a POSIX one at /bin/sh; and the
    # make it tries out is given the same shell, or it finds it can do
    # nothing with an include or with dependencies
    export CONFIG_SHELL=/disk/bin/sh
fi
sh ./configure --build=aarch64-linux-gnu MAKE="$MKMAKE" > configure.out 2>&1 \
    || { tail -30 configure.out; exit 1; }
echo "checks: $(grep -c '^checking' configure.out)"
grep '\.\.\. no$' configure.out || true
echo "== make"
# configure's own trials of make ran serially; the build itself goes three
# jobs at a time on the guest's three CPUs
if [ -n "$ON_MALIX" ]; then
    make -j3 > make.log 2>&1 || { tail -30 make.log; exit 1; }
else
    make > make.log 2>&1 || { tail -30 make.log; exit 1; }
fi
echo "compiled: $(grep -c ' CC  ' make.log)"
mkdir -p "$OUT"
cp configure.out config.h "$OUT/"
echo "== what it built, at work"
status=0
./src/dash /tmp/dash-test.sh > "$OUT/script.out" 2>&1 || status=$?
echo "the script's own exit status: $status (it ends with exit 3)"
