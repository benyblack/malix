#!/usr/bin/env python3
"""git on Malix: the source of Malix is a git repository on Malix.

The third station takes one program of Debian's after another and lets the
first system call Malix does not answer name the next piece of the kernel.
git went first and named two: linkat, which it makes for every object it
writes, and setitimer, for the line of its progress.  Both are answered now.

A system disk is made as make system makes one, with the tree the kernel under
test carries in its partition, and Debian's git is put on it at the paths
Debian gives it: /usr/bin, /usr/lib/git-core, its templates and the libraries
it needs.  Booted with root=vblk0p1, /src is the source of Malix as files of
the disk:

  1.  git --version says what the container's says.  A name and an address
      for the one who commits go into the configuration of the disk.  /src
      becomes a repository: git init, git add -A and git commit; status is
      clean, log names the commit (on the terminal git wants a pager, and the
      disk has none: it says so, and core.pager cat is set), fsck finds
      nothing wrong, and ls-files
      names every file of the source, each by its name, as the host put them.
  2.  A file changed is seen, and git checkout gives it back from its object,
      to the byte; a file made is untracked.
  3.  After the poweroff e2fsck -fn says the partition is clean, and the
      host's debugfs reads the branch and the commit object out of the disk:
      the commit the machine said, and what it says.  Started again, the
      repository is there with its configuration, clean, and a second commit
      is made on it.
  4.  The kernel answered every call git made, without a word.

usage: test_git.py <kernel.elf> <kernel.img>
"""

import hashlib
import os
import re
import shutil
import sys
import tempfile
import time
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import debian_toolchain as dt  # noqa: E402
import install as installer  # noqa: E402

SIZE_MIB = 256
G = "/usr/bin/git"
MESSAGE = "The source of Malix, committed on Malix"
SECOND = "Made on Malix, committed on Malix"
ANSI = re.compile(r"\x1b\[[0-9;]*m")


def said(out: str) -> str:
    """what the shell printed of a command: without its echo, the prompt after,
    the ends of lines of the terminal and the colours git gives one.  What a
    line begins with stays: git's status indents a file it sees changed"""
    if "\r\n" in out:
        out = out.split("\r\n", 1)[1]
    return ANSI.sub("", out).replace("\r", "").rsplit("malix:/# ", 1)[0].strip("\n")


def put_git(stage: str) -> int:
    """Debian's git into the staged tree of a system disk, at the paths Debian
    gives it.  The names in git-core are hard links to a few files: one copy
    is made of each and the rest are links in the staging directory, which
    mke2fs makes links of the disk.  How many files, not names, were put."""
    copied = {}
    for src, rel in dt.git_files():
        real = os.path.realpath(src)
        dst = os.path.join(stage, rel)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        if os.path.isdir(real):
            shutil.copytree(real, dst, symlinks=True)
            continue
        key = (os.stat(real).st_dev, os.stat(real).st_ino)
        if key in copied:
            os.link(copied[key], dst)
            continue
        shutil.copy2(real, dst)
        copied[key] = dst
    return len(copied)


def partition(disk: str, work: str) -> str:
    """the filesystem of the first partition of DISK as a file of its own, for
    e2fsck and debugfs, as the disk is after whatever the machine has done"""
    path = os.path.join(work, "partition.img")
    installer.partition_image(disk, path)
    return path


def boot(elf: str, disk: str, mem_mb: int):
    """the machine started from the disk, with the partition as its root: its
    session and what it said"""
    sess = dt.QemuDiskSession(elf, disk, mem_mb=mem_mb, cmdline="root=vblk0p1", ncpus=4)
    out = sess.read_until("malix:/# ", 30.0)
    assert "[KERNEL PANIC]" not in out, f"Kernel panic at the boot:\n{out[-3000:]}"
    return sess, out


def dump(part: str, path_in: str, out_file: str) -> bytes:
    """a file of the partition read out by the host's debugfs"""
    rc, out, err = dt.run(["debugfs", "-R", f"dump {path_in} {out_file}", part])
    assert rc == 0 and os.path.exists(out_file), f"debugfs could not read {path_in}:\n{out}{err}"
    with open(out_file, "rb") as f:
        return f.read()


def main() -> int:
    if len(sys.argv) != 3:
        print(f"usage: {sys.argv[0]} <build/malix.elf> <build/malix.img>", file=sys.stderr)
        return 2
    elf, img = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    failures = 0

    def check(cond, message, detail=""):
        nonlocal failures
        print(("[pass] " if cond else "[fail] ") + message +
              ("" if cond else "  " + str(detail)[-1500:]), flush=True)
        if not cond:
            failures += 1

    def timed(sess, cmd, what):
        t0 = time.monotonic()
        out = sess.run(cmd, timeout=300.0)
        took = time.monotonic() - t0
        print(f"[time] {what}: {took:.1f} s", flush=True)
        return said(out), took

    rc, host_version, _ = dt.run(["git", "--version"])
    assert rc == 0 and host_version.strip(), "the build image has no git: make docker-image builds it again"

    work = tempfile.mkdtemp(prefix="malix-git-")
    sess = None
    try:
        print(f"[test-git] Making a system disk with the tree {os.path.basename(elf)} carries, and Debian's git on it...",
              flush=True)
        disk = os.path.join(work, "system.img")
        stage = os.path.join(work, "stage")
        installer.stage_tree(stage, elf, img)
        put_git(stage)
        installer.write_disk(disk, stage, SIZE_MIB)
        src = os.path.join(stage, "src")
        src_names = sorted(os.path.relpath(os.path.join(r, n), src)
                           for r, _, names in os.walk(src) for n in names)
        src_files = len(src_names)

        # --- 1. the source becomes a repository
        sess, out = boot(elf, disk, 256)
        check("[ext2] mounted / from vblk0p1" in out and "[KERNEL PANIC]" not in out,
              "boot: the partition is the root", out[-1200:])
        version, _ = timed(sess, G + " --version", "git --version")
        check(version == host_version.strip(), f"git --version says what the container's says: {version}", version)
        for setting in ("user.name 'Malix on Malix'", "user.email malix@malix",
                        "init.defaultBranch main", "color.ui false"):
            sess.run(G + " config --global " + setting)
        config, _ = timed(sess, "cat /.gitconfig", "reading the configuration")
        check("name = Malix on Malix" in config and "email = malix@malix" in config
              and "defaultBranch = main" in config,
              "who commits, and the name of the first branch, are in the configuration of the disk", config)
        init, _ = timed(sess, G + " init /src", "git init")
        check("Initialized empty Git repository in /src/.git/" in init and "warning" not in init,
              "git init makes /src a repository, with the hooks its templates hold", init[-600:])
        counts0 = dt.disk_counts(sess.run("free"))
        add, add_s = timed(sess, G + " -C /src add -A", "git add -A")
        check(add == "", f"git add -A says nothing and takes {add_s:.1f} s: every file is an object", add[-800:])
        commit, commit_s = timed(sess, G + " -C /src commit -m '" + MESSAGE + "'", "git commit")
        m = re.search(r"\[main \(root-commit\) ([0-9a-f]{7,40})\] " + re.escape(MESSAGE), commit)
        check(m is not None and f"{src_files} files changed" in commit,
              f"git commit makes the first commit on the branch main, {src_files} files in it, in {commit_s:.1f} s", commit)
        head = m.group(1) if m else ""
        counts1 = dt.disk_counts(sess.run("free"))
        print(f"[time] the repository: the disk has {counts1[0] - counts0[0]} reads and {counts1[1] - counts0[1]} writes", flush=True)
        status, _ = timed(sess, G + " -C /src status", "git status")
        check("On branch main" in status and "nothing to commit, working tree clean" in status, "git status: clean", status)
        log, _ = timed(sess, G + " --no-pager -C /src log --oneline", "git log")
        check(log.startswith(head) and log.endswith(MESSAGE), "git log names the commit", log)
        paged, _ = timed(sess, G + " -C /src log --oneline", "git log on the terminal")
        check("fatal: unable to execute pager" in paged and head not in paged,
              "on the terminal git wants a pager, and the disk has none: it says so, and prints nothing", paged)
        sess.run(G + " config --global core.pager cat")
        paged, _ = timed(sess, G + " -C /src log --oneline", "git log through its pager")
        check(paged.startswith(head) and paged.endswith(MESSAGE),
              "with core.pager cat the log comes through the pager, which git starts through the shell", paged)
        fsck, _ = timed(sess, G + " -C /src fsck", "git fsck")
        check("error" not in fsck and "missing" not in fsck and "broken" not in fsck and "dangling" not in fsck,
              "git fsck finds nothing wrong", fsck)
        objects, _ = timed(sess, G + " -C /src count-objects -v", "git count-objects")
        m = re.search(r"^count: (\d+)$", objects, re.M)
        check(m is not None and int(m.group(1)) >= src_files and "garbage: 0" in objects,
              f"git count-objects: {m.group(1) if m else '?'} loose objects, one for each file and more for the directories and the commit", objects)
        listed, _ = timed(sess, G + " -C /src ls-files", "git ls-files")
        names = listed.splitlines()
        check(names == src_names,
              f"git ls-files names the {src_files} files of the source, each by its name, as the host put them on the disk",
              f"{len(names)} lines against {src_files} files\n{listed[:300]}\n...\n{listed[-300:]}")

        # --- 2. what changed is seen, and comes back from an object
        before = said(sess.run("sha256sum /src/bin/echo.c")).split()[0]
        sess.run("echo changed on Malix >> /src/bin/echo.c")
        changed = said(sess.run("sha256sum /src/bin/echo.c")).split()[0]
        status, _ = timed(sess, G + " -C /src status --short", "git status of a changed file")
        check(changed != before and status == " M bin/echo.c", "a file changed is seen as changed", status)
        back, _ = timed(sess, G + " -C /src checkout -- bin/echo.c", "git checkout")
        after = said(sess.run("sha256sum /src/bin/echo.c")).split()[0]
        status, _ = timed(sess, G + " -C /src status --short", "git status after")
        check(back == "" and after == before and status == "",
              "and git checkout gives the file back from its object, to the byte", f"{back[-300:]} {after[:8]} {status}")
        sess.run("echo made on Malix > /src/made-on-malix.txt")
        status, _ = timed(sess, G + " -C /src status --short", "git status of a file made")
        check(status == "?? made-on-malix.txt", "a file made is untracked", status)
        sess.run("rm /src/made-on-malix.txt")
        sess.check_kernel_log("the first boot")
        print("[pass] the kernel answered every call git made, without a word")
        sess.poweroff()
        sess.close()
        sess = None

        # --- 3. the disk after the stop, read by the host
        part = partition(disk, work)
        rc, out, _ = dt.run(["e2fsck", "-fn", part])
        check(rc == 0, "e2fsck -fn of the partition after the first stop: clean", out[-600:])
        ref = dump(part, "/src/.git/refs/heads/main", os.path.join(work, "main")).decode().strip()
        check(ref.startswith(head) and len(ref) == 40,
              "the host's debugfs reads the head of the branch out of the disk: the commit the machine said", ref)
        obj = dump(part, f"/src/.git/objects/{ref[:2]}/{ref[2:]}", os.path.join(work, "commit"))
        commit_text = zlib.decompress(obj).decode(errors="replace")
        check(MESSAGE in commit_text and "author Malix on Malix <malix@malix>" in commit_text,
              "and the commit object, as git wrote it: zlib, and what it says", commit_text[:300])

        # --- 4. started again: the repository is there, and gets a second commit
        sess, _ = boot(elf, disk, 256)
        status, _ = timed(sess, G + " -C /src status", "git status, started again")
        check("On branch main" in status and "nothing to commit, working tree clean" in status,
              "started again, the repository is there and clean", status)
        log, _ = timed(sess, G + " --no-pager -C /src log --oneline", "git log, started again")
        check(log.startswith(head), "with its commit in the log", log)
        fsck, _ = timed(sess, G + " -C /src fsck", "git fsck, started again")
        check("error" not in fsck and "missing" not in fsck, "and git fsck finds nothing wrong", fsck)
        sess.run("echo made on Malix > /src/made-on-malix.txt")
        sess.run(G + " -C /src add made-on-malix.txt")
        commit, _ = timed(sess, G + " -C /src commit -m '" + SECOND + "'", "the second commit")
        m = re.search(r"\[main ([0-9a-f]{7,40})\] " + re.escape(SECOND), commit)
        check(m is not None and "1 file changed" in commit, "a second commit is made on Malix", commit)
        head2 = m.group(1) if m else ""
        count, _ = timed(sess, G + " -C /src rev-list --count HEAD", "git rev-list")
        check(count == "2", "and the branch has two commits", count)
        log, _ = timed(sess, G + " --no-pager -C /src log --oneline", "git log of two")
        check(log.splitlines()[0].startswith(head2) and log.splitlines()[1].startswith(head), "and the log names both, the new first", log)
        sess.check_kernel_log("the second boot")
        sess.poweroff()
        sess.close()
        sess = None
        part = partition(disk, work)
        rc, out, _ = dt.run(["e2fsck", "-fn", part])
        check(rc == 0, "e2fsck -fn of the partition after the second stop: clean", out[-600:])
        ref = dump(part, "/src/.git/refs/heads/main", os.path.join(work, "main2")).decode().strip()
        check(ref.startswith(head2) and ref != head, "and the head of the branch on the disk is the second commit", ref)
    finally:
        if sess:
            sess.close()
        shutil.rmtree(work, ignore_errors=True)

    if failures:
        print(f"\n{failures} check(s) failed")
        return 1
    print("\ngit on Malix: all tests passed!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
