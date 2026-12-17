#!/usr/bin/env python3
"""Stage the GTS7 USB shell payload for the gts7lwifi iPadOS 17 addon.

This mirrors the proven BlueTool packaging (scripts/build-t970-bluetool.py):

  1. build and ad-hoc sign the arm64 daemon and shell for iOS 17;
  2. add org.unixnu.gts7usb.shell to the launchd cache with UniXNU's
     merge_launchd_cache (canonical /System/Library/LaunchDaemons/<label>.plist
     key) and re-sign the cache with sign_launchd_cache;
  3. append wifi-xpc/ (the cache) and gts7usb/ (daemon, shell, plist) to a
     GPU addon with UniXNU scripts/addon-add-dir.py;
  4. append the daemon, shell and cache CDHashes to the trust bundle with
     UniXNU scripts/trust-append-module.py.

Run it after the Wi-Fi and Bluetooth builds, using their output cache as
--cache-in. Nothing is written into the main UniXNU repo.

Example:
  ./stage-gts7usb.py --unixnu ~/src/UniXNU \\
      --cache-in /tmp/wifi/xpc/launchd.plist \\
      --addon /tmp/wifi/addon.bin --addon-out /tmp/usb/addon.bin \\
      --trust /tmp/wifi/trust.bin --trust-out /tmp/usb/trust.bin \\
      --out /tmp/usb/stage
"""

import argparse
import importlib.util
import json
import plistlib
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
BASE = HERE.parent
JOB = "org.unixnu.gts7usb.shell"
EXEC_DIR = "gts7usb"
EXEC_PATH = "/private/var/ngpu/gts7usb/gts7usb-shell"
SHELL_PATH = "/private/var/ngpu/gts7usb/bin/gts7sh"


def run(cmd):
    print("+", " ".join(str(c) for c in cmd))
    subprocess.run([str(c) for c in cmd], check=True)


def load_runtime(unixnu: Path):
    spec = importlib.util.spec_from_file_location(
        "boot_runtime", unixnu / "scripts/build-boot-runtime.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def build(cc, sdk, source, output, extra):
    cmd = [cc]
    if sdk:
        cmd += ["--sdk", sdk]
    cmd += ["-arch", "arm64", "-miphoneos-version-min=17.0",
            "-O2", "-Wall", "-Wextra", "-I", str(BASE.parent / "kernel")]
    cmd += extra
    cmd += ["-o", str(output), str(source)]
    output.parent.mkdir(parents=True, exist_ok=True)
    run(cmd)


def sign(binary: Path, entitlements: Path):
    run(["codesign", "-f", "-s", "-", "--entitlements", str(entitlements),
         "--pagesize", "4096", str(binary)])
    run(["codesign", "-dvvv", str(binary)])


JOB_KEY = "/System/Library/LaunchDaemons/" + JOB + ".plist"


def shell_job():
    return {
        "Label": JOB,
        # The daemon opens /dev/gts7usb itself; argv[1] is an optional shell
        # executable, so passing the cdev path here made it try to execl the
        # device node instead of gts7sh.
        "ProgramArguments": [EXEC_PATH],
        "UserName": "root",
        "GroupName": "wheel",
        "RunAtLoad": True,
        "KeepAlive": {"SuccessfulExit": False},
        "ThrottleInterval": 5,
        "ProcessType": "Interactive",
        "EnvironmentVariables": {
            "TERM": "xterm-256color",
            "HOME": "/var/root",
            "PATH": ("/private/var/ngpu/gts7usb/bin:/var/jb/usr/bin:"
                     "/usr/bin:/bin:/usr/sbin:/sbin"),
        },
        "StandardOutPath": "/private/var/log/gts7usb-shell.log",
        "StandardErrorPath": "/private/var/log/gts7usb-shell.log",
    }


def merge_cache(cache_in: Path, cache_out: Path, daemons_dir: Path, runtime):
    original = plistlib.loads(cache_in.read_bytes())
    if original.get("VersionNumber") != 7:
        raise SystemExit("unexpected launchd cache version: %r" %
                         original.get("VersionNumber"))
    job = shell_job()
    daemons_dir.mkdir(parents=True, exist_ok=True)
    (daemons_dir / f"{JOB}.plist").write_bytes(plistlib.dumps(job))
    report = runtime.merge_launchd_cache(cache_in, daemons_dir, cache_out)
    report.update(runtime.sign_launchd_cache(cache_out))
    merged = plistlib.loads(cache_out.read_bytes())
    if merged["LaunchDaemons"].pop(JOB_KEY, None) != job or merged != original:
        raise SystemExit("launchd cache merge changed an original entry")
    return report


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--unixnu", type=Path, required=True,
                    help="UniXNU checkout (for addon/trust/sign helpers)")
    ap.add_argument("--cc", default="xcrun", help="compiler driver (default xcrun)")
    ap.add_argument("--sdk", default="iphoneos", help="SDK for xcrun (default iphoneos)")
    ap.add_argument("--cache-in", type=Path, required=True,
                    help="existing launchd.plist to extend")
    ap.add_argument("--addon", type=Path)
    ap.add_argument("--addon-out", type=Path)
    ap.add_argument("--trust", type=Path)
    ap.add_argument("--trust-out", type=Path)
    ap.add_argument("--out", type=Path, required=True,
                    help="staging directory (under /tmp/opencode/portage/usb-shell)")
    ap.add_argument("--skip-build", action="store_true")
    args = ap.parse_args()

    if bool(args.addon) != bool(args.addon_out) or \
            bool(args.trust) != bool(args.trust_out):
        raise SystemExit("--addon needs --addon-out and --trust needs --trust-out")
    unixnu = args.unixnu.resolve()
    runtime = load_runtime(unixnu)
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    ent = BASE / "userland/entitlements.plist"

    daemon = out / "gts7usb" / "gts7usb-shell"
    shell = out / "gts7usb" / "bin" / "gts7sh"
    if not args.skip_build:
        build(args.cc, args.sdk, BASE / "userland/gts7usb-shell.c", daemon, [])
        build(args.cc, args.sdk, BASE / "shell/gts7sh.c", shell, [])
        sign(daemon, ent)
        sign(shell, ent)
    if not daemon.is_file() or not shell.is_file():
        raise SystemExit("missing built binaries under " + str(out))

    shutil.copy2(BASE / "userland/org.unixnu.gts7usb.shell.plist",
                 out / "gts7usb/org.unixnu.gts7usb.shell.plist")
    daemon_cdhash = runtime.verified_cdhash(daemon)
    shell_cdhash = runtime.verified_cdhash(shell)
    cache_report = merge_cache(args.cache_in, out / "xpc/launchd.plist",
                               out / "daemons", runtime)
    hashes = sorted({daemon_cdhash, shell_cdhash, cache_report["cdhash"]})

    report = {
        "daemon_cdhash": daemon_cdhash,
        "shell_cdhash": shell_cdhash,
        "launchd_cache": cache_report,
        "trust_cdhashes": hashes,
        "job": JOB,
        "exec_path": EXEC_PATH,
        "shell_path": SHELL_PATH,
        "cache_in": str(args.cache_in),
    }
    if args.addon:
        run([sys.executable, unixnu / "scripts/addon-add-dir.py",
             args.addon, args.addon_out,
             "wifi-xpc", out / "xpc", "gts7usb", out / "gts7usb"])
        report["addon"] = str(args.addon_out)
    if args.trust:
        run([sys.executable, unixnu / "scripts/trust-append-module.py",
             args.trust, args.trust_out, *hashes])
        report["trust"] = str(args.trust_out)
    (out / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
