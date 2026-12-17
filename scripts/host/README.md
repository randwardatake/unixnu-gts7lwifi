# Verified host workflow (gts7lwifi)

These scripts are the durable copies of the host methods that actually booted
and wrote this tablet.  The write scripts only drive a device that is already
in the custom recovery, and every write ends with an on-device full-region
SHA-256 readback; `xnu_session_ctl.py` attaches to the XNU USB shell after a
boot.  I keep runtime logs, FIFOs and sockets outside the repo; each script
takes a directory or file option for them.

## Workflow

| Step | Script | Verified example |
| --- | --- | --- |
| Build kernel + payload | `build_xnu_payload.sh` | `./build_xnu_payload.sh --kernel-arg debug=0x8` |
| Build ESP | `build_xnu_esp.py` | `./build_xnu_esp.py --payload-sha 27ad2593d40948e2dd01e6ef2a106d66625a5fc5b90d754a44187a390505f49c --out .../esp-boot44.img` |
| Deploy ESP | `deploy_esp.sh` | `./deploy_esp.sh --image .../esp-boot44.img --sha256 a4c6ac4a31f4bd46f55b24f1866eb5ecfa054cc460f98b35386bd4acdcfb69ca` |
| Boot / return to recovery | `xnu_session_ctl.py` + `xnu_usb_control.py` | `./xnu_session_ctl.py --prefix boot46run`, then `xnu_usb_control.py --socket .../boot46run-control.sock status` |
| Back up Data | `backup_data_chunks.sh` | `./backup_data_chunks.sh --image /mnt/vaultSECDISK/gts7lwifi-boot46-pre-data-20261217/data-pre-boot46.img --expected-sha 7554b82f82e6d8e81e8bc11f6054d4c7627602f85b3fc76d2a0ac8ac0340ccb0` |
| Deploy Data | `deploy_data_chunks.sh` | `./deploy_data_chunks.sh --image /mnt/vaultSECDISK/gts7lwifi-boot46-pre-data-20261217/data-boot46-mad.img --sha256 a0e6c7f2ba095110ec0a9634c6bae294269b7fe45637bc47f6dc25acc2dbfad8` |

`build_xnu_payload.sh` defaults to the verified Boot44 inputs:

```
cd /mnt/nvme2/gts7lwifi-work/UniXNU
UNIXNU_UEFI=/mnt/nvme2/gts7lwifi-work/mu-silicium \
  python3 unixnu payload \
    --owner-trust-cache /mnt/nvme2/gts7lwifi-work/images/boot43-reboot-worker-20261217/trust.bin \
    --gpu-addon        /mnt/nvme2/gts7lwifi-work/images/boot43-reboot-worker-20261217/gpu.addon \
    --kernel-arg debug=0x8
```

`board.toml` supplies the remaining kernel arguments (including
`reset-recovery=1`); `debug=0x8` is not in `board.toml` and must be passed
explicitly.

## Block deltas and boot cycles

`apply_block_delta.sh` writes only the patched 4 KiB blocks from a TSV manifest
to Data (`sda37`) instead of transferring the whole 24 GiB image.  It pushes
each block, checks the pushed copy, refuses to write unless the on-device block
still matches the manifest source SHA-256, then proves every written block and
the full Data region on the device.

```
./apply_block_delta.sh \
  --manifest /mnt/nvme2/gts7lwifi-work/patches/boot48-mad-delta-v2/manifest.tsv \
  --expected-full-sha256 <expected full-region SHA-256>
```

The generated manifest has five columns
`seq block_index source_sha256 patched_sha256 dd_seek_block`; the patched
4 KiB block files live next to it as `<seq>_<block_index>.bin`.
`block_index` is relative to the Data region start (`--data-skip-mib`,
default 8948), not to the sda37 start.  A four-column layout
`block_index source_sha256 patched_file patched_sha256` is also accepted.

`boot_cycle.py` drives one boot cycle with the existing session tools: it
reboots recovery into XNU, waits for the USB tty and the shell prompt, runs a
smoke command through the command FIFO, waits for the control socket to answer
HELLO, and optionally reboots back to recovery.  It never writes Data or ESP.

```
./boot_cycle.py --prefix boot48run
./boot_cycle.py --prefix boot48run --reboot-recovery
./boot_cycle.py --prefix boot48run --skip-reboot-from-recovery --no-launch
```

## Verified hashes

Boot44 (`images/boot44-resetmark-20261217/`):

| Artifact | SHA-256 |
| --- | --- |
| raw kernel | `1094cb7543af5a206fb55bbb84cfc71befb2e1c7fe8e35d088603744ae7ccf98` |
| processed kernel | `9faafec7cd4a2a5623c9a87152d2ac83df0c030f446ede2820d905300998cb9f` |
| payload | `27ad2593d40948e2dd01e6ef2a106d66625a5fc5b90d754a44187a390505f49c` |
| trust cache | `df04979315d55aa603480856e29f50791f9be3f3d93314bc558bc2b83f3bf934` |
| GPU addon | `4bb29db978fea7a835c79349d4435cf1b1c53d83b0ea7dcab1ca4e3ace2018ee` |
| ADT | `18a2c1c78f9d47338a7df28bf97c9f6447f2844cfdddb09e944f8ecd73d9656d` |
| unixnu.toml | `7b4367c496beddccd519787462a2457c367a5622ac9407e40e471ef18491ef6e` |
| ESP | `a4c6ac4a31f4bd46f55b24f1866eb5ecfa054cc460f98b35386bd4acdcfb69ca` |

Boot45 (`images/boot45-uuid-dirs-20261217/`):

| Artifact | SHA-256 |
| --- | --- |
| raw kernel | `72f47c473d2d533f1ecb4ce53ebbb40a97d7964d34853b186ef7753b19b72215` |
| processed kernel | `295a82451cc7a3058627cb7a1306f1f8ca444adeb40008873781f81a21041d24` |
| payload | `d166140f40253796735001ca63afb51d33c13f81d084ab08a655eff3b3bfe595` |
| ESP | `1939d3f60f74164a3e5ce584abe52586ba7c71fb079059c3671d9831ffb9a633` |

The Boot44 and Boot45 ESP images were written to `sda36` and accepted only
after the on-device full-region SHA-256 readback matched.  The Boot46 Data
deploy was accepted the same way on `sda37` with expected region SHA-256
`a0e6c7f2ba095110ec0a9634c6bae294269b7fe45637bc47f6dc25acc2dbfad8`.

## Safety rules

- **Never touch `sda35`.** It holds the boot image; every script refuses it by
  name, and the ESP/Data defaults are `sda36` / `sda37`.
- **Recovery only.** Every write script checks `adb get-state` and refuses
  anything other than `recovery`.
- **On-device full-region SHA-256 is the only write proof.** A host hash or a
  hash of the pushed copy proves transport, not the written block device.
- **One variable per boot.** Change one kernel argument, one payload file or
  one Data entry, then verify with BootLog and the live shell before the next.
- Keep logs, sockets and FIFOs outside the repo; pass `--run-dir`, `--log-dir`
  or `--log` when the defaults under `/mnt/nvme2/gts7lwifi-work/` do not fit.
