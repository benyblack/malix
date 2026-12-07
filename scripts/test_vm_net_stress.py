#!/usr/bin/env python3
"""The network stress on the machine itself: the VM of a Mac with two CPUs
and a NAT network, which is what make vm-gui runs, here without the window.

scripts/test_net_stress.py has the exchange.  This one starts the machine the
way the window does and takes the host from the gateway of the boot.

    python3 scripts/test_vm_net_stress.py [build/malix-vm] [build-applevz/malix.img]
"""

import argparse
import os
import platform
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import test_net_stress as stress


def main() -> int:
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        print("error: this one wants macOS on Apple Silicon (arm64)", file=sys.stderr)
        return 2

    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    launcher = sys.argv[1] if len(sys.argv) > 1 else os.path.join(repo_root, "build", "malix-vm")
    kernel_img = sys.argv[2] if len(sys.argv) > 2 else os.path.join(repo_root, "build-applevz", "malix.img")
    rest = sys.argv[3:]
    if not os.path.exists(launcher):
        print(f"error: launcher not found: {launcher} (run 'make vm-build')", file=sys.stderr)
        return 2
    if not os.path.exists(kernel_img):
        print(f"error: kernel image not found: {kernel_img} (run 'make vm-build')", file=sys.stderr)
        return 2

    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--seconds", type=float, default=6.0, help="how long the echo goes")
    ap.add_argument("--records", type=int, default=2000, help="how many records go over UDP")
    ap.add_argument("--procs", type=int, default=4, help="how many processes share a socket or connect at once")
    ap.add_argument("--fanout-records", type=int, default=250, help="how many records each of them sends")
    ap.add_argument("--rounds", type=int, default=60, help="how many rounds of connections go")
    ap.add_argument("--timeout", type=float, default=60.0, help="how long a wait may be")
    ap.add_argument("--diagnose", action="store_true", help="go on after a phase that did not hold")
    ap.add_argument("--only", choices=["echo", "records", "fanout", "clients"],
                    help="one phase on its own")
    args = ap.parse_args(rest)
    args.host = None  # the gateway of the boot
    args.listen_on = "0.0.0.0"
    args.pace = 1.0

    sess = stress.Console([launcher, "--kernel", kernel_img, "--cpus", "2", "--mem", "128", "--net"])
    try:
        return 0 if stress.run_on(sess, 2, args) else 1
    finally:
        sess.close()


if __name__ == "__main__":
    sys.exit(main())
