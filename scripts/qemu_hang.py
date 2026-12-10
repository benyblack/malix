#!/usr/bin/env python3
"""Shared hang diagnosis and CPU count helper for QEMU test suites.

Each QEMU launcher adds ``-gdb tcp:127.0.0.1:<port>`` via ``pick_gdb_port()``
and ``gdb_args()``.  When a wait or poweroff times out while QEMU is still
alive, ``diagnose()`` attaches ``gdb-multiarch`` in batch mode against the
kernel ELF and dumps every CPU's stack backtrace and PC/LR/SP/CPSR before the
launcher kills QEMU.

In addition to gdb's ``bt``, it walks the AArch64 ``x29`` frame-pointer chain
and resolves kernel addresses against the ELF's ``.symtab`` directly.  That
gives named backtraces for both gcc-built and mcc-built kernels (mcc marks
function symbols with a fixed 8-byte size, which hides them from gdb's own
symbolizer and unwinder).
"""

import bisect
import os
import re
import shutil
import socket
import struct
import subprocess
import tempfile


def default_cpus(default: int = 4) -> int:
    """Return guest CPU count from MALIX_CPUS if set, else default (four)."""
    raw = os.environ.get("MALIX_CPUS", "").strip()
    if not raw:
        return default
    try:
        n = int(raw)
        return n if n >= 1 else default
    except ValueError:
        return default


def pick_gdb_port() -> int:
    """Reserve a free local TCP port for QEMU's gdb stub."""
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def gdb_args(port: int) -> list:
    """QEMU command-line flags to expose the gdb stub on localhost."""
    if not port:
        return []
    return ["-gdb", f"tcp:127.0.0.1:{port}"]


def _resolve_elf(kernel_path):
    """Return an ELF path for symbol loading, checking sibling .elf for .img."""
    if not kernel_path:
        return None
    candidates = [kernel_path]
    if kernel_path.endswith(".img"):
        candidates.append(kernel_path[:-4] + ".elf")
    for path in candidates:
        if os.path.isfile(path):
            try:
                with open(path, "rb") as f:
                    if f.read(4) == b"\x7fELF":
                        return path
            except OSError:
                pass
    return None


def _load_elf_symbols(elf_path):
    """Read sorted (addr, name) pairs from an ELF64 little-endian .symtab."""
    if not elf_path:
        return [], []
    try:
        with open(elf_path, "rb") as f:
            data = f.read()
    except OSError:
        return [], []
    if len(data) < 64 or data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        return [], []
    e_shoff, = struct.unpack_from("<Q", data, 40)
    e_shentsize, e_shnum = struct.unpack_from("<HH", data, 58)
    if not e_shoff or e_shentsize < 64:
        return [], []

    sections = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        if off + 64 > len(data):
            break
        # sh_name, sh_type, sh_flags, sh_addr, sh_offset, sh_size, sh_link,
        # sh_info, sh_addralign, sh_entsize
        sections.append(struct.unpack_from("<IIQQQQIIQQ", data, off))

    syms = []
    for sh in sections:
        sh_type, sh_offset, sh_size, sh_link, sh_entsize = (
            sh[1], sh[4], sh[5], sh[6], sh[9]
        )
        if sh_type != 2 or sh_entsize < 24 or sh_link >= len(sections):
            continue
        str_sh = sections[sh_link]
        str_off, str_size = str_sh[4], str_sh[5]
        strtab = data[str_off:str_off + str_size]
        count = sh_size // sh_entsize
        for j in range(count):
            pos = sh_offset + j * sh_entsize
            if pos + 24 > len(data):
                break
            st_name, st_info, _st_other, st_shndx, st_value, _st_size = (
                struct.unpack_from("<IBBHQQ", data, pos)
            )
            if st_shndx == 0 or st_value == 0:
                continue
            st_type = st_info & 0xf
            # Keep FUNC (2) and NOTYPE (0) code labels; skip mapping symbols ($x/$d)
            if st_type not in (0, 2):
                continue
            if st_name >= len(strtab):
                continue
            end = strtab.find(b"\x00", st_name)
            name = strtab[st_name:end if end != -1 else None].decode("utf-8", errors="replace")
            if not name or name.startswith("$"):
                continue
            syms.append((st_value, name))

    if not syms:
        return [], []
    syms.sort(key=lambda x: x[0])
    # Deduplicate identical addresses, keeping the last (often global) name.
    addrs = []
    names = []
    for addr, name in syms:
        if addrs and addrs[-1] == addr:
            names[-1] = name
        else:
            addrs.append(addr)
            names.append(name)
    return addrs, names


def _sym_for(addr: int, addrs, names) -> str:
    """Resolve a kernel address to 'name+0xoff', or '' if out of range."""
    if not addrs:
        return ""
    idx = bisect.bisect_right(addrs, addr) - 1
    if idx < 0:
        return ""
    off = addr - addrs[idx]
    if off > 0x10000:
        return ""
    return f"{names[idx]}+0x{off:x}" if off else names[idx]


_HEX_ADDR_RE = re.compile(r"0x(ffffff80[0-9a-fA-F]{8})")


def _symbolize_fp_lines(text: str, addrs, names) -> str:
    """Annotate raw kernel addresses on fp-chain lines with symbol+offset."""
    if not addrs:
        return text
    out = []
    for line in text.splitlines():
        if line.startswith("  pc=") or line.startswith("  frame "):
            if line.startswith("  frame "):
                # Return PCs point after the `bl`; subtract 4 so a noreturn
                # call at the end of a function resolves to its caller.
                def repl_ret(m):
                    addr = int(m.group(1), 16)
                    sym = _sym_for(addr - 4, addrs, names)
                    return f"{m.group(0)} <{sym}>" if sym else m.group(0)
                line = _HEX_ADDR_RE.sub(repl_ret, line, count=1)
            else:
                def repl_pc(m):
                    addr = int(m.group(1), 16)
                    sym = _sym_for(addr, addrs, names)
                    return f"{m.group(0)} <{sym}>" if sym else m.group(0)
                parts = line.split()
                for i, p in enumerate(parts):
                    if p.startswith("pc=") or p.startswith("lr="):
                        parts[i] = _HEX_ADDR_RE.sub(repl_pc, p, count=1)
                line = "  " + " ".join(parts)
        out.append(line)
    return "\n".join(out)


_GDB_SCRIPT = """\
set pagination off
set confirm off
set architecture aarch64
set remotetimeout 5
define malix_fp_bt
  printf "  pc=0x%016lx lr=0x%016lx sp=0x%016lx fp=0x%016lx cpsr=0x%08x\\n", (unsigned long)$pc, (unsigned long)$x30, (unsigned long)$sp, (unsigned long)$x29, (unsigned int)$cpsr
  set $cur_fp = (unsigned long)$x29
  set $i = 0
  while $i < 16 && $cur_fp >= 0xffffff8000000000 && ($cur_fp & 7) == 0
    set $next_fp = *(unsigned long *)$cur_fp
    set $ret_pc  = *(unsigned long *)($cur_fp + 8)
    printf "  frame %d: 0x%016lx (fp=0x%016lx)\\n", $i, $ret_pc, $cur_fp
    if $next_fp <= $cur_fp || ($next_fp - $cur_fp) > 0x100000
      loop_break
    end
    set $cur_fp = $next_fp
    set $i = $i + 1
  end
end
"""


def diagnose(gdb_port, kernel_path=None, proc=None, timeout: float = 15.0) -> str:
    """Attach gdb-multiarch to a hung QEMU and return all-CPU backtraces."""
    if proc is not None:
        rc = proc.poll()
        if rc is not None:
            return f"[hang-diag] QEMU already exited with code {rc}"
    if not gdb_port:
        return "[hang-diag] no gdb stub port configured"

    gdb = shutil.which("gdb-multiarch") or shutil.which("gdb")
    if not gdb:
        return ("[hang-diag] gdb-multiarch not installed; rebuild the build "
                "image (make docker-image) for CPU backtraces")

    elf = _resolve_elf(kernel_path)
    addrs, names = _load_elf_symbols(elf)

    script_lines = [_GDB_SCRIPT]
    if elf:
        script_lines.append(f"file {elf}\n")
    script_lines.extend([
        f"target remote 127.0.0.1:{gdb_port}\n",
        "info threads\n",
        "thread apply all bt 12\n",
        "echo --- frame-pointer unwind (all CPUs) ---\\n\n",
        "thread apply all malix_fp_bt\n",
        "detach\n",
        "quit\n",
    ])

    script_path = None
    try:
        with tempfile.NamedTemporaryFile(
            "w", prefix="malix_gdb_", suffix=".gdb", delete=False
        ) as tf:
            tf.write("".join(script_lines))
            script_path = tf.name

        res = subprocess.run(
            [gdb, "-batch", "-nx", "-x", script_path],
            capture_output=True, text=True, timeout=timeout,
        )
        body = _symbolize_fp_lines((res.stdout or "").strip(), addrs, names)
        err = (res.stderr or "").strip()
        parts = ["=== Hang diagnosis (gdb-multiarch, all CPUs) ==="]
        if elf:
            parts.append(f"symbols: {elf}")
        if body:
            parts.append(body)
        if err:
            parts.append("--- gdb stderr ---\n" + err)
        parts.append("=== End hang diagnosis ===")
        return "\n".join(parts)
    except subprocess.TimeoutExpired as e:
        out = (e.stdout.decode("utf-8", errors="replace")
               if isinstance(e.stdout, bytes) else (e.stdout or ""))
        out = _symbolize_fp_lines(out.strip(), addrs, names)
        return (f"=== Hang diagnosis timed out after {timeout:.0f}s ===\n"
                f"{out}\n=== End hang diagnosis ===")
    except Exception as e:
        return f"[hang-diag] failed to run {gdb}: {type(e).__name__}: {e}"
    finally:
        if script_path:
            try:
                os.unlink(script_path)
            except OSError:
                pass


def format_timeout(msg: str, gdb_port, kernel_path=None, proc=None) -> str:
    """Append the hang diagnosis block to a timeout message."""
    return msg + "\n" + diagnose(gdb_port, kernel_path=kernel_path, proc=proc)
