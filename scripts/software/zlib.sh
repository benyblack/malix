# zlib: its configure script, its Makefile, its own test, and what it built
# put to work on the tarball it came from
PKG=zlib
TARBALL=zlib-1.4.tar.gz
. "$(dirname "$0")/where.sh"
set -e
WORK=/tmp/software/$PKG
rm -rf "$WORK" && mkdir -p "$WORK" && cd "$WORK"
tar xf "$TARBALL_PATH"
cd zlib-1.4
echo "== configure"
sh ./configure > configure.out 2>&1 || { cat configure.out; exit 1; }
echo "== make"
$MKJ > make.log 2>&1 || { tail -30 make.log; exit 1; }
echo "compiled: $(grep -c ' -c ' make.log)"
ls -l libz.so libz.so.1 | awk '{print $(NF-2), $(NF-1), $NF}'
echo "== make test"
$MK test > test.out 2>&1 || { tail -30 test.out; exit 1; }
grep 'OK\|FAIL' test.out
mkdir -p "$OUT"
cp configure.out test.out "$OUT/"
echo "== what it built, at work"
./minigzip < "$TARBALL_PATH" > "$OUT/minigzip.gz"
./minigzip -d < "$OUT/minigzip.gz" | cmp - "$TARBALL_PATH" && echo "minigzip: the tarball, compressed and decompressed, is the same bytes"
LD_LIBRARY_PATH="$WORK/zlib-1.4${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" ./minigzipsh -d < "$OUT/minigzip.gz" \
    | cmp - "$TARBALL_PATH" && echo "minigzipsh: the same, through the shared library"
./example > "$OUT/example.out"
echo "example exit $?"
