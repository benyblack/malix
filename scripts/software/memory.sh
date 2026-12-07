# The memory a build may take: nearly all of what is free, touched and given
# back; and more than there is, which costs the program its life and the
# kernel nothing.  Malix only.
set -e
cd /tmp
gcc /disk/oom.c -o oom
echo "== before"
free
free_pages=$(free | awk '/^Pages\(4K\):/ {print $4}')
touch=$((free_pages / 256 - 8))
[ "$touch" -gt 100 ] || { echo "too little memory free to try: $touch MiB"; exit 1; }
./oom "$touch" && status=0 || status=$?
echo "$touch MiB touched, and the program exited with $status"
echo "== after"
free
asked=$((touch + 200))
./oom "$asked" && status=0 || status=$?
echo "$asked MiB asked for: exit $status (139 is a fault, as running out of memory is)"
echo "== after"
free
