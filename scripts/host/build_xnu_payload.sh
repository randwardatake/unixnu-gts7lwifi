#!/usr/bin/env bash
# Build the UniXNU payload for gts7lwifi with the verified inputs.
#
# Verified Boot44 invocation (from /mnt/nvme2/gts7lwifi-work/build-boot44-payload.log):
#   cd /mnt/nvme2/gts7lwifi-work/UniXNU
#   UNIXNU_UEFI=/mnt/nvme2/gts7lwifi-work/mu-silicium \
#     python3 unixnu payload \
#       --owner-trust-cache .../images/boot43-reboot-worker-20261217/trust.bin \
#       --gpu-addon        .../images/boot43-reboot-worker-20261217/gpu.addon \
#       --kernel-arg debug=0x8
#
# board.toml already supplies the rest of the kernel arguments (including
# reset-recovery=1); debug=0x8 is NOT in board.toml, so I pass it explicitly.
set -euo pipefail

UNIXNU_DIR=${UNIXNU_DIR:-/mnt/nvme2/gts7lwifi-work/UniXNU}
UEFI=${UNIXNU_UEFI:-/mnt/nvme2/gts7lwifi-work/mu-silicium}
TRUST=${TRUST_CACHE:-/mnt/nvme2/gts7lwifi-work/images/boot43-reboot-worker-20261217/trust.bin}
GPU=${GPU_ADDON:-/mnt/nvme2/gts7lwifi-work/images/boot43-reboot-worker-20261217/gpu.addon}
LOG=${LOG:-/mnt/nvme2/gts7lwifi-work/logs/build-xnu-payload.log}
RUN_KERNEL=1
DRY_RUN=0
KERNEL_ARGS=(debug=0x8)
EXTRA=()

usage() {
  cat <<'EOF'
Usage: build_xnu_payload.sh [options] [-- extra unixnu payload args]

  --unixnu-dir DIR    UniXNU checkout (default: /mnt/nvme2/gts7lwifi-work/UniXNU)
  --uefi DIR          UNIXNU_UEFI tree (default: /mnt/nvme2/gts7lwifi-work/mu-silicium)
  --trust FILE        owner trust cache (default: images/boot43-reboot-worker-20261217/trust.bin)
  --gpu FILE          GPU addon (default: images/boot43-reboot-worker-20261217/gpu.addon)
  --kernel-arg ARG    extra kernel argument; may be repeated (default: debug=0x8)
  --skip-kernel       do not run "python3 unixnu build kernel" first
  --dry-run           pass --dry-run to unixnu payload and skip the kernel build
  --log FILE          log file (default: /mnt/nvme2/gts7lwifi-work/logs/build-xnu-payload.log)
  -h, --help          this help

By default I build the kernel and then the payload, exactly as verified for
Boot44.  I never touch the device and I never deploy anything.
EOF
}

die() { echo "build_xnu_payload: $*" >&2; exit 1; }

while [ $# -gt 0 ]; do
  case "$1" in
    --unixnu-dir) UNIXNU_DIR=$2; shift 2 ;;
    --uefi) UEFI=$2; shift 2 ;;
    --trust) TRUST=$2; shift 2 ;;
    --gpu) GPU=$2; shift 2 ;;
    --kernel-arg) KERNEL_ARGS+=("$2"); shift 2 ;;
    --skip-kernel) RUN_KERNEL=0; shift ;;
    --dry-run) DRY_RUN=1; RUN_KERNEL=0; shift ;;
    --log) LOG=$2; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    --) shift; EXTRA+=("$@"); break ;;
    *) die "unknown argument: $1 (use -- for unixnu payload options)" ;;
  esac
done

[ -d "$UNIXNU_DIR" ] || die "UniXNU directory not found: $UNIXNU_DIR"
[ -f "$UNIXNU_DIR/unixnu" ] || die "unixnu CLI not found in $UNIXNU_DIR"
[ -d "$UEFI" ] || die "UEFI tree not found: $UEFI"
[ -f "$TRUST" ] || die "trust cache not found: $TRUST"
[ -f "$GPU" ] || die "GPU addon not found: $GPU"
mkdir -p "$(dirname "$LOG")"

cmd=(python3 unixnu payload --owner-trust-cache "$TRUST" --gpu-addon "$GPU")
for arg in "${KERNEL_ARGS[@]}"; do
  cmd+=(--kernel-arg "$arg")
done
[ "$DRY_RUN" -eq 1 ] && cmd+=(--dry-run)
cmd+=("${EXTRA[@]}")

cd "$UNIXNU_DIR"
if [ "$RUN_KERNEL" -eq 1 ]; then
  echo "== kernel build $(date +%H:%M:%S)"
  UNIXNU_UEFI="$UEFI" python3 unixnu build kernel 2>&1 | tee -a "$LOG"
fi
echo "== payload $(date +%H:%M:%S)"
printf '== command:'
printf ' %q' env "UNIXNU_UEFI=$UEFI" "${cmd[@]}"
printf '\n'
UNIXNU_UEFI="$UEFI" "${cmd[@]}" 2>&1 | tee -a "$LOG"
echo "== payload done $(date +%H:%M:%S)"
