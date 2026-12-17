#!/usr/bin/env python3
"""usb-console.py: host side of the gts7lwifi USB debug shell.

The tablet's CDC ACM debug port carries two interleaved things:

  * the kernel console (plain ASCII, including SXNU1 control replies)
  * G7S1 frames for /dev/gts7usb (see gts7usb_proto.py)

This tool attaches to the CDC port, keeps the console visible on stderr,
and gives you an interactive shell on stdout/stdin. It is the equivalent of
the PianoDwc3 host tool for our muxed single-port design.

Examples:
    usb-console.py --list
    usb-console.py --port 1
    usb-console.py --device /dev/cu.usbmodem1234 --reset
"""

import argparse
import fcntl
import glob
import os
import select
import signal
import struct
import sys
import termios
import time
import tty

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gts7usb_proto as proto  # noqa: E402

ESCAPE = 0x1D  # Ctrl-]


def candidate_ports():
    ports = []
    for pattern in ("/dev/cu.usbmodem*", "/dev/ttyACM*",
                    "/dev/cu.usbserial*", "/dev/ttyUSB*"):
        ports.extend(sorted(glob.glob(pattern)))
    # Keep order but drop duplicates.
    seen = set()
    unique = []
    for p in ports:
        if p not in seen:
            seen.add(p)
            unique.append(p)
    return unique


def pick_port(args):
    if args.device:
        return args.device
    ports = candidate_ports()
    if not ports:
        raise SystemExit("no USB serial port found; use --device or --list")
    if args.port is None:
        return ports[0]
    if args.port < 1 or args.port > len(ports):
        raise SystemExit("--port %d out of range (1..%d)" %
                         (args.port, len(ports)))
    return ports[args.port - 1]


def open_serial(path, baud):
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    attrs = termios.tcgetattr(fd)
    attrs[0] = 0                                      # iflag
    attrs[1] = 0                                      # oflag
    attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
    attrs[3] = 0                                      # lflag
    attrs[6][termios.VMIN] = 1
    attrs[6][termios.VTIME] = 0
    speed = getattr(termios, "B%d" % baud, termios.B115200)
    attrs[4] = speed
    attrs[5] = speed
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    # Raise DTR/RTS so the board's DWC3 pump arms its bulk-IN TX transfer.
    fcntl.ioctl(fd, termios.TIOCMBIS,
                struct.pack("I", termios.TIOCM_DTR | termios.TIOCM_RTS))
    return fd


def write_all(fd, data, pending):
    pending += data
    while pending:
        try:
            n = os.write(fd, pending)
        except BlockingIOError:
            break
        except OSError as exc:
            raise SystemExit("serial write: %s" % exc)
        pending = pending[n:]
    return pending


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", type=int, default=None,
                    help="1-based index into the detected CDC ports")
    ap.add_argument("--device", help="serial device path (overrides --port)")
    ap.add_argument("--baud", type=int, default=115200,
                    help="line speed (USB CDC ignores it, default 115200)")
    ap.add_argument("--list", action="store_true", help="list candidate ports")
    ap.add_argument("--console", action="store_true",
                    help="print kernel console text on stdout too")
    ap.add_argument("--reset", action="store_true",
                    help="send a G7S1 RESET before relaying")
    ap.add_argument("--no-local-raw", action="store_true",
                    help="do not put the local terminal in raw mode")
    args = ap.parse_args()

    if args.list:
        ports = candidate_ports()
        for i, p in enumerate(ports, 1):
            print("%d: %s" % (i, p))
        if not ports:
            print("(none)")
        return 0

    path = pick_port(args)
    serial_fd = open_serial(path, args.baud)
    print("usb-console: %s (Ctrl-] to quit)" % path, file=sys.stderr)

    stdin_fd = sys.stdin.fileno()
    stdin_is_tty = os.isatty(stdin_fd)
    saved = None
    if stdin_is_tty and not args.no_local_raw:
        saved = termios.tcgetattr(stdin_fd)
        tty.setraw(stdin_fd)

    demux = proto.Demux()
    tx_pending = b""
    if args.reset:
        tx_pending = write_all(serial_fd, proto.encode(proto.TYPE_RESET),
                               tx_pending)

    stop = [False]

    def on_signal(_sig, _frame):
        stop[0] = True

    signal.signal(signal.SIGINT, on_signal)
    signal.signal(signal.SIGTERM, on_signal)

    out = sys.stdout.buffer
    console_out = sys.stdout.buffer if args.console else sys.stderr.buffer
    try:
        while not stop[0]:
            rlist = [serial_fd, stdin_fd]
            wlist = [serial_fd] if tx_pending else []
            try:
                readable, writable, _ = select.select(rlist, wlist, [], 0.5)
            except InterruptedError:
                continue

            if fd_readable(readable, stdin_fd):
                chunk = os.read(stdin_fd, proto.MAX_PAYLOAD)
                if not chunk:
                    break
                if ESCAPE in chunk:
                    chunk = chunk[:chunk.index(ESCAPE)]
                    stop[0] = True
                for i in range(0, len(chunk), proto.MAX_PAYLOAD):
                    tx_pending = write_all(
                        serial_fd,
                        proto.encode(proto.TYPE_DATA,
                                     chunk[i:i + proto.MAX_PAYLOAD]),
                        tx_pending)

            if fd_readable(readable, serial_fd):
                data = os.read(serial_fd, 4096)
                if not data:
                    time.sleep(0.1)
                    continue
                text, frames = demux.feed(data)
                if text:
                    console_out.write(text)
                    console_out.flush()
                for ftype, _flags, payload in frames:
                    if ftype == proto.TYPE_DATA_OUT:
                        out.write(payload)
                        out.flush()
                    elif ftype == proto.TYPE_STATUS:
                        sys.stderr.buffer.write(b"[status] " + payload + b"\n")
                        sys.stderr.buffer.flush()

            if tx_pending and fd_readable(writable, serial_fd):
                try:
                    n = os.write(serial_fd, tx_pending)
                    tx_pending = tx_pending[n:]
                except BlockingIOError:
                    pass
    finally:
        if saved is not None:
            termios.tcsetattr(stdin_fd, termios.TCSANOW, saved)
        os.close(serial_fd)
    return 0


def fd_readable(ready, fd):
    return any(fd == item for item in ready)


if __name__ == "__main__":
    sys.exit(main())
