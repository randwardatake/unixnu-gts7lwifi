#!/usr/bin/env python3
"""Host monitor for the QcomXnuUsbDebug CDC-ACM console (SXNU1).

I enumerate candidate USB serial ports, open the first one I can at 115200 8N1 raw,
timestamp and append whatever the kernel sends to an output log, and keep retrying
when the device disappears or has not shown up yet.  On connect I can optionally
run the exact SXNU1 control handshake (HELLO, then PING and STATUS with the
kernel-issued session and next sequence) against the frames defined in
drivers/QcomXnuUsbDebug/kernel/QcomUsbControl.h and
drivers/QcomXnuUsbDebug/scripts/xnu_usb_control.py:

    SXNU1 <16hex session> <8hex seq> <VERB> <8hex crc32>\n
    SXNU1R <16hex session> <8hex seq> <VERB> <OK|ERR> [key=value ...] <8hex crc32>\n

HELLO requires session 0 / seq 0 and returns session + last_seq; every later
verb requires that nonzero session and seq == last_seq + 1.  I reuse the strict
codec from xnu_usb_control.py (loaded by path, never copied) so a drifted frame
is rejected, not guessed at.  Ctrl-C (SIGINT) and SIGTERM stop cleanly.

I never touch ADB or any other device: this is a plain serial reader.
"""

import argparse
import datetime
import glob
import importlib.util
import os
import select
import signal
import sys
import termios
import threading
import time
import tty
import zlib
from pathlib import Path

BAUD = 115200
CANDIDATE_GLOBS = ("/dev/ttyACM*", "/dev/cu.usbmodem*")
REPLY_MAGIC = b"SXNU1R "


def utc_now():
    return datetime.datetime.now(datetime.timezone.utc).isoformat()


def crc32(data):
    return zlib.crc32(data) & 0xFFFFFFFF


def find_candidates(explicit=None):
    """Return candidate serial paths in a stable order, explicit port first."""
    seen = []
    if explicit:
        seen.append(explicit)
    for pattern in CANDIDATE_GLOBS:
        for path in sorted(glob.glob(pattern)):
            if path not in seen:
                seen.append(path)
    return seen


def set_raw_115200(fd):
    """Set 115200 8N1 raw without flushing input already buffered by the kernel.

    I use TCSANOW (not tty.setraw's default TCSAFLUSH) because the collector
    this is modelled on found TCSAFLUSH discards kernel logs buffered while
    IOKit publishes the callout port.  CLOCAL keeps a dropped DCD from
    looking like a disconnect; CREAD enables the receiver.
    """
    is_tty = os.isatty(fd)
    if is_tty:
        tty.setraw(fd, termios.TCSANOW)
    attrs = termios.tcgetattr(fd) if is_tty else None
    if attrs is None:
        return
    # speed fields: c_cflag bits B38400|CSIZE masked, then B115200|CS8
    attrs[2] &= ~(termios.CSIZE | termios.PARENB | termios.CSTOPB)
    try:
        b115200 = termios.B115200
    except AttributeError:  # very old / non-Linux termios without the alias
        b115200 = 0o10002  # B115200 on Linux
    speed_mask = getattr(termios, "CBAUD", 0o10017)
    attrs[2] = (attrs[2] & ~speed_mask) | (b115200 | termios.CS8 | termios.CLOCAL | termios.CREAD)
    if attrs[4] != b115200 or attrs[5] != b115200:
        attrs[4] = b115200
        attrs[5] = b115200
    termios.tcsetattr(fd, termios.TCSANOW, attrs)


def open_port(path):
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    try:
        set_raw_115200(fd)
    except BaseException:
        os.close(fd)
        raise
    return fd


# ---------------------------------------------------------------- SXNU1 codec
# I load the strict codec that ships with the driver instead of reimplementing
# it.  It validates frames, CRC, session and exact-next-sequence rules.

def load_codec():
    here = Path(__file__).resolve()
    candidates = [
        here.parent.parent / "drivers" / "QcomXnuUsbDebug" / "scripts" / "xnu_usb_control.py",
        Path("/mnt/nvme2/gts7lwifi-work/repos/unixnu-gts7lwifi/drivers/QcomXnuUsbDebug/scripts/xnu_usb_control.py"),
    ]
    for path in candidates:
        if path.is_file():
            spec = importlib.util.spec_from_file_location("xnu_usb_control_host", path)
            module = importlib.util.module_from_spec(spec)
            sys.modules[spec.name] = module
            spec.loader.exec_module(module)
            return module
    return None


CODEC = load_codec()


def encode_request(verb, session=0, seq=0):
    """Encode one SXNU1 request line, preferring the driver's strict codec."""
    if CODEC is not None:
        return CODEC.encode_request(verb, session=session, seq=seq)
    if verb == "HELLO" and (session or seq):
        raise ValueError("HELLO requires session zero and sequence zero")
    if verb != "HELLO" and (not session or not seq):
        raise ValueError("non-HELLO commands require nonzero session and sequence")
    prefix = f"SXNU1 {session:016x} {seq:08x} {verb}".encode("ascii")
    return prefix + f" {crc32(prefix):08x}\n".encode("ascii")


def parse_reply(line):
    """Parse one SXNU1R reply line (with or without trailing newline)."""
    if CODEC is not None:
        frame = line if line.endswith(b"\n") else line + b"\n"
        return CODEC.validate_reply(CODEC.parse_reply(frame))
    # Fallback: CRC check only; shape validation lives in the driver codec.
    body = line.rstrip(b"\n")
    split = body.rfind(b" ")
    if split < 0:
        raise ValueError("reply has no CRC field")
    if crc32(body[:split]) != int(body[split + 1:], 16):
        raise ValueError("reply CRC mismatch")
    parts = body[:split].split(b" ")
    if len(parts) < 5 or parts[0] != b"SXNU1R":
        raise ValueError("reply grammar differs from SXNU1R")
    fields = {}
    for token in parts[5:]:
        name, sep, value = token.partition(b"=")
        if not sep:
            raise ValueError("reply field is not key=value")
        fields[name.decode("ascii")] = value.decode("ascii")
    return type("Reply", (), {
        "session": int(parts[1], 16), "seq": int(parts[2], 16),
        "verb": parts[3].decode("ascii"), "status": parts[4].decode("ascii"),
        "fields": fields, "raw": line,
    })()


# ------------------------------------------------------------------- monitor

class SerialMonitor:
    def __init__(self, out_path, explicit_port=None, probe=False,
                 probe_timeout=5.0, retry_delay=2.0, once=False,
                 read_size=65536, should_stop=None):
        self.out_path = Path(out_path)
        self.explicit_port = explicit_port
        self.probe = probe
        self.probe_timeout = probe_timeout
        self.retry_delay = retry_delay
        self.once = once
        self.read_size = read_size
        self.should_stop = should_stop or (lambda: False)
        self.session = 0
        self.next_seq = 1
        self.bytes_seen = 0
        self._stopped = False
        self._rx_leftover = bytearray()

    # -- logging ------------------------------------------------------------
    def _log(self, fh, message):
        line = f"{utc_now()} [xnu-usb-monitor] {message}\n"
        fh.write(line.encode("utf-8", "replace"))
        fh.flush()
        print(line, end="", flush=True)

    def _write(self, fh, data):
        view = memoryview(data)
        while view:
            written = fh.write(view)
            if not written:
                raise OSError("log write made no progress")
            view = view[written:]
        self.bytes_seen += len(data)

    # -- SXNU1 probe ---------------------------------------------------------
    def _read_until_reply(self, fd, deadline):
        """Read until one complete SXNU1R line arrives (or the deadline).

        Console lines seen while I wait for a reply, and any bytes that
        arrive in the same read chunk after the reply line, are stashed in
        self._rx_leftover and written to the log by _pump — I must not eat
        kernel console output just because it raced a control reply.
        """
        buf = bytearray(self._rx_leftover)
        self._rx_leftover.clear()
        while time.monotonic() < deadline and not self.should_stop():
            while b"\n" in buf:
                if buf.startswith(REPLY_MAGIC):
                    line, _, rest = buf.partition(b"\n")
                    self._rx_leftover.extend(rest)
                    return parse_reply(line + b"\n")
                line, _, rest = buf.partition(b"\n")
                self._rx_leftover.extend(line + b"\n")
                buf = bytearray(rest)
            timeout = max(0.0, deadline - time.monotonic())
            ready, _, _ = select.select([fd], [], [], min(timeout, 0.5))
            if not ready:
                continue
            try:
                chunk = os.read(fd, 4096)
            except BlockingIOError:
                continue
            if not chunk:
                raise EOFError("serial port reached EOF during SXNU1 probe")
            buf.extend(chunk)
        self._rx_leftover.extend(buf)
        raise TimeoutError("no SXNU1R reply before the probe deadline")

    def _send(self, fd, fh, verb, session, seq):
        frame = encode_request(verb, session=session, seq=seq)
        self._log(fh, f"TX {frame.decode('ascii').strip()}")
        os.write(fd, frame)
        deadline = time.monotonic() + self.probe_timeout
        reply = self._read_until_reply(fd, deadline)
        self._log(fh, f"RX {reply.raw.decode('ascii', 'replace').strip()}")
        return reply

    def probe_session(self, fd, fh):
        """HELLO for a session, then (when --probe) PING and STATUS in order."""
        hello = self._send(fd, fh, "HELLO", 0, 0)
        if CODEC is not None:
            session, last_seq = CODEC._hello_fields(hello)
        else:
            session = int(hello.fields["session"], 16)
            last_seq = int(hello.fields["last_seq"], 16)
            if session != hello.session or session == 0:
                raise ValueError("HELLO fields disagree with the kernel session")
        if last_seq == 0xFFFFFFFF:
            raise ValueError("sequence exhausted; a new transport session is required")
        self.session = session
        self.next_seq = last_seq + 1
        self._log(fh, f"session={session:016x} last_seq={last_seq:08x} next_seq={self.next_seq:08x}")
        if self.probe:
            for verb in ("PING", "STATUS"):
                reply = self._send(fd, fh, verb, self.session, self.next_seq)
                if reply.session != self.session or reply.seq != self.next_seq or reply.verb != verb:
                    raise ValueError(f"{verb} reply does not match the issued command")
                self.next_seq += 1
        return hello

    # -- main loop -----------------------------------------------------------
    def run(self, deadline=None):
        self.out_path.parent.mkdir(parents=True, exist_ok=True)
        with open(self.out_path, "ab", buffering=0) as fh:
            while not self.should_stop():
                if deadline is not None and time.monotonic() >= deadline:
                    self._log(fh, "timeout reached; stopping")
                    return 0
                port = None
                for candidate in find_candidates(self.explicit_port):
                    if os.path.exists(candidate):
                        port = candidate
                        break
                if port is None:
                    self._log(fh, "no USB serial candidate present; waiting to retry")
                    if self._sleep(deadline):
                        return 0
                    continue
                fd = None
                try:
                    fd = open_port(port)
                    self._log(fh, f"opened {port} at 115200 8N1 raw")
                    self.session = 0
                    self.next_seq = 1
                    if self.probe:
                        try:
                            self.probe_session(fd, fh)
                        except Exception as exc:  # keep monitoring the console anyway
                            self._log(fh, f"SXNU1 probe failed ({exc}); continuing as a plain monitor")
                    ran = self._pump(fd, fh, deadline)
                    if ran in ("timeout", "once", "stopped"):
                        return 0
                    self._log(fh, f"disconnected from {port}; will reconnect")
                except OSError as exc:
                    self._log(fh, f"cannot use {port}: {exc}")
                    if self.once:
                        return 1
                finally:
                    if fd is not None:
                        try:
                            os.close(fd)
                        except OSError:
                            pass
                if self.once:
                    return 0
                if self._sleep(deadline):
                    return 0
            self._log(fh, "interrupted; stopping")
            return 0

    def _sleep(self, deadline):
        """Sleep retry_delay, honouring --timeout; True means stop now."""
        end = time.monotonic() + self.retry_delay
        if deadline is not None:
            end = min(end, deadline)
        while time.monotonic() < end and not self.should_stop():
            remaining = end - time.monotonic()
            time.sleep(min(0.25, max(0.0, remaining)))
        return self.should_stop() or (deadline is not None and time.monotonic() >= deadline)

    def _pump(self, fd, fh, deadline):
        """Copy serial bytes to the log until EOF/error, --once or timeout."""
        if self._rx_leftover:
            self._write(fh, bytes(self._rx_leftover))
            self._rx_leftover.clear()
        while not self.should_stop():
            if deadline is not None and time.monotonic() >= deadline:
                self._log(fh, "timeout reached; stopping")
                return "timeout"
            tick = 0.5
            if deadline is not None:
                tick = min(tick, max(0.0, deadline - time.monotonic()))
            ready, _, _ = select.select([fd], [], [], tick)
            if not ready:
                continue
            try:
                data = os.read(fd, self.read_size)
            except BlockingIOError:
                continue
            except OSError:
                return "error"
            if not data:
                return "eof"
            self._write(fh, data)
            if self.once:
                return "once"
        return "stopped"


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-o", "--output", type=Path, default=Path("xnu-usb-monitor.log"),
                        help="log file to append timestamped bytes to (default: xnu-usb-monitor.log)")
    parser.add_argument("--port", default=None,
                        help="explicit serial device (default: first of /dev/ttyACM*, /dev/cu.usbmodem*)")
    parser.add_argument("--probe", action="store_true",
                        help="on connect, send SXNU1 HELLO/PING/STATUS (session/seq handshake)")
    parser.add_argument("--probe-timeout", type=float, default=5.0,
                        help="seconds to wait for each SXNU1R reply (default: 5)")
    parser.add_argument("--retry-delay", type=float, default=2.0,
                        help="seconds between reconnect attempts (default: 2)")
    parser.add_argument("--once", action="store_true",
                        help="connect once, copy until disconnect/EOF, then exit")
    parser.add_argument("--timeout", type=float, default=0.0,
                        help="overall wall-clock limit in seconds; 0 (default) runs until SIGINT")
    args = parser.parse_args(argv)
    if args.probe_timeout <= 0:
        parser.error("--probe-timeout must be positive")
    if args.retry_delay < 0:
        parser.error("--retry-delay must be nonnegative")
    if args.timeout < 0:
        parser.error("--timeout must be nonnegative (0 = no limit)")

    stop = {"requested": False}

    def request_stop(signum, frame):
        # I only set a flag here: I never unwind between a write and its
        # byte accounting, and select() is re-entered with a short tick.
        stop["requested"] = True

    previous_int = previous_term = None
    if threading.current_thread() is threading.main_thread():
        previous_int = signal.signal(signal.SIGINT, request_stop)
        previous_term = signal.signal(signal.SIGTERM, request_stop)
    deadline = time.monotonic() + args.timeout if args.timeout > 0 else None
    monitor = SerialMonitor(args.output, explicit_port=args.port, probe=args.probe,
                            probe_timeout=args.probe_timeout, retry_delay=args.retry_delay,
                            once=args.once, should_stop=lambda: stop["requested"])
    try:
        return monitor.run(deadline=deadline)
    except KeyboardInterrupt:
        return 0
    finally:
        if previous_int is not None:
            signal.signal(signal.SIGINT, previous_int)
        if previous_term is not None:
            signal.signal(signal.SIGTERM, previous_term)


if __name__ == "__main__":
    raise SystemExit(main())
