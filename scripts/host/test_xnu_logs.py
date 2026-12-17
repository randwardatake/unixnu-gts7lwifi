#!/usr/bin/env python3
"""Offline tests for xnu_logs.py.

I keep these tests host-only and stdlib-only. They do not touch adb or the
live device.
"""

from __future__ import annotations

import json
import os
import tempfile
import unittest
from pathlib import Path

import xnu_logs


SYNTHETIC_LATEST = """#slot 0 t=0s tag=
[page]
 UniXNU boot diagnostics - live XNU - native 4K - no automatic reboot
time=0s idle=0s IRQ=33 monitor=1 lost=0 root=0 procs=0 free=1192692
stage: pid=0 kernel_task bsd_init: calling bsd_autoconf?
DISPLAY stage=3 PM=0 calls=0 callbacks=0 guard=0 owned=0
SMP req=1 run=5 cond=1 boot=0 | c1=step7 c2=step7 c3=step7 c4=step7 c5=step7 c6=step4 c7=step4
PROC pass0 seen0 worker2 attempt0 busy0 age0s; trace phase0 index0; EXIT 0 nonzero0 crashsig0 drop0
CPU IRQ phase=0 id=1023 quiesce=0 halt=0; phase 0=exit 2=clock 4=IPI 6=EOI
QCOM USB REFUSED error=11 core=4294967292 domain=0 smr=15000814 s2cr=80000000 sctlr=0 ttbr0=80000000
[reset]
psci v10001 reset=0 reset2_32=0 reset2_64=0 | imem 146bf65c = 04f78092 known=0
mark: 04f78092 -> 77665502 rc=0 | pon: subtype 04 shift 1 spare 00 -> 02 want 02 rc=0 ok pon_rc=0
watchdog: not armed; kona has no Gunyah and the APSS watchdog protocol is not implemented (deadline 660s)
[spawn]
names=0 dropped=0
P3 SP1 pid=355 name=SpringBoard pc=+1a42144ac lr=+1a42144a8
mobileactivationd 32/16@51  contactsd 2/0@52
SH probe=1 weak=1 parse=1 val=1 call=1 rc=0
BRESET marker
EXITLOG 0 nonzero0 crashsig0 drop0
"""

SYNTHETIC_HEADER = """magic              SHLOG001
version            4
header_bytes       152
boot_id            0x264c272d
first_lba          0x1dc3bfb
window_blocks      8192
msg_first          1
msg_blocks         32
msg_bytes          21579
slot_first         33
slot_blocks        16
slot_count         509
slots_written      56
uptime_s           110
rounds             56
write_errors       0
gpt_open           0
gpt_last           0
state              2
tag                
"""


class ParseBootlogTextTests(unittest.TestCase):
    def test_parses_key_facts(self):
        facts = xnu_logs.parse_bootlog_text(SYNTHETIC_LATEST, source="synthetic")
        self.assertEqual(facts["slot"], 0)
        self.assertEqual(facts["slot_time"], "0s")
        self.assertIn("UniXNU boot diagnostics", facts["page"])
        self.assertTrue(facts["reset"]["present"])
        self.assertIn("mark:", facts["reset"]["mark"])
        self.assertIn("pon:", facts["reset"]["pon"])
        self.assertIn("SpringBoard", facts["marker_names"])
        self.assertIn("mobileactivationd", facts["marker_names"])
        self.assertIn("QCOM_USB", facts["marker_names"])
        self.assertIn("BRESET", facts["marker_names"])
        self.assertIn("EXITLOG", facts["marker_names"])
        self.assertIn("SH", facts["marker_names"])

    def test_header_parse(self):
        h = xnu_logs.parse_bootlog_header(SYNTHETIC_HEADER)
        self.assertEqual(h["boot_id"], 0x264C272D)
        self.assertEqual(h["boot_id_hex"], "0x264c272d")
        self.assertEqual(h["slots_written"], 56)
        self.assertEqual(h["slot_count"], 509)
        self.assertEqual(h["uptime_s"], 110)
        self.assertEqual(h["rounds"], 56)
        self.assertEqual(h["write_errors"], 0)
        self.assertEqual(h["state"], 2)


class SummarizeRunTests(unittest.TestCase):
    def test_summarize_run_with_archived_logs(self):
        with tempfile.TemporaryDirectory() as td:
            run_dir = Path(td) / "run1"
            logs_dir = run_dir / "logs"
            bootlog_dir = run_dir / "bootlog" / "alioth-00000000264c272d"
            logs_dir.mkdir(parents=True)
            bootlog_dir.mkdir(parents=True)

            (logs_dir / "xnu-session-console.log").write_text(
                "QCOM XNU USB CDC ACM ready\nUSB RETRY control started\nhello\n",
                encoding="utf-8",
            )
            (logs_dir / "xnu-session-dataout.log").write_text(
                "gts7sh:/# uname -a\nDarwin\n",
                encoding="utf-8",
            )
            (logs_dir / "xnu-session-events.log").write_text(
                "12:00:00 control reply STATUS OK session=0000000000000001 seq=00000001 fields={}\n",
                encoding="utf-8",
            )
            (bootlog_dir / "latest.txt").write_text(SYNTHETIC_LATEST, encoding="utf-8")
            (bootlog_dir / "header.txt").write_text(SYNTHETIC_HEADER, encoding="utf-8")

            summary = xnu_logs.summarize_run(
                run_dir=run_dir,
                session_dir=Path(td) / "missing-session",
                prefix="xnu-session",
                serial="R52R602Z32V",
                notes="test",
                data_sha="deadbeef",
                adb={"serial": "R52R602Z32V", "state": "recovery", "rc": 0},
                pull_result={"skipped": False, "rc": 0},
                archived=[],
            )
            self.assertEqual(summary["schema_version"], xnu_logs.SCHEMA_VERSION)
            self.assertTrue(summary["bootlog"]["found"])
            self.assertTrue(summary["probes"]["has_bootlog"])
            self.assertTrue(summary["probes"]["has_reset_section"])
            self.assertTrue(summary["probes"]["has_mobileactivationd"])
            self.assertTrue(summary["probes"]["has_springboard"])
            self.assertTrue(summary["probes"]["usb_cdc_seen"])
            self.assertTrue(summary["probes"]["serial_prompt_seen"])

            xnu_logs.write_summary(run_dir, summary)
            self.assertTrue((run_dir / "summary.json").exists())
            report = (run_dir / "REPORT.md").read_text(encoding="utf-8")
            self.assertIn("BootLog facts", report)
            self.assertIn("SpringBoard", report)
            loaded = json.loads((run_dir / "summary.json").read_text(encoding="utf-8"))
            self.assertEqual(loaded["bootlog"]["header"]["boot_id_hex"], "0x264c272d")


class RealFixtureTests(unittest.TestCase):
    def test_real_bootlog_fixture_if_present(self):
        root = Path("/mnt/nvme2/gts7lwifi-work/bootlog-pull")
        if not root.exists():
            self.skipTest("bootlog-pull fixture not present")
        latest = sorted(root.rglob("latest.txt"))
        if not latest:
            self.skipTest("no latest.txt fixtures")
        # Parse a small selection to keep test quick.
        sample = latest[:5] + latest[-5:]
        seen = set()
        for p in sample:
            if p in seen:
                continue
            seen.add(p)
            facts = xnu_logs.parse_bootlog_text(p.read_text(encoding="utf-8", errors="replace"), source=str(p))
            self.assertIsInstance(facts.get("marker_names"), list)
            self.assertIn("line_count", facts)
            # header parse should work when header exists
            header = p.parent / "header.txt"
            if header.exists():
                h = xnu_logs.parse_bootlog_header(header.read_text(encoding="utf-8", errors="replace"))
                self.assertIn("boot_id", h)
                self.assertIn("slots_written", h)


if __name__ == "__main__":
    unittest.main()
