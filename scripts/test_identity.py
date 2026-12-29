#!/usr/bin/env python3
"""The identity of a process: who it is, and what the bits of a file say to it.

The kernel had no identity at all: every process was root by default, nothing
was said of a setuid, and the permission bits of a file were recorded and
told and never read.  Debian's vim, through ncurses, asked for setfsuid: it
drops to the real user for the moment it opens the terminfo file, and is
root again after.

A thread is now its user and its group, real, effective and saved, with the
two its files are opened as; a child has its parent's and exec takes the
set-user-id bit of the file.  A file has an owner, the one who made it, and
the bits of its class answer another than root: read, write, run, search, make
a name in a directory, take one away.  A program of the build container's gcc,
linked statically, goes on a small disk and runs on Malix as root, makes files
and users, and asks for what POSIX and Linux promise:

  1.  Root: who it is, that no bit refuses it a read or a write, and that no
      bit lets it run a file that none may run.
  2.  A user, made by setuid: the three classes of bits, on a disk and in the
      tree in RAM; a directory of the way that refuses to be searched; making
      a name where the directory lets it; taking a name away, and the sticky
      bit of /tmp; the bits and the owner changed by the owner only.
  3.  The calls that change an identity, by Linux's rules: what a user may
      keep and may not become, what root may, what setresuid and setreuid
      leave of the saved one, setfsuid telling the one before, an id above
      what a disk keeps.
  4.  exec: a user runs a file that lets it, is refused one that does not,
      and a set-user-id file makes it root for the run, its real user kept:
      access(2) asks the real one, AT_EACCESS the effective one, and the
      idiom of ncurses drops to the real user for a file and is root again.
  5.  After the stop e2fsck -fn is clean, and the disk says of each file who
      owns it: the user's file the user, and the set-user-id file its bits.

Runs inside the build container:  make test-identity
  or directly:  python3 scripts/test_identity.py <build/malix.elf>
"""

import os
import re
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import debian_toolchain as dt  # noqa: E402

TEST_C = r"""
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define USER 1000

/* glibc names setfsuid and setfsgid no more: they are asked of the kernel
 * as Debian's ncurses asks them, through the library's own way */
static int set_fsuid(uid_t id) { return (int)syscall(SYS_setfsuid, id); }
static int set_fsgid(gid_t id) { return (int)syscall(SYS_setfsgid, id); }

/* the name of what a call answered: ok, or the error */
static const char *ans(int rc) {
    if (rc == 0) return "ok";
    switch (errno) {
    case EACCES: return "EACCES";
    case EPERM:  return "EPERM";
    case ENOENT: return "ENOENT";
    case EINVAL: return "EINVAL";
    case EISDIR: return "EISDIR";
    case ENOTDIR: return "ENOTDIR";
    default:     return "other";
    }
}

/* what NAME's call answered, on a line of its own */
#define TRY(name, call) do { \
    errno = 0; \
    int r_ = (int)(call); \
    printf("%s: %s\n", name, ans(r_)); \
} while (0)

/* setfsuid of -1 changes nothing and tells the one there is */
static unsigned fs_id(int user) {
    return user ? (unsigned)set_fsuid((uid_t)-1) : (unsigned)set_fsgid((gid_t)-1);
}

/* the eight of a thread: user, effective, saved, for files; and its group's */
static void ids(const char *tag) {
    uid_t r, e, s;
    gid_t gr, ge, gs;
    getresuid(&r, &e, &s);
    getresgid(&gr, &ge, &gs);
    printf("the eight of %s: %u %u %u %u %u %u %u %u\n", tag, (unsigned)r, (unsigned)e, (unsigned)s, fs_id(1),
           (unsigned)gr, (unsigned)ge, (unsigned)gs, fs_id(0));
}

static int open_try(const char *path, int flags, int mode) {
    errno = 0;
    int fd = open(path, flags, mode);
    if (fd >= 0) {
        close(fd);
        return 0;
    }
    return -1;
}

/* the owner, the group and the bits of a file, as stat tells them */
static void stat_show(const char *name, const char *path) {
    struct stat st;
    errno = 0;
    if (stat(path, &st) < 0) {
        printf("%s: %s\n", name, ans(-1));
        return;
    }
    printf("%s: %u %u %04o\n", name, (unsigned)st.st_uid, (unsigned)st.st_gid,
           (unsigned)(st.st_mode & 07777));
}

static int try_stat(const char *path) {
    struct stat st;
    errno = 0;
    return stat(path, &st);
}

static void make(const char *path, int flags, int mode, const char *text) {
    int fd = open(path, flags, mode);
    if (fd < 0) {
        printf("make %s: %s\n", path, ans(-1));
        return;
    }
    if (text && write(fd, text, strlen(text)) < 0) {
        printf("write %s: %s\n", path, ans(-1));
    }
    close(fd);
}

/* a file of TEXT and MODE, its bits set as named and not less the umask */
static void file_of(const char *path, int mode, const char *text) {
    make(path, O_WRONLY | O_CREAT | O_TRUNC, mode, text);
    if (chmod(path, mode) < 0) {
        printf("chmod %s: %s\n", path, ans(-1));
    }
}

static void copy(const char *from, const char *to, int mode) {
    static char buf[65536];
    int in = open(from, O_RDONLY);
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    ssize_t n;
    int bad = (in < 0 || out < 0);
    while (!bad && (n = read(in, buf, sizeof buf)) > 0) {
        if (write(out, buf, (size_t)n) != n) {
            bad = 1;
        }
    }
    if (in >= 0) close(in);
    if (out >= 0) close(out);
    printf("copy %s: %s\n", to, ans(bad ? -1 : chmod(to, mode)));
}

/* fork: the child does PART as root and goes */
static void in_a_child(void (*part)(void)) {
    pid_t pid = fork();
    if (pid == 0) {
        part();
        _exit(0);
    }
    int st;
    waitpid(pid, &st, 0);
}

/* fork: the child becomes USER, does PART and goes */
static void as_user(void (*part)(void)) {
    pid_t pid = fork();
    if (pid == 0) {
        setgid(USER);
        setuid(USER);
        part();
        _exit(0);
    }
    int st;
    waitpid(pid, &st, 0);
}

/* a child that execs PATH as USER, or as root where USER_IT is 0; where the
 * exec is refused the child says so under NAME and goes */
static void exec_as(const char *name, const char *path, const char *tag, int user_it) {
    pid_t pid = fork();
    if (pid == 0) {
        if (user_it) {
            setgid(USER);
            setuid(USER);
        }
        char *av[3] = { (char *)path, (char *)tag, NULL };
        execv(path, av);
        printf("%s: %s\n", name, ans(-1));
        _exit(127);
    }
    int st;
    waitpid(pid, &st, 0);
}

/* what the program says of itself run by a user, as the copy TAG it was:
 * plain, or a set-user-id one.  Every line is TAG's own. */
static void run_as(const char *tag) {
    char line[96];
#define LN(part) (snprintf(line, sizeof line, "%s: %s", tag, part), line)
    ids(tag);
    TRY(LN("the secret file"), open_try("/disk/w/secret", O_RDONLY, 0));
    TRY(LN("access by the real user"), access("/disk/w/secret", R_OK));
    TRY(LN("access by the effective one"), faccessat(AT_FDCWD, "/disk/w/secret", R_OK, AT_EACCESS));
    /* the idiom of ncurses: the real user for a file, and root again.  The
     * class of the bits is the real user's now; root, by its effective user,
     * is refused nothing all the same */
    printf("%s: %u\n", LN("setfsuid the real user, told the one before"), (unsigned)set_fsuid(getuid()));
    TRY(LN("the secret file as the real user"), open_try("/disk/w/secret", O_RDONLY, 0));
    printf("%s: %u\n", LN("setfsuid the effective one, told the one before"), (unsigned)set_fsuid(geteuid()));
    TRY(LN("the secret file again"), open_try("/disk/w/secret", O_RDONLY, 0));
    TRY(LN("setuid 0"), setuid(0));
    ids(LN("ids after setuid 0"));
#undef LN
}

static void user_part(void) {
    ids("user");
    TRY("user: getuid", getuid() == USER ? 0 : -1);
    TRY("user: a file of 0600 of root, read", open_try("/disk/w/secret", O_RDONLY, 0));
    TRY("user: a file of 0644 of root, read", open_try("/disk/w/ro", O_RDONLY, 0));
    TRY("user: a file of 0644 of root, write", open_try("/disk/w/ro", O_WRONLY, 0));
    TRY("user: a file of 0666, read and write", open_try("/disk/w/all", O_RDWR, 0));
    TRY("user: a file of 0640 of its group, read", open_try("/disk/w/grp", O_RDONLY, 0));
    TRY("user: a file of 0640 of its group, write", open_try("/disk/w/grp", O_WRONLY, 0));
    TRY("user: a file of 0604 of its group, read, its class alone answering",
        open_try("/disk/w/others", O_RDONLY, 0));
    TRY("user: make a name in a directory of 0755 of root", open_try("/disk/w/home/mine", O_CREAT | O_WRONLY, 0666));
    TRY("user: make a name in a directory of 0777", open_try("/disk/w/open/mine", O_CREAT | O_WRONLY, 0666));
    stat_show("user: the file it made, owner and bits", "/disk/w/open/mine");
    TRY("user: a directory of 0700 of root, chdir", chdir("/disk/w/private"));
    TRY("user: a file in it, open", open_try("/disk/w/private/in", O_RDONLY, 0));
    TRY("user: a file in it, stat", try_stat("/disk/w/private/in"));
    TRY("user: take a name away in a directory of 0755 of root", unlink("/disk/w/ro"));
    TRY("user: take its own name away", unlink("/disk/w/open/mine"));
    TRY("user: take root's name away in /tmp", unlink("/tmp/rootfile"));
    make("/tmp/mine", O_CREAT | O_WRONLY, 0666, "mine\n");
    stat_show("user: a file of the tree in RAM, owner and bits", "/tmp/mine");
    TRY("user: take its own name away in /tmp", unlink("/tmp/mine"));
    TRY("user: a file of 0600 of root in the tree in RAM", open_try("/tmp/secret", O_RDONLY, 0));
    TRY("user: /dev/null, write", open_try("/dev/null", O_WRONLY, 0));
    TRY("user: chmod a file of root", chmod("/disk/w/ro", 0666));
    make("/disk/w/open/mine", O_CREAT | O_WRONLY, 0600, "x");
    TRY("user: chmod its own file", chmod("/disk/w/open/mine", 0644));
    stat_show("user: its file after the chmod", "/disk/w/open/mine");
    TRY("user: chown a file of root", chown("/disk/w/ro", USER, USER));
    TRY("user: chown its own file to another user", chown("/disk/w/open/mine", USER + 1, (gid_t)-1));
    TRY("user: chown its own file's group to its own", chown("/disk/w/open/mine", (uid_t)-1, USER));
    TRY("user: setuid 0", setuid(0));
    TRY("user: setuid 12345", setuid(12345));
    TRY("user: setuid itself", setuid(USER));
    printf("user: setfsuid 0, told the one before: %u\n", (unsigned)set_fsuid(0));
    printf("user: setfsuid of -1: %u\n", fs_id(1));
    TRY("user: setgid 0", setgid(0));
    printf("user: getgroups: %d\n", getgroups(0, NULL));
    TRY("user: mkdir in /tmp", mkdir("/tmp/udir", 0777));
    stat_show("user: the directory it made", "/tmp/udir");
    TRY("user: chdir into it", chdir("/tmp/udir"));
    TRY("user: rmdir it", rmdir("/tmp/udir"));
}

/* the same user, once root has opened the directory to 0755 */
static void opened_part(void) {
    TRY("user: the directory of 0755, chdir", chdir("/disk/w/private"));
    TRY("user: a file in it, stat now", try_stat("/disk/w/private/in"));
    TRY("user: a file in it, read now", open_try("/disk/w/private/in", O_RDONLY, 0));
    TRY("user: make a name in a directory of 0755", open_try("/disk/w/private/new", O_CREAT | O_WRONLY, 0666));
}

/* root's own changes, in a child of its own: what it may make of itself */
static void root_part(void) {
    TRY("root child: setresuid 0, 1000, 0", setresuid(0, 1000, 0));
    ids("root child after setresuid 0, 1000, 0");
    /* not root any more, its files are opened as its fsuid: which may be its
     * saved one, 0, and then the file of root is its owner's */
    printf("root child: setfsuid to its saved 0, told the one before: %u\n", (unsigned)set_fsuid(0));
    TRY("root child: the secret file as fsuid 0", open_try("/disk/w/secret", O_RDONLY, 0));
    printf("root child: setfsuid back to 1000, told the one before: %u\n", (unsigned)set_fsuid(1000));
    TRY("root child: the secret file as fsuid 1000", open_try("/disk/w/secret", O_RDONLY, 0));
    ids("root child after setfsuid back to 1000");
    TRY("root child: then setresuid 5, 5, 5", setresuid(5, 5, 5));
    TRY("root child: setresuid -1, 0, -1, back to the saved one", setresuid((uid_t)-1, 0, (uid_t)-1));
    ids("root child after setresuid -1, 0, -1");
    TRY("root child: setreuid -1, 1000", setreuid((uid_t)-1, 1000));
    ids("root child after setreuid -1, 1000");
    TRY("root child: setuid 0, its real one", setuid(0));
    ids("root child after setuid 0");
    TRY("root child: setregid -1, 7", setregid((gid_t)-1, 7));
    ids("root child after setregid -1, 7");
    TRY("root child: setresgid -1, 0, -1", setresgid((gid_t)-1, 0, (gid_t)-1));
    ids("root child after setresgid -1, 0, -1");
    TRY("root child: setgid 65536", setgid(65536));
}

int main(int argc, char **argv) {
    if (argc > 1) {
        run_as(argv[1]);
        return 0;
    }
    const char *me = argc > 0 ? argv[0] : "/disk/w/identityw";
    ids("root");
    file_of("/disk/w/secret", 0600, "the secret\n");
    file_of("/disk/w/ro", 0644, "read only\n");
    file_of("/disk/w/all", 0666, "all\n");
    file_of("/disk/w/grp", 0640, "group\n");
    file_of("/disk/w/others", 0604, "others\n");
    chown("/disk/w/grp", 0, USER);
    chown("/disk/w/others", 0, USER);
    mkdir("/disk/w/home", 0755);
    mkdir("/disk/w/open", 0777);
    mkdir("/disk/w/private", 0700);
    chmod("/disk/w/home", 0755);
    chmod("/disk/w/open", 0777);
    chmod("/disk/w/private", 0700);
    file_of("/disk/w/private/in", 0644, "in\n");
    file_of("/tmp/rootfile", 0644, "root's\n");
    file_of("/tmp/secret", 0600, "secret\n");
    file_of("/disk/w/zero", 0000, "");
    copy(me, "/disk/w/plain", 0755);
    copy(me, "/disk/w/suid", 04755);
    copy(me, "/disk/w/noexec", 0600);
    copy(me, "/disk/w/nox", 0644);

    /* --- 1. root */
    TRY("root: a file of 0000, read and write", open_try("/disk/w/zero", O_RDWR, 0));
    exec_as("root: a file of 0000, run", "/disk/w/zero", "zero", 0);
    exec_as("root: a file of 0600 with no x bit, run", "/disk/w/secret", "secret", 0);

    /* fchownat with AT_SYMLINK_NOFOLLOW, as GNU tar asks of every file it
     * unpacks as root: a directory, a plain file and a link, in the tree in
     * RAM and on the disk.  Until it was answered, the unpacking of a
     * tarball stopped at its first file, and nothing built on Malix */
    mkdir("/tmp/own", 0755);
    file_of("/tmp/own/f", 0644, "f\n");
    chmod("/tmp/own/f", 04755);
    symlink("/tmp/own/f", "/tmp/own/l");
    mkdir("/disk/w/dir", 0755);
    file_of("/disk/w/dir/f", 0644, "f\n");
    TRY("root: fchownat NOFOLLOW, a directory in RAM",
        syscall(SYS_fchownat, AT_FDCWD, "/tmp/own", 1000, 20, AT_SYMLINK_NOFOLLOW));
    TRY("root: fchownat NOFOLLOW, a file in RAM, with the set-user-id bit",
        syscall(SYS_fchownat, AT_FDCWD, "/tmp/own/f", 1001, (gid_t)-1, AT_SYMLINK_NOFOLLOW));
    TRY("root: fchownat NOFOLLOW, a link in RAM",
        syscall(SYS_fchownat, AT_FDCWD, "/tmp/own/l", 1002, 22, AT_SYMLINK_NOFOLLOW));
    TRY("root: fchownat NOFOLLOW, a directory on the disk",
        syscall(SYS_fchownat, AT_FDCWD, "/disk/w/dir", 1003, 23, AT_SYMLINK_NOFOLLOW));
    TRY("root: fchownat NOFOLLOW, a file on the disk",
        syscall(SYS_fchownat, AT_FDCWD, "/disk/w/dir/f", 1004, 24, AT_SYMLINK_NOFOLLOW));
    {
        struct stat a, b, c, d, e, t;
        stat("/tmp/own", &a);
        stat("/tmp/own/f", &b);
        lstat("/tmp/own/l", &c);
        stat("/tmp/own/l", &t);     /* the link's target */
        stat("/disk/w/dir", &d);
        stat("/disk/w/dir/f", &e);
        printf("owners through NOFOLLOW: %u %u | %u %u %o | %u %u | %u %u | %u %u | %u %u\n",
               a.st_uid, a.st_gid, b.st_uid, b.st_gid, b.st_mode & 07777, c.st_uid, c.st_gid,
               t.st_uid, t.st_gid, d.st_uid, d.st_gid, e.st_uid, e.st_gid);
    }

    /* --- 2. a user, and the bits */
    as_user(user_part);
    chmod("/disk/w/private", 0755);
    as_user(opened_part);

    /* --- 4. exec */
    exec_as("exec /disk/w/plain", "/disk/w/plain", "plain", 1);
    exec_as("exec /disk/w/suid", "/disk/w/suid", "suid", 1);
    exec_as("exec /disk/w/noexec", "/disk/w/noexec", "noexec", 1);
    exec_as("exec /disk/w/nox", "/disk/w/nox", "nox", 1);

    /* --- 3. root's own changes, in a child */
    in_a_child(root_part);
    ids("root, at the end");
    printf("witness done\n");
    return 0;
}
"""

ID_LINE = re.compile(r"^(\d+) (\d+) (\d+) (\d+) (\d+) (\d+) (\d+) (\d+)$")


def said(out: str) -> str:
    """what the shell printed of a command: without its echo and the prompt after"""
    if "\r\n" in out:
        out = out.split("\r\n", 1)[1]
    return out.rsplit("malix:/# ", 1)[0].strip()


def make_disk(disk: str, files) -> None:
    """a small ext2 disk with FILES, (path here, path on the disk), on it"""
    with tempfile.TemporaryDirectory() as stage:
        for src, rel in files:
            dst = os.path.join(stage, rel)
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            shutil.copyfile(src, dst)
            shutil.copymode(src, dst)
        subprocess.run(["dd", "if=/dev/zero", "of=" + disk, "bs=1M", "count=64", "status=none"], check=True)
        subprocess.run(["mke2fs", "-t", "ext2", "-b", "4096", "-d", stage, "-O", "^dir_index",
                        "-F", "-q", disk], check=True)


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

    work = tempfile.mkdtemp(prefix="malix-identity-")
    sess = None
    try:
        # the program, built by the container's gcc, static: it needs no library on the disk
        src = os.path.join(work, "identityw.c")
        with open(src, "w") as f:
            f.write(TEST_C.lstrip("\n"))
        prog = os.path.join(work, "identityw")
        rc, out, err = dt.run(["gcc", "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-static",
                               "-o", prog, src])
        assert rc == 0, f"gcc did not build the program:\n{out}{err}"
        disk = os.path.join(work, "disk.img")
        make_disk(disk, [(prog, "w/identityw")])
        sess = dt.QemuDiskSession(elf, disk)
        boot = sess.read_until("malix:/# ", 30.0)
        check("[ext2] mounted /disk" in boot and "[KERNEL PANIC]" not in boot,
              "boot: the disk is mounted", boot[-1500:])

        out = said(sess.run("/disk/w/identityw", timeout=180.0))
        # what each line says, by its name: the name runs to the last colon
        lines = dict((k.strip(), v.strip()) for k, v in
                     (l.rsplit(":", 1) for l in out.splitlines() if ": " in l))
        print(out, flush=True)

        def is_(name, want):
            return lines.get(name) == want

        def ids_of(name, want):
            m = ID_LINE.match(lines.get("the eight of " + name, ""))
            return m is not None and tuple(int(g) for g in m.groups()) == tuple(want)

        # --- 1. root
        check(ids_of("root", [0] * 8), "root is 0 in all of its eight", lines)
        check(is_("root: a file of 0000, read and write", "ok"), "no bit refuses root a read or a write of a file of 0000", lines)
        check(is_("root: a file of 0000, run", "EACCES") and is_("root: a file of 0600 with no x bit, run", "EACCES"),
              "and no bit lets root run a file that none may run", lines)
        check(all(is_(f"copy /disk/w/{n}", "ok") for n in ("plain", "suid", "noexec", "nox")),
              "root makes four copies of the program on the disk", lines)
        check(all(is_("root: fchownat NOFOLLOW, " + what, "ok") for what in
                  ("a directory in RAM", "a file in RAM, with the set-user-id bit", "a link in RAM",
                   "a directory on the disk", "a file on the disk")) and
              is_("owners through NOFOLLOW", "1000 20 | 1001 0 755 | 1002 22 | 1001 0 | 1003 23 | 1004 24"),
              "fchownat with AT_SYMLINK_NOFOLLOW, as GNU tar asks of every file it unpacks: the owner and the group "
              "of a directory, a file and a link in the tree in RAM and of two on the disk; the set-user-id bit gone "
              "with the owner of the file; the target of the link left as it was", lines)

        # --- 2. a user, and the bits
        u = USER = 1000
        check(ids_of("user", [u] * 8) and is_("user: getuid", "ok"),
              "a child of root, setgid and setuid to 1000, is 1000 in all of its eight", lines)
        check(is_("user: a file of 0600 of root, read", "EACCES") and is_("user: a file of 0644 of root, read", "ok")
              and is_("user: a file of 0644 of root, write", "EACCES") and is_("user: a file of 0666, read and write", "ok"),
              "a user reads what the others' bits let it read, writes what they let it write, and a file of 0600 of root refuses it", lines)
        check(is_("user: a file of 0640 of its group, read", "ok") and is_("user: a file of 0640 of its group, write", "EACCES")
              and is_("user: a file of 0604 of its group, read, its class alone answering", "EACCES"),
              "a file of its group answers by the group's bits alone: 0640 is read and not written, and 0604 is not read though the others' bits would let it", lines)
        check(is_("user: make a name in a directory of 0755 of root", "EACCES") and
              is_("user: make a name in a directory of 0777", "ok") and
              is_("user: the file it made, owner and bits", f"{u} {u} 0644"),
              "a name is made where the directory lets everyone write, and is the user's, with the bits asked for less the umask", lines)
        check(is_("user: a directory of 0700 of root, chdir", "EACCES") and is_("user: a file in it, open", "EACCES")
              and is_("user: a file in it, stat", "EACCES"),
              "a directory of 0700 of root does not let a user search it: chdir, open and stat of a file in it are EACCES", lines)
        check(is_("user: take a name away in a directory of 0755 of root", "EACCES") and is_("user: take its own name away", "ok")
              and is_("user: take root's name away in /tmp", "EPERM") and is_("user: take its own name away in /tmp", "ok"),
              "a name is taken away by one the directory lets write, and in /tmp, which keeps names for their owners, only by the owner", lines)
        check(is_("user: a file of the tree in RAM, owner and bits", f"{u} {u} 0644") and
              is_("user: a file of 0600 of root in the tree in RAM", "EACCES") and is_("user: /dev/null, write", "ok"),
              "the tree in RAM answers the same: the user's file is its, a file of 0600 of root refuses it, and /dev/null takes its write", lines)
        check(is_("user: chmod a file of root", "EPERM") and is_("user: chmod its own file", "ok") and
              is_("user: its file after the chmod", f"{u} {u} 0644"),
              "the bits of a file are changed by its owner or by root: a user changes its own file's and is refused root's", lines)
        check(is_("user: chown a file of root", "EPERM") and is_("user: chown its own file to another user", "EPERM") and
              is_("user: chown its own file's group to its own", "ok"),
              "chown: root's file is not the user's to give, the owner does not make it another's, and its group it may name", lines)
        check(is_("user: mkdir in /tmp", "ok") and is_("user: the directory it made", f"{u} {u} 0755") and
              is_("user: chdir into it", "ok") and is_("user: rmdir it", "ok"),
              "a directory is made and taken away in the tree in RAM, with the bits of a directory less the umask", lines)

        # the directory opened to 0755
        check(is_("user: the directory of 0755, chdir", "ok") and is_("user: a file in it, stat now", "ok") and
              is_("user: a file in it, read now", "ok") and is_("user: make a name in a directory of 0755", "EACCES"),
              "the same directory at 0755 is searched and its files are read, and no name is made in it", lines)

        # --- 3. the calls that change an identity
        check(is_("user: setuid 0", "EPERM") and is_("user: setuid 12345", "EPERM") and is_("user: setuid itself", "ok")
              and is_("user: setfsuid 0, told the one before", str(u)) and is_("user: setfsuid of -1", str(u))
              and is_("user: setgid 0", "EPERM") and is_("user: getgroups", "0"),
              "a user does not become root or anyone else by setuid, setgid or setfsuid, and setfsuid tells the one before", lines)
        check(is_("root child: setresuid 0, 1000, 0", "ok") and ids_of("root child after setresuid 0, 1000, 0", [0, 1000, 0, 1000, 0, 0, 0, 0])
              and is_("root child: then setresuid 5, 5, 5", "EPERM"),
              "root makes its effective user 1000 and keeps 0 as the real and the saved one; from there it is not root any more", lines)
        check(is_("root child: setresuid -1, 0, -1, back to the saved one", "ok") and
              ids_of("root child after setresuid -1, 0, -1", [0, 0, 0, 0, 0, 0, 0, 0]),
              "the saved one is had again for the effective one", lines)
        check(is_("root child: setreuid -1, 1000", "ok") and ids_of("root child after setreuid -1, 1000", [0, 1000, 1000, 1000, 0, 0, 0, 0])
              and is_("root child: setuid 0, its real one", "ok") and ids_of("root child after setuid 0", [0, 0, 1000, 0, 0, 0, 0, 0]),
              "setreuid to what the real one is not makes it the saved one too; setuid may go back to the real one, and the saved one stays", lines)
        check(is_("root child: setregid -1, 7", "ok") and ids_of("root child after setregid -1, 7", [0, 0, 1000, 0, 0, 7, 7, 7])
              and is_("root child: setresgid -1, 0, -1", "ok") and ids_of("root child after setresgid -1, 0, -1", [0, 0, 1000, 0, 0, 0, 7, 0]),
              "the groups go the same way: setregid as root, then back to the real one with the saved one kept", lines)
        check(is_("root child: setgid 65536", "EINVAL"), "a disk keeps sixteen bits of an id: 65536 is EINVAL", lines)

        # --- 4. exec
        check(ids_of("plain", [u] * 8) and is_("plain: the secret file", "EACCES"),
              "a user runs a copy of the program that lets everyone run it, and is still itself", lines)
        check(ids_of("suid", [u, 0, 0, 0, u, u, u, u]) and is_("suid: the secret file", "ok"),
              "a copy with the set-user-id bit makes the user root for the run, its real user kept", lines)
        check(is_("suid: access by the real user", "EACCES") and is_("suid: access by the effective one", "ok")
              and is_("plain: access by the real user", "EACCES") and is_("plain: access by the effective one", "EACCES"),
              "access(2) asks the bits with the real user, and AT_EACCESS with the effective one", lines)
        check(is_("suid: setfsuid the real user, told the one before", "0") and is_("suid: the secret file as the real user", "ok")
              and is_("suid: setfsuid the effective one, told the one before", str(u)) and is_("suid: the secret file again", "ok"),
              "the idiom of ncurses, setfsuid to the real user and back: it tells the one before each time; root, by its effective user, is refused nothing all the while", lines)
        check(is_("root child: setfsuid to its saved 0, told the one before", str(u)) and is_("root child: the secret file as fsuid 0", "ok")
              and is_("root child: setfsuid back to 1000, told the one before", "0") and is_("root child: the secret file as fsuid 1000", "EACCES")
              and ids_of("root child after setfsuid back to 1000", [0, 1000, 0, 1000, 0, 0, 0, 0]),
              "a thread that is not root opens its files as its fsuid: as its saved 0 the file of root is its owner's, as 1000 it is refused, and its eight are as they were", lines)
        check(is_("suid: setuid 0", "ok") and ids_of("suid: ids after setuid 0", [0, 0, 0, 0, u, u, u, u])
              and is_("plain: setuid 0", "EPERM") and ids_of("plain: ids after setuid 0", [u, u, u, u, u, u, u, u]),
              "a set-user-id program may become root whole; the other may not", lines)
        check(is_("exec /disk/w/noexec", "EACCES") and is_("exec /disk/w/nox", "EACCES"),
              "a user is refused a file of 0600 and one of 0644 of root: EACCES", lines)
        check(is_("exec /disk/w/plain", "ok") is False and is_("exec /disk/w/suid", "ok") is False,
              "and the two that let it were run, not refused", lines)
        check(ids_of("root, at the end", [0] * 8) and "witness done" in out, "root is itself at the end of its children", lines)

        sess.check_kernel_log("the identity suite")
        print("[pass] the kernel answered every call the witness made, without a word")
        sess.poweroff()
        sess.close()
        sess = None
        print("[pass] clean PSCI poweroff")

        # --- 5. the disk after the stop
        rc, out, _ = dt.run(["e2fsck", "-fn", disk])
        check(rc == 0, "e2fsck -fn of the disk after the stop: clean", out[-600:])
        owners = {}
        for rel in ("secret", "open/mine", "suid", "grp"):
            rc, out, _ = dt.run(["debugfs", "-R", f"stat /w/{rel}", disk])
            m = re.search(r"Mode:\s+([0-7]+).*?User:\s+(\d+)\s+Group:\s+(\d+)", out, re.S)
            owners[rel] = (int(m.group(1), 8), int(m.group(2)), int(m.group(3))) if m else None
        check(owners["secret"] == (0o600, 0, 0), "the disk says of root's file that root owns it, 0600", owners)
        check(owners["open/mine"] == (0o644, u, u), "and of the file the user made, that the user owns it, 0644", owners)
        check(owners["suid"] == (0o4755, 0, 0), "and of the set-user-id copy, 4755, of root", owners)
        check(owners["grp"] == (0o640, 0, u), "and of the file given to the group of 1000, its bits whole", owners)
    finally:
        if sess:
            sess.close()
        shutil.rmtree(work, ignore_errors=True)

    if failures:
        print(f"\n{failures} check(s) failed")
        return 1
    print("\nthe identity of a process on Malix: all tests passed!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
