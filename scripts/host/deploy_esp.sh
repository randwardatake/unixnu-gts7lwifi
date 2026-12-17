#!/usr/bin/env bash
# Deploy a verified ESP image to the gts7lwifi ESP partition.
#
# I never trust a host-side hash as write proof: after dd I read the whole
# written region back from the block device and compare its SHA-256 with the
# expected image hash.  I refuse to run outside recovery, and I refuse sda35
# (the boot image) no matter what the caller passes.
set -euo pipefail

SERIAL=R52R602Z32V
DEVICE=/dev/block/sda36
PARTS="sda36"
IMAGE=
EXPECTED_SHA=
LOG=/mnt/nvme2/gts7lwifi-work/logs/deploy-esp.log
TMP=/tmp/opencode/deploy-esp.img

usage() {
  cat <<'EOF'
Usage: deploy_esp.sh --image FILE --sha256 HEX [options]

  --image FILE        ESP image to write (required)
  --sha256 HEX        expected SHA-256 of the image and of the written region (required)
  --serial SERIAL     adb serial (default: R52R602Z32V)
  --device DEVICE     target block device (default: /dev/block/sda36)
  --parts LIST        allowed partition basenames, space or comma separated
                      (default: sda36). sda35 is always refused.
  --log FILE          log file (default: /mnt/nvme2/gts7lwifi-work/logs/deploy-esp.log)
  --tmp FILE          host staging file (default: /tmp/opencode/deploy-esp.img)
  -h, --help          this help

The device must be in recovery.  The script pushes the image, verifies the
pushed copy, writes it with dd conv=fsync, syncs, then reads the full region
back and verifies the on-device SHA-256.
EOF
}

die() { echo "deploy_esp: $*" >&2; exit 1; }

while [ $# -gt 0 ]; do
  case "$1" in
    --image) IMAGE=$2; shift 2 ;;
    --sha256) EXPECTED_SHA=$2; shift 2 ;;
    --serial) SERIAL=$2; shift 2 ;;
    --device) DEVICE=$2; shift 2 ;;
    --parts) PARTS=$2; shift 2 ;;
    --log) LOG=$2; shift 2 ;;
    --tmp) TMP=$2; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) die "unknown argument: $1" ;;
  esac
done

[ -n "$IMAGE" ] || die "--image is required"
[ -n "$EXPECTED_SHA" ] || die "--sha256 is required"
[ -f "$IMAGE" ] || die "image not found: $IMAGE"
EXPECTED_SHA=$(printf '%s' "$EXPECTED_SHA" | tr 'A-F' 'a-f')
case "$EXPECTED_SHA" in
  *[!0-9a-f]*|'') die "--sha256 must be 64 hexadecimal characters" ;;
esac
[ ${#EXPECTED_SHA} -eq 64 ] || die "--sha256 must be 64 hexadecimal characters"

# I normalise the allow-list and make sda35 impossible.
PARTS=${PARTS//,/ }
for part in $PARTS; do
  [ "$part" = sda35 ] && die "sda35 is the boot image and is never a deploy target"
done
case "$DEVICE" in
  *sda35*) die "refusing sda35 (boot image)" ;;
esac
dev_base=$(basename "$DEVICE")
allowed=0
for part in $PARTS; do
  [ "$part" = "$dev_base" ] && allowed=1
done
[ $allowed -eq 1 ] || die "device $DEVICE is not in --parts ($PARTS)"

mkdir -p "$(dirname "$LOG")" "$(dirname "$TMP")"
exec > >(tee -a "$LOG") 2>&1
echo "deploy_esp start $(date +%H:%M:%S) serial=$SERIAL device=$DEVICE image=$IMAGE"

img_size=$(stat -c%s "$IMAGE")
[ "$img_size" -gt 0 ] || die "image is empty"
[ $((img_size % 1048576)) -eq 0 ] || die "image size must be a multiple of 1 MiB for dd bs=1M"
img_mib=$((img_size / 1048576))

host_sha=$(sha256sum "$IMAGE" | awk '{print $1}')
echo "host_sha=$host_sha expected=$EXPECTED_SHA size=$img_size"
[ "$host_sha" = "$EXPECTED_SHA" ] || die "host image SHA-256 mismatch"

state=$(adb -s "$SERIAL" get-state 2>&1 || true)
echo "adb_state=$state"
[ "$state" = recovery ] || die "device is not in recovery (state=$state)"

adb -s "$SERIAL" push "$IMAGE" "$TMP" >/dev/null
push_sha=$(adb -s "$SERIAL" shell "sha256sum $TMP" | awk '{print $1}')
echo "push_sha=$push_sha"
[ "$push_sha" = "$EXPECTED_SHA" ] || die "pushed copy SHA-256 mismatch"

echo "writing $img_mib MiB to $DEVICE $(date +%H:%M:%S)"
adb -s "$SERIAL" shell "dd if=$TMP of=$DEVICE bs=1M count=$img_mib conv=fsync 2>&1; sync"

echo "reading back $img_mib MiB from $DEVICE $(date +%H:%M:%S)"
read_sha=$(adb -s "$SERIAL" shell "dd if=$DEVICE bs=1M count=$img_mib 2>/dev/null | sha256sum" | awk '{print $1}')
echo "readback_sha=$read_sha expected=$EXPECTED_SHA"
adb -s "$SERIAL" shell "rm -f $TMP" >/dev/null 2>&1 || true
[ "$read_sha" = "$EXPECTED_SHA" ] || die "on-device readback mismatch"

echo "VERIFY_OK $(date +%H:%M:%S)"
