# lua: its Makefile's linux target, the make test of it, and what it built
# running a script of the language and the bytecode its compiler made of it
PKG=lua
TARBALL=lua-5.4.9.tar.gz
. "$(dirname "$0")/where.sh"
set -e
WORK=/tmp/software/$PKG
rm -rf "$WORK" && mkdir -p "$WORK" && cd "$WORK"
tar xf "$TARBALL_PATH"
cp "$(dirname "$0")/lua-test.lua" /tmp/lua-test.lua
cd lua-5.4.9
echo "== make linux"
$MKJ linux > make.log 2>&1 || { tail -30 make.log; exit 1; }
echo "compiled: $(grep -c ' -c ' make.log)"
echo "== make test"
$MK test
echo "== what it built, at work"
mkdir -p "$OUT"
./src/lua /tmp/lua-test.lua > "$OUT/script.out"
./src/luac -o "$OUT/test.luac" /tmp/lua-test.lua
./src/lua "$OUT/test.luac" > "$OUT/bytecode.out"
cmp "$OUT/script.out" "$OUT/bytecode.out" && echo "the bytecode luac made says the same"
echo "lines: $(wc -l < "$OUT/script.out" | tr -d ' ')"
