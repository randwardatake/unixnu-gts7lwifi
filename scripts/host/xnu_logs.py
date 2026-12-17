#!/usr/bin/env python3
"""Collect, archive and parse UniXNU gts7lwifi boot-test logs.

I keep this script stdlib-only and host-only: it archives local session logs,
optionally pulls a BootLog over adb (read-only), parses the captured text, and
writes machine/human reports. I do not touch the live device beyond adb reads.
"""

from __future__ import annotations

import argparse
import datetime as _dt
import fcntl
import glob
import hashlib
import json
import os
import re
import subprocess
import sys
from pathlib import Path
from typing import Any

SCHEMA_VERSION = 1
DEFAULT_RUN_ROOT = "/mnt/nvme2/gts7lwifi-work/runs"
DEFAULT_SESSION_DIR = "/mnt/nvme2/gts7lwifi-work/run"
DEFAULT_PREFIX = "xnu-session"
DEFAULT_SERIAL = "R52R602Z32V"
DEFAULT_INDEX = "/mnt/nvme2/gts7lwifi-work/runs/index.jsonl"
DEFAULT_READ_BOOT_LOG = "/mnt/nvme2/gts7lwifi-work/repos/unixnu-gts7lwifi/tools/read-boot-log.py"

# I match both the names xnu_session_ctl.py writes and the names requested in the
# automation brief, so older/newer session controllers both archive cleanly.
SESSION_NAME_HINTS = (
    "{prefix}-console.log",
    "{prefix}-dataout.log",
    "{prefix}-shell-session.log",
    "{prefix}-serial-capture.log",
    "{prefix}-serial.log",
    "{prefix}-events.log",
    "{prefix}-cmd",
    "{prefix}-control.sock",
)

BOOTLOG_MARKERS = {
    "mobileactivationd": re.compile(r"mobileactivationd", re.I),
    "SpringBoard": re.compile(r"SpringBoard"),
    "SIGTRAP": re.compile(r"SIGTRAP|trap", re.I),
    "PerfPowerServices": re.compile(r"PerfPowerServices"),
    "BLPHASE": re.compile(r"BLPHASE"),
    "WALLPAPER": re.compile(r"WALLPAPER"),
    "GPUROW": re.compile(r"GPUROW"),
    "EXITLOG": re.compile(r"EXITLOG|EXIT\s"),
    "SH": re.compile(r"\bSH:\s|SH probe="),
    "sheng_madir": re.compile(r"sheng madir"),
    "sheng_mobileactivation_dirs_failed": re.compile(r"sheng mobileactivation dirs failed"),
    "QCOM_USB": re.compile(r"QCOM USB|QCOM XNU USB CDC ACM|USB RETRY"),
    "timeout": re.compile(r"timeout|timed out", re.I),
    "BRESET": re.compile(r"\bBRESET\b"),
}

CONSOLE_MARKERS = {
    "qcom_usb_cdc_acm": re.compile(r"QCOM XNU USB CDC ACM"),
    "usb_retry_control_started": re.compile(r"USB RETRY control started"),
    "exitlog": re.compile(r"EXITLOG"),
    "sh": re.compile(r"\bSH\b|gts7sh:"),
    "shell_prompt": re.compile(r"gts7sh:/#|[#\$] "),
    "crash": re.compile(r"panic|SIGTRAP|fault|crash|mobileactivationd|SpringBoard", re.I),
    "control_reply": re.compile(r"SXNU1R|control reply|hello|status|reboot", re.I),
}


def utc_now() -> str:
    return _dt.datetime.now(_dt.timezone.utc).replace(microsecond=0).isoformat()


def local_run_name() -> str:
    return _dt.datetime.now().strftime("%Y%m%d-%H%M%S")


def eprint(msg: str) -> None:
    print(msg, file=sys.stderr)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def read_text(path: Path, limit: int | None = None) -> str:
    data = path.read_bytes()
    if limit is not None and len(data) > limit:
        data = data[-limit:]
    return data.decode("utf-8", errors="replace")


def tail_lines(text: str, n: int = 40) -> list[str]:
    lines = text.splitlines()
    return lines[-n:]


def safe_mkdir(path: Path) -> None:
    path.mkdir(parents=True, exist_ok=True)


def _run_cmd(cmd: list[str], timeout: float = 30.0, cwd: Path | None = None) -> dict[str, Any]:
    proc = subprocess.run(
        cmd,
        cwd=str(cwd) if cwd else None,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        errors="replace",
        timeout=timeout,
    )
    return {
        "cmd": cmd,
        "rc": proc.returncode,
        "stdout": proc.stdout,
        "stderr": proc.stderr,
    }


def adb_state(serial: str | None) -> dict[str, Any]:
    cmd = ["adb"]
    if serial:
        cmd += ["-s", serial]
    cmd += ["get-state"]
    try:
        r = _run_cmd(cmd, timeout=10.0)
        state = (r["stdout"] or "").strip() or None
        return {"serial": serial, "state": state, "rc": r["rc"], "stderr": (r["stderr"] or "").strip() or None}
    except Exception as exc:
        return {"serial": serial, "state": None, "rc": None, "error": str(exc)}


def discover_session_files(session_dir: Path, prefix: str) -> list[Path]:
    found: list[Path] = []
    seen: set[Path] = set()
    for tmpl in SESSION_NAME_HINTS:
        name = tmpl.format(prefix=prefix)
        p = session_dir / name
        if p.exists() and p.is_file() and p not in seen:
            found.append(p)
            seen.add(p)
    # Also pick up any other files that start with prefix and look like logs.
    for p in sorted(session_dir.glob(prefix + "*")):
        if p.is_file() and p not in seen:
            found.append(p)
            seen.add(p)
    return found


def copy_artifact(src: Path, dst_dir: Path) -> dict[str, Any]:
    safe_mkdir(dst_dir)
    dst = dst_dir / src.name
    # Snapshot copy; never delete source.
    data = src.read_bytes()
    dst.write_bytes(data)
    st = src.stat()
    return {
        "name": src.name,
        "source": str(src),
        "archived": str(dst),
        "size": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
        "mtime_utc": _dt.datetime.fromtimestamp(st.st_mtime, _dt.timezone.utc).replace(microsecond=0).isoformat(),
    }

def parse_bootlog_header(text: str) -> dict[str, Any]:
    # I parse key=value lines from header.txt (read-boot-log.py format).
    out: dict[str, Any] = {}
    for line in text.splitlines():
        m = re.match(r"^([A-Za-z_][A-Za-z0-9_]*)\s+(.*\S)\s*$", line)
        if not m:
            continue
        key, val = m.group(1), m.group(2)
        if key in {"boot_id", "first_lba"}:
            try:
                out[key] = int(val, 16) if val.lower().startswith("0x") else int(val)
                out[key + "_hex"] = "0x%x" % out[key]
            except ValueError:
                out[key] = val
        elif re.fullmatch(r"-?\d+", val):
            try:
                out[key] = int(val)
            except ValueError:
                out[key] = val
        else:
            out[key] = val
    return out


def parse_reset_section(text: str) -> dict[str, Any]:
    # I capture the [reset] block lines and key fields; absent -> nulls.
    lines = text.splitlines()
    start = None
    for i, line in enumerate(lines):
        if line.strip() == "[reset]":
            start = i
            break
    if start is None:
        return {"present": False, "lines": [], "mark": None, "pon": None, "psci": None, "imem": None, "watchdog": None}
    collected: list[dict[str, Any]] = []
    # include section header and following lines until next section header like [foo] or EOF
    for j in range(start, len(lines)):
        line = lines[j]
        if j > start and re.match(r"^\[[^\]]+\]\s*$", line):
            break
        collected.append({"line": j + 1, "text": line})
        # stop if we have enough (reset section is small)
        if len(collected) > 20:
            break
    blob = "\n".join(x["text"] for x in collected)
    def find(pat: str) -> str | None:
        m = re.search(pat, blob)
        return m.group(0) if m else None
    return {
        "present": True,
        "lines": collected,
        "psci": find(r"psci[^\n]*"),
        "imem": find(r"imem[^\n]*"),
        "mark": find(r"mark:[^\n]*"),
        "pon": find(r"pon:[^\n]*"),
        "watchdog": find(r"watchdog:[^\n]*"),
    }


def parse_bootlog_text(text: str, source: str | None = None) -> dict[str, Any]:
    lines = text.splitlines()
    facts: dict[str, Any] = {
        "source": source,
        "line_count": len(lines),
        "slot": None,
        "slot_time": None,
        "tag": None,
        "page": None,
    }
    # slot header like: #slot 0 t=0s tag=
    for i, line in enumerate(lines[:20]):
        m = re.match(r"^#slot\s+(\d+)\s+t=(\S+)\s+tag=(.*)$", line.strip())
        if m:
            facts["slot"] = int(m.group(1))
            facts["slot_time"] = m.group(2)
            facts["tag"] = m.group(3)
            facts["slot_line"] = i + 1
            break
    for i, line in enumerate(lines[:40]):
        if line.strip() == "[page]":
            # next non-empty line is page title
            for k in range(i + 1, min(i + 5, len(lines))):
                if lines[k].strip():
                    facts["page"] = lines[k].strip()
                    facts["page_line"] = k + 1
                    break
            break

    # key fields from body
    def grab(pat: str) -> str | None:
        m = re.search(pat, text, re.MULTILINE)
        return m.group(1) if m else None
    facts["boot_id_hint"] = grab(r"boot\s+([0-9a-fA-Fx]+)")
    facts["uptime_line"] = grab(r"^(time=.*)$")
    facts["stage_line"] = grab(r"^(stage:.*)$")
    facts["panic_line"] = grab(r"^(panic:.*)$")
    facts["usb_refused"] = grab(r"^(QCOM USB REFUSED.*)$")
    facts["display_line"] = grab(r"^(DISPLAY .*)$")
    facts["smp_line"] = grab(r"^(SMP .*)$")
    facts["proc_line"] = grab(r"^(PROC .*)$")
    facts["cpu_irq_line"] = grab(r"^(CPU IRQ .*)$")

    reset = parse_reset_section(text)
    facts["reset"] = reset

    matches: dict[str, list[dict[str, Any]]] = {}
    for name, rx in BOOTLOG_MARKERS.items():
        hits: list[dict[str, Any]] = []
        for i, line in enumerate(lines, start=1):
            if rx.search(line):
                hits.append({"line": i, "text": line})
                if len(hits) >= 20:
                    break
        if hits:
            matches[name] = hits
    facts["markers"] = matches
    facts["marker_names"] = sorted(matches.keys())

    # compact notable lines for report
    notable_keys = [
        "mobileactivationd", "SpringBoard", "SIGTRAP", "PerfPowerServices",
        "BLPHASE", "WALLPAPER", "GPUROW", "EXITLOG", "SH",
        "sheng_madir", "sheng_mobileactivation_dirs_failed", "QCOM_USB", "BRESET", "timeout",
    ]
    notable: list[dict[str, Any]] = []
    seen_lines: set[int] = set()
    for k in notable_keys:
        for hit in matches.get(k, [])[:5]:
            ln = hit["line"]
            if ln in seen_lines:
                continue
            seen_lines.add(ln)
            notable.append({"marker": k, "line": ln, "text": hit["text"]})
    facts["notable"] = notable
    return facts

def parse_bootlog_dir(bootlog_dir: Path) -> dict[str, Any]:
    # I locate the newest alioth-* directory containing latest.txt.
    result: dict[str, Any] = {
        "bootlog_dir": str(bootlog_dir),
        "found": False,
        "alioth_dir": None,
        "latest_txt": None,
        "header_txt": None,
        "header": None,
        "facts": None,
    }
    if not bootlog_dir.exists():
        return result
    candidates: list[Path] = []
    for p in bootlog_dir.rglob("latest.txt"):
        # prefer .../alioth-*/latest.txt
        if p.is_file():
            candidates.append(p)
    if not candidates:
        return result
    # pick newest by mtime
    candidates.sort(key=lambda p: p.stat().st_mtime, reverse=True)
    latest = candidates[0]
    alioth_dir = latest.parent
    result["found"] = True
    result["alioth_dir"] = str(alioth_dir)
    result["latest_txt"] = str(latest)
    header = alioth_dir / "header.txt"
    if header.exists():
        result["header_txt"] = str(header)
        try:
            result["header"] = parse_bootlog_header(read_text(header))
        except Exception as exc:
            result["header"] = {"error": str(exc)}
    try:
        result["facts"] = parse_bootlog_text(read_text(latest, limit=2 * 1024 * 1024), source=str(latest))
    except Exception as exc:
        result["facts"] = {"error": str(exc), "source": str(latest)}
    # also record available files
    result["files"] = sorted([str(p) for p in alioth_dir.iterdir() if p.is_file()])
    return result


def summarize_text_log(path: Path, markers: dict[str, re.Pattern[str]], tail_n: int = 40) -> dict[str, Any]:
    text = read_text(path, limit=4 * 1024 * 1024)
    lines = text.splitlines()
    hits: dict[str, list[dict[str, Any]]] = {}
    for name, rx in markers.items():
        found: list[dict[str, Any]] = []
        for i, line in enumerate(lines, start=1):
            if rx.search(line):
                found.append({"line": i, "text": line})
                if len(found) >= 20:
                    break
        if found:
            hits[name] = found
    return {
        "path": str(path),
        "size": path.stat().st_size,
        "sha256": sha256_file(path),
        "line_count": len(lines),
        "markers": hits,
        "marker_names": sorted(hits.keys()),
        "tail": tail_lines(text, tail_n),
    }


def summarize_console_like_logs(paths: list[Path]) -> dict[str, Any]:
    out: dict[str, Any] = {"files": [], "markers": {}, "marker_names": []}
    all_markers: dict[str, list[dict[str, Any]]] = {}
    for p in paths:
        info = summarize_text_log(p, CONSOLE_MARKERS)
        out["files"].append(info)
        for k, v in info.get("markers", {}).items():
            all_markers.setdefault(k, [])
            for hit in v:
                h = dict(hit)
                h["file"] = str(p)
                all_markers[k].append(h)
                if len(all_markers[k]) >= 20:
                    break
    out["markers"] = all_markers
    out["marker_names"] = sorted(all_markers.keys())
    # convenience tails from preferred files
    for info in out["files"]:
        name = Path(info["path"]).name
        if name.endswith("console.log") or name.endswith("serial-capture.log") or name.endswith("serial.log"):
            out.setdefault("tails", {})[name] = info.get("tail", [])[-40:]
    return out


def find_latest_bootlog_dir(bootlog_out: Path) -> Path | None:
    # read-boot-log.py writes <out>/alioth-<bootid>/latest.txt
    if not bootlog_out.exists():
        return None
    candidates = [p for p in bootlog_out.rglob("latest.txt") if p.is_file()]
    if not candidates:
        return None
    candidates.sort(key=lambda p: p.stat().st_mtime, reverse=True)
    return candidates[0].parent


def pull_bootlog(serial: str | None, out_dir: Path, read_boot_log: Path, timeout: float = 120.0) -> dict[str, Any]:
    safe_mkdir(out_dir)
    cmd = [sys.executable, str(read_boot_log), "--out", str(out_dir)]
    if serial:
        cmd += ["--port", serial]
    try:
        r = _run_cmd(cmd, timeout=timeout)
    except subprocess.TimeoutExpired as exc:
        r = {"cmd": cmd, "rc": None, "stdout": exc.stdout or "", "stderr": (exc.stderr or "") + f"\nTIMEOUT after {timeout}s"}
    except Exception as exc:
        r = {"cmd": cmd, "rc": None, "stdout": "", "stderr": str(exc)}
    latest = find_latest_bootlog_dir(out_dir)
    r["out_dir"] = str(out_dir)
    r["latest_dir"] = str(latest) if latest else None
    r["latest_txt"] = str(latest / "latest.txt") if latest and (latest / "latest.txt").exists() else None
    return r

def collect_run(
    run_dir: Path,
    session_dir: Path,
    prefix: str,
    serial: str | None,
    read_boot_log: Path,
    bootlog_out: Path,
    pull_bootlog_flag: bool | None,
    notes: str | None,
    data_sha: str | None,
    index_path: Path | None,
) -> dict[str, Any]:
    logs_dir = run_dir / "logs"
    safe_mkdir(logs_dir)
    safe_mkdir(run_dir)

    state = adb_state(serial)
    do_pull = pull_bootlog_flag
    if do_pull is None:
        do_pull = (state.get("state") == "recovery")
    pull_result: dict[str, Any] | None = None
    pull_log_path = logs_dir / "bootlog-pull.log"

    # Archive session logs
    archived: list[dict[str, Any]] = []
    for src in discover_session_files(session_dir, prefix):
        try:
            archived.append(copy_artifact(src, logs_dir))
        except Exception as exc:
            archived.append({"source": str(src), "error": str(exc)})

    if do_pull:
        # Do not block forever; record outcome.
        pull_result = pull_bootlog(serial, bootlog_out, read_boot_log, timeout=120.0)
        pull_log_path.write_text(
            "# bootlog pull\ncmd: %s\nrc: %s\nlatest: %s\n\n## stdout\n%s\n## stderr\n%s\n"
            % (
                " ".join(pull_result.get("cmd", [])),
                pull_result.get("rc"),
                pull_result.get("latest_txt"),
                pull_result.get("stdout", ""),
                pull_result.get("stderr", ""),
            ),
            encoding="utf-8",
        )
    else:
        pull_log_path.write_text(
            "# bootlog pull skipped\nreason: pull_bootlog=%s adb_state=%s\n"
            % (pull_bootlog_flag, state.get("state")),
            encoding="utf-8",
        )
        pull_result = {
            "skipped": True,
            "reason": "not requested" if pull_bootlog_flag is False else "device not in recovery",
            "adb_state": state.get("state"),
        }

    # Also archive the pull log itself as artifact (it lives in logs_dir already)
    # Parse/summarize
    summary = summarize_run(run_dir=run_dir, session_dir=session_dir, prefix=prefix, serial=serial,
                            notes=notes, data_sha=data_sha, adb=state, pull_result=pull_result,
                            archived=archived)
    write_summary(run_dir, summary)
    if index_path:
        append_index(index_path, summary)
    return summary


def load_manifest_artifacts(logs_dir: Path) -> list[dict[str, Any]]:
    artifacts: list[dict[str, Any]] = []
    if not logs_dir.exists():
        return artifacts
    for p in sorted(logs_dir.iterdir()):
        if not p.is_file():
            continue
        try:
            artifacts.append({
                "name": p.name,
                "path": str(p),
                "size": p.stat().st_size,
                "sha256": sha256_file(p),
            })
        except Exception as exc:
            artifacts.append({"name": p.name, "path": str(p), "error": str(exc)})
    return artifacts


def summarize_run(
    run_dir: Path,
    session_dir: Path,
    prefix: str,
    serial: str | None,
    notes: str | None = None,
    data_sha: str | None = None,
    adb: dict[str, Any] | None = None,
    pull_result: dict[str, Any] | None = None,
    archived: list[dict[str, Any]] | None = None,
) -> dict[str, Any]:
    logs_dir = run_dir / "logs"
    bootlog_out = run_dir / "bootlog"
    # prefer archived logs in run_dir/logs; fall back to session dir
    log_files = [p for p in sorted(logs_dir.glob("*")) if p.is_file()] if logs_dir.exists() else []
    # classify
    console_like: list[Path] = []
    for p in log_files:
        n = p.name
        if n.endswith((".log", ".txt")) and ("console" in n or "serial" in n or "dataout" in n or "shell-session" in n or "events" in n):
            console_like.append(p)
    # if no archived logs, look at session dir (parse mode without collect)
    if not console_like:
        for p in discover_session_files(session_dir, prefix):
            if p.suffix in (".log", ".txt") or p.name.endswith("events.log"):
                console_like.append(p)

    bootlog = parse_bootlog_dir(bootlog_out)
    log_summary = summarize_console_like_logs(console_like)

    artifacts = load_manifest_artifacts(logs_dir)
    # include bootlog files
    if bootlog_out.exists():
        for p in sorted(bootlog_out.rglob("*")):
            if p.is_file():
                try:
                    artifacts.append({
                        "name": str(p.relative_to(run_dir)),
                        "path": str(p),
                        "size": p.stat().st_size,
                        "sha256": sha256_file(p),
                    })
                except Exception as exc:
                    artifacts.append({"name": str(p.relative_to(run_dir)), "path": str(p), "error": str(exc)})

    # probes / quick flags
    boot_facts = bootlog.get("facts") or {}
    reset = (boot_facts.get("reset") or {}) if isinstance(boot_facts, dict) else {}
    markers = boot_facts.get("marker_names", []) if isinstance(boot_facts, dict) else []
    probes = {
        "has_bootlog": bool(bootlog.get("found")),
        "has_reset_section": bool(reset.get("present")),
        "has_mobileactivationd": "mobileactivationd" in markers,
        "has_springboard": "SpringBoard" in markers,
        "has_sigtrap": "SIGTRAP" in markers,
        "has_exitlog": "EXITLOG" in markers,
        "has_usb": "QCOM_USB" in markers,
        "serial_prompt_seen": "shell_prompt" in (log_summary.get("marker_names") or []),
        "usb_cdc_seen": "qcom_usb_cdc_acm" in (log_summary.get("marker_names") or []),
    }

    return {
        "schema_version": SCHEMA_VERSION,
        "collected_at": utc_now(),
        "run_dir": str(run_dir),
        "session_dir": str(session_dir),
        "prefix": prefix,
        "serial": serial,
        "adb": adb,
        "notes": notes,
        "data_sha": data_sha,
        "pull_bootlog": pull_result,
        "archived_session_files": archived or [],
        "artifacts": artifacts,
        "bootlog": bootlog,
        "logs": log_summary,
        "probes": probes,
    }

def render_report(summary: dict[str, Any]) -> str:
    bootlog = summary.get("bootlog") or {}
    facts = bootlog.get("facts") or {}
    header = bootlog.get("header") or {}
    logs = summary.get("logs") or {}
    probes = summary.get("probes") or {}
    adb = summary.get("adb") or {}
    pull = summary.get("pull_bootlog") or {}

    lines: list[str] = []
    lines.append("# UniXNU boot log report")
    lines.append("")
    lines.append("## Run")
    lines.append(f"- Collected at (UTC): `{summary.get('collected_at')}`")
    lines.append(f"- Run dir: `{summary.get('run_dir')}`")
    lines.append(f"- Session dir: `{summary.get('session_dir')}`")
    lines.append(f"- Prefix: `{summary.get('prefix')}`")
    if summary.get("notes"):
        lines.append(f"- Notes: {summary.get('notes')}")
    if summary.get("data_sha"):
        lines.append(f"- Data SHA note: `{summary.get('data_sha')}`")
    lines.append("")
    lines.append("## Device")
    lines.append(f"- Serial: `{summary.get('serial')}`")
    lines.append(f"- adb state: `{adb.get('state')}` (rc={adb.get('rc')})")
    if adb.get("error"):
        lines.append(f"- adb error: `{adb.get('error')}`")
    lines.append(f"- BootLog pull: skipped={pull.get('skipped', False)} rc={pull.get('rc')} latest={pull.get('latest_txt')}")
    if pull.get("reason"):
        lines.append(f"- Pull reason: {pull.get('reason')}")
    lines.append("")
    lines.append("## Artifacts")
    arts = summary.get("artifacts") or []
    if not arts:
        lines.append("- (no archived artifacts found)")
    else:
        for a in arts[:60]:
            if a.get("error"):
                lines.append(f"- `{a.get('name')}` ERROR: {a.get('error')}")
            else:
                lines.append(f"- `{a.get('name')}` size={a.get('size')} sha256={a.get('sha256')}")
        if len(arts) > 60:
            lines.append(f"- ... ({len(arts) - 60} more)")
    lines.append("")
    lines.append("## BootLog facts")
    if not bootlog.get("found"):
        lines.append("- No BootLog `latest.txt` found in run bootlog dir.")
    else:
        lines.append(f"- alioth dir: `{bootlog.get('alioth_dir')}`")
        lines.append(f"- latest: `{bootlog.get('latest_txt')}`")
        if header:
            for k in ["boot_id_hex", "boot_id", "first_lba", "slots_written", "slots_total", "uptime_s", "rounds", "write_errors", "state", "version"]:
                if k in header:
                    lines.append(f"- header.{k}: `{header.get(k)}`")
        if isinstance(facts, dict):
            for k in ["slot", "slot_time", "page", "uptime_line", "stage_line", "panic_line", "usb_refused", "display_line", "smp_line", "proc_line", "cpu_irq_line"]:
                v = facts.get(k)
                if v is not None:
                    lines.append(f"- {k}: `{v}`")
    lines.append("")
    lines.append("## Reset/Recovery evidence")
    reset = (facts.get("reset") or {}) if isinstance(facts, dict) else {}
    if not reset or not reset.get("present"):
        lines.append("- No `[reset]` section found in BootLog.")
    else:
        for k in ["psci", "imem", "mark", "pon", "watchdog"]:
            v = reset.get(k)
            if v:
                lines.append(f"- {k}: `{v}`")
    lines.append("")
    lines.append("## MobileActivation/SpringBoard observations")
    notable = (facts.get("notable") or []) if isinstance(facts, dict) else []
    if not notable:
        lines.append("- No selected crash/service markers matched in BootLog.")
    else:
        for n in notable[:40]:
            lines.append(f"- L{n.get('line')} [{n.get('marker')}] `{n.get('text')}`")
    lines.append("")
    lines.append("## Serial/Shell tail")
    tails = logs.get("tails") or {}
    if not tails:
        # fallback: show tail from any file
        files = logs.get("files") or []
        if files:
            f0 = files[0]
            lines.append(f"- tail from `{Path(f0.get('path','')).name}`:")
            for t in (f0.get("tail") or [])[-20:]:
                lines.append(f"  - `{t}`")
        else:
            lines.append("- No console/serial logs found.")
    else:
        for name, tail in tails.items():
            lines.append(f"- `{name}` (last {min(len(tail), 20)} lines):")
            for t in tail[-20:]:
                lines.append(f"  - `{t}`")
    lines.append("")
    lines.append("## Marker summary")
    lines.append(f"- BootLog markers: {', '.join((facts.get('marker_names') or [])) if isinstance(facts, dict) else ''}")
    lines.append(f"- Session log markers: {', '.join(logs.get('marker_names') or [])}")
    lines.append(f"- Probes: {json.dumps(probes, sort_keys=True)}")
    lines.append("")
    lines.append("## Next checks")
    # I emit conservative next checks based on probes.
    if not probes.get("has_bootlog"):
        lines.append("- Pull BootLog in recovery (`--pull-bootlog`) to confirm kernel-side state.")
    if probes.get("has_reset_section"):
        lines.append("- Compare `[reset]` mark/pon with previous known-good/bad boot for watchdog-vs-manual reset signature.")
    if probes.get("has_mobileactivationd") or probes.get("has_springboard"):
        lines.append("- Inspect mobileactivationd/SpringBoard lines around first crash and correlate with userspace fix payload.")
    if probes.get("usb_cdc_seen") or probes.get("serial_prompt_seen"):
        lines.append("- Confirm USB shell command round-trip and capture command transcript in dataout/events logs.")
    if not (probes.get("has_bootlog") or probes.get("serial_prompt_seen") or probes.get("usb_cdc_seen")):
        lines.append("- No strong boot evidence captured; verify session controller paths/prefix and device mode.")
    lines.append("")
    return "\n".join(lines)


def write_summary(run_dir: Path, summary: dict[str, Any]) -> None:
    safe_mkdir(run_dir)
    (run_dir / "summary.json").write_text(json.dumps(summary, indent=2, sort_keys=True, ensure_ascii=False) + "\n", encoding="utf-8")
    (run_dir / "REPORT.md").write_text(render_report(summary), encoding="utf-8")

def append_index(index_path: Path, summary: dict[str, Any]) -> None:
    safe_mkdir(index_path.parent)
    bootlog = summary.get("bootlog") or {}
    facts = bootlog.get("facts") or {}
    header = bootlog.get("header") or {}
    entry = {
        "ts": summary.get("collected_at"),
        "run_dir": summary.get("run_dir"),
        "serial": summary.get("serial"),
        "adb_state": ((summary.get("adb") or {}).get("state")),
        "boot_id": header.get("boot_id_hex") or header.get("boot_id"),
        "slot": facts.get("slot") if isinstance(facts, dict) else None,
        "uptime_s": header.get("uptime_s"),
        "markers": facts.get("marker_names") if isinstance(facts, dict) else [],
        "probes": summary.get("probes"),
    }
    line = json.dumps(entry, sort_keys=True, ensure_ascii=False)
    # simple append; optional flock to avoid interleaving.
    with index_path.open("a", encoding="utf-8") as f:
        try:
            fcntl.flock(f.fileno(), fcntl.LOCK_EX)
        except Exception:
            pass
        f.write(line + "\n")
        f.flush()
        try:
            os.fsync(f.fileno())
        except Exception:
            pass
        try:
            fcntl.flock(f.fileno(), fcntl.LOCK_UN)
        except Exception:
            pass


def cmd_collect(args: argparse.Namespace) -> int:
    run_dir = Path(args.run_dir) if args.run_dir else Path(args.run_root) / (args.run_name or local_run_name())
    session_dir = Path(args.session_dir)
    bootlog_out = Path(args.bootlog_out) if args.bootlog_out else (run_dir / "bootlog")
    read_boot_log = Path(args.read_boot_log)
    index = Path(args.index) if args.index else None

    pull_flag: bool | None
    if args.pull_bootlog and args.no_pull_bootlog:
        eprint("cannot set both --pull-bootlog and --no-pull-bootlog")
        return 2
    if args.pull_bootlog:
        pull_flag = True
    elif args.no_pull_bootlog:
        pull_flag = False
    else:
        pull_flag = None

    summary = collect_run(
        run_dir=run_dir,
        session_dir=session_dir,
        prefix=args.prefix,
        serial=args.serial,
        read_boot_log=read_boot_log,
        bootlog_out=bootlog_out,
        pull_bootlog_flag=pull_flag,
        notes=args.notes,
        data_sha=args.data_sha,
        index_path=index,
    )
    print(json.dumps({
        "ok": True,
        "run_dir": summary["run_dir"],
        "summary": str(run_dir / "summary.json"),
        "report": str(run_dir / "REPORT.md"),
        "bootlog_found": ((summary.get("bootlog") or {}).get("found")),
    }, sort_keys=True))
    return 0


def cmd_parse(args: argparse.Namespace) -> int:
    run_dir = Path(args.run_dir)
    summary = summarize_run(
        run_dir=run_dir,
        session_dir=Path(args.session_dir),
        prefix=args.prefix,
        serial=args.serial,
        notes=args.notes,
        data_sha=args.data_sha,
        adb=adb_state(args.serial) if args.adb_state else None,
        pull_result=None,
        archived=None,
    )
    # Preserve pull_result/notes if existing summary had them and args didn't override.
    old = {}
    old_path = run_dir / "summary.json"
    if old_path.exists():
        try:
            old = json.loads(old_path.read_text(encoding="utf-8"))
        except Exception:
            old = {}
    if summary.get("pull_bootlog") is None and old.get("pull_bootlog") is not None:
        summary["pull_bootlog"] = old["pull_bootlog"]
    if summary.get("notes") is None and old.get("notes") is not None:
        summary["notes"] = old["notes"]
    if summary.get("data_sha") is None and old.get("data_sha") is not None:
        summary["data_sha"] = old["data_sha"]
    if summary.get("adb") is None and old.get("adb") is not None:
        summary["adb"] = old["adb"]
    write_summary(run_dir, summary)
    print(json.dumps({
        "ok": True,
        "run_dir": str(run_dir),
        "summary": str(run_dir / "summary.json"),
        "report": str(run_dir / "REPORT.md"),
        "bootlog_found": ((summary.get("bootlog") or {}).get("found")),
    }, sort_keys=True))
    return 0


def cmd_status(args: argparse.Namespace) -> int:
    state = adb_state(args.serial)
    print(json.dumps({"adb": state}, sort_keys=True))
    index = Path(args.index)
    if index.exists():
        lines = index.read_text(encoding="utf-8", errors="replace").splitlines()
        print("# last runs")
        for line in lines[-args.tail:]:
            print(line)
    else:
        print(f"# no index at {index}")
    return 0


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description=__doc__)
    sub = p.add_subparsers(dest="cmd", required=True)

    def add_common(sp: argparse.ArgumentParser) -> None:
        sp.add_argument("--serial", default=DEFAULT_SERIAL, help="adb serial (default: %(default)s)")
        sp.add_argument("--prefix", default=DEFAULT_PREFIX, help="session file prefix (default: %(default)s)")
        sp.add_argument("--session-dir", default=DEFAULT_SESSION_DIR, help="xnu_session_ctl.py run dir (default: %(default)s)")

    c = sub.add_parser("collect", help="archive session logs, optionally pull BootLog, write summary/report")
    add_common(c)
    c.add_argument("--run-dir", help="output run dir (default: <run-root>/<run-name>)")
    c.add_argument("--run-root", default=DEFAULT_RUN_ROOT, help="run root when --run-dir not set")
    c.add_argument("--run-name", help="run name under --run-root (default: timestamp)")
    c.add_argument("--bootlog-out", help="BootLog pull output dir (default: <run-dir>/bootlog)")
    c.add_argument("--read-boot-log", default=DEFAULT_READ_BOOT_LOG, help="path to read-boot-log.py")
    c.add_argument("--pull-bootlog", action="store_true", help="pull BootLog via adb/read-boot-log.py")
    c.add_argument("--no-pull-bootlog", action="store_true", help="do not pull BootLog")
    c.add_argument("--notes", help="free-form note stored in summary")
    c.add_argument("--data-sha", help="expected/actual data SHA note")
    c.add_argument("--index", default=DEFAULT_INDEX, help="append JSONL index path (default: %(default)s)")
    c.set_defaults(func=cmd_collect)

    pr = sub.add_parser("parse", help="reparse an existing run dir and regenerate summary/report")
    add_common(pr)
    pr.add_argument("run_dir_pos", nargs="?", help="run dir (positional)")
    pr.add_argument("--run-dir", help="run dir (alternative to positional)")
    pr.add_argument("--notes", help="override notes")
    pr.add_argument("--data-sha", help="override data SHA note")
    pr.add_argument("--adb-state", action="store_true", help="query adb state during parse (read-only)")
    pr.set_defaults(func=cmd_parse)

    st = sub.add_parser("status", help="print adb state and last index entries (read-only)")
    st.add_argument("--serial", default=DEFAULT_SERIAL)
    st.add_argument("--index", default=DEFAULT_INDEX)
    st.add_argument("--tail", type=int, default=10)
    st.set_defaults(func=cmd_status)

    return p


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.cmd == "parse":
        run_dir = args.run_dir or args.run_dir_pos
        if not run_dir:
            parser.error("parse requires run dir (positional or --run-dir)")
        args.run_dir = run_dir
    return args.func(args)


if __name__ == "__main__":
    raise SystemExit(main())
