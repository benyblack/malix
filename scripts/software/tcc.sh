# tcc: its configure script and Makefile, installed where the script puts it,
# then compiling a program of C three ways and compiling itself; and the part
# of its own test suite that needs no reference made by gcc
PKG=tcc
TARBALL=tcc-0.9.27.tar.bz2
. "$(dirname "$0")/where.sh"
set -e
WORK=/tmp/software/$PKG
rm -rf "$WORK" && mkdir -p "$WORK" && cd "$WORK"
tar xf "$TARBALL_PATH"
cp "$(dirname "$0")/tcc-test.c" /tmp/tcc-test.c
cd tcc-0.9.27
PREFIX="$WORK/install"
echo "== configure"
if [ -n "$ON_MALIX" ]; then
    # where the C library's headers, start files and libraries are on Malix,
    # and the loader, which the link script of libm names
    sh ./configure --prefix="$PREFIX" --sysroot=/disk --triplet=aarch64-linux-gnu \
        --libpaths=/lib:/disk/lib/aarch64-linux-gnu:/disk/usr/lib/aarch64-linux-gnu \
        > configure.out 2>&1
else
    sh ./configure --prefix="$PREFIX" > configure.out 2>&1
fi || { cat configure.out; exit 1; }
grep -v directory configure.out
echo "== make"
$MKJ > make.log 2>&1 || { tail -30 make.log; exit 1; }
echo "compiled: $(grep -c '^gcc' make.log)"
$MK install > install.log 2>&1 || { tail install.log; exit 1; }
T="$PREFIX/bin/tcc"
$T -v
mkdir -p "$OUT"
echo "== a program of C: compiled and run, run from memory, and the same by gcc"
$T /tmp/tcc-test.c -lm -o "$WORK/tcc-test" && "$WORK/tcc-test" > "$OUT/compiled.out"
$T -lm -run /tmp/tcc-test.c > "$OUT/run.out"
gcc /tmp/tcc-test.c -lm -o "$WORK/gcc-test" && "$WORK/gcc-test" > "$OUT/gcc.out"
cmp "$OUT/compiled.out" "$OUT/gcc.out" && cmp "$OUT/run.out" "$OUT/gcc.out" && echo "tcc and gcc say the same of it"
echo "== tcc compiles tcc, as its tests Makefile does, and that says its version"
# the Makefile's NATIVE_DEFINES for the compiler it builds, with the flags
# its tests give that compiler: the target, and the paths of this tree
ND=$($MK -s --eval='print-native-defines: ; @echo $(NATIVE_DEFINES)' print-native-defines)
SELF="-B. -I./include -I. $ND -run tcc.c"
$T $SELF -v > "$OUT/tcc-on-tcc.out"
$T $SELF $SELF -v >> "$OUT/tcc-on-tcc.out"
$T $SELF -run examples/ex1.c >> "$OUT/tcc-on-tcc.out"
cat "$OUT/tcc-on-tcc.out"
echo "== tcc's tests that need no reference from gcc"
$MK -C tests hello-exe hello-run libtest vla_test-run abitest tests2-dir pp-dir > tests.log 2>&1 \
    || { grep -i -B2 -A6 'fail\|error' tests.log | head -60; tail -5 tests.log; exit 1; }
cp tests.log "$OUT/tests.log"
echo "tests2: $(grep -c '^Test: ' tests.log), pp: $(grep -c '^PPTest ' tests.log)"
