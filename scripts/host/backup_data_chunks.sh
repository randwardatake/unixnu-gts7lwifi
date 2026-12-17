#!/usr/bin/env bash
# Back up a Data-volume region from gts7lwifi, binary-safe and resumable.
#
# For every chunk I hash the bytes on the device, pull them, hash them again on
# the host, and compare both size and SHA-256 before appending.  A full chunk
# whose device hash equals the SHA-256 of that many zero bytes is appended as
# local zeros without a pull.  The output stays in <image>.part until the final
# size and full SHA-256 verify and the source still has the same SHA-256.
# I never touch sda35 (the boot image).
set -euo pipefail

SERIAL=R52R602Z32V
SOURCE_DEVICE=/dev/block/sda37
START_MIB=8948
COUNT_MIB=23820
CHUNK_MIB=1024
EXPECTED_SHA=
IMAGE=
LOG_DIR=/mnt/nvme2/gts7lwifi-work/logs
TMP=/tmp/opencode/backup-data-chunk.img

usage() {
  cat <<'EOF'
Usage: backup_data_chunks.sh --image FILE [options]

  --image FILE        output image path (required); data goes to FILE.part first
  --serial SERIAL     adb serial (default: R52R602Z32V)
  --source-device DEV source block device (default: /dev/block/sda37)
  --start-mib N       first MiB of the region (default: 8948)
  --count-mib N       region length in MiB (default: 23820)
  --chunk-mib N       chunk size in MiB (default: 1024)
  --expected-sha HEX  optional expected SHA-256 of the source region
  --log-dir DIR       log directory (default: /mnt/nvme2/gts7lwifi-work/logs)
  --tmp FILE          host chunk staging file (default: /tmp/opencode/backup-data-chunk.img)
  -h, --help          this help

The device must be in recovery.  sda35 is always refused.  Re-running the
same command resumes from the existing .part file.
EOF
}

die() { echo "backup_data_chunks: $*" >&2; exit 1; }

while [ $# -gt 0 ]; do
  case "$1" in
    --image) IMAGE=$2; shift 2 ;;
    --serial) SERIAL=$2; shift 2 ;;
    --source-device) SOURCE_DEVICE=$2; shift 2 ;;
    --start-mib) START_MIB=$2; shift 2 ;;
    --count-mib) COUNT_MIB=$2; shift 2 ;;
    --chunk-mib) CHUNK_MIB=$2; shift 2 ;;
    --expected-sha) EXPECTED_SHA=$2; shift 2 ;;
    --log-dir) LOG_DIR=$2; shift 2 ;;
    --tmp) TMP=$2; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) die "unknown argument: $1" ;;
  esac
done

[ -n "$IMAGE" ] || die "--image is required"
case "$SOURCE_DEVICE" in
  *sda35*) die "refusing sda35 (boot image)" ;;
esac
[ "$START_MIB" -ge 0 ] 2>/dev/null || die "--start-mib must be a non-negative integer"
[ "$COUNT_MIB" -gt 0 ] 2>/dev/null || die "--count-mib must be positive"
[ "$CHUNK_MIB" -gt 0 ] 2>/dev/null || die "--chunk-mib must be positive"
if [ -n "$EXPECTED_SHA" ]; then
  EXPECTED_SHA=$(printf '%s' "$EXPECTED_SHA" | tr 'A-F' 'a-f')
  [ ${#EXPECTED_SHA} -eq 64 ] || die "--expected-sha must be 64 hexadecimal characters"
fi

PART="$IMAGE.part"
LOG="$LOG_DIR/backup-data-chunks.log"
TOTAL_BYTES=$((COUNT_MIB * 1048576))
ZERO_SHA=$(dd if=/dev/zero bs=1M count="$CHUNK_MIB" status=none | sha256sum | awk '{print $1}')

mkdir -p "$(dirname "$IMAGE")" "$LOG_DIR" "$(dirname "$TMP")"
exec > >(tee -a "$LOG") 2>&1
echo "backup_data_chunks start $(date +%H:%M:%S) serial=$SERIAL source=$SOURCE_DEVICE"
echo "image=$IMAGE size=$TOTAL_BYTES expected=${EXPECTED_SHA:-<none>} zero_sha(${CHUNK_MIB}MiB)=$ZERO_SHA"

state=$(adb -s "$SERIAL" get-state 2>&1 || true)
echo "adb_state=$state"
[ "$state" = recovery ] || die "device is not in recovery (state=$state)"

if [ -f "$IMAGE" ]; then
  got_size=$(stat -c%s "$IMAGE")
  got_sha=$(sha256sum "$IMAGE" | awk '{print $1}')
  if [ "$got_size" = "$TOTAL_BYTES" ] && [ -n "$EXPECTED_SHA" ] && [ "$got_sha" = "$EXPECTED_SHA" ]; then
    echo "already complete: $IMAGE size=$got_size sha=$got_sha"
    exit 0
  fi
  die "$IMAGE exists but is not the verified expected image; remove it or choose another path"
fi

off_bytes=0
if [ -f "$PART" ]; then
  off_bytes=$(stat -c%s "$PART")
  [ $((off_bytes % 1048576)) -eq 0 ] || die ".part size is not MiB aligned: $off_bytes"
  [ "$off_bytes" -le "$TOTAL_BYTES" ] || die ".part is larger than the requested region"
  echo "resume $(date +%H:%M:%S) off=$((off_bytes / 1048576)) MiB"
else
  : > "$PART"
fi

off=$((off_bytes / 1048576))
idx=$((off / CHUNK_MIB))
rm -f "$TMP"
while [ $off -lt "$COUNT_MIB" ]; do
  n=$((COUNT_MIB - off))
  [ $n -gt "$CHUNK_MIB" ] && n=$CHUNK_MIB
  nbytes=$((n * 1048576))
  echo "[$idx] read skip=$((START_MIB + off)) count=$n MiB $(date +%H:%M:%S)"
  dev_line=$(adb -s "$SERIAL" shell "dd if=$SOURCE_DEVICE of=/tmp/backup-data-chunk.img bs=1M skip=$((START_MIB + off)) count=$n 2>/dev/null; sync; sha256sum /tmp/backup-data-chunk.img; stat -c%s /tmp/backup-data-chunk.img")
  dev_sha=$(printf '%s\n' "$dev_line" | awk 'NF==2 && length($1)==64 {print $1}' | tail -1)
  dev_size=$(printf '%s\n' "$dev_line" | awk 'NF==1 && $1 ~ /^[0-9]+$/ {print $1}' | tail -1)
  [ -n "$dev_sha" ] || die "could not parse on-device SHA-256"
  [ "$dev_size" = "$nbytes" ] || die "on-device chunk size $dev_size != $nbytes"
  echo "[$idx] dev_sha=$dev_sha size=$dev_size"

  if [ "$n" -eq "$CHUNK_MIB" ] && [ "$dev_sha" = "$ZERO_SHA" ]; then
    dd if=/dev/zero bs=1M count="$n" status=none >> "$PART"
    echo "[$idx] ZERO skip_pull dev_sha=$dev_sha appended=$nbytes $(date +%H:%M:%S)"
  else
    rm -f "$TMP"
    adb -s "$SERIAL" pull /tmp/backup-data-chunk.img "$TMP" >/dev/null
    host_sha=$(sha256sum "$TMP" | awk '{print $1}')
    host_size=$(stat -c%s "$TMP")
    if [ "$dev_sha" != "$host_sha" ] || [ "$dev_size" != "$host_size" ]; then
      echo "[$idx] MISMATCH dev_sha=$dev_sha host_sha=$host_sha dev_size=$dev_size host_size=$host_size"
      exit 1
    fi
    cat "$TMP" >> "$PART"
    echo "[$idx] OK host_sha=$host_sha $(date +%H:%M:%S)"
  fi
  adb -s "$SERIAL" shell 'rm -f /tmp/backup-data-chunk.img' >/dev/null 2>&1 || true
  off=$((off + n))
  idx=$((idx + 1))
  got=$(stat -c%s "$PART")
  [ "$got" -eq $((off * 1048576)) ] || die ".part size $got does not match offset $((off * 1048576))"
done
rm -f "$TMP"

full_size=$(stat -c%s "$PART")
full_sha=$(sha256sum "$PART" | awk '{print $1}')
echo "backup_size=$full_size full_sha=$full_sha $(date +%H:%M:%S)"
[ "$full_size" = "$TOTAL_BYTES" ] || die "FULL_SIZE_MISMATCH expected=$TOTAL_BYTES got=$full_size"
if [ -n "$EXPECTED_SHA" ] && [ "$full_sha" != "$EXPECTED_SHA" ]; then
  die "FULL_MISMATCH expected=$EXPECTED_SHA got=$full_sha (.part kept)"
fi

src_now=$(adb -s "$SERIAL" shell "dd if=$SOURCE_DEVICE bs=1M skip=$START_MIB count=$COUNT_MIB 2>/dev/null | sha256sum" | awk '{print $1}')
echo "source_now=$(date +%H:%M:%S) $src_now"
if [ "$src_now" != "$full_sha" ]; then
  die "SOURCE_CHANGED local=$full_sha source_now=$src_now (.part kept)"
fi

mv "$PART" "$IMAGE"
echo "BACKUP_VERIFY_OK $(date +%H:%M:%S) $IMAGE sha=$full_sha"
