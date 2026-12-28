#!/usr/bin/env python3
"""sqlite3 on Malix: a database of Debian's sqlite3, whole, and between processes.

The second program of the third station.  It asked for no call the kernel did
not have, and showed one that was answered with a yes and kept nothing: the
record locks of fcntl, which sqlite takes before every transaction it writes.
With them kept nowhere, two of its processes wrote one database at once, each
told it had committed, and the database was left corrupt.  They are kept now
(kernel/filelock.c), and this suite runs the program itself.

A system disk is made as make system makes one, with Debian's sqlite3 on it at
the paths Debian gives it.  Booted with root=vblk0p1:

  1.  What it is and that it figures: --version, arithmetic and functions, a
      recursive query of a hundred thousand rows.
  2.  A database on the disk: a table with rows, read back by the next
      process; integrity_check; the schema through a pipe.
  3.  WAL mode: rows written and read by the next process, a checkpoint.
  4.  The locks.  One process holds a transaction of 300000 rows open and
      another, beside it, is told database is locked; once the first has
      committed, the second writes.  Then two processes write 200000 rows
      each at once: what each committed is whole, nothing of both is mixed,
      and integrity_check says ok.
  5.  In WAL, with the file of shared memory and the log beside the database
      while a connection is open, a reader beside a writer sees one whole
      state, the one before the commit or the one after, never a malformed
      page.
  6.  What else it does: a sort of 1.2 million rows, FTS5, ATTACH, VACUUM,
      and blobs of 5 MB and 3 MB.
  7.  Its interactive shell: the prompt, column output, the schema, the
      date, a query cut short by Ctrl-C, and a history file kept.
  8.  After the stop e2fsck -fn says the partition is clean, and the host's
      own sqlite opens the database: integrity ok, the rows as Malix said.

usage: test_sqlite.py <kernel.elf> <kernel.img>
"""

import os
import re
import shutil
import sqlite3
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import debian_toolchain as dt  # noqa: E402
import install as installer  # noqa: E402

SIZE_MIB = 256
S = "/usr/bin/sqlite3"
T = "/root/w/t.db"
ANSI = re.compile(r"\x1b\[[0-9;?]*[a-zA-Z]")
JOB_NOTICE = re.compile(r"^\[\d+\]\+ Done ")
CTE100K = "with recursive c(x) as (select 1 union all select x+1 from c where x<100000) select sum(x), count(*) from c;"
CTE12M = ("with recursive c(x) as (select 1 union all select x+1 from c where x<1200000) "
          "select count(*) from (select x from c order by -x limit 5);")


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


def put_sqlite(stage: str) -> None:
    """Debian's sqlite3 into the staged tree of a system disk, at its paths"""
    for src, rel in dt.sqlite_files():
        dst = os.path.join(stage, rel)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copy2(src, dst)


def partition(disk: str, work: str) -> str:
    path = os.path.join(work, "partition.img")
    installer.partition_image(disk, path)
    return path


def boot(elf: str, disk: str, mem_mb: int):
    sess = dt.QemuDiskSession(elf, disk, mem_mb=mem_mb, cmdline="root=vblk0p1", ncpus=4)
    out = sess.read_until("malix:/# ", 30.0)
    assert "[KERNEL PANIC]" not in out, f"Kernel panic at the boot:\n{out[-3000:]}"
    return sess, out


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

    rc, host_version, _ = dt.run([S, "--version"])
    assert rc == 0 and host_version.strip(), "the build image has no sqlite3: make docker-image builds it again"
    host_version = host_version.strip()
    host_short = host_version.split()[0]

    work = tempfile.mkdtemp(prefix="malix-sqlite-")
    sess = None

    ended = []   # the background jobs the shell has told of, in their order

    def timed(cmd, what, timeout=300.0):
        t0 = time.monotonic()
        out = sess.run(cmd, timeout=timeout)
        took = time.monotonic() - t0
        print(f"[time] {what}: {took:.2f} s", flush=True)
        return said(out, cmd, ended), took

    def wait_jobs(before, n, what, limit=240.0):
        """wait for N background jobs, started when ENDED had BEFORE tellings,
        to end: the shell tells of each at a prompt after it, and a sleep
        brings a prompt.  How long the jobs take is the machine's to say."""
        t0 = time.monotonic()
        while len(ended) < before + n and time.monotonic() - t0 < limit:
            said(sess.run("sleep 1", timeout=30.0), "sleep 1", ended)
        took = time.monotonic() - t0
        print(f"[time] {what}: {n} job(s) to end, {took:.1f} s of waiting after the last command", flush=True)
        return len(ended) >= before + n

    def run_sql(database, statement, what, timeout=300.0):
        """a statement given to sqlite3 on the shell's line: in single quotes,
        unless it has one of its own, as the literals of SQL do"""
        quote = '"' if "'" in statement else "'"
        return timed(S + " " + database + " " + quote + statement + quote, what, timeout)

    def sql(statement, what, timeout=300.0):
        return run_sql(T, statement, what, timeout)

    def mem(statement, what, timeout=300.0):
        return run_sql(":memory:", statement, what, timeout)

    def script(name, text):
        """a file of SQL on the disk, written by lines the shell takes"""
        assert "\n" not in text and len(text) < 200
        sess.run("echo '" + text + "' > /root/w/" + name)
        return "/root/w/" + name

    try:
        print(f"[test-sqlite] Making a system disk with the tree {os.path.basename(elf)} carries, and Debian's sqlite3 on it...",
              flush=True)
        disk = os.path.join(work, "system.img")
        stage = os.path.join(work, "stage")
        installer.stage_tree(stage, elf, img)
        put_sqlite(stage)
        installer.write_disk(disk, stage, SIZE_MIB)

        # --- 1. what it is, and that it figures
        sess, out = boot(elf, disk, 256)
        check("[ext2] mounted / from vblk0p1" in out, "boot: the partition is the root", out[-1200:])
        version, _ = timed(S + " --version", "sqlite3 --version")
        check(version == host_version, f"sqlite3 --version says what the container's does: {host_short}", version)
        answer, _ = mem("select 1+1;", "select 1+1")
        check(answer == "2", "select 1+1 gives 2", answer)
        answer, _ = mem('select sqlite_version(), sqrt(25), hex(255), upper("abc"), length("hello");', "functions")
        check(answer == f"{host_short}|5.0|323535|ABC|5", "its version, a square root, a hex, an upper and a length", answer)
        answer, took = mem(CTE100K, "a recursive query of 100000 rows")
        check(answer == "5000050000|100000", f"a recursive query of a hundred thousand rows: the sum and the count, in {took:.1f} s", answer)

        # --- 2. a database on the disk
        sess.run("mkdir /root/w")
        out, _ = sql('create table t(a int, b text); insert into t values(1,"one"),(2,"two"),(3,"three"); select * from t;',
                     "making a table")
        check(out == "1|one\n2|two\n3|three", "a table with three rows is made on the disk, and listed", out)
        listing, _ = timed("ls -l /root/w", "the directory")
        check(re.search(r"\b8192\s+.*\bt\.db$", listing) is not None, "the database is a file of 8192 bytes on the disk", listing)
        counts0 = dt.disk_counts(sess.run("free"))
        answer, _ = sql("select count(*), sum(a), group_concat(b) from t;", "an aggregate")
        check(answer == "3|6|one,two,three", "the next process reads it: count, sum and a group", answer)
        answer, _ = sql("pragma integrity_check;", "integrity_check")
        check(answer == "ok", "integrity_check says ok", answer)
        schema, _ = timed("echo '.schema' | " + S + " " + T, "the schema through a pipe")
        check(schema == "CREATE TABLE t(a int, b text);", "the schema, through a pipe and a dot command", schema)

        # --- 3. WAL
        answer, _ = sql("pragma journal_mode=wal;", "journal_mode=wal")
        check(answer == "wal", "WAL mode is had", answer)
        out, _ = sql('create table p(i int primary key, s text); insert into p values(1,"wal one"),(2,"wal two");',
                     "a table in WAL")
        answer, _ = sql("pragma integrity_check; pragma journal_mode; select count(*) from p;", "in WAL")
        check(answer == "ok\nwal\n2", "integrity ok, the journal WAL, the two rows there", answer)
        a3000 = script("a3000.sql", "insert into p select 10+value, \"w\" from (with recursive v(value) as "
                                     "(select 1 union all select value+1 from v where value<3000) select value from v);")
        timed(S + " " + T + f" '.read {a3000}'", "3000 rows in WAL")
        answer, _ = sql("select count(*), max(i) from p; pragma integrity_check;", "after the 3000")
        check(answer == "3002|3010\nok", "3002 rows, the largest key 3010, integrity ok", answer)
        answer, _ = sql("pragma wal_checkpoint(TRUNCATE);", "a checkpoint")
        check(answer == "0|0|0", "a checkpoint of the whole log: nothing left to write, nothing left in it", answer)
        counts1 = dt.disk_counts(sess.run("free"))
        print(f"[time] so far the disk has {counts1[0] - counts0[0]} reads and {counts1[1] - counts0[1]} writes", flush=True)

        # --- 4. the locks
        answer, _ = sql("pragma journal_mode=delete;", "back to the rollback journal")
        check(answer == "delete", "and back to the rollback journal", answer)
        big = script("big.sql", "begin exclusive; insert into p select 1000000+value, \"a\" from (with recursive v(value) as "
                                "(select 1 union all select value+1 from v where value<300000) select value from v); commit;")
        timed(S + " " + T + f" '.read {big}' &", "the holder started in the background", timeout=5.0)
        jobs = len(ended)
        answer, took = timed(S + " " + T + " 'insert into p values(9999999,\"too late\");'", "a writer beside a holder")
        check("database is locked" in answer and took < 2.0,
              f"while one process holds a transaction open, another is told the database is locked, at once ({took:.2f} s)", answer)
        beside, _ = sql("select count(*) from p;", "a reader beside the holder")
        check(beside in ("3002", "303002") or "database is locked" in beside,
              "and a reader beside the holder sees one whole state, or is told to wait", beside)
        check(wait_jobs(jobs, 1, "waiting for the holder"), "the holder ends")
        answer, _ = sql("select count(*) from p where s='a'; pragma integrity_check;", "after the holder committed")
        check(answer == "300000\nok", "the holder committed its 300000 rows, integrity ok", answer)
        answer, _ = sql("insert into p values(9999999,\"now\"); select count(*) from p;", "the writer again")
        check(answer == "303003", "and the writer that was refused writes now", answer)
        sess.run(S + " " + T + " 'delete from p where i=9999999;'")
        c = script("c.sql", "begin; insert into p select 2000000+value, \"c\" from (with recursive v(value) as "
                            "(select 1 union all select value+1 from v where value<200000) select value from v); commit;")
        d = script("d.sql", "begin; insert into p select 3000000+value, \"d\" from (with recursive v(value) as "
                            "(select 1 union all select value+1 from v where value<200000) select value from v); commit;")
        counts0 = dt.disk_counts(sess.run("free"))
        timed(S + " " + T + f" '.read {c}' &", "two writers at once, the first", timeout=5.0)
        timed(S + " " + T + f" '.read {d}' &", "two writers at once, the second", timeout=5.0)
        jobs = len(ended)
        check(wait_jobs(jobs, 2, "waiting for the two"), "the two writers end")
        counts1 = dt.disk_counts(sess.run("free"))
        answer, _ = sql("select count(*) from p where s='c'; select count(*) from p where s='d'; "
                        "select count(*) from p; pragma integrity_check;", "what the two left")
        print(f"[time] the two writers: the disk has {counts1[0] - counts0[0]} reads and {counts1[1] - counts0[1]} writes", flush=True)
        rows = answer.splitlines()
        whole = (len(rows) == 4 and rows[0] in ("0", "200000") and rows[1] in ("0", "200000")
                 and rows[3] == "ok" and rows[2] == str(303002 + int(rows[0]) + int(rows[1])))
        check(whole and (rows[0] == "200000") != (rows[1] == "200000"),
              "two processes write 200000 rows each at once: one is refused, the other's rows are whole, the count is right and integrity_check says ok",
              answer)
        check(whole, "what the two left is whole, whatever each was told", answer)

        # --- 5. in WAL, a reader beside a writer
        answer, _ = sql("pragma journal_mode=wal;", "WAL again")
        check(answer == "wal", "WAL again", answer)
        before, _ = sql("select count(*) from p;", "the count before")
        e = script("e.sql", "insert into p select 4000000+value, \"e\" from (with recursive v(value) as "
                            "(select 1 union all select value+1 from v where value<200000) select value from v);")
        timed(S + " " + T + f" '.read {e}' &", "a writer in WAL, in the background", timeout=5.0)
        jobs = len(ended)
        timed("sleep 1", "while the writer works")
        listing, _ = timed("ls -l /root/w", "the directory while the writer holds the database open")
        check("t.db-shm" in listing and "t.db-wal" in listing,
              "while a connection is open in WAL, its file of shared memory and its log are beside the database", listing)
        reads = [sql("select count(*) from p;", f"a reader beside the writer, {n}")[0] for n in (1, 2, 3)]
        check(wait_jobs(jobs, 1, "waiting for the writer"), "the writer in WAL ends")
        after, _ = sql("select count(*) from p; pragma integrity_check;", "after the writer")
        after_rows = after.splitlines()
        n_after = after_rows[0] if after_rows else "?"
        whole_reads = all(r in (before, n_after) or "database is locked" in r for r in reads)
        check(after.endswith("ok") and whole_reads,
              "in WAL a reader beside a writer sees the state before the commit or the one after, and never a malformed page",
              f"before {before}; reads {reads}; after {after}")

        # --- 6. what else it does
        answer, took = mem(CTE12M, "a sort of 1.2 million rows", timeout=600.0)
        check(answer == "5", f"a sort of 1.2 million rows keeps its five largest, in {took:.1f} s", answer)
        answer, _ = sql('create virtual table f using fts5(s); insert into f values("the quick brown fox"),("a lazy dog"); '
                        'select * from f where f match "quick";', "full-text search")
        check(answer == "the quick brown fox", "a full-text search finds its row", answer)
        answer, _ = sql("attach '/root/w/u.db' as u; create table u.x(a int); insert into u.x select i from p limit 7; "
                        "select count(*), max(a) from u.x; detach u;", "a second database attached")
        check(re.fullmatch(r"7\|\d+", answer) is not None, "a second database is attached, written with 7 rows and read", answer)
        answer, took = sql("vacuum; pragma integrity_check;", "vacuum", timeout=600.0)
        check(answer == "ok", f"VACUUM, and integrity ok after it, in {took:.1f} s", answer)
        answer, took = sql("create table b(i int primary key, x blob); insert into b values(1, zeroblob(5000000)); "
                           "insert into b values(2, randomblob(3000000)); select i, length(x) from b; pragma integrity_check;",
                           "blobs", timeout=600.0)
        check(answer == "1|5000000\n2|3000000\nok", f"blobs of 5,000,000 and 3,000,000 bytes are written and measured back, in {took:.1f} s", answer)
        answer, _ = sql("pragma journal_mode=delete;", "back to the rollback journal, for the stop")
        check(answer == "delete", "and back to the rollback journal before the stop, so the log is in the database", answer)
        listing, _ = timed("ls -l /root/w", "the directory at the end")
        print(listing, flush=True)

        # --- 7. the interactive shell
        sess.send(S + " " + T)
        banner = ANSI.sub("", sess.read_until("sqlite> ", 30.0)).replace("\r", "")
        check(f"SQLite version {host_short}" in banner, "the interactive shell comes up with its banner and prompt", banner[-300:])
        steps = [(".headers on", ""), (".mode column", ""), ("select * from t;", "one"), (".schema p", "CREATE TABLE p(i int primary key, s text);"),
                 ("select date('now');", time.strftime("%Y-%m-%d", time.gmtime()))]
        for line, want in steps:
            sess.send(line)
            out = ANSI.sub("", sess.read_until("sqlite> ", 30.0)).replace("\r", "")
            check(want in out, f"at the prompt: {line}", out[-400:])
        sess.send("with recursive c(x) as (select 1 union all select x+1 from c where x<300000000) select max(x) from c;")
        time.sleep(2.0)
        os.write(sess.master_fd, b"\x03")
        out = ANSI.sub("", sess.read_until("sqlite> ", 30.0)).replace("\r", "")
        check("interrupted" in out, "Ctrl-C cuts a long query short, and the prompt comes back", out[-300:])
        sess.send(".quit")
        sess.read_until("malix:/# ", 30.0)
        listing, _ = timed("ls -l /.sqlite_history", "the history file")
        check(".sqlite_history" in listing, "the shell's history is kept in a file, as readline keeps it", listing)

        sess.check_kernel_log("the sqlite3 suite")
        print("[pass] the kernel answered every call sqlite3 made, without a word")
        sess.poweroff()
        sess.close()
        sess = None

        # --- 8. the disk after the stop, read by the host
        part = partition(disk, work)
        rc, out, _ = dt.run(["e2fsck", "-fn", part])
        check(rc == 0, "e2fsck -fn of the partition after the stop: clean", out[-600:])
        dt.run(["debugfs", "-R", f"dump /root/w/t.db {os.path.join(work, 't.db')}", part])
        db = sqlite3.connect("file:" + os.path.join(work, "t.db") + "?mode=ro", uri=True)
        host_integrity = db.execute("pragma integrity_check").fetchall()
        host_t = db.execute("select a, b from t order by a").fetchall()
        host_p = db.execute("select count(*) from p").fetchone()[0]
        host_b = db.execute("select i, length(x) from b order by i").fetchall()
        db.close()
        check(host_integrity == [("ok",)], f"the host's own sqlite opens the database: integrity_check {host_integrity[0][0] if host_integrity else '?'}", host_integrity)
        check(host_t == [(1, "one"), (2, "two"), (3, "three")], "the table as Malix said", host_t)
        check(str(host_p) == n_after and host_b == [(1, 5000000), (2, 3000000)],
              f"{n_after} rows of the other table and the two blobs, as Malix said", (host_p, n_after, host_b))
    finally:
        if sess:
            sess.close()
        shutil.rmtree(work, ignore_errors=True)

    if failures:
        print(f"\n{failures} check(s) failed")
        return 1
    print("\nsqlite3 on Malix: all tests passed!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
