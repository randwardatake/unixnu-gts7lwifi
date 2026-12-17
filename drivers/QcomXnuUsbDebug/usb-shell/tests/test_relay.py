#!/usr/bin/env python3
"""Exercise the daemon's PTY relay on a Linux host.

/dev/gts7usb is replaced by one side of a PTY (GTS7USB_CDEV); the daemon runs
/bin/sh on its own PTY. Bytes written to the fake cdev must reach the shell
and the shell's answer must come back out of the fake cdev.
"""
import os
import pty
import select
import signal
import subprocess
import sys
import time

EXE = os.environ.get("RELAY_EXE",
                     "/tmp/opencode/usb-build/gts7usb-shell-linux")


def main():
    cdev_master, cdev_slave = pty.openpty()
    env = dict(os.environ, GTS7USB_CDEV=os.ttyname(cdev_slave))
    proc = subprocess.Popen([EXE, "/bin/sh"], env=env,
                            stdin=subprocess.DEVNULL,
                            stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE)
    try:
        os.write(cdev_master, b"echo relay-ok\n")
        buf = b""
        deadline = time.time() + 5
        while time.time() < deadline:
            ready, _, _ = select.select([cdev_master], [], [], 0.2)
            if ready:
                try:
                    buf += os.read(cdev_master, 4096)
                except OSError:
                    break
                if b"relay-ok" in buf:
                    break
        if b"relay-ok" not in buf:
            err = proc.stderr.read(4096) if proc.poll() is not None else b""
            raise SystemExit("relay did not answer: %r %r" % (buf, err))
        print("test_relay: ok")
    finally:
        proc.send_signal(signal.SIGTERM)
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()
        os.close(cdev_master)
        os.close(cdev_slave)


if __name__ == "__main__":
    main()
