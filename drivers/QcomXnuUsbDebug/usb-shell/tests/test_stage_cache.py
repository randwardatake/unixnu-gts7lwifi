#!/usr/bin/env python3
"""Host test for the launchd cache job key produced by stage-gts7usb.py."""
import importlib.util
import plistlib
import sys
import tempfile
from pathlib import Path

SCRIPT = Path(__file__).resolve().parent.parent / "scripts" / "stage-gts7usb.py"
spec = importlib.util.spec_from_file_location("stage_gts7usb", SCRIPT)
stage = importlib.util.module_from_spec(spec)
spec.loader.exec_module(stage)


class FakeRuntime:
    """Mirror UniXNU build-boot-runtime.merge_launchd_cache key handling."""

    def merge_launchd_cache(self, source, daemons, destination):
        original = plistlib.loads(source.read_bytes())
        merged = plistlib.loads(source.read_bytes())
        jobs = merged["LaunchDaemons"]
        added = []
        for path in sorted(daemons.glob("*.plist")):
            job = plistlib.loads(path.read_bytes())
            if not job["Label"].startswith("org.unixnu."):
                raise ValueError("owner service label required")
            key = "/System/Library/LaunchDaemons/" + path.name
            if key in jobs:
                raise ValueError("OS launchd cache already owns " + key)
            jobs[key] = job
            added.append(key)
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.write_bytes(plistlib.dumps(merged, fmt=plistlib.FMT_BINARY))
        return {"added_jobs": added}

    def sign_launchd_cache(self, path):
        return {"cdhash": "test-cdhash"}


def main():
    with tempfile.TemporaryDirectory(prefix="test-stage-cache-") as td:
        root = Path(td)
        source = root / "launchd.plist"
        original = {
            "VersionNumber": 7,
            "LaunchDaemons": {
                "/System/Library/LaunchDaemons/com.apple.foo.plist": {
                    "Label": "com.apple.foo",
                    "ProgramArguments": ["/usr/libexec/foo"],
                },
            },
        }
        source.write_bytes(plistlib.dumps(original))
        out = root / "xpc" / "launchd.plist"
        report = stage.merge_cache(source, out, root / "daemons", FakeRuntime())
        assert report["cdhash"] == "test-cdhash"
        merged = plistlib.loads(out.read_bytes())
        jobs = merged["LaunchDaemons"]
        assert stage.JOB not in jobs
        assert jobs[stage.JOB_KEY] == stage.shell_job()
        assert jobs[stage.JOB_KEY]["ProgramArguments"] == [stage.EXEC_PATH]
        userland = plistlib.loads(
            (stage.BASE / "userland/org.unixnu.gts7usb.shell.plist").read_bytes())
        assert userland["ProgramArguments"] == [stage.EXEC_PATH]
        assert "/System/Library/LaunchDaemons/com.apple.foo.plist" in jobs
        assert merged["VersionNumber"] == 7
    print("test_stage_cache: ok")


if __name__ == "__main__":
    main()
