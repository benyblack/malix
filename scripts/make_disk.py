#!/usr/bin/env python3
"""An ext2 disk for Malix, with the kernel installed on it or without one.

    make_disk.py DISK.img [KERNEL.img] [SIZE_MiB]

Runs where mke2fs is, the build container:  make vm-disk.  With a kernel,
the disk carries it the way make install puts it on Malix, at its root:
malix.img with malix.img.sha256 beside it.  The window of an Apple Silicon
Mac boots from that disk alone (malix-vm --disk DISK.img), and boots no
image that does not agree with its sha256.
"""

import hashlib
import os
import shutil
import subprocess
import sys
import tempfile


def main() -> int:
    if len(sys.argv) not in (2, 3, 4):
        print("usage: make_disk.py DISK.img [KERNEL.img] [SIZE_MiB]", file=sys.stderr)
        return 2
    disk = sys.argv[1]
    kernel = sys.argv[2] if len(sys.argv) > 2 else None
    size_mib = int(sys.argv[3]) if len(sys.argv) > 3 else 256
    os.makedirs(os.path.dirname(os.path.abspath(disk)), exist_ok=True)
    with tempfile.TemporaryDirectory() as stage:
        if kernel:
            shutil.copyfile(kernel, os.path.join(stage, "malix.img"))
            with open(kernel, "rb") as f:
                digest = hashlib.sha256(f.read()).hexdigest()
            with open(os.path.join(stage, "malix.img.sha256"), "w") as f:
                f.write("%s  malix.img\n" % digest)
        with open(disk, "wb") as f:
            f.truncate(size_mib * 1024 * 1024)
        subprocess.run(["mke2fs", "-t", "ext2", "-b", "4096", "-d", stage, "-F", "-q", disk],
                       check=True)
    print("made %s: %d MiB of ext2%s" % (disk, size_mib, ", with malix.img installed" if kernel else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
