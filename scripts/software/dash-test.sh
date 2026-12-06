# What a shell does: one script for three dashes to say the same of, the one
# built on Malix, the one built on the build host, and Debian's own /bin/sh.
# Every line printed is decided by the shell and the files this script makes.
cd /tmp
rm -rf dash-test && mkdir dash-test && cd dash-test || exit 1

echo "== variables"
a=hello
b="world  with   spaces"
c='single $a `quoted`'
d=$(printf 'sub stitution\nsecond line')
echo "$a-$b|$c|${d}|${#b}|${a:-default}|${unsetvar:-default}|${unsetvar-others}"
echo "last-status:${?}"
path=/usr/local/bin:/usr/bin:/bin
echo "${path#*:}|${path%:*}|${path%%:*}"
echo "at:$@:#$#:1:$1:star:$*"
set -- "one two" three four
echo "at:$@:#$#:1:$1:star:$*"
for arg in "$@"; do echo "[$arg]"; done
shift 2
echo "shifted:$#:$1"
echo "$a $a" | read x y
echo "read:${x:-none}:${y:-none}"
x=7; y=3
echo "arith:$((x + y)):$((x * y - 1)):$((x / y)):$((x % y)):$(( (x > y) ? 100 : 200 )):$((1 << 5))"
echo "arith2:$((x += 2)):$x:$((x -= 10)):$((x = y * 4)):$x"

echo "== quoting and tests"
echo 'single $a `quoted` "double"' "double $a \`quoted\` \\"
printf '%s|%d|%5d|%-5s|%x|%o|%c|%%\n' str 42 7 ab 255 8 65
echo A >file1
echo B >>file1
cat file1 file1 | sort -u | tr 'A-Z' 'a-z'
[ -f file1 ] && echo "file1 is a file"
[ -d /tmp/dash-test ] && echo "a directory"
[ ! -e nofile ] && echo "no such file"
[ -z "" ] && [ -n "x" ] && echo "empty and not"
[ "abc" = "abc" ] && [ "abc" != "abd" ] && echo "strings"
[ 3 -lt 5 ] && [ 5 -le 5 ] && [ 7 -gt 5 ] && [ 7 -ge 8 ] || echo "numbers"
test "x" || echo "should not print"
echo "or-status:$?"
if [ "$a" = hello ] && [ "$x" -eq 12 ]; then echo "both"; elif false; then echo "never"; else echo "else"; fi
case "$b" in
  world*) echo "case world" ;;
  *) echo "case default" ;;
esac
case "$a" in
  a|b|c) echo "case abc" ;;
  hello) echo "case hello" ;;
  *) echo "case default too" ;;
esac
case "$d" in
  *second*) echo "case newline" ;;
esac
case "$path" in
  *bin*) echo "case glob" ;;
esac

echo "== loops and functions"
i=0
while [ $i -lt 3 ]; do echo "while $i"; i=$((i + 1)); done
until [ $i -ge 6 ]; do i=$((i + 1)); [ $i -eq 5 ] && continue; echo "until $i"; done
for f in 1 2 3 4 5; do
  if [ $f -eq 4 ]; then break; fi
  if [ $f -eq 2 ]; then continue; fi
  echo "for $f"
done
counter=0
inc() {
  counter=$((counter + $1))
  return $counter
}
inc 5; inc 3
echo "inc:$counter"
fact() {
  if [ "$1" -le 1 ]; then echo 1; return; fi
  echo $(( $1 * $(fact $(($1 - 1))) ))
}
echo "fact:$(fact 6)"
locals() {
  local v=inner
  v2=outer2
  echo "locals:$v:$v2:$a"
}
v=outer
locals
echo "after-locals:$v:$v2"
( v=subshell; echo "subshell:$v"; exit 4 )
echo "subshell-status:$?"
{ echo "grouped"; } | cat
echo "backticks:`echo bt`"
eval "ev=evaluated; echo \"\$ev\""
. /dev/null 2>/dev/null && echo "dot-ok"
printf 'sourced=fromfile\n' > sourced.sh
. ./sourced.sh
echo "$sourced"
type printf | sed 's/ .*//'
command -v cat > /dev/null && echo "cat-found"

echo "== redirections and here documents"
cat <<EOF
small heredoc with $a and $(echo substitution)
EOF
cat <<-TAB
	tab stripped heredoc
		line two
	TAB
cat <<'EOF'
quoted heredoc: $a stays `as is`
EOF
cat <<EOF | wc -l | tr -d ' '
one
two
three
EOF
{
  n=0
  while [ $n -lt 80 ]; do echo "line $n of a here document long enough to need a pipe that takes more than a page"; n=$((n + 1)); done
} > long-body.txt
bytes=$(wc -c < long-body.txt | tr -d ' ')
echo "long-body:$bytes"
cat <<EOF | tail -1
$(cat long-body.txt)
EOF
cat long-body.txt - <<EOF | wc -l | tr -d ' '
after the file
EOF
# a here document of exactly 4096 bytes, the most dash writes into a pipe
# without forking a process to write it
exact=$(head -c 4095 /dev/zero | tr '\0' x)
cat <<EOF | wc -c | tr -d ' '
$exact
EOF
exact=$(head -c 4096 /dev/zero | tr '\0' y)
cat <<EOF | wc -c | tr -d ' '
$exact
EOF
cat <<EOF | md5sum | cut -c1-32
$exact
EOF
exec 3>&1
echo "to fd 3" >&3
exec 3>&-
( echo "to stderr" >&2; echo "to stdout" ) 2>&1 | sort
echo "stdin from file:"; while IFS= read -r line; do echo "[$line]"; done < file1
cat < file1
: > empty; wc -c < empty | tr -d ' '
echo "trailing" >> /dev/null; echo "devnull-ok:$?"

echo "== traps, jobs and misc"
trap 'echo "exit trap ran, status $?"' EXIT
trap 'echo "term ignored"' TERM
( trap 'echo "subshell exit trap"' EXIT; echo "in subshell" )
tmp=$$
echo "pid-positive:$([ $$ -gt 0 ] && echo yes)"
kill -0 $$ && echo "kill-0-ok"
( sleep 1; echo "background" ) &
wait
echo "waited:$?"
echo "umask:$(umask)"
export EXPORTED=value
unset unsetvar
echo "exported:${EXPORTED:-none}:readonly-test" | cut -d: -f1-2
set -e
false || echo "set-e-with-or"
set +e
set -u
echo "set-u:${unsetvar2:-default}"
set +u
echo "line1\nline2" | wc -l | tr -d ' '
printf '%s\n' a b c | {
  while read x; do echo "pipe-read:$x"; done
}
echo "== done"
exit 3
