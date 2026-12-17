#!/usr/bin/env python3
"""Build a gts7lwifi ESP image by embedding a UniXNU payload into the base ESP.

I keep the verified Boot44 byte layout: same base image, same FAT/FSI patch
offsets, same payload directory sectors and same allocation start.  Paths,
expected hashes and the argument needles are command-line options, so the same
script can reproduce Boot44 exactly or describe a later boot without copying
the file again.

Boot44 defaults (byte-identical behaviour):
  base    images/boot31-kprintf-diag-20261216/esp-boot31-kprintf.img
  payload UniXNU .../gts7lwifi/payload/payload.img
  out     images/boot44-resetmark-20261217/esp-boot44.img
"""

import argparse
import hashlib
import os
import struct
import subprocess
import sys
import tempfile

BASE = "/mnt/nvme2/gts7lwifi-work/images/boot31-kprintf-diag-20261216/esp-boot31-kprintf.img"
PAY = "/mnt/nvme2/gts7lwifi-work/UniXNU/out/gts7lwifi/ipados-17.7.11-21H461/gts7lwifi/payload/payload.img"
OUT = "/mnt/nvme2/gts7lwifi-work/images/boot44-resetmark-20261217/esp-boot44.img"
BASE_SHA = "bef8cd95d9328f58a2565f3987bc85c8228ff19da3d546036bb90658036133bd"
PAY_SHA = "27ad2593d40948e2dd01e6ef2a106d66625a5fc5b90d754a44187a390505f49c"
SEC = 512
CLUSTER_BYTES = 4096
DATA_SEC = 2076
MAX_CLUSTER = 130813
START_CLUSTER = 84012
CLEAR_FROM_CLUSTER = 48536
NAMES = ["kernel.macho", "kernel.macho.trustcache", "kernel.macho.gpuaddon",
         "kernel.macho.adt", "unixnu.toml"]
DEFAULT_EXPECTED = {
    "kernel.macho": ("9faafec7cd4a2a5623c9a87152d2ac83df0c030f446ede2820d905300998cb9f", 136626176),
    "kernel.macho.trustcache": ("df04979315d55aa603480856e29f50791f9be3f3d93314bc558bc2b83f3bf934", 61556),
    "kernel.macho.gpuaddon": ("4bb29db978fea7a835c79349d4435cf1b1c53d83b0ea7dcab1ca4e3ace2018ee", 9228512),
    "kernel.macho.adt": ("18a2c1c78f9d47338a7df28bf97c9f6447f2844cfdddb09e944f8ecd73d9656d", 16620),
    "unixnu.toml": ("7b4367c496beddccd519787462a2457c367a5622ac9407e40e471ef18491ef6e", 1293),
}
DEFAULT_REQUIRED_ARGS = [
    "debug=0x8", "qcom-usb-debug=1", "qcom-usb-ctl=1", "gts7usb-shell=1",
    "t970-wifi-svc=1", "reset-recovery=1",
]
DEFAULT_REJECTED_ARGS = ["autoreset", "diag-export=570", "-enable_kprintf_spam"]


def sha_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(8 << 20), b""):
            h.update(block)
    return h.hexdigest()


def sec_off(sec, nbytes):
    return sec * SEC, sec * SEC + nbytes


def patch_short(data, off, cluster, size):
    struct.pack_into("<H", data, off + 20, cluster >> 16)
    struct.pack_into("<H", data, off + 26, cluster & 0xFFFF)
    struct.pack_into("<I", data, off + 28, size)


def parse_expected(values):
    expected = dict(DEFAULT_EXPECTED)
    for value in values:
        try:
            name, rest = value.split("=", 1)
        except ValueError:
            raise argparse.ArgumentTypeError("--expect must be NAME=HEX[:SIZE]")
        if name not in NAMES:
            raise argparse.ArgumentTypeError("unknown payload file %r" % name)
        digest, _, size = rest.partition(":")
        digest = digest.lower()
        if len(digest) != 64 or any(c not in "0123456789abcdef" for c in digest):
            raise argparse.ArgumentTypeError("bad SHA-256 for %s" % name)
        if size:
            try:
                expected[name] = (digest, int(size, 0))
            except ValueError:
                raise argparse.ArgumentTypeError("bad size for %s" % name)
        else:
            expected[name] = (digest, expected[name][1])
    return expected


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--base", default=BASE, help="base ESP image")
    parser.add_argument("--base-sha", default=BASE_SHA, help="expected base SHA-256")
    parser.add_argument("--payload", default=PAY, help="UniXNU payload.img")
    parser.add_argument("--payload-sha", default=PAY_SHA, help="expected payload SHA-256")
    parser.add_argument("--out", default=OUT, help="output ESP image")
    parser.add_argument("--expect", action="append", default=[],
                        metavar="NAME=HEX[:SIZE]",
                        help="override an expected payload file hash/size (repeatable)")
    parser.add_argument("--require-arg", action="append", default=None,
                        help="unixnu.toml must contain this argument (repeatable)")
    parser.add_argument("--reject-arg", action="append", default=None,
                        help="unixnu.toml must not contain this argument (repeatable)")
    parser.add_argument("--tmp-dir", default="/mnt/nvme2/gts7lwifi-work/tmp-build",
                        help="temporary extraction directory")
    args = parser.parse_args(argv)

    try:
        expected = parse_expected(args.expect)
    except argparse.ArgumentTypeError as exc:
        parser.error(str(exc))
    required_args = DEFAULT_REQUIRED_ARGS if args.require_arg is None else args.require_arg
    rejected_args = DEFAULT_REJECTED_ARGS if args.reject_arg is None else args.reject_arg

    if sha_file(args.base) != args.base_sha.lower():
        sys.exit("base sha mismatch")
    if not os.path.isfile(args.payload):
        sys.exit("payload missing")
    if sha_file(args.payload) != args.payload_sha.lower():
        sys.exit("payload sha mismatch")

    os.makedirs(args.tmp_dir, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="xnu-esp-extract-", dir=args.tmp_dir) as td:
        files = {}
        for name in NAMES:
            dst = os.path.join(td, name)
            src = f"::/EFI/UniXNU/Payloads/{name}" if name != "unixnu.toml" else "::/EFI/UniXNU/unixnu.toml"
            subprocess.run(["mcopy", "-i", args.payload, src, dst], check=True)
            with open(dst, "rb") as f:
                files[name] = f.read()

    toml = files["unixnu.toml"]
    for needle in required_args:
        if needle.encode() not in toml:
            sys.exit(f"payload unixnu.toml missing {needle!r}")
    for needle in rejected_args:
        if needle.encode() in toml:
            sys.exit(f"payload unixnu.toml contains rejected {needle!r}")

    for name, (digest, size) in expected.items():
        data = files[name]
        if hashlib.sha256(data).hexdigest() != digest:
            sys.exit(f"payload {name} sha mismatch")
        if size is not None and len(data) != size:
            sys.exit(f"payload {name} size mismatch: {len(data)}")

    # I verify the executable kernel carries the new addon embedded in __t970_gpu_addon.
    kernel = files["kernel.macho"]
    pos = kernel.find(b"NGPUADD2", 0x400000)
    if pos < 0:
        sys.exit("embedded NGPUADD2 section not found")
    count = struct.unpack_from("<I", kernel, pos + 8)[0]
    total = struct.unpack_from("<Q", kernel, pos + 16)[0]
    if count != 15 or total != len(files["kernel.macho.gpuaddon"]):
        sys.exit(f"embedded addon header wrong: count={count} total={total}")
    if hashlib.sha256(kernel[pos:pos + total]).hexdigest() != expected["kernel.macho.gpuaddon"][0]:
        sys.exit("embedded addon bytes mismatch")
    print("selected files:", {n: (len(d), hashlib.sha256(d).hexdigest()) for n, d in files.items()})
    print("embedded addon at", hex(pos), "count", count, "total", total)

    layout = []
    cluster = START_CLUSTER
    for key in NAMES:
        data = files[key]
        count = (len(data) + CLUSTER_BYTES - 1) // CLUSTER_BYTES
        layout.append((key, cluster, count, data))
        cluster += count
    last_cluster = cluster - 1
    if last_cluster > MAX_CLUSTER:
        sys.exit(f"allocation overflow: last cluster {last_cluster} > {MAX_CLUSTER}")
    by_key = {k: (cl, cnt, data) for k, cl, cnt, data in layout}
    print("layout:", [(k, cl, cnt, len(data)) for k, cl, cnt, data in layout], "last", last_cluster)

    with open(args.base, "rb") as f:
        base = bytearray(f.read())
    assert len(base) == 536870912
    with open(args.payload, "rb") as f:
        pay = f.read()
    assert len(pay) == 536870912

    fat_off, _ = sec_off(32, 1022 * SEC)
    orig_fat = bytes(base[fat_off:fat_off + 1022 * SEC])
    fat2_off, _ = sec_off(1054, 1022 * SEC)
    assert orig_fat == bytes(base[fat2_off:fat2_off + 1022 * SEC])
    fat = bytearray(orig_fat)
    for cl in range(CLEAR_FROM_CLUSTER, MAX_CLUSTER + 1):
        struct.pack_into("<I", fat, 4 * cl, 0)
    for cl, cnt, data in [(cl, cnt, data) for _, cl, cnt, data in layout]:
        for cluster in range(cl, cl + cnt):
            struct.pack_into("<I", fat, 4 * cluster,
                             0x0FFFFFFF if cluster == cl + cnt - 1 else cluster + 1)
        off = (DATA_SEC + (cl - 2) * 8) * SEC
        base[off:off + cnt * CLUSTER_BYTES] = data + bytes(cnt * CLUSTER_BYTES - len(data))
    assert fat[4 * 31126:4 * CLEAR_FROM_CLUSTER] == orig_fat[4 * 31126:4 * CLEAR_FROM_CLUSTER]
    for cl in range(6, 31126):
        assert struct.unpack_from("<I", fat, 4 * cl)[0] == 0, f"cluster {cl} not free in base"
    base[fat_off:fat_off + 1022 * SEC] = fat
    base[fat2_off:fat2_off + 1022 * SEC] = fat

    fsi_off, _ = sec_off(1, SEC)
    fsi = bytearray(base[fsi_off:fsi_off + SEC])
    used_clusters = sum(1 for cl in range(2, MAX_CLUSTER + 1)
                        if struct.unpack_from("<I", fat, 4 * cl)[0] != 0)
    free_clusters = (MAX_CLUSTER - 1) - used_clusters
    struct.pack_into("<II", fsi, 488, free_clusters, last_cluster)
    base[fsi_off:fsi_off + SEC] = fsi

    pay_d2100 = bytearray(pay[2100 * SEC:2101 * SEC])
    pay_d2092 = bytearray(pay[2092 * SEC:2093 * SEC])
    for off, key in [(96, "kernel.macho"), (192, "kernel.macho.trustcache"),
                     (288, "kernel.macho.gpuaddon"), (384, "kernel.macho.adt")]:
        cl, cnt, data = by_key[key]
        patch_short(pay_d2100, off, cl, len(data))
    cl, cnt, data = by_key["unixnu.toml"]
    patch_short(pay_d2092, 160, cl, len(data))
    base[2100 * SEC:2101 * SEC] = pay_d2100
    base[2092 * SEC:2093 * SEC] = pay_d2092

    os.makedirs(os.path.dirname(args.out), exist_ok=True)
    tmp = args.out + ".tmp"
    with open(tmp, "wb") as f:
        f.write(base)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, args.out)
    print("wrote", args.out, "sha", sha_file(args.out))
    print("fat sha", hashlib.sha256(fat).hexdigest())
    print("fsi sha", hashlib.sha256(fsi).hexdigest())
    print("dir2100 sha", hashlib.sha256(pay_d2100).hexdigest())
    print("dir2092 sha", hashlib.sha256(pay_d2092).hexdigest())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
