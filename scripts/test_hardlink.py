#!/usr/bin/env python3
"""Hard links on a disk of ext2.

A file had one name in Malix, and linkat was not answered: git, which makes a
hard link for every object it writes, went on by renaming.  Here a disk is
made with Debian's coreutils on it, and on Malix:

  1.  Malix's own ln gives a file a second name: stat tells both names one
      inode and two links, and what is written through one is read through the
      other.  Debian's ln, through linkat, gives a third.  The tree in RAM
      answers EPERM and no link is made there; a name in the tree in RAM and
      one on the disk are two filesystems, EXDEV; a directory is not linked; a
      name that is there already is left alone.
  2.  A link of a symlink is the symlink: two names for the one link, each
      read back to the same target, and two links told.  With the flag that
      follows, linkat gives the file the symlink names a name of its own.
  3.  A rename keeps the count.  A directory's count is told from the disk,
      and follows a directory made and removed under it.  Names go one by one
      and the count follows, and with the last the file goes: its inode is
      nobody's, as the host's debugfs says after the stop.  A descriptor that
      holds the file open keeps its blocks after every name is gone, and reads
      what was there; closed, the inode is nobody's too.
  4.  After the poweroff e2fsck -fn says the disk is clean, and the links that
      stayed are there, with their counts, when the machine is started again.

Runs inside the build container:  make test-hardlink
  or directly:  python3 scripts/test_hardlink.py <build/malix.elf>
"""

import os
import re
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import debian_toolchain as dt  # noqa: E402

U = "/disk/usr/bin/"
W = "/disk/w/"
ONE = "one file, under many names\n"
KEPT = "kept over a stop\n"
STAT = U + "stat -c '%h %i %F %n'"
HOLD_SH = """\
# A descriptor holds the file while every name of it goes
exec 3</disk/w/one.txt
/disk/usr/bin/rm /disk/w/one.txt /disk/w/two.txt
echo "held: $(/disk/usr/bin/cat <&3)"
exec 3<&-
echo closed
"""
STAT_LINE = re.compile(r"^(\d+) (\d+) (\S.*?) (/disk/\S+)$")


def said(out: str) -> str:
    """what the shell printed of a command: without its echo and the prompt after"""
    if "\r\n" in out:
        out = out.split("\r\n", 1)[1]
    return out.rsplit("malix:/# ", 1)[0].strip()


def stats(out: str) -> dict:
    """{path: (links, inode, kind)} of what stat -c '%h %i %F %n' said"""
    got = {}
    for line in said(out).splitlines():
        m = STAT_LINE.match(line.strip())
        if m:
            got[m.group(4)] = (int(m.group(1)), int(m.group(2)), m.group(3))
    return got


def free_pages(out: str) -> int:
    m = re.search(r"Pages\(4K\):\s+(\d+)\s+(\d+)\s+(\d+)", out)
    assert m, f"Could not parse Pages(4K) from free output:\n{out}"
    return int(m.group(3))


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <build/malix.elf>", file=sys.stderr)
        return 2
    elf = os.path.abspath(sys.argv[1])
    failures = 0

    def check(cond, message, detail=""):
        nonlocal failures
        print(("[pass] " if cond else "[fail] ") + message +
              ("" if cond else "  " + str(detail)[-1500:]), flush=True)
        if not cond:
            failures += 1

    parts = dt.compiler()
    assert parts is not None, "the build image has no toolchain of this machine's own"
    work = tempfile.mkdtemp(prefix="malix-hardlink-")
    disk = os.path.join(work, "disk.img")
    sess = None
    try:
        dt.make_disk(disk, parts, texts={
            "w/one.txt": (ONE, 0o644),
            "w/kept.txt": (KEPT, 0o644),
            "w/hold.sh": (HOLD_SH, 0o755),
        })
        sess = dt.QemuDiskSession(elf, disk)
        out = sess.read_until("malix:/# ", 30.0)
        check("[ext2] mounted /disk" in out and "[KERNEL PANIC]" not in out,
              "boot: the disk with coreutils on it is mounted", out[-1500:])

        # --- 1. a second name by Malix's own ln, a third by Debian's
        free_before = free_pages(sess.run("free"))
        sess.run("ln " + W + "one.txt " + W + "two.txt")
        out = sess.run("cat " + W + "two.txt")
        check(ONE.strip() in said(out), "Malix's ln gives a file a second name, and it reads the file", out)
        st = stats(sess.run(STAT + " " + W + "one.txt " + W + "two.txt"))
        one_ino = st.get(W + "one.txt", (0, 0, ""))[1]
        check(st.get(W + "one.txt") == (2, one_ino, "regular file") and one_ino != 0
              and st.get(W + "two.txt") == (2, one_ino, "regular file"),
              "stat tells the two names one inode and two links", st)
        sess.run("echo and more >> " + W + "two.txt")
        out = sess.run("cat " + W + "one.txt")
        check(ONE.strip() in said(out) and "and more" in said(out),
              "what is written through one name is read through the other", out)
        sess.run(U + "ln " + W + "one.txt " + W + "three.txt")
        st = stats(sess.run(STAT + " " + W + "one.txt " + W + "two.txt " + W + "three.txt"))
        check(all(st.get(W + n) == (3, one_ino, "regular file")
                  for n in ("one.txt", "two.txt", "three.txt")),
              "Debian's ln, through linkat, gives a third name: three links told", st)
        out = sess.run(U + "cat " + W + "three.txt")
        check("and more" in said(out), "and the third name reads the file too", out)

        # refused: the tree in RAM, two filesystems, a directory, a name that is
        sess.run("echo in RAM > /tmp/ram.txt")
        out = sess.run("ln /tmp/ram.txt /tmp/ram2.txt")
        check("cannot make the link /tmp/ram2.txt" in said(out), "a hard link is not made in the tree in RAM", out)
        out = sess.run(U + "ln /tmp/ram.txt /tmp/ram3.txt")
        check("Operation not permitted" in said(out),
              "and linkat there is answered EPERM, as Linux answers for a filesystem that keeps none", out)
        out = sess.run(U + "ln /tmp/ram.txt " + W + "from-ram.txt")
        check("Invalid cross-device link" in said(out), "a name in the tree in RAM and one on the disk are two filesystems", out)
        sess.run("mkdir " + W + "dir")
        out = sess.run("ln " + W + "dir " + W + "dir2")
        check("cannot make the link" in said(out), "Malix's ln does not link a directory", out)
        out = sess.run(U + "ln " + W + "dir " + W + "dir3")
        check("hard link not allowed for directory" in said(out), "Debian's ln says so too", out)
        sess.run(U + "rmdir " + W + "dir")
        out = sess.run("ln " + W + "one.txt " + W + "two.txt")
        check("something is there already" in said(out), "a name that is there already is left alone", out)
        out = sess.run(U + "ln " + W + "one.txt " + W + "two.txt")
        check("File exists" in said(out), "by linkat too", out)
        out = sess.run(U + "ls " + W)
        for gone in ("ram2", "from-ram", "dir2", "dir3"):
            check(gone not in said(out), f"and {gone} was not made", out)

        # --- 2. a link of a symlink is the symlink; with the flag, it is the file
        sess.run("ln -s one.txt " + W + "link.txt")
        sess.run("ln " + W + "link.txt " + W + "link2.txt")
        out = sess.run("ls -l " + W)
        check("link.txt -> one.txt" in said(out) and "link2.txt -> one.txt" in said(out),
              "Malix's ln links a symlink as the symlink: two names for one link", out)
        st = stats(sess.run(STAT + " " + W + "link.txt " + W + "link2.txt " + W + "one.txt"))
        link_ino = st.get(W + "link.txt", (0, 0, ""))[1]
        check(st.get(W + "link.txt") == (2, link_ino, "symbolic link")
              and st.get(W + "link2.txt") == (2, link_ino, "symbolic link")
              and st.get(W + "one.txt") == (3, one_ino, "regular file"),
              "stat tells the two names of the link one inode and two links, and the file its three", st)
        out = sess.run(U + "readlink " + W + "link2.txt")
        check(said(out) == "one.txt", "and the second name reads back the same target", out)
        sess.run(U + "ln -L " + W + "link.txt " + W + "followed.txt")
        st = stats(sess.run(STAT + " " + W + "followed.txt " + W + "one.txt"))
        check(st.get(W + "followed.txt") == (4, one_ino, "regular file")
              and st.get(W + "one.txt") == (4, one_ino, "regular file"),
              "linkat with the flag that follows gives the file the link names a fourth name", st)
        out = sess.run("cat " + W + "followed.txt")
        check("and more" in said(out), "which reads the file", out)

        # --- 3. a rename keeps the count; a directory's count; the names go
        sess.run(U + "mv " + W + "three.txt " + W + "moved.txt")
        st = stats(sess.run(STAT + " " + W + "one.txt " + W + "moved.txt"))
        check(st.get(W + "one.txt") == (4, one_ino, "regular file")
              and st.get(W + "moved.txt") == (4, one_ino, "regular file"),
              "a rename of one name keeps the count", st)
        sess.run("mkdir " + W + "under")
        st = stats(sess.run(STAT + " " + W.rstrip("/") + " " + W + "under"))
        check(st.get(W.rstrip("/"), (0, 0, ""))[0] == 3 and st.get(W + "under", (0, 0, ""))[0] == 2,
              "a directory's count is told from the disk: its own two and one for a child, and two for the child", st)
        sess.run(U + "rmdir " + W + "under")
        st = stats(sess.run(STAT + " " + W.rstrip("/")))
        check(st.get(W.rstrip("/"), (0, 0, ""))[0] == 2, "and goes down with the child removed", st)

        # links that stay over the stop
        sess.run("ln " + W + "kept.txt " + W + "kept2.txt")
        sess.run(U + "ln " + W + "kept.txt " + W + "kept3.txt")
        st = stats(sess.run(STAT + " " + W + "kept.txt"))
        kept_ino = st.get(W + "kept.txt", (0, 0, ""))[1]
        check(st.get(W + "kept.txt") == (3, kept_ino, "regular file"), "a file with three names, to stay over the stop", st)

        # the names go one by one, and the count follows
        for name, links in (("moved.txt", 3), ("followed.txt", 2)):
            sess.run("rm " + W + name)
            st = stats(sess.run(STAT + " " + W + "one.txt"))
            check(st.get(W + "one.txt") == (links, one_ino, "regular file"),
                  f"{name} gone: {links} links told", st)
        sess.run("rm " + W + "link.txt")
        st = stats(sess.run(STAT + " " + W + "one.txt " + W + "link2.txt"))
        check(st.get(W + "one.txt") == (2, one_ino, "regular file")
              and st.get(W + "link2.txt") == (1, link_ino, "symbolic link"),
              "a name of the link gone: the file's count stands and the link's goes down", st)
        sess.run("rm " + W + "link2.txt")
        out = sess.run("cat " + W + "one.txt")
        check("and more" in said(out), "and the file is whole under its last two names", out)

        # a descriptor holds the file while its last names go
        out = sess.run("/disk/bin/sh " + W + "hold.sh")
        held = said(out)
        check("held: " + ONE.strip() in held and "and more" in held and "closed" in held,
              "a descriptor holding the file reads it after every name went, and is closed", out)
        out = sess.run(STAT + " " + W + "one.txt " + W + "two.txt")
        check("No such file" in said(out), "and no name of it is left", out)
        out = sess.run("ln " + W + "nothere " + W + "nothing.txt")
        check("no such file" in said(out), "a link of what is not there says so", out)

        sess.run("rm /tmp/ram.txt")               # the page of its content is not a loss
        free_after = free_pages(sess.run("free"))
        check(free_before == free_after, f"no page is lost over the work ({free_before} free before, {free_after} after)")
        sess.check_kernel_log("the hard links")
        print("[pass] the kernel answered every syscall the lot of them asked for, without a word")
        sess.poweroff()
        sess.close()
        sess = None
        print("[pass] clean PSCI poweroff")

        # --- 4. the disk after the stop, and the machine started again
        rc, out, err = dt.run(["e2fsck", "-fn", disk])
        check(rc == 0, "e2fsck -fn says the disk is clean after the stop", out + err)
        rc, out, _ = dt.run(["debugfs", "-R", f"testi <{one_ino}>", disk])
        check(rc == 0 and "not in use" in out, f"the inode of the file whose names all went is nobody's ({one_ino})", out)
        rc, out, _ = dt.run(["debugfs", "-R", f"stat <{kept_ino}>", disk])
        check(rc == 0 and re.search(r"Links:\s+3\b", out) is not None, "the host's debugfs tells the kept file three links", out)

        sess = dt.QemuDiskSession(elf, disk)
        sess.read_until("malix:/# ", 30.0)
        st = stats(sess.run(STAT + " " + W + "kept.txt " + W + "kept2.txt " + W + "kept3.txt"))
        check(all(st.get(W + n) == (3, kept_ino, "regular file") for n in ("kept.txt", "kept2.txt", "kept3.txt")),
              "started again, the three names are there: one inode, three links", st)
        out = sess.run("cat " + W + "kept3.txt")
        check(KEPT.strip() in said(out), "and read the file", out)
        out = sess.run(STAT + " " + W + "one.txt")
        check("No such file" in said(out), "and the file whose names went is gone", out)
        sess.poweroff()
        sess.close()
        sess = None
        rc, out, err = dt.run(["e2fsck", "-fn", disk])
        check(rc == 0, "e2fsck -fn says the disk is clean after the second stop", out + err)
    finally:
        if sess:
            sess.close()
        shutil.rmtree(work, ignore_errors=True)

    if failures:
        print(f"\n{failures} check(s) failed")
        return 1
    print("\nHard links on a disk of ext2: all tests passed!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
