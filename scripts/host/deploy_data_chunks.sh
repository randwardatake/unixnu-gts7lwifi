#!/usr/bin/env bash
# Deploy a Data-volume image to the gts7lwifi Data partition in chunks.
#
# This is the generalized Boot46 fast deploy: for every chunk I push the host
# bytes, compare the on-device SHA-256 of the pushed file, then dd them at the
# right seek offset.  Full 1 GiB zero chunks are written from /dev/zero without
# a push.  The only accepted write proof is the final full-region SHA-256 read
# back from the block device.  I refuse to run outside recovery and I never
# touch sda35 (the boot image).
set -euo pipefail

SERIAL=R52R602Z32V
DEVICE=/dev/block/sda37
START_MIB=8948
COUNT_MIB=23820
CHUNK_MIB=1024
LOG_DIR=/tmp/opencode
EXPECT_SHA=
IMG=
TMP=/tmp/opencode/deploy-data-chunk.img

usage() {
  cat <<'EOF'
Usage: deploy_data_chunks.sh --image FILE --sha256 HEX [options]

  --image FILE        Data image to deploy (required)
  --sha256 HEX        expected SHA-256 of the whole region (required)
  --serial SERIAL     adb serial (default: R52R602Z32V)
  --device DEVICE     target block device (default: /dev/block/sda37)
  --start-mib N       first MiB of the region (default: 8948)
  --count-mib N       region length in MiB (default: 23820)
  --chunk-mib N       chunk size in MiB (default: 1024)
  --log-dir DIR       log directory (default: /tmp/opencode)
  --tmp FILE          host chunk staging file (default: /tmp/opencode/deploy-data-chunk.img)
  -h, --help          this help

The image size must equal --count-mib MiB.  The device must be in recovery.
sda35 is always refused.  Zero chunks are written from /dev/zero; all other
chunks are pushed and their on-device SHA-256 is checked before dd.
EOF
}

die() { echo "deploy_data_chunks: $*" >&2; exit 1; }

while [ $# -gt 0 ]; do
  case "$1" in
    --image) IMG=$2; shift 2 ;;
    --sha256) EXPECT_SHA=$2; shift 2 ;;
    --serial) SERIAL=$2; shift 2 ;;
    --device) DEVICE=$2; shift 2 ;;
    --start-mib) START_MIB=$2; shift 2 ;;
    --count-mib) COUNT_MIB=$2; shift 2 ;;
    --chunk-mib) CHUNK_MIB=$2; shift 2 ;;
    --log-dir) LOG_DIR=$2; shift 2 ;;
    --tmp) TMP=$2; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) die "unknown argument: $1" ;;
  esac
done

[ -n "$IMG" ] || die "--image is required"
[ -n "$EXPECT_SHA" ] || die "--sha256 is required"
[ -f "$IMG" ] || die "image not found: $IMG"
EXPECT_SHA=$(printf '%s' "$EXPECT_SHA" | tr 'A-F' 'a-f')
[ ${#EXPECT_SHA} -eq 64 ] || die "--sha256 must be 64 hexadecimal characters"

case "$DEVICE" in
  *sda35*) die "refusing sda35 (boot image)" ;;
esac
[ "$START_MIB" -ge 0 ] 2>/dev/null || die "--start-mib must be a non-negative integer"
[ "$COUNT_MIB" -gt 0 ] 2>/dev/null || die "--count-mib must be positive"
[ "$CHUNK_MIB" -gt 0 ] 2>/dev/null || die "--chunk-mib must be positive"

LOG="$LOG_DIR/deploy-data-chunks.log"
mkdir -p "$LOG_DIR" "$(dirname "$TMP")"
exec > >(tee -a "$LOG") 2>&1

img_size=$(stat -c%s "$IMG")
want_size=$((COUNT_MIB * 1048576))
echo "deploy_data_chunks start $(date +%H:%M:%S) serial=$SERIAL device=$DEVICE image=$IMG"
echo "image_size=$img_size expected_size=$want_size expect_sha=$EXPECT_SHA"
[ "$img_size" -eq "$want_size" ] || die "image size does not match --count-mib"

state=$(adb -s "$SERIAL" get-state 2>&1 || true)
echo "adb_state=$state"
[ "$state" = recovery ] || die "device is not in recovery (state=$state)"

# I derive the zero-chunk digest from the actual chunk size so the
# optimization stays correct if --chunk-mib changes.
zero_sha=$(dd if=/dev/zero bs=1M count="$CHUNK_MIB" status=none | sha256sum | awk '{print $1}')
echo "zero_sha(${CHUNK_MIB}MiB)=$zero_sha"

off=0
idx=0
rm -f "$TMP"
while [ $off -lt "$COUNT_MIB" ]; do
  n=$((COUNT_MIB - off))
  [ $n -gt "$CHUNK_MIB" ] && n=$CHUNK_MIB
  echo "[$idx] off=$off count=$n $(date +%H:%M:%S)"
  dd if="$IMG" of="$TMP" bs=1M skip="$off" count="$n" status=none
  host_sha=$(sha256sum "$TMP" | awk '{print $1}')
  if [ "$n" -eq "$CHUNK_MIB" ] && [ "$host_sha" = "$zero_sha" ]; then
    adb -s "$SERIAL" shell "dd if=/dev/zero of=$DEVICE bs=1M seek=$((START_MIB + off)) count=$n conv=fsync 2>&1 | tail -1; sync"
    echo "[$idx] ZERO_WRITTEN seek=$((START_MIB + off)) count=$n $(date +%H:%M:%S)"
  else
    adb -s "$SERIAL" push "$TMP" /tmp/deploy-data-chunk.img >/dev/null
    dev_sha=$(adb -s "$SERIAL" shell "sha256sum /tmp/deploy-data-chunk.img" | awk '{print $1}')
    if [ "$host_sha" != "$dev_sha" ]; then
      echo "[$idx] PUSH_SHA_MISMATCH host=$host_sha dev=$dev_sha"
      exit 1
    fi
    adb -s "$SERIAL" shell "dd if=/tmp/deploy-data-chunk.img of=$DEVICE bs=1M seek=$((START_MIB + off)) count=$n conv=fsync 2>&1 | tail -1; sync; rm -f /tmp/deploy-data-chunk.img"
    echo "[$idx] PUSHED_WRITTEN sha=$host_sha seek=$((START_MIB + off)) $(date +%H:%M:%S)"
  fi
  off=$((off + n))
  idx=$((idx + 1))
done
rm -f "$TMP"

echo "write_done $(date +%H:%M:%S); verifying full-region on-device sha"
read_sha=$(adb -s "$SERIAL" shell "dd if=$DEVICE bs=1M skip=$START_MIB count=$COUNT_MIB 2>/dev/null | sha256sum" | awk '{print $1}')
echo "readback_sha=$read_sha expected=$EXPECT_SHA $(date +%H:%M:%S)"
[ "$read_sha" = "$EXPECT_SHA" ] || die "READBACK_MISMATCH_EXPECTED=$EXPECT_SHA"
echo "DEPLOY_DATA_VERIFY_OK $(date +%H:%M:%S)"
