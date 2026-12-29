# A roadmap

Written on the 27th of December 2026, from what `main` had that day and from the README's own list of what Malix does not do yet.  It is a plan that changes as the work does: when a station is reached, this file says so, and the README says how.

## Where Malix stands

A hundred and eight thousand lines: thirty-five in the kernel, thirty in the programs (sixteen and a half of them the compiler), twenty-five in the suites.  The kernel answers 172 Linux system calls, and Debian's busybox, bash, dash, python3, git, sqlite3, vim and the whole of its GCC toolchain run on it unmodified.  Malix builds itself with its own compiler, and builds zlib, lua, tcc and dash with Debian's.  No release is tagged yet.

## What it is not yet

| | Today |
| --- | --- |
| **It does not keep your work.** | A build lives in the RAM file system and the disk has no symlinks, so `poweroff` loses it.  An install writes over the last kernel, and only the native window of a Mac boots what Malix built.  *Since the second station, under QEMU and in the window of a Mac: the disk has symlinks, the first partition of a disk is the root, an install keeps the kernel before, and a disk starts the machine by itself.  The card of a Raspberry Pi is the system too, under QEMU: its second partition is the root, and an install writes the kernel onto its first.  On a Raspberry Pi of its own nothing has run.* |
| **It does not know the time.** | There is no RTC driver: the clock is the build's epoch plus the uptime, or the seconds the loader names on the command line, and nothing inside can set it.  *Since the first station: the clock of the machine is read at the boot where there is one, `date` and `ntpdate` set it, and files keep real times.* |
| **Its I/O is polled.** | One disk request at a time; the USB devices, the network and the console are polled on the tick of CPU 0, and every device's interrupt comes to CPU 0. |
| **Its memory stops at 512 MiB.** | There is no swap and no reclaim under pressure; a program over the limit dies with `[fault]`.  This is why sqlite cannot build. |
| **It has one user.** | *Since the third station: the permission bits are enforced at every open, exec and rename, a thread is a user with the identities Linux keeps for one, and an exec takes the set-user-id bit (`make test-identity`); there are no supplementary groups and no capabilities.* There is no `ptrace` and no `mount`, and `/proc` is too small for busybox `ps`. |
| **Its own tools are small.** | The compiler has no floating point, no bit-fields and no anonymous members; `/bin/sh` is not a POSIX shell; TCP has no SACK, no fast retransmit and no checksums; and the desktop has no pixel blit, one font and no clock. |

## Eight stations, in order

Each station ends in a sentence that must become true, and a suite in CI says whether it has.  The sizes are relative to the branches before this file: *small* is one or two commits, *medium* a branch like the suite of leaks, *large* a branch like the locks that sleep, or more than one.

### 1. It tells the time

An RTC driver where the machine has one (QEMU, the Raspberry Pi), `clock_settime` and `settimeofday`, a program that sets the clock from an NTP server when there is a network, and a clock in the panel of the desktop.  *Small.*

*Done when* `date` is right after boot and files keep real times.

*Reached* on the 27th of December 2026: `make test-rtc` says so, and runs in CI.

### 2. It keeps what you make

Symlinks on `ext2`; a root file system on the disk.  An inode cache and a name cache were planned here as well, and are not wanted: the metadata of the disk is kept in memory since the disk was made to be read once, and a lookup that has happened before reads nothing from it.  An install with two slots, so that one cut short leaves the last whole kernel where it was; a boot partition on the Raspberry Pi that can be written.  A way to boot from the disk under QEMU and on the Raspberry Pi.  *Large.*

*Done when* `make -C /src install && reboot` comes back in the new kernel under QEMU, and a file in `/home` is there after a `poweroff`.

*Reached* under QEMU and in the window of a Mac on the 27th of December 2026: `make test-system`, `make test-symlink` and `make test-boot-disk` say so; and on the card of a Raspberry Pi, under QEMU, on the 28th: `make test-pi-card`.  The card has the layout the system disk has.  Its ext2 partition is the root, told so by `cmdline.txt`; its FAT partition can be written, and an install puts `kernel8.img` there, keeping the one before as `kernel8.old`.  Under QEMU nothing reads the first partition of a card, for the machine of a Raspberry Pi there has no firmware: the suite takes the kernel off the card and hands it to the machine, as the firmware would.  On a Raspberry Pi of its own that step is the firmware's, and nothing has run there.

### 3. Other people's programs run there

Each track takes one program of Debian's and lets its first system call that Malix does not answer name the next piece of the kernel; it ends with a suite that runs the real program.  First `git`, then `sqlite3`, then `vim` with ncurses.  *Medium, in several short tracks.*

*Done when* the source of Malix is a git repository on Malix.

*Reached* with the first track, on the 28th of December 2026: `make test-git` makes it so.  Debian's git, at the paths Debian gives it on a system disk, makes `/src` a repository: `init`, `add -A` of the files and the first commit, `status`, `log`, `fsck`; the host's `debugfs` reads the commit out of the disk after the stop, and a second boot commits to it again.  git asked for two calls the kernel did not answer, and both are answered: `linkat`, which it makes for every object it writes, is a hard link on `ext2` now (`make test-hardlink`), and `setitimer`, for the line of its progress, sets the interval timers of a process (`make test-itimer`).

*The second track reached* the same day: `sqlite3`, `make test-sqlite`.  It asked for no call the kernel lacked, and named one by what it did with a yes: the record locks of `fcntl` were kept nowhere, and two of its processes writing one database were each told they had committed while the database was left corrupt.  They are kept now, with `flock` beside them (`make test-filelock`), and the suite runs the program on a system disk, two of its processes kept apart on one database.

*The third track reached* the same day: `vim` with ncurses, `make test-vim`.  It asked for no call the kernel did not answer, and named three pieces the kernel did not have.  Who a thread is: through ncurses it sets its user for the files to the real one and back, and no thread had a user (`make test-identity`).  The timers of POSIX and a signal that carries something: it makes a timer when it draws its first screen, and glibc answers with a thread waiting for its signal (`make test-posixtimer`).  And two faults of the signals, found when it was stopped with Ctrl-Z: `kill(0, sig)` went to nobody, and a stop stopped one thread of it and left the other running, so that the shell never had its prompt back.  On a system disk now, Debian's vim edits in ex mode and on the screen, with its help, its colours, the recovery of a file and its job under the shell.  The station is reached: its three tracks are in CI.

### 4. Memory to the edge

The limit of 512 MiB lifted; file pages given back under pressure, and then anonymous ones; swap on the disk; and a kill that says which process asked for how much.  *Large.*

*Done when* sqlite builds.

### 5. I/O by interrupt

A queue of requests to the disk with many of them in flight, answered by interrupt; the same for the USB devices, the network and the console; and interrupts taken on every CPU instead of CPU 0.  It goes on from where the locks that sleep began.  *Large.*

*Done when* several times as much is read from the disk in a second, and CPU 0 polls nothing.

### 6. Users, and a way in

UIDs enforced at every open, create and exec; `setuid` (*both since the third station, which vim asked for: `make test-identity`; no supplementary groups and no capabilities yet*); `ptrace`, so that gdb and strace run; `/proc` and `/sys` grown until the `ps`, `top` and `pidof` of busybox work; and TCP with checksums, SACK, fast retransmit and window scaling.  *Large.*

*Done when* one can ssh into Malix.

### 7. The image builds itself entirely

The compiler gains floating point, bit-fields, anonymous members and arrays of a length set at run time; and a POSIX `/bin/sh` comes from porting dash to the C library of Malix.  *Large, in several tracks.*

*Done when* zlib, lua, tcc and dash build on Malix with the compiler of Malix, and no Makefile needs `SHELL=/disk/bin/sh`.

### 8. On a desk

A Raspberry Pi 4 of one's own, not its emulation; a desktop with pixel blits, more fonts, windows that resize, an editor and a viewer for images; and a release with a tag, holding the image for QEMU, the image for an SD card and the app for a Mac.  *Large.*

*Done when* a release boots on all three.

## Why this order

Stations 1 and 2 come first because nearly all that follows leans on them: git wants a clock that is right and symlinks on the disk, a home directory is worth something only if it is there after a reboot, and "installs itself" should be true on more than one machine.  Station 3 is early because each of its tracks is short and ends in something to use.  Stations 4 and 5 may change places, or mix with 3, whenever a program asks for the memory or the throughput.

## Left out on purpose

For an architecture of a second kind, a journal for the file system, the kernel taking a process away in the middle of a system call wherever it may, and IPv6: nothing above asks for them yet.

## Decisions, taken on the 27th of December 2026

1. The work starts with stations 1 and 2.  The hardware of station 8 can be done at any time, since it depends on nothing else, whenever a Raspberry Pi is on the desk.
2. The shell: dash is ported to the C library of Malix, rather than the shell of Malix being finished to POSIX, because dash is the shell that the scripts of every package already assume.
3. The userland of Malix and the binaries of Debian are both kept.  A feature of the kernel lands when a real program asks for it, and then runs in CI, as zlib, lua, tcc and dash do.
4. The disk that starts the machine: Debian's U-Boot, from its package, as the firmware under QEMU; a partition table on the system disk, as on the card of a Raspberry Pi; and a boot script in `/boot` of it, which U-Boot's own boot flow finds.  EDK2 with GRUB was the other way: it asks for an EFI partition in the disk and checks no more than the script does.  This was taken on the recommendation of the agent that did the work, on the user's standing word to go ahead with its suggestions, before the user's own word on it; the disk is made by one script, so another firmware would change little.
