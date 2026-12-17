#!/usr/bin/env python3
"""Long-lived USB-shell session plus raw SXNU1 control socket.

I keep the proven Boot43 session behaviour: I own the XNU USB CDC tty, I split
console text from G7S1 frames, I expose a command FIFO for shell input, and I
forward raw SXNU1 control requests from a private Unix socket to the kernel and
the matching reply back to the client.  Unlike the original Boot43 script, the
port, runtime directory and file prefix are command-line options so the same
verified code can drive any boot.

Runtime files (all below --run-dir, default /mnt/nvme2/gts7lwifi-work/run):
  <prefix>-serial.log   raw bytes read from the tty
  <prefix>-console.log  demuxed console text
  <prefix>-dataout.log  TYPE_DATA_OUT payloads
  <prefix>-events.log   one timestamped event per line
  <prefix>-cmd          FIFO; write shell commands here
  <prefix>-control.sock private SXNU1 control socket
"""

import argparse
import errno
import fcntl
import importlib.util
import os
import select
import socket
import struct
import sys
import termios
import time


def default_repo():
    """I derive the repo root from this file: scripts/host/ -> ../.."""
    here = os.path.dirname(os.path.abspath(__file__))
    return os.path.abspath(os.path.join(here, "..", ".."))


def load_repo_modules(repo):
    """I load the repo's framing codec and the SXNU1 control codec."""
    host_dir = os.path.join(repo, "drivers/QcomXnuUsbDebug/usb-shell/host")
    sys.path.insert(0, host_dir)
    import gts7usb_proto as proto

    control_path = os.path.join(repo, "drivers/QcomXnuUsbDebug/scripts/xnu_usb_control.py")
    spec = importlib.util.spec_from_file_location("xnu_usb_control_host", control_path)
    if spec is None or spec.loader is None:
        raise SystemExit("cannot load %s" % control_path)
    control = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(control)
    return proto, control


class EventLog:
    def __init__(self, path):
        self.path = path

    def __call__(self, text):
        line = "%s %s" % (time.strftime("%H:%M:%S"), text)
        print(line, flush=True)
        with open(self.path, "a") as f:
            f.write(line + "\n")


def configure(fd):
    """I put the CDC tty in raw 115200 mode and raise DTR/RTS."""
    attrs = termios.tcgetattr(fd)
    iflag, oflag, cflag, lflag, _ispeed, _ospeed, cc = attrs
    iflag &= ~(termios.IGNBRK | termios.BRKINT | termios.PARMRK |
               termios.ISTRIP | termios.INLCR | termios.IGNCR |
               termios.ICRNL | termios.IXON)
    oflag &= ~termios.OPOST
    lflag &= ~(termios.ECHO | termios.ECHONL | termios.ICANON |
               termios.ISIG | termios.IEXTEN)
    cflag &= ~(termios.CSIZE | termios.PARENB | termios.CSTOPB)
    cflag |= termios.CS8 | termios.CREAD | termios.CLOCAL
    cc[termios.VMIN] = 0
    cc[termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW,
                      [iflag, oflag, cflag, lflag,
                       termios.B115200, termios.B115200, cc])
    fcntl.ioctl(fd, termios.TIOCMBIS,
                struct.pack("I", termios.TIOCM_DTR | termios.TIOCM_RTS))


def write_all(fd, data, deadline):
    """I write every byte or I return False at the deadline."""
    view = memoryview(data)
    while view:
        try:
            n = os.write(fd, view)
        except BlockingIOError:
            remaining = deadline - time.time()
            if remaining <= 0:
                return False
            select.select([], [fd], [], min(0.2, remaining))
            continue
        if n <= 0:
            return False
        view = view[n:]
    return True


def send_shell(fd, payload, proto, event):
    """I split one shell command into 64-byte G7S1 TYPE_DATA frames."""
    for off in range(0, len(payload), proto.MAX_PAYLOAD):
        data = proto.encode(proto.TYPE_DATA, payload[off:off + proto.MAX_PAYLOAD])
        if not write_all(fd, data, time.time() + 3.0):
            event("shell write failed")
            return False
    event("sent %r" % payload)
    return True


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--port", default="/dev/ttyACM1",
                        help="XNU USB CDC tty (default: /dev/ttyACM1)")
    parser.add_argument("--run-dir", default="/mnt/nvme2/gts7lwifi-work/run",
                        help="directory for runtime logs, FIFO and socket")
    parser.add_argument("--prefix", default="xnu-session",
                        help="runtime file prefix (default: xnu-session)")
    parser.add_argument("--repo", default=default_repo(),
                        help="UniXNU board repo root (default: derived from this file)")
    parser.add_argument("--timeout", type=float, default=4000.0,
                        help="total session lifetime in seconds (default: 4000)")
    parser.add_argument("--keep-socket", action="store_true",
                        help="do not unlink the control socket on exit")
    args = parser.parse_args(argv)

    if args.timeout <= 0:
        parser.error("--timeout must be positive")
    os.makedirs(args.run_dir, exist_ok=True)
    raw_path = os.path.join(args.run_dir, args.prefix + "-serial.log")
    console_path = os.path.join(args.run_dir, args.prefix + "-console.log")
    dataout_path = os.path.join(args.run_dir, args.prefix + "-dataout.log")
    events_path = os.path.join(args.run_dir, args.prefix + "-events.log")
    fifo_path = os.path.join(args.run_dir, args.prefix + "-cmd")
    sock_path = os.path.join(args.run_dir, args.prefix + "-control.sock")

    event = EventLog(events_path)
    proto, control = load_repo_modules(args.repo)

    try:
        os.unlink(sock_path)
    except FileNotFoundError:
        pass
    listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    listener.bind(sock_path)
    os.chmod(sock_path, 0o600)
    listener.listen(4)
    listener.setblocking(False)
    event("control socket %s ready" % sock_path)

    try:
        os.mkfifo(fifo_path)
    except FileExistsError:
        pass
    cmd_fd = os.open(fifo_path, os.O_RDWR | os.O_NONBLOCK)
    out_raw = open(raw_path, "ab", buffering=0)
    out_console = open(console_path, "ab", buffering=0)
    out_data = open(dataout_path, "ab", buffering=0)
    demux = proto.Demux()
    extractor = control.ReplyExtractor()
    pending = None  # {"client": socket, "request": Request, "deadline": float}
    clients = {}
    deadline = time.time() + args.timeout
    seen_tty = False
    prompt_seen = False
    out_acc = b""
    console_acc = b""

    try:
        while time.time() < deadline:
            try:
                fd = os.open(args.port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
            except OSError as exc:
                if exc.errno not in (errno.ENOENT, errno.ENODEV, errno.EIO, errno.EACCES):
                    raise
                time.sleep(0.2)
                continue
            seen_tty = True
            configure(fd)
            event("opened %s" % args.port)
            disconnect = False
            try:
                while time.time() < deadline:
                    read_fds = [fd, cmd_fd, listener] + list(clients)
                    ready, _, _ = select.select(read_fds, [], [], 0.2)
                    if cmd_fd in ready:
                        payload = os.read(cmd_fd, 4096)
                        if payload:
                            send_shell(fd, payload, proto, event)
                    if listener in ready:
                        try:
                            conn, _ = listener.accept()
                        except BlockingIOError:
                            conn = None
                        if conn is not None:
                            conn.setblocking(False)
                            clients[conn] = bytearray()
                    for conn in list(clients):
                        if conn not in ready:
                            continue
                        try:
                            chunk = conn.recv(control.FRAME_BYTES + 1)
                        except BlockingIOError:
                            continue
                        except OSError:
                            chunk = b""
                        buf = clients[conn]
                        buf.extend(chunk)
                        if not chunk:
                            clients.pop(conn, None)
                            conn.close()
                            continue
                        newline = buf.find(b"\n")
                        if newline < 0:
                            if len(buf) > control.FRAME_BYTES:
                                clients.pop(conn, None)
                                conn.close()
                            continue
                        try:
                            req = control.parse_request(bytes(buf[:newline + 1]))
                        except control.ControlError as exc:
                            event("control rejected: %s" % exc)
                            clients.pop(conn, None)
                            conn.close()
                            continue
                        clients.pop(conn, None)
                        if pending is not None:
                            event("control busy, rejected %s" % req.verb)
                            conn.close()
                            continue
                        if not write_all(fd, req.raw, time.time() + 2.0):
                            event("control write timeout %s" % req.verb)
                            conn.close()
                            continue
                        event("control %s session=%016x seq=%08x" %
                              (req.verb, req.session, req.seq))
                        pending = {
                            "client": conn,
                            "request": req,
                            "deadline": time.time() + 15.0,
                        }
                    if pending is not None and time.time() >= pending["deadline"]:
                        event("control timeout %s" % pending["request"].verb)
                        try:
                            pending["client"].close()
                        except OSError:
                            pass
                        pending = None
                    if fd in ready:
                        try:
                            data = os.read(fd, 65536)
                        except BlockingIOError:
                            continue
                        except OSError as exc:
                            event("read disconnect: %s" % exc)
                            disconnect = True
                            break
                        if not data:
                            event("eof/disconnect")
                            disconnect = True
                            break
                        out_raw.write(data)
                        for reply in extractor.feed(data):
                            event("control reply %s %s session=%016x seq=%08x fields=%s" %
                                  (reply.verb, reply.status, reply.session, reply.seq,
                                   reply.fields))
                            if pending is None:
                                continue
                            req = pending["request"]
                            matches = reply.verb == req.verb and (
                                (req.verb == "HELLO" and reply.seq == 0) or
                                (reply.session == req.session and reply.seq == req.seq))
                            if not matches:
                                continue
                            client = pending["client"]
                            pending = None
                            try:
                                client.setblocking(True)
                                client.sendall(reply.raw)
                            except OSError as exc:
                                event("control reply send failed: %s" % exc)
                            try:
                                client.close()
                            except OSError:
                                pass
                        text, frames = demux.feed(data)
                        if text:
                            out_console.write(text)
                            console_acc += text
                            if b"gts7usb ready" in console_acc or b"USB RETRY" in console_acc:
                                event("console tail: %r" % console_acc[-300:])
                                console_acc = b""
                        for ftype, flags, payload in frames:
                            if ftype == proto.TYPE_STATUS:
                                event("STATUS %r" % payload)
                            elif ftype == proto.TYPE_DATA_OUT:
                                out_data.write(payload)
                                out_acc += payload
                                if b"gts7sh:/# " in out_acc:
                                    event("PROMPT_SEEN=%r" % out_acc[-300:])
                                    prompt_seen = True
                                    out_acc = b""
                                elif len(out_acc) > 4096:
                                    out_acc = out_acc[-4096:]
                            else:
                                event("frame type=%d flags=%d len=%d" %
                                      (ftype, flags, len(payload)))
            finally:
                try:
                    os.close(fd)
                except OSError:
                    pass
            if disconnect:
                event("serial disconnected; waiting for reconnect")
                time.sleep(0.5)
        event("session deadline reached (tty_seen=%s prompt_seen=%s)" %
              (seen_tty, prompt_seen))
    finally:
        if pending is not None:
            try:
                pending["client"].close()
            except OSError:
                pass
        for conn in clients:
            try:
                conn.close()
            except OSError:
                pass
        listener.close()
        os.close(cmd_fd)
        for handle in (out_raw, out_console, out_data):
            handle.close()
        if not args.keep_socket:
            try:
                os.unlink(sock_path)
            except FileNotFoundError:
                pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
