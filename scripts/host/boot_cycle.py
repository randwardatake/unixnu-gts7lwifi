#!/usr/bin/env python3
"""Drive one gts7lwifi boot cycle: recovery -> XNU -> smoke -> optional recovery.

I only reboot the device and talk to the existing session tools; I never write
Data or ESP.  I reboot recovery into XNU, wait for the USB tty and the shell
prompt, run a smoke command through the command FIFO, wait for the control
socket to answer HELLO (the first HELLO often times out, so I retry), and
optionally send REBOOT and wait until adb reports recovery again.  Every stage
is timestamped and every wait has its own timeout.

Runtime file defaults match xnu_session_ctl.py: <run-dir>/<prefix>-events.log,
<prefix>-cmd, <prefix>-control.sock, <prefix>-serial.log and
<prefix>-dataout.log below /mnt/nvme2/gts7lwifi-work/run; the session log,
pidfile and saved control replies live in /mnt/nvme2/gts7lwifi-work/logs.
"""

import argparse
import errno
import glob
import json
import os
import subprocess
import sys
import time


def now():
    return time.strftime('%H:%M:%S')


def log(message):
    print(f'[{now()}] {message}', flush=True)


class CycleError(RuntimeError):
    pass


def default_repo():
    here = os.path.dirname(os.path.abspath(__file__))
    return os.path.abspath(os.path.join(here, '..', '..'))


def file_size(path):
    try:
        return os.path.getsize(path)
    except OSError:
        return 0


# --- adb ---------------------------------------------------------------

def run_adb(args, adb_args, timeout):
    cmd = ['adb', '-s', args.serial] + adb_args
    try:
        return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    except FileNotFoundError as exc:
        raise CycleError('adb not found in PATH') from exc
    except subprocess.TimeoutExpired as exc:
        raise CycleError(f'adb timed out after {timeout}s: {" ".join(cmd)}') from exc


def adb_state(args):
    proc = run_adb(args, ['get-state'], args.adb_timeout)
    return (proc.stdout or '').strip() or (proc.stderr or '').strip()


# --- waits -------------------------------------------------------------

def wait_port(args):
    deadline = time.time() + args.tty_timeout
    if args.port:
        while time.time() < deadline:
            if os.path.exists(args.port):
                return args.port
            time.sleep(0.5)
        raise CycleError(f'tty {args.port} did not appear within {args.tty_timeout}s')
    while time.time() < deadline:
        matches = sorted(glob.glob(args.port_glob))
        if matches:
            if len(matches) > 1:
                log(f'port glob {args.port_glob} matched {matches}; using {matches[0]}')
            return matches[0]
        time.sleep(0.5)
    raise CycleError(f'no tty matched {args.port_glob} within {args.tty_timeout}s')


def wait_for_outputs(paths, needles, timeout, starts=None):
    """I poll append-only logs and return (path, line) on the first needle."""
    starts = starts or {}
    positions = {path: starts.get(path, 0) for path in paths}
    buffers = {path: b'' for path in paths}
    deadline = time.time() + timeout
    while time.time() < deadline:
        for path in paths:
            if not os.path.exists(path):
                continue
            with open(path, 'rb') as handle:
                handle.seek(positions[path])
                chunk = handle.read()
                positions[path] = handle.tell()
            if not chunk:
                continue
            buffers[path] += chunk
            while b'\n' in buffers[path]:
                line, buffers[path] = buffers[path].split(b'\n', 1)
                text = line.decode('utf-8', 'replace')
                for needle in needles:
                    if needle in text:
                        return path, text
        time.sleep(0.25)
    raise CycleError(f'timed out after {timeout}s waiting for {needles} in {paths}')


def send_fifo(path, command, timeout):
    payload = (command.rstrip('\n') + '\n').encode('utf-8')
    deadline = time.time() + timeout
    while True:
        try:
            fd = os.open(path, os.O_WRONLY | os.O_NONBLOCK)
            break
        except OSError as exc:
            if exc.errno in (errno.ENXIO, errno.ENOENT) and time.time() < deadline:
                time.sleep(0.2)
                continue
            raise CycleError(f'cannot open command FIFO {path}: {exc}') from exc
    try:
        os.write(fd, payload)
    finally:
        os.close(fd)
    log(f'wrote to {path}: {command!r}')


# --- session control ---------------------------------------------------

def check_existing_session(args):
    pidfile = os.path.join(args.run_dir, args.prefix + '-session.pid')
    if not os.path.exists(pidfile):
        return
    try:
        with open(pidfile, encoding='utf-8') as handle:
            pid = int(handle.read().strip())
    except (OSError, ValueError):
        os.unlink(pidfile)
        return
    try:
        with open(f'/proc/{pid}/cmdline', 'rb') as handle:
            cmdline = handle.read().replace(b'\0', b' ').decode('utf-8', 'replace')
    except OSError:
        os.unlink(pidfile)
        return
    if 'xnu_session_ctl' in cmdline or (args.prefix in cmdline and args.run_dir in cmdline):
        raise CycleError(
            f'an xnu_session_ctl is already running for this prefix (pid {pid}): '
            f'{cmdline.strip()}; stop it or use another --prefix')
    os.unlink(pidfile)


def launch_session(args, port):
    cmd = [sys.executable, args.session_ctl, '--port', port,
           '--run-dir', args.run_dir, '--prefix', args.prefix]
    if args.session_timeout is not None:
        cmd += ['--timeout', str(args.session_timeout)]
    os.makedirs(os.path.dirname(args.session_log), exist_ok=True)
    handle = open(args.session_log, 'ab')
    try:
        proc = subprocess.Popen(cmd, stdout=handle, stderr=subprocess.STDOUT,
                                start_new_session=True)
    finally:
        handle.close()
    pidfile = os.path.join(args.run_dir, args.prefix + '-session.pid')
    with open(pidfile, 'w', encoding='utf-8') as out:
        out.write(f'{proc.pid}\n')
    log(f'session started pid={proc.pid} log={args.session_log} pidfile={pidfile}')
    return proc


def stop_session(proc, timeout):
    if proc.poll() is not None:
        log(f'session pid={proc.pid} already exited rc={proc.returncode}')
        return
    log(f'stopping session pid={proc.pid} (SIGTERM)')
    proc.terminate()
    try:
        proc.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        log('session did not stop; sending SIGKILL')
        proc.kill()
        proc.wait(timeout=5)


def usb_control(args, verb, timeout):
    cmd = [sys.executable, args.usb_control, '--socket', args.socket,
           '--timeout', str(timeout), verb]
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout + 15)
    except subprocess.TimeoutExpired as exc:
        raise CycleError(f'{verb} timed out after {timeout + 15}s') from exc
    reply = None
    out = (proc.stdout or '').strip()
    if out:
        try:
            reply = json.loads(out)
        except json.JSONDecodeError:
            reply = None
    detail = (proc.stderr or '').strip() or out
    return proc.returncode, reply, detail


def save_status(args, verb, reply, detail):
    os.makedirs(args.log_dir, exist_ok=True)
    if reply is not None:
        line = f'{now()} {verb} {json.dumps(reply, sort_keys=True)}'
    else:
        line = f'{now()} {verb} ERROR {detail}'
    with open(args.status_log, 'a', encoding='utf-8') as handle:
        handle.write(line + '\n')
    log(line)


def wait_control(args):
    deadline = time.time() + args.control_timeout
    attempt = 0
    while time.time() < deadline:
        attempt += 1
        remaining = deadline - time.time()
        per = max(1.0, min(args.control_attempt_timeout, remaining))
        rc, reply, detail = usb_control(args, 'hello', per)
        if rc == 0 and reply and reply.get('ok'):
            log(f'control HELLO ok on attempt {attempt}: {reply.get("fields")}')
            return reply
        log(f'control HELLO attempt {attempt} not ready: rc={rc} {detail}')
        time.sleep(max(1.0, min(3.0, deadline - time.time())))
    raise CycleError(
        f'control socket {args.socket} did not answer HELLO within {args.control_timeout}s')


def wait_recovery_after_reboot(args):
    deadline = time.time() + args.recovery_timeout
    seen_gone = False
    while time.time() < deadline:
        state = adb_state(args)
        if state != 'recovery':
            seen_gone = True
        elif seen_gone:
            return
        time.sleep(0.5)
    raise CycleError(f'device did not return to recovery within {args.recovery_timeout}s')


# --- main --------------------------------------------------------------

def build_parser(repo):
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog='''examples:
  boot_cycle.py --prefix boot48run
  boot_cycle.py --prefix boot48run --reboot-recovery
  boot_cycle.py --prefix boot48run --skip-reboot-from-recovery --no-launch
  boot_cycle.py --prefix boot48run --smoke-cmd 'ls /' --smoke-expect 'gts7sh'

--no-launch attaches to a session that is already running with the same
--run-dir and --prefix, so custom --socket/--fifo/--events-log paths only make
sense when the running xnu_session_ctl uses the same paths.
''')
    parser.add_argument('--serial', default='R52R602Z32V', help='adb serial')
    parser.add_argument('--port', default=None,
                        help='exact XNU USB tty (default: first --port-glob match)')
    parser.add_argument('--port-glob', default='/dev/ttyACM*',
                        help='glob for the XNU USB tty (default: /dev/ttyACM*)')
    parser.add_argument('--prefix', default='boot-cycle',
                        help='runtime file prefix (default: boot-cycle)')
    parser.add_argument('--run-dir', default='/mnt/nvme2/gts7lwifi-work/run',
                        help='runtime directory (default: /mnt/nvme2/gts7lwifi-work/run)')
    parser.add_argument('--log-dir', default='/mnt/nvme2/gts7lwifi-work/logs',
                        help='log directory (default: /mnt/nvme2/gts7lwifi-work/logs)')
    parser.add_argument('--socket', default=None,
                        help='control socket (default: <run-dir>/<prefix>-control.sock)')
    parser.add_argument('--fifo', default=None,
                        help='command FIFO (default: <run-dir>/<prefix>-cmd)')
    parser.add_argument('--events-log', default=None,
                        help='session events log (default: <run-dir>/<prefix>-events.log)')
    parser.add_argument('--raw-log', default=None,
                        help='raw tty log (default: <run-dir>/<prefix>-serial.log)')
    parser.add_argument('--dataout-log', default=None,
                        help='shell output log (default: <run-dir>/<prefix>-dataout.log)')
    parser.add_argument('--status-log', default=None,
                        help='saved control replies (default: <log-dir>/<prefix>-boot-cycle-status.log)')
    parser.add_argument('--session-log', default=None,
                        help='xnu_session_ctl output (default: <log-dir>/<prefix>-session-ctl.log)')
    parser.add_argument('--session-ctl', default=os.path.join(repo, 'scripts/host/xnu_session_ctl.py'),
                        help='xnu_session_ctl.py path')
    parser.add_argument('--usb-control',
                        default=os.path.join(repo, 'drivers/QcomXnuUsbDebug/scripts/xnu_usb_control.py'),
                        help='xnu_usb_control.py path')
    parser.add_argument('--session-timeout', type=float, default=None,
                        help='xnu_session_ctl --timeout (default: its own default)')

    parser.add_argument('--tty-timeout', type=float, default=240.0,
                        help='seconds to wait for the USB tty (default: 240)')
    parser.add_argument('--prompt-timeout', type=float, default=120.0,
                        help='seconds to wait for PROMPT_SEEN (default: 120)')
    parser.add_argument('--control-timeout', type=float, default=90.0,
                        help='seconds to retry HELLO on the control socket (default: 90)')
    parser.add_argument('--control-attempt-timeout', type=float, default=10.0,
                        help='per-request control timeout (default: 10)')
    parser.add_argument('--recovery-timeout', type=float, default=180.0,
                        help='seconds to wait for recovery after REBOOT (default: 180)')
    parser.add_argument('--adb-timeout', type=float, default=30.0,
                        help='per adb command timeout (default: 30)')
    parser.add_argument('--fifo-timeout', type=float, default=10.0,
                        help='seconds to wait for the command FIFO (default: 10)')
    parser.add_argument('--smoke-cmd', default='echo BOOT_CYCLE_OK',
                        help="shell command sent through the FIFO; '' disables the smoke test")
    parser.add_argument('--smoke-expect', default='BOOT_CYCLE_OK',
                        help='text to wait for in the shell output (default: BOOT_CYCLE_OK)')
    parser.add_argument('--smoke-timeout', type=float, default=30.0,
                        help='seconds to wait for the smoke response (default: 30)')
    parser.add_argument('--session-stop-timeout', type=float, default=10.0,
                        help='seconds to wait for SIGTERM after --reboot-recovery (default: 10)')

    parser.add_argument('--skip-reboot-from-recovery', action='store_true',
                        help='do not run adb reboot system (attach to a running boot)')
    parser.add_argument('--reboot-recovery', action='store_true',
                        help='after the smoke test send REBOOT and wait for recovery')
    parser.add_argument('--no-launch', action='store_true',
                        help='do not start xnu_session_ctl; use an existing session')
    return parser


def main(argv=None):
    repo = default_repo()
    parser = build_parser(repo)
    args = parser.parse_args(argv)
    started = time.time()

    args.run_dir = os.path.abspath(args.run_dir)
    args.log_dir = os.path.abspath(args.log_dir)
    args.socket = args.socket or os.path.join(args.run_dir, args.prefix + '-control.sock')
    args.fifo = args.fifo or os.path.join(args.run_dir, args.prefix + '-cmd')
    args.events_log = args.events_log or os.path.join(args.run_dir, args.prefix + '-events.log')
    args.raw_log = args.raw_log or os.path.join(args.run_dir, args.prefix + '-serial.log')
    args.dataout_log = args.dataout_log or os.path.join(args.run_dir, args.prefix + '-dataout.log')
    args.status_log = args.status_log or os.path.join(args.log_dir, args.prefix + '-boot-cycle-status.log')
    args.session_log = args.session_log or os.path.join(args.log_dir, args.prefix + '-session-ctl.log')

    try:
        for path, name in ((args.session_ctl, '--session-ctl'), (args.usb_control, '--usb-control')):
            if not os.path.isfile(path):
                raise CycleError(f'{name} not found: {path}')
        os.makedirs(args.run_dir, exist_ok=True)
        os.makedirs(args.log_dir, exist_ok=True)
        if args.no_launch:
            for path in (args.events_log, args.fifo, args.socket):
                if not os.path.exists(path):
                    raise CycleError(f'--no-launch needs a running session, but {path} is missing')

        if not args.skip_reboot_from_recovery:
            log('STAGE reboot-from-recovery')
            state = adb_state(args)
            log(f'adb state is {state!r}')
            if state != 'recovery':
                raise CycleError(
                    f'device is not in recovery (state={state!r}); '
                    'use --skip-reboot-from-recovery to attach to a running boot')
            proc = run_adb(args, ['reboot', 'system'], args.adb_timeout)
            if proc.returncode != 0:
                detail = (proc.stderr or proc.stdout or '').strip()
                raise CycleError(f'adb reboot system failed: {detail}')
            log('reboot system sent')
        else:
            log('STAGE reboot-from-recovery: skipped')

        session = None
        if args.no_launch:
            log('STAGE wait-xnu: skipped (--no-launch)')
            log('STAGE launch: skipped (--no-launch)')
            prompt_start = 0
        else:
            log('STAGE wait-xnu')
            port = wait_port(args)
            log(f'XNU tty ready: {port}')
            log('STAGE launch')
            check_existing_session(args)
            prompt_start = file_size(args.events_log)
            session = launch_session(args, port)

        log('STAGE wait-prompt')
        path, line = wait_for_outputs([args.events_log], ['PROMPT_SEEN'],
                                      args.prompt_timeout, {args.events_log: prompt_start})
        log(f'prompt event in {path}: {line}')

        if args.smoke_cmd:
            log(f'STAGE smoke: {args.smoke_cmd!r}')
            expect = args.smoke_expect or args.smoke_cmd.split()[-1]
            starts = {args.dataout_log: file_size(args.dataout_log),
                      args.raw_log: file_size(args.raw_log)}
            send_fifo(args.fifo, args.smoke_cmd, args.fifo_timeout)
            path, line = wait_for_outputs([args.dataout_log, args.raw_log], [expect],
                                          args.smoke_timeout, starts)
            log(f'smoke response in {path}: {line}')
        else:
            log('STAGE smoke: skipped (empty --smoke-cmd)')

        log('STAGE control-hello')
        wait_control(args)

        log('STAGE control-status')
        rc, reply, detail = usb_control(args, 'status', args.control_attempt_timeout)
        save_status(args, 'STATUS', reply, detail)
        if rc != 0 or not reply or not reply.get('ok'):
            raise CycleError(f'STATUS failed: rc={rc} {detail}')

        if args.reboot_recovery:
            log('STAGE reboot-to-recovery')
            rc, reply, detail = usb_control(args, 'reboot', args.control_attempt_timeout)
            save_status(args, 'REBOOT', reply, detail)
            if rc != 0 or not reply or not reply.get('ok'):
                log(f'REBOOT reply not OK (rc={rc}); still waiting for recovery: {detail}')
            wait_recovery_after_reboot(args)
            log('device is back in recovery')
            if session is not None:
                stop_session(session, args.session_stop_timeout)
        else:
            log('STAGE reboot-to-recovery: skipped')
            if session is not None:
                log(f'session left running pid={session.pid}; stop it when done')

        log(f'BOOT_CYCLE_DONE elapsed={time.time() - started:.1f}s')
        return 0
    except CycleError as exc:
        log(f'BOOT_CYCLE_FAILED: {exc} elapsed={time.time() - started:.1f}s')
        return 1


if __name__ == '__main__':
    raise SystemExit(main())
