set -e
cd /tmp
rm -rf stagep && mkdir -p stagep/bin stagep/lib/aarch64-linux-gnu stagep/usr/bin stagep/usr/lib stagep/py_tests
cp /bin/bash /bin/dash /bin/busybox stagep/bin/
cp /lib/aarch64-linux-gnu/libc.so.6 /lib/aarch64-linux-gnu/libm.so.6 stagep/lib/aarch64-linux-gnu/
cp $(realpath /lib/aarch64-linux-gnu/libtinfo.so.6) stagep/lib/aarch64-linux-gnu/libtinfo.so.6
cp $(realpath /usr/lib/aarch64-linux-gnu/libz.so.1) stagep/lib/aarch64-linux-gnu/libz.so.1
cp $(realpath /usr/lib/aarch64-linux-gnu/libexpat.so.1) stagep/lib/aarch64-linux-gnu/libexpat.so.1
cp /usr/bin/python3.13 stagep/usr/bin/
cp -r /usr/lib/python3.13 stagep/usr/lib/python3.13
dd if=/dev/zero of=/tmp/ppy.img bs=1M count=192 status=none
mke2fs -t ext2 -b 4096 -d /tmp/stagep -O ^dir_index -F -q /tmp/ppy.img
echo staged
