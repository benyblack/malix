#!/usr/bin/env python3
"""vim on Malix: the editor of Debian on the screen of its console.

The third program of the third station.  It asked for three pieces the kernel
did not have, and each is in: who a thread is, since a program of Debian's
looks its files up as the user it runs as and opens a window on the screen as
the terminal it is told of; the timers of POSIX and a signal that carries
something, since vim makes a timer of its own when it draws its first screen;
and kill(0, sig), which goes to the group of the caller, since vim stops
itself with it.

A system disk is made as make system makes one, with Debian's vim on it at
the paths Debian gives it: the program, called vim.basic, with a link named
vim beside it; its runtime, 2231 files that it reads for the syntax and the
help; the entries of two terminals; and beside them Debian's dash, which a
command run from vim asks for, and coreutils' env, which names the terminal
and the shell on the shell's line, Malix's own shell having no variables.
Booted with root=vblk0p1:

  1.  What it is: --version, as the container's says it.
  2.  Ex mode, without a screen: a file made of three lines, and every
      "vim" of a file of the documentation made "VIM", byte for byte as
      the container's vim makes it.
  3.  The screen: the file drawn on the alternate screen; a command of the
      shell from the editor, listing the swap file beside the file; a line
      put in and the file written, with what vim says of it.
  4.  The syntax of C in three colours.
  5.  The help: insert.txt, read only, beside the file, in a split.
  6.  Recovery: a vim killed with its text in the swap file and none in the
      file, and the next vim bringing the text back and writing it; the
      swap file stays, as it does on Linux.
  7.  Two files in diff mode.
  8.  Ctrl-Z: vim stops itself, the shell tells of it and lists it, and fg
      brings the screen back.
  9.  The file of viminfo, kept with the marks of the file in it.
  10. A file of 9880 lines, the options of vim, on the screen, to its last
      line.
  11. After the stop e2fsck -fn says the partition is clean, and the files
      are as Malix said and the container's vim says.

usage: test_vim.py <kernel.elf> <kernel.img>
"""

import os
import re
import select
import shutil
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import debian_toolchain as dt  # noqa: E402
import install as installer  # noqa: E402

SIZE_MIB = 320
VIM = "/usr/bin/vim"
EX = VIM + " -u NONE -i NONE -es"   # ex mode: no vimrc, no viminfo, nothing said
SCREEN = "/usr/bin/env TERM=xterm SHELL=/usr/bin/dash " + VIM   # on the screen
W = "/root/w"
DOC = "/usr/share/vim/vim91/doc"
ANSI = re.compile(r"\x1b\[[0-9;?]*[a-zA-Z]|\x1b[>=][0-9;]*m?|\x1b.")
JOB_NOTICE = re.compile(r"^\[\d+\]\+ (Done|Killed) ")
STOPPED_JOB = re.compile(r"\[\d+\]\+?\s+Stopped\s+" + re.escape(SCREEN + " -u NONE -i NONE"))


def said(out: str, cmd: str, ended: list) -> str:
    """what the shell printed of CMD: from after its echo, which the terminal
    gives back as it is typed, to the prompt after, without the colours a
    terminal is given and the telling of a background job that ended, which
    the shell prints before the prompt: each of those goes to ENDED"""
    at = out.find(cmd)
    if at >= 0:
        out = out[at + len(cmd):]
    text = ANSI.sub("", out).replace("\r", "").rsplit("malix:/# ", 1)[0].strip("\n")
    kept = []
    for line in text.splitlines():
        if JOB_NOTICE.match(line):
            ended.append(line)
        else:
            kept.append(line)
    return "\n".join(kept)


def shown(raw: str) -> str:
    """the text of what the console gave, without what a terminal is told"""
    return ANSI.sub("", raw).replace("\r", "")


def put_vim(stage: str) -> None:
    """Debian's vim into the staged tree of a system disk, at its paths, and
    the link by which it is called"""
    for src, rel in dt.vim_files():
        dst = os.path.join(stage, rel)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copy2(src, dst)
    os.symlink("vim.basic", os.path.join(stage, "usr/bin/vim"))


def ex(commands, path: str) -> str:
    """the line of the shell that runs vim in ex mode on PATH, with each of
    COMMANDS as a -c, in single quotes as the shell takes them"""
    return EX + "".join(" -c '" + c + "'" for c in commands) + " " + path


def main() -> int:
    if len(sys.argv) != 3:
        print(f"usage: {sys.argv[0]} <build/malix.elf> <build/malix.img>", file=sys.stderr)
        return 2
    elf, img = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    failures = 0

    def check(cond, message, detail=""):
        nonlocal failures
        print(("[pass] " if cond else "[fail] ") + message +
              ("" if cond else "  " + str(detail)[-1800:]), flush=True)
        if not cond:
            failures += 1

    rc, host_version, _ = dt.run([VIM, "--version"])
    assert rc == 0 and host_version.strip(), "the build image has no vim: make docker-image builds it again"
    host_version = host_version.strip()

    work = tempfile.mkdtemp(prefix="malix-vim-")
    sess = None
    ended = []   # the background jobs the shell has told of, in their order

    def timed(cmd, what, timeout=300.0):
        t0 = time.monotonic()
        out = sess.run(cmd, timeout=timeout)
        took = time.monotonic() - t0
        print(f"[time] {what}: {took:.2f} s", flush=True)
        return said(out, cmd, ended), took

    def keys(data: bytes) -> None:
        """what is typed when a program has the console: the shell is not
        reading, and nothing is echoed"""
        os.write(sess.master_fd, data)

    def settle(sec: float) -> str:
        """what the console gives in the next SEC seconds"""
        buf = ""
        end = time.monotonic() + sec
        while True:
            left = end - time.monotonic()
            if left <= 0:
                break
            rlist, _, _ = select.select([sess.master_fd], [], [], min(left, 0.2))
            if not rlist:
                continue
            try:
                chunk = os.read(sess.master_fd, 65536)
            except OSError:
                break
            if not chunk:
                break
            text = chunk.decode("utf-8", errors="replace")
            buf += text
            sess.transcript.append(text)
        return buf

    def until(marker: str, what: str, timeout=60.0, rest=0.6) -> str:
        """what the console gives up to MARKER and a little after it"""
        try:
            out = sess.read_until(marker, timeout=timeout)
        except RuntimeError:
            check(False, f"the console says {what}: {marker!r} never came")
            raise
        return out + settle(rest)

    def leaves_screen(out: str) -> bool:
        return "\x1b[?1049l" in out

    def enters_screen(out: str) -> bool:
        return "\x1b[?1049h" in out

    try:
        print(f"[test-vim] Making a system disk with the tree {os.path.basename(elf)} carries, and Debian's vim on it...",
              flush=True)
        disk = os.path.join(work, "system.img")
        stage = os.path.join(work, "stage")
        installer.stage_tree(stage, elf, img)
        put_vim(stage)
        installer.write_disk(disk, stage, SIZE_MIB)

        # what the container's own vim makes of the same edits, for the end
        host_dir = os.path.join(work, "host")
        os.makedirs(host_dir)
        host_help = os.path.join(host_dir, "help.txt")
        shutil.copy2(os.path.join(DOC, "usr_01.txt"), host_help)
        rc, _, err = dt.run([VIM, "-u", "NONE", "-i", "NONE", "-es", "-c", "%s/vim/VIM/g", "-c", "wq", host_help],
                            cwd=host_dir)
        assert rc == 0, f"the container's vim did not edit help.txt: rc {rc}\n{err}"
        with open(host_help, "rb") as f:
            host_help_bytes = f.read()
        assert b"VIM" in host_help_bytes, "the container's vim made no substitution in help.txt"
        with open(os.path.join(DOC, "insert.txt"), "rb") as f:
            insert_lines = len(f.read().splitlines())
        insert_bytes = os.path.getsize(os.path.join(DOC, "insert.txt"))
        with open(os.path.join(DOC, "options.txt"), "rb") as f:
            options_text = f.read()
        options_lines = len(options_text.splitlines())
        options_last = options_text.decode("utf-8", "replace").splitlines()[-1]

        # --- 1. what it is
        sess = dt.QemuDiskSession(elf, disk, mem_mb=512, cmdline="root=vblk0p1", ncpus=4)
        out = sess.read_until("malix:/# ", 30.0)
        check("[KERNEL PANIC]" not in out and "[ext2] mounted / from vblk0p1" in out,
              "boot: the partition is the root", out[-1200:])
        version, took = timed(VIM + " --version", "vim --version")
        # to a terminal vim pads the last line of it with a space
        same = [l.rstrip() for l in version.splitlines()] == [l.rstrip() for l in host_version.splitlines()]
        if not same:
            guest_lines, host_lines = version.splitlines(), host_version.splitlines()
            for n, (g, h) in enumerate(zip(guest_lines, host_lines)):
                if g != h:
                    print(f"[note] line {n + 1} of --version differs:\n  guest: {g!r}\n  host:  {h!r}", flush=True)
                    break
            print(f"[note] {len(guest_lines)} lines against {len(host_lines)}", flush=True)
        check(same, f"vim --version says what the container's does, {len(host_version.splitlines())} lines, in {took:.1f} s",
              version)
        patches = host_version.splitlines()[1]
        check(patches in version and "Huge version without GUI" in version and
              'fall-back for $VIM: "/usr/share/vim"' in version,
              f"...{patches}, a huge version without a GUI, its runtime where Debian keeps it", patches)

        # --- 2. ex mode, without a screen
        sess.run("mkdir " + W)
        sess.run("cp " + DOC + "/usr_01.txt " + W + "/help.txt")
        text, took = timed(ex(['call setline(1, ["alpha", "beta", "gamma"])', "wq"], W + "/a.txt"), "making a.txt in ex mode")
        check(text == "", f"vim -es makes a file of three lines, saying nothing, in {took:.1f} s", text)
        text, _ = timed("cat " + W + "/a.txt", "cat a.txt")
        check(text == "alpha\nbeta\ngamma", "the file has the three lines", text)
        text, took = timed(ex(["%s/vim/VIM/g", "wq"], W + "/help.txt"), "every vim of usr_01.txt made VIM")
        check(text == "", f"every \"vim\" of a file of the documentation is made \"VIM\", in {took:.2f} s", text)
        listing, _ = timed("ls -l " + W, "the directory")
        check(re.search(r"\b7319\s+.*help\.txt$", listing, re.M) is not None and "a.txt" in listing,
              "both files are on the disk, usr_01.txt still 7319 bytes", listing)

        # --- 3. the screen
        sess.send(SCREEN + " -u NONE -i NONE " + W + "/a.txt")
        raw = until("gamma", "the file drawn")
        check(enters_screen(raw) and "alpha" in raw and "beta" in raw and raw.count("~") >= 20,
              "the file is drawn on the alternate screen, three lines and the ~ lines under them", shown(raw)[-700:])
        keys(b":!ls -l " + W.encode()); keys(b"\r")
        raw = until("Press ENTER", "a command of the shell from the editor")
        text = shown(raw)
        check(re.search(r"-rw-r--r--\s+4096\s+.*\.a\.txt\.swp", text) is not None and
              re.search(r"-rw-r--r--\s+17\s+.*a\.txt$", text, re.M) is not None,
              ":!ls -l, run by dash, lists the swap file beside the file, a block of 4096 bytes", text[-700:])
        keys(b"\r")
        raw = until("gamma", "back in the editor")
        check("Press ENTER" not in shown(raw) and "alpha" in shown(raw), "and ENTER comes back to the file", shown(raw)[-500:])
        keys(b"Gothird line\x1b")
        raw = until("third line", "a line put in")
        keys(b":w\r")
        raw = until("written", ":w")
        check(re.search(r'"/?[^"]*a\.txt" 4 lines, 28 bytes written', shown(raw)) is not None,
              ":w says the file is written, 4 lines and 28 bytes", shown(raw)[-500:])
        keys(b":q\r")
        out = sess.read_until("malix:/# ", 30.0)
        check(leaves_screen(out), ":q leaves the alternate screen for the shell", shown(out)[-400:])
        text, _ = timed("cat " + W + "/a.txt", "cat a.txt after :w")
        check(text == "alpha\nbeta\ngamma\nthird line", "the file has the fourth line", text)
        listing, _ = timed("ls -l " + W, "the directory after :q")
        check("swp" not in listing and re.search(r"-rw-r--r--\s+28\s+.*a\.txt$", listing, re.M) is not None,
              "and the swap file is gone when vim has left the file", listing)

        # --- 4. the syntax of C
        sess.run("echo 'int main(void) {' > " + W + "/t.c")
        sess.run("echo '    return 0;' >> " + W + "/t.c")
        sess.run("echo '}' >> " + W + "/t.c")
        sess.send(SCREEN + " -u NONE -i NONE -c 'syntax on' -c 'set ft=c' " + W + "/t.c")
        raw = until("return", "the C file drawn with its syntax")
        colours = sorted(set(m.decode() for m in re.findall(rb"\x1b\[[0-9;]*m", raw.encode())))
        check("\x1b[32mint" in raw and "\x1b[33mreturn" in raw and "\x1b[31m0" in raw,
              "the syntax of C is drawn in colours: int green, return yellow, 0 red", f"{colours} {shown(raw)[-500:]}")
        changes = len(re.findall(rb"\x1b\[[0-9;]*m", raw.encode()))
        check(changes >= 12, f"{changes} colour changes on the screen", colours)
        keys(b":qa!\r")
        out = sess.read_until("malix:/# ", 30.0)
        check(leaves_screen(out), "and :qa! comes back to the shell", shown(out)[-400:])

        # --- 5. the help
        sess.send(SCREEN + " -u NONE -i NONE -c 'help insert' " + W + "/a.txt")
        raw = until("*<Insert>*", "the help of insert")
        text = shown(raw)
        check('"insert.txt" [readonly] ' + f"{insert_lines} lines, {insert_bytes} bytes" in text,
              f'the help opens insert.txt, read only: {insert_lines} lines, {insert_bytes} bytes', text[-900:])
        check("insert.txt [Help][RO]" in text and "alpha" in text,
              "in a window beside the file, by its status line", text[-900:])
        keys(b":qa!\r")
        out = sess.read_until("malix:/# ", 30.0)
        check(leaves_screen(out), "and :qa! comes back to the shell", shown(out)[-400:])

        # --- 6. recovery: the text in the swap file, and nowhere else.  The
        # vim in ex mode sets its lines, keeps them in the swap file with
        # :preserve, and sleeps; a block of 4096 bytes is the file made, and
        # more is the text in it
        jobs_before = len(ended)
        sess.run(EX + ' -c \'call setline(1, ["recovered one", "recovered two"])\' -c \'preserve\' -c \'sleep 30\' ' + W + "/b.txt &",
                 timeout=10.0)
        listing, _ = timed("ls -l " + W, "the directory, at once")
        t0 = time.monotonic()
        while time.monotonic() - t0 < 30.0 and not re.search(r"-rw-------\s+(?!4096\s)\d+\s+.*\.b\.txt\.swp$", listing, re.M):
            settle(0.2)
            listing, _ = timed("ls -l " + W, "the directory, looking for the text kept")
        print(f"[time] the swap file has its text after {time.monotonic() - t0:.1f} s of looking", flush=True)
        check(re.search(r"-rw-------\s+12288\s+.*\.b\.txt\.swp$", listing, re.M) is not None and
              not re.search(r" b\.txt$", listing, re.M),
              "a vim in ex mode keeps two lines in its swap file, 12288 bytes, and the file is not there: nothing was written to it", listing)
        jobs_out, _ = timed("jobs", "the jobs")
        m = re.search(r"\[(\d+)\]\s+Running\s+/usr/bin/vim .*recovered one", jobs_out)
        check(m is not None, "and it is a job of the shell, sleeping", jobs_out)
        if m:
            timed(f"kill -9 %{m.group(1)}", "the kill")
        for _ in range(20):
            if len(ended) >= jobs_before + 1:
                break
            timed("echo waiting", "a line while the killed job is told of")
        check(len(ended) >= jobs_before + 1 and "recovered one" in ended[-1], "the shell tells of the killed job", ended[-1:])
        listing, _ = timed("ls -l " + W, "the directory after the kill")
        check(re.search(r"-rw-------\s+12288\s+.*\.b\.txt\.swp$", listing, re.M) is not None,
              "the swap file stays after the kill", listing)
        sess.send(SCREEN + " -u NONE -i NONE -r " + W + "/b.txt")
        raw = until("Press ENTER", "what the recovery says")
        text = shown(raw)
        check(enters_screen(raw) and 'Using swap file "/root/w/.b.txt.swp"' in text and "Recovery completed" in text and
              "STILL RUNNING" not in text,
              "vim -r reads the swap file and recovers, of a process that is gone", text[-900:])
        keys(b"\r")
        raw = until("recovered one", "the text on the screen")
        check("recovered two" in shown(raw), "and the two lines are on the screen",
              re.findall(r".{0,60}recovered.{0,60}", shown(raw)))
        keys(b":wq\r")
        out = sess.read_until("malix:/# ", 30.0)
        text, _ = timed("cat " + W + "/b.txt", "cat b.txt")
        check(text == "recovered one\nrecovered two", "the file is written with what was recovered", text)
        listing, _ = timed("ls -l " + W, "the directory after the recovery")
        check(re.search(r"-rw-r--r--\s+28\s+.* b\.txt$", listing, re.M) is not None and
              re.search(r"-rw-------\s+12288\s+.*\.b\.txt\.swp$", listing, re.M) is not None,
              "the file is 28 bytes on the disk, and the swap file stays, as it does on Linux: vim says one may want to delete it", listing)

        # --- 7. two files in diff mode
        timed(ex(['call setline(1, ["one", "two", "three"])', "wq"], W + "/d1.txt"), "making d1.txt")
        timed(ex(['call setline(1, ["one", "TWO", "three", "four"])', "wq"], W + "/d2.txt"), "making d2.txt")
        sess.send(SCREEN + " -u NONE -i NONE -d " + W + "/d1.txt " + W + "/d2.txt")
        raw = until("Press ENTER", "what it says of the two files")
        text = shown(raw)
        check(enters_screen(raw) and "2 files to edit" in text and '"/root/w/d1.txt" 3 lines, 14 bytes' in text and
              '"/root/w/d2.txt" 4 lines, 19 bytes' in text,
              "two files to edit: it says the lines and bytes of each, and waits for ENTER", text[-600:])
        keys(b"\r")
        raw = until("four", "the diff drawn", rest=1.5)
        text = shown(raw)
        check(W + "/d1.txt" in text and W + "/d2.txt" in text and "two" in text and "TWO" in text and
              "\x1b[41mtwo" in raw and "\x1b[41mTWO" in raw and "\x1b[44mfour" in raw,
              "two files are drawn side by side in diff mode, each by its name: the line that differs marked in both, the added one in the second",
              text[-1500:])
        keys(b":qa!\r")
        out = sess.read_until("malix:/# ", 30.0)
        check(leaves_screen(out), "and :qa! comes back to the shell", shown(out)[-400:])

        # --- 8. stopped with Ctrl-Z, and brought back with fg
        sess.send(SCREEN + " -u NONE -i NONE " + W + "/a.txt")
        raw = until("gamma", "the file drawn again")
        keys(b"\x1a")
        out = sess.read_until("malix:/# ", 30.0) + settle(0.3)
        text = shown(out)
        check(leaves_screen(out) and STOPPED_JOB.search(text) is not None,
              "Ctrl-Z: vim stops itself, leaves the screen, and the shell tells the job stopped", repr(out[-900:]))
        jobs_out, _ = timed("jobs", "the jobs")
        check(STOPPED_JOB.search(jobs_out) is not None, "and `jobs` lists it, stopped", jobs_out)
        sess.send("fg")
        raw = until("gamma", "the screen back")
        check(enters_screen(raw) and "alpha" in raw, "fg brings the screen back, vim continued where it was", shown(raw)[-500:])
        keys(b":q!\r")
        out = sess.read_until("malix:/# ", 30.0)
        check(leaves_screen(out), "and :q! comes back to the shell", shown(out)[-400:])

        # --- 9. the file of viminfo
        # -N: out of the compatible mode, in which vim keeps no viminfo
        sess.send(SCREEN + " -N -u NONE " + W + "/a.txt")
        raw = until("gamma", "the file drawn, with the viminfo kept")
        keys(b"G")
        settle(0.3)
        keys(b":q\r")
        out = sess.read_until("malix:/# ", 30.0)
        check(leaves_screen(out), ":q comes back to the shell", shown(out)[-400:])
        listing, _ = timed("ls -l /.viminfo", "the viminfo")
        check(re.search(r"\.viminfo$", listing, re.M) is not None, "viminfo is written in the home directory, /", listing)
        info, _ = timed("cat /.viminfo", "the viminfo read")
        check("This viminfo file was generated by Vim" in info and "a.txt" in info,
              "and it says what made it, with the file and its mark", info)

        # --- 10. a file of 3500 lines on the screen
        sess.send(SCREEN + " -u NONE -i NONE " + DOC + "/options.txt")
        t0 = time.monotonic()
        raw = until("*options.txt*", "options.txt drawn")
        text = shown(raw)
        check(enters_screen(raw) and
              f'"{DOC}/options.txt" {options_lines} lines, {os.path.getsize(os.path.join(DOC, "options.txt"))} bytes' in text,
              f"a file of {options_lines} lines, {os.path.getsize(os.path.join(DOC, 'options.txt')) // 1000} KB, is opened and drawn", text[-900:])
        keys(b"G")
        raw = until(options_last.strip()[:20], "the last line")
        check(options_last.strip()[:20] in shown(raw), "G goes to its last line", shown(raw)[-500:])
        print(f"[time] options.txt drawn in {time.monotonic() - t0:.2f} s", flush=True)
        keys(b":q!\r")
        out = sess.read_until("malix:/# ", 30.0)
        check(leaves_screen(out), "and :q! comes back to the shell", shown(out)[-400:])

        sess.check_kernel_log("the vim suite")
        print("[pass] the kernel answered every call vim made, without a word")
        sess.poweroff()
        sess.close()
        sess = None

        # --- 11. the disk after the stop
        part = os.path.join(work, "partition.img")
        installer.partition_image(disk, part)
        rc, out, _ = dt.run(["e2fsck", "-fn", part])
        check(rc == 0, "e2fsck -fn of the partition after the stop: clean", out[-600:])
        dumped = {}
        for name in ("a.txt", "help.txt", "b.txt"):
            target = os.path.join(work, "guest-" + name)
            dt.run(["debugfs", "-R", f"dump {W}/{name} {target}", part])
            with open(target, "rb") as f:
                dumped[name] = f.read()
        check(dumped["a.txt"] == b"alpha\nbeta\ngamma\nthird line\n", "a.txt on the disk is as Malix said", dumped["a.txt"])
        check(dumped["b.txt"] == b"recovered one\nrecovered two\n", "b.txt on the disk is what was recovered", dumped["b.txt"])
        check(dumped["help.txt"] == host_help_bytes,
              "help.txt on the disk is byte for byte what the container's own vim makes of the same substitution",
              f"the guest's is {len(dumped['help.txt'])} bytes, the container's {len(host_help_bytes)}")
    finally:
        if sess:
            sess.close()
        shutil.rmtree(work, ignore_errors=True)

    if failures:
        print(f"\n{failures} check(s) failed")
        return 1
    print("\nvim on Malix: all tests passed!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
