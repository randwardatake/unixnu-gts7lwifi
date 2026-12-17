#!/usr/bin/env bash
# Apply a small list of patched 4 KiB blocks to the gts7lwifi Data partition.
#
# I avoid the 24 GiB image transfer of deploy_data_chunks.sh: for every block I
# push only the patched 4 KiB block, prove the pushed copy, prove that the
# current on-device block still equals the manifest source SHA-256, write the
# block with dd conv=fsync, and prove the written block by reading it back on
# the device.  The final proof is the on-device full-region SHA-256 over the
# Data region, exactly like the other write scripts.  I refuse to run outside
# recovery and I never touch sda35 (the boot image).
set -euo pipefail

SERIAL=R52R602Z32V
DEVICE=/dev/block/sda37
BLOCK_SIZE=4096
MANIFEST=
EXPECTED_FULL_SHA=
DATA_SKIP_MIB=8948
DATA_COUNT_MIB=23820
LOG=/mnt/nvme2/gts7lwifi-work/logs/apply-block-delta.log
DEV_TMP=/tmp/apply-block-delta.bin

MANIFEST_IDX=()
MANIFEST_SRC=()
MANIFEST_FILE=()
MANIFEST_SHA=()

usage() {
  cat <<'EOF'
Usage: apply_block_delta.sh --manifest FILE --expected-full-sha256 HEX [options]

  --manifest FILE           TSV block list (required)
  --expected-full-sha256 HEX  expected SHA-256 of the whole Data region (required)
  --serial SERIAL           adb serial (default: R52R602Z32V)
  --device DEVICE           target block device (default: /dev/block/sda37)
  --block-size N            block size in bytes (default: 4096)
  --data-skip-mib N         first MiB of the Data region inside DEVICE (default: 8948)
  --data-count-mib N        Data region length in MiB (default: 23820)
  --log FILE                log file (default: /mnt/nvme2/gts7lwifi-work/logs/apply-block-delta.log)
  --tmp PATH                on-device staging file (default: /tmp/apply-block-delta.bin)
  -h, --help                this help

Manifest lines (tab separated, '#' comments and empty lines skipped):
  block_index  source_sha256  patched_file  patched_sha256

Extra columns are tolerated.  A five-column layout such as
  seq  block_index  source_sha256  patched_sha256  dd_seek_block
also works: when no patched file column is present I look for
<seq>_<block_index>.bin and then <block_index>.bin next to the manifest.
A relative patched file is resolved against the manifest directory first.

block_index is 0-based in BLOCK_SIZE units from the START of the Data region
(--data-skip-mib), not from the start of DEVICE, so the dd seek is
data_skip_mib * (1 MiB / block_size) + block_index.

For every block I push the patched block, check the pushed copy, refuse to
write unless the on-device block still matches source_sha256, write it, and
check the on-device readback.  The device must be in recovery.  sda35 is always
refused.  Only an on-device full-region SHA-256 matching
--expected-full-sha256 prints DELTA_VERIFY_OK.
EOF
}

die() { echo "apply_block_delta: $*" >&2; exit 1; }

is_sha256() { [[ $1 =~ ^[0-9a-fA-F]{64}$ ]]; }

while [ $# -gt 0 ]; do
  case "$1" in
    --manifest) MANIFEST=$2; shift 2 ;;
    --expected-full-sha256) EXPECTED_FULL_SHA=$2; shift 2 ;;
    --serial) SERIAL=$2; shift 2 ;;
    --device) DEVICE=$2; shift 2 ;;
    --block-size) BLOCK_SIZE=$2; shift 2 ;;
    --data-skip-mib) DATA_SKIP_MIB=$2; shift 2 ;;
    --data-count-mib) DATA_COUNT_MIB=$2; shift 2 ;;
    --log) LOG=$2; shift 2 ;;
    --tmp) DEV_TMP=$2; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) die "unknown argument: $1" ;;
  esac
done

[ -n "$MANIFEST" ] || die "--manifest is required"
[ -f "$MANIFEST" ] || die "manifest not found: $MANIFEST"
[ -n "$EXPECTED_FULL_SHA" ] || die "--expected-full-sha256 is required"
EXPECTED_FULL_SHA=$(printf '%s' "$EXPECTED_FULL_SHA" | tr 'A-F' 'a-f')
is_sha256 "$EXPECTED_FULL_SHA" || die "--expected-full-sha256 must be 64 hexadecimal characters"

case "$DEVICE" in
  *sda35*) die "refusing sda35 (boot image)" ;;
  /dev/block/*) ;;
  *) die "device must be an absolute /dev/block path: $DEVICE" ;;
esac
[ "$BLOCK_SIZE" -gt 0 ] 2>/dev/null || die "--block-size must be positive"
[ $((1048576 % BLOCK_SIZE)) -eq 0 ] || die "--block-size must divide 1 MiB"
[ "$DATA_SKIP_MIB" -ge 0 ] 2>/dev/null || die "--data-skip-mib must be a non-negative integer"
[ "$DATA_COUNT_MIB" -gt 0 ] 2>/dev/null || die "--data-count-mib must be positive"

MANIFEST_DIR=$(cd "$(dirname "$MANIFEST")" && pwd)
REGION_OFFSET_BLOCKS=$((DATA_SKIP_MIB * 1048576 / BLOCK_SIZE))
REGION_BLOCKS=$((DATA_COUNT_MIB * 1048576 / BLOCK_SIZE))

# I parse the manifest and validate every local patched file up front, so a bad
# entry stops the run before anything touches the device.
read_manifest() {
  local lineno=0 line n i s idx source patched_file patched_sha size sha seq
  while IFS= read -r line || [ -n "$line" ]; do
    lineno=$((lineno + 1))
    line=${line%$'\r'}
    [ -n "$line" ] || continue
    case "$line" in \#*) continue ;; esac
    local IFS=$'\t'
    local -a f=()
    read -r -a f <<< "$line"
    n=${#f[@]}
    [ "$n" -ge 4 ] || die "manifest line $lineno: expected at least 4 tab-separated columns, got $n"
    s=-1
    for ((i = 0; i < n; i++)); do
      if is_sha256 "${f[$i]}"; then s=$i; break; fi
    done
    [ "$s" -ge 1 ] || die "manifest line $lineno: no source SHA-256 column"
    idx=${f[$((s - 1))]}
    [[ $idx =~ ^[0-9]+$ ]] || die "manifest line $lineno: block index '$idx' is not a non-negative integer"
    source=${f[$s],,}
    patched_sha=
    patched_file=
    if [ $((s + 1)) -lt "$n" ] && ! is_sha256 "${f[$((s + 1))]}"; then
      patched_file=${f[$((s + 1))]}
      for ((i = s + 2; i < n; i++)); do
        if is_sha256 "${f[$i]}"; then patched_sha=${f[$i],,}; break; fi
      done
      [ -n "$patched_sha" ] || die "manifest line $lineno: patched SHA-256 column missing"
    else
      [ $((s + 1)) -lt "$n" ] || die "manifest line $lineno: patched SHA-256 column missing"
      patched_sha=${f[$((s + 1))],,}
      seq=${f[0]}
      if [ -f "$MANIFEST_DIR/${seq}_${idx}.bin" ]; then
        patched_file="$MANIFEST_DIR/${seq}_${idx}.bin"
      elif [ -f "$MANIFEST_DIR/${idx}.bin" ]; then
        patched_file="$MANIFEST_DIR/${idx}.bin"
      else
        die "manifest line $lineno: no patched file column and neither ${seq}_${idx}.bin nor ${idx}.bin exists in $MANIFEST_DIR"
      fi
    fi
    case "$patched_file" in
      /*) ;;
      *) [ -e "$MANIFEST_DIR/$patched_file" ] && patched_file="$MANIFEST_DIR/$patched_file" ;;
    esac
    [ -f "$patched_file" ] || die "manifest line $lineno: patched file not found: $patched_file"
    size=$(stat -c%s "$patched_file")
    [ "$size" -eq "$BLOCK_SIZE" ] || die "manifest line $lineno: $patched_file is $size bytes, expected $BLOCK_SIZE"
    sha=$(sha256sum "$patched_file" | awk '{print $1}')
    [ "$sha" = "$patched_sha" ] || die "manifest line $lineno: $patched_file SHA-256 mismatch (local=$sha manifest=$patched_sha)"
    [ "$idx" -lt "$REGION_BLOCKS" ] || die "manifest line $lineno: block $idx is outside the Data region ($REGION_BLOCKS blocks)"
    MANIFEST_IDX+=("$idx")
    MANIFEST_SRC+=("$source")
    MANIFEST_FILE+=("$patched_file")
    MANIFEST_SHA+=("$patched_sha")
  done < "$MANIFEST"
  [ "${#MANIFEST_IDX[@]}" -gt 0 ] || die "manifest has no block entries: $MANIFEST"
}

# I only ever let the SHA-256 of a dd readback cross adb, never raw bytes.
device_block_sha() {
  local block=$1
  adb -s "$SERIAL" shell "dd if=$DEVICE bs=$BLOCK_SIZE skip=$block count=1 2>/dev/null | sha256sum" \
    | awk 'NF==2 && length($1)==64 {print $1}' | tail -1
}

cleanup() {
  adb -s "$SERIAL" shell "rm -f $DEV_TMP" >/dev/null 2>&1 || true
}

mkdir -p "$(dirname "$LOG")"
exec > >(tee -a "$LOG") 2>&1

echo "apply_block_delta start $(date +%H:%M:%S) serial=$SERIAL device=$DEVICE"
echo "manifest=$MANIFEST block_size=$BLOCK_SIZE region=${DATA_SKIP_MIB}MiB+${DATA_COUNT_MIB}MiB expect_full=$EXPECTED_FULL_SHA"

read_manifest
echo "manifest_entries=${#MANIFEST_IDX[@]}"
for i in "${!MANIFEST_IDX[@]}"; do
  echo "  entry[$i] block=${MANIFEST_IDX[$i]} file=${MANIFEST_FILE[$i]} patched=${MANIFEST_SHA[$i]}"
done

state=$(adb -s "$SERIAL" get-state 2>&1 || true)
echo "adb_state=$state"
[ "$state" = recovery ] || die "device is not in recovery (state=$state)"

trap cleanup EXIT INT TERM

count=0
for i in "${!MANIFEST_IDX[@]}"; do
  idx=${MANIFEST_IDX[$i]}
  source=${MANIFEST_SRC[$i]}
  patched_file=${MANIFEST_FILE[$i]}
  patched_sha=${MANIFEST_SHA[$i]}
  dev_block=$((REGION_OFFSET_BLOCKS + idx))
  echo "[$count] block=$idx dev_block=$dev_block $(date +%H:%M:%S)"

  adb -s "$SERIAL" push "$patched_file" "$DEV_TMP" >/dev/null
  push_sha=$(adb -s "$SERIAL" shell "sha256sum $DEV_TMP" | awk 'NF==2 && length($1)==64 {print $1}' | tail -1)
  [ "$push_sha" = "$patched_sha" ] || die "pushed copy SHA-256 mismatch block=$idx pushed=${push_sha:-<none>} expected=$patched_sha"

  current_sha=$(device_block_sha "$dev_block")
  echo "[$count] current=$current_sha source=$source"
  if [ "$current_sha" = "$patched_sha" ]; then
    echo "[$count] SKIP_ALREADY_PATCHED block=$idx"
    count=$((count + 1))
    continue
  fi
  [ "$current_sha" = "$source" ] || die "current block $idx does not match source SHA-256 (current=${current_sha:-<none>} source=$source); refusing to write"

  adb -s "$SERIAL" shell "dd if=$DEV_TMP of=$DEVICE bs=$BLOCK_SIZE seek=$dev_block count=1 conv=fsync 2>/dev/null; sync"
  written_sha=$(device_block_sha "$dev_block")
  [ "$written_sha" = "$patched_sha" ] || die "written block $idx readback mismatch (readback=${written_sha:-<none>} expected=$patched_sha)"
  echo "[$count] WRITTEN_VERIFIED block=$idx sha=$written_sha $(date +%H:%M:%S)"
  count=$((count + 1))
done

echo "verifying full Data region on device $(date +%H:%M:%S)"
full_sha=$(adb -s "$SERIAL" shell "dd if=$DEVICE bs=1M skip=$DATA_SKIP_MIB count=$DATA_COUNT_MIB 2>/dev/null | sha256sum" \
  | awk 'NF==2 && length($1)==64 {print $1}' | tail -1)
echo "full_region_sha=$full_sha expected=$EXPECTED_FULL_SHA"
[ "$full_sha" = "$EXPECTED_FULL_SHA" ] || die "FULL_REGION_MISMATCH expected=$EXPECTED_FULL_SHA got=${full_sha:-<none>}"

echo "DELTA_VERIFY_OK $(date +%H:%M:%S)"
