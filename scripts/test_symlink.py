#!/usr/bin/env python3
"""Links on a disk.

A symbolic link was not a file ext2 knew: on the disk it came up as a plain
file, readlink had nothing to say of it, symlink under a disk was refused, and
a link let go of its name had its words freed as block numbers.  Here a disk
is made on the host with links of every form on it, read by the guest, and
the guest makes links of its own, which the host's debugfs and e2fsck then
look at.

  1.  The host's links: one with its target in the inode and one with a block
      of its own, one of sixty characters, the shortest that has a block of
      its own, one with a block of extended attributes beside a target of two
      characters kept in the inode, one to a directory and one gone through in
      the middle of a path, one with an absolute target, one naming nothing,
      one naming another link, and one inside a directory naming its
      neighbour.  ls -l shows each with what it names; cat goes through each
      to the file; the one naming nothing is no file.
  2.  The guest's links, with ln -s: shown, gone through, and on the disk as
      the host sees them with debugfs; one made where something is already
      is refused; two naming each other are gone through to nothing.  Then
      links are removed, one made with a target of one character, whose word
      is the number of a block of the inode table of a disk this size and was
      freed before, and the one with the block of attributes; e2fsck -fn says
      the disk is clean, and started again the file they named is whole.
  3.  Debian's busybox makes a link and reads one, through the Linux ABI;
      cp -r copies a link as the link it is; and tar archives links as GNU
      tar does, to the byte.
  4.  A link made in the tree of a system disk is built into the next image,
      as /etc of the tree and under /src, and in the tree that image carries
      it is a link, and goes through.

usage: test_symlink.py <kernel.elf> <kernel.img>
"""

import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import debian_toolchain as dt  # noqa: E402
import install as installer  # noqa: E402

SIZE_MIB = 128
GNU_TAR = ["tar", "--sort=name", "--mtime=@0", "--owner=0", "--group=0", "--numeric-owner",
           "--format=ustar", "--hard-dereference"]
SLOW_TARGET = "notes/" + "./" * 27 + "hi.txt"      # in a block of its own: sixty characters and more
SIXTY_TARGET = "notes/" + "./" * 24 + "hi.txt"     # sixty characters: the shortest with a block of its own
ATTR_NOTE = "x" * 150                              # an attribute too big for the tail of an inode: a block
LONG_NAME = "notes/" + "x" * 70                    # long, and to nothing
HI = "persistent_hello\nline2\n"


def said(out: str) -> str:
    """what the shell printed of a command: without its echo and the prompt after"""
    if "\r\n" in out:
        out = out.split("\r\n", 1)[1]
    return out.rsplit("malix:/# ", 1)[0].strip()


def link_line(name: str, target: str):
    """the line ls -l writes of the link NAME naming TARGET"""
    return re.compile(r"lrwxrwxrwx\s+\d+ \d{4}-\d{2}-\d{2} \d{2}:\d{2} " + re.escape(name) +
                      " -> " + re.escape(target) + r"\s", re.M)


def boot(elf: str, disk: str, cmdline: str, mem_mb: int):
    sess = dt.QemuDiskSession(elf, disk, mem_mb=mem_mb, cmdline=cmdline, ncpus=4)
    out = sess.read_until("malix:/# ", 30.0)
    assert "[KERNEL PANIC]" not in out, f"Kernel panic at the boot with {cmdline!r}:\n{out[-3000:]}"
    return sess, out


def debugfs(disk: str, command: str) -> str:
    rc, out, err = dt.run(["debugfs", "-R", command, disk])
    assert rc == 0, f"debugfs {command} failed:\n{out}{err}"
    return out


def main() -> int:
    if len(sys.argv) != 3:
        print(f"usage: {sys.argv[0]} <kernel.elf> <kernel.img>", file=sys.stderr)
        return 2
    elf, img = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    failures = 0

    def check(cond, message, detail=""):
        nonlocal failures
        print(("[pass] " if cond else "[fail] ") + message +
              ("" if cond else "  " + str(detail)[-1500:]), flush=True)
        if not cond:
            failures += 1

    work = tempfile.mkdtemp(prefix="malix-symlink-")
    sess = None
    try:
        # --- the disk, with links of every form on it
        stage = os.path.join(work, "stage")
        os.makedirs(os.path.join(stage, "notes"))
        os.makedirs(os.path.join(stage, "tree", "sub"))
        with open(os.path.join(stage, "notes", "hi.txt"), "w") as f:
            f.write(HI)
        with open(os.path.join(stage, "tree", "a.txt"), "w") as f:
            f.write("a\n")
        with open(os.path.join(stage, "tree", "sub", "b.txt"), "w") as f:
            f.write("b\n")
        shutil.copy2("/bin/busybox", os.path.join(stage, "busybox"))
        os.symlink("hi.txt", os.path.join(stage, "notes", "shortcut"))
        os.symlink("notes/hi.txt", os.path.join(stage, "fast"))
        os.symlink(SIXTY_TARGET, os.path.join(stage, "sixty"))
        os.symlink("sh", os.path.join(stage, "attrlink"))
        os.symlink(SLOW_TARGET, os.path.join(stage, "slow"))
        os.symlink("notes", os.path.join(stage, "dirlink"))
        os.symlink("/notes/hi.txt", os.path.join(stage, "absolute"))
        os.symlink("nowhere", os.path.join(stage, "dangling"))
        os.symlink("fast", os.path.join(stage, "chain"))
        os.symlink("a.txt", os.path.join(stage, "tree", "link"))
        os.symlink("../a.txt", os.path.join(stage, "tree", "sub", "up"))
        gnu_archive = os.path.join(work, "gnu.tar")
        subprocess.run(GNU_TAR + ["-cf", gnu_archive, "-C", stage, "tree"], check=True)
        disk = os.path.join(work, "disk.img")
        with open(disk, "wb") as f:
            f.truncate(SIZE_MIB << 20)
        subprocess.run(["mke2fs", "-t", "ext2", "-b", "4096", "-d", stage, "-F", "-q", disk], check=True)

        # a block of extended attributes beside a target kept in the inode: the
        # inode has a block then, and its first word is still its target's
        dt.run(["debugfs", "-w", "-R", f"ea_set /attrlink user.note {ATTR_NOTE}", disk])
        st = debugfs(disk, "stat /attrlink")
        check('Fast link dest: "sh"' in st and re.search(r"File ACL:\s+[1-9]\d*", st) is not None
              and "Blockcount: 8" in st,
              "on the host: a link with a target of two characters in its inode and a block of attributes "
              "beside it, as debugfs sees it", st)
        st = debugfs(disk, "stat /sixty")
        check("Fast link dest" not in st and "Blockcount: 8" in st,
              "and one of sixty characters with a block of its own, as mke2fs keeps it", st)

        print("[test-symlink] Boot 1: the host's links, and the guest's...", flush=True)
        sess, _ = boot(elf, disk, "", 128)
        listing = said(sess.run("ls -l /disk")) + "\n"
        for name, target in (("fast", "notes/hi.txt"), ("slow", SLOW_TARGET), ("sixty", SIXTY_TARGET),
                             ("dirlink", "notes"),
                             ("absolute", "/notes/hi.txt"), ("dangling", "nowhere"), ("chain", "fast")):
            check(link_line(name, target).search(listing) is not None,
                  f"ls -l shows {name} as a link, and what it names, {target!r}", listing)
        check(link_line("shortcut", "hi.txt").search(said(sess.run("ls -l /disk/notes")) + "\n") is not None,
              "and a link inside a directory, naming its neighbour")
        check(link_line("attrlink", "sh").search(listing) is not None,
              "a link with a block of attributes beside its target is a link with that target, "
              "its words taken for no block number", listing)
        for path in ("fast", "slow", "sixty", "dirlink/hi.txt", "absolute", "chain", "notes/shortcut",
                     "dirlink/../notes/hi.txt"):
            out = said(sess.run(f"cat /disk/{path}"))
            check(out == HI.replace("\n", "\r\n") or out.replace("\r", "") == HI.strip("\n"),
                  f"cat /disk/{path} goes through the link to the file", out)
        out = said(sess.run("cat /disk/dangling"))
        check("no such file" in out, "a link naming nothing is no file to read", out)
        check(link_line("/disk/dangling", "nowhere").search(said(sess.run("ls -l /disk/dangling")) + "\n") is not None,
              "and is still a link, shown as one")

        # --- the guest's links
        sess.run("ln -s notes/hi.txt /disk/mine")
        out = said(sess.run("ls -l /disk/mine; cat /disk/mine"))
        check(link_line("/disk/mine", "notes/hi.txt").search(out + "\n") is not None and "persistent_hello" in out,
              "ln -s makes a link on the disk, shown with what it names and gone through", out)
        sess.run(f"ln -s {SLOW_TARGET} /disk/longreal")
        out = said(sess.run("cat /disk/longreal"))
        check("persistent_hello" in out, "one with a target of sixty characters and more, which has a block of its own", out)
        sess.run(f"ln -s {LONG_NAME} /disk/longlink")
        check(link_line("/disk/longlink", LONG_NAME).search(said(sess.run("ls -l /disk/longlink")) + "\n") is not None,
              "and one of those naming nothing")
        out = said(sess.run("ln -s x /disk/mine"))
        check("something is there already" in out, "a link made where something is already is refused", out)
        sess.run("ln -s loop /disk/loop; ln -s a /disk/la; ln -s b /disk/lb; ln -s la /disk/lb2")
        out = said(sess.run("cat /disk/loop; cat /disk/la"))
        check(out.count("no such file") == 2, "a link naming itself, and two naming each other, are gone through to nothing", out)
        sess.run("ln -s /disk/fast /tmp/tolink; ln -s notes/hi.txt /disk/tolink")
        out = said(sess.run("cat /tmp/tolink"))
        check("persistent_hello" in out, "a link in the tree in RAM naming one on the disk is gone through", out)

        # --- busybox, through the Linux ABI
        sess.run("/disk/busybox ln -s notes/hi.txt /disk/bbl")
        out = said(sess.run("/disk/busybox ls -l /disk/bbl; cat /disk/bbl; /disk/busybox readlink /disk/chain"))
        check("bbl -> notes/hi.txt" in out and "persistent_hello" in out and out.rstrip().endswith("fast"),
              "Debian's busybox makes a link, lists it, reads through it and reads what another names", out)
        out = said(sess.run(f"/disk/busybox readlink /disk/slow; /disk/busybox readlink /disk/sixty; "
                            "/disk/busybox readlink /disk/absolute; /disk/busybox readlink /disk/attrlink"))
        check(SLOW_TARGET in out and SIXTY_TARGET in out and "/notes/hi.txt" in out and out.rstrip().endswith("sh"),
              "and reads the target of one kept in a block, of one of sixty characters, of an absolute one, "
              "and of one with a block of attributes beside it", out)

        # --- removed, and the disk still whole
        sess.run("rm /disk/slow; rm /disk/mine; rm /disk/longlink; rm /disk/attrlink")
        sess.run("ln -s x /disk/short; rm /disk/short")   # "x": 120, a block of the inode table of this disk
        listing = said(sess.run("ls /disk")).split()
        check(all(n not in listing for n in ("slow", "mine", "longlink", "attrlink")) and "fast" in listing,
              "links removed are gone, and the others stay", listing)

        # --- cp and tar
        sess.run("cp -r /disk/notes /disk/copy")
        out = said(sess.run("ls -l /disk/copy; cat /disk/copy/shortcut; cat /disk/copy/hi.txt"))
        check(link_line("shortcut", "hi.txt").search(out + "\n") is not None and out.count("persistent_hello") == 2,
              "cp -r copies a link as the link it is, and it goes through in the copy", out)
        sess.run("tar -c -f /disk/tree.tar -C /disk tree")
        sess.check_kernel_log("the first boot")
        sess.poweroff()
        sess.close()
        sess = None

        rc, o, _ = dt.run(["e2fsck", "-fn", disk])
        check(rc == 0, "e2fsck -fn of the disk after the links were made and removed: clean", o[-600:])
        # a one-character target: "x" is 120 read as a little-endian word, a block
        # of the inode table of a disk of this size.  A link's words were freed as
        # block numbers before this, and that one was freed, to e2fsck -fn's
        # "Block bitmap differences: +120".  The link beside the block of
        # attributes is among those removed too: its words freed no block, and
        # the block of the attributes went with it
        check("Fix?" not in o and "count wrong" not in o and "differences" not in o,
              "with nothing for e2fsck to fix: the short targets' numbers freed no block, and the block "
              "of the attributes is gone with its link", o[-600:])
        st = debugfs(disk, "stat /longreal")
        check("Type: symlink" in st and "Fast link dest" not in st and "Blockcount: 8" in st,
              "the link with a long target is on the disk as a symlink with a block of its own, as debugfs sees it", st)
        st = debugfs(disk, "stat /bbl")
        check("Type: symlink" in st and 'Fast link dest: "notes/hi.txt"' in st,
              "and busybox's, with its target in the inode", st)
        root = debugfs(disk, "ls /")
        check(not re.search(r"\sshort\s", root) and not re.search(r"\sattrlink\s", root),
              "and the links with the short targets are gone, the one beside a block of attributes among "
              "them, their numbers having freed nothing", root)
        tar_on_disk = os.path.join(work, "tree.tar")
        rc, o, _ = dt.run(["debugfs", "-R", f"dump /tree.tar {tar_on_disk}", disk])
        with open(tar_on_disk, "rb") as f1, open(gnu_archive, "rb") as f2:
            same = rc == 0 and f1.read() == f2.read()
        check(same, "tar archives a tree with links in it as GNU tar does, to the byte")

        # --- the same disk again
        print("[test-symlink] Boot 2, the same disk...", flush=True)
        sess, _ = boot(elf, disk, "", 128)
        out = said(sess.run("cat /disk/chain; cat /disk/notes/hi.txt"))
        check(out.count("persistent_hello") == 2, "started again from the disk, a link to a link and the file are whole", out)
        out = said(sess.run("cat /disk/copy/shortcut"))
        check("persistent_hello" in out, "and the copy's link goes through", out)
        sess.poweroff()
        sess.close()
        sess = None

        # --- a link built into the next image
        print("[test-symlink] Boot 3, a system disk: a link in its tree, built into the next image...", flush=True)
        system = os.path.join(work, "system.img")
        installer.make_disk(elf, img, system, SIZE_MIB)
        sess, out = boot(elf, system, "root=vblk0p1", 256)
        check("[vfs]  the root is on the disk" in out, "the system disk is the root", out[-800:])
        sess.run("ln -s ../etc/motd /src/etc/motdlink; ln -s /etc/motd /root/abs")
        out = said(sess.run("ls -l /src/etc/motdlink; cat /src/etc/motdlink; cat /root/abs"))
        check("motdlink -> ../etc/motd" in out and out.count("Welcome to Malix") == 2,
              "links are made on the root of the disk, one relative and one absolute, and gone through", out)
        out = sess.run("make -C /src install", timeout=1200)
        check("make: ***" not in out and "mv /boot/malix.new.img /boot/malix.img" in out,
              "make -C /src install builds the system with the link in its tree, and installs it", out[-1500:])
        built_sum = said(sess.run("cat /boot/malix.img.sha256")).split()[0]
        sess.poweroff()
        sess.close()
        sess = None
        built = os.path.join(work, "built.img")
        # the filesystem of the partition as a file of its own: debugfs reads one from its first byte
        partition = os.path.join(work, "partition.img")
        installer.partition_image(system, partition)
        rc, o, _ = dt.run(["debugfs", "-R", f"dump /boot/malix.img {built}", partition])
        with open(built, "rb") as f:
            on_host = hashlib.sha256(f.read()).hexdigest()
        check(rc == 0 and on_host == built_sum, "the image built is read from the disk whole")
        # the tree the image carries is the root here: with the disk as the root,
        # its own /etc and /src would stand over it, and the tree is what is asked of
        print("[test-symlink] Boot 4, that image, the tree it carries as the root...", flush=True)
        sess, out = boot(built, system, "", 256)
        out = said(sess.run("ls -l /etc/motdlink; cat /etc/motdlink; ls -l /src/etc/motdlink; cat /src/etc/motdlink"))
        check(out.count("motdlink -> ../etc/motd") == 2 and out.count("Welcome to Malix") == 2,
              "in the image the system built, the links of its tree are unpacked as links, and go through", out)
        out = said(sess.run("cat /disk/root/abs"))
        check("Welcome to Malix" in out,
              "and what was made on the disk before is there, link included: its absolute target is taken from the disk's own root", out)
        sess.poweroff()
        sess.close()
        sess = None
    finally:
        if sess:
            sess.close()
        shutil.rmtree(work, ignore_errors=True)

    if failures:
        print(f"test-symlink: {failures} check(s) failed")
        return 1
    print("test-symlink: all checks passed!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
