# UniXNU — Galaxy Tab S7 Wi-Fi (SM-T870, gts7lwifi)

I am porting UniXNU (iPadOS 17.7.11, 21H461) to my Samsung Galaxy Tab S7
Wi-Fi — SM-T870, codename `gts7lwifi`, Snapdragon 865 (SM8250) with the
Adreno 650 GPU. This repository is the device side of that port: board DTS,
peripheral wiring, component selection, firmware inputs, partition layout
and packaging. The Mu-Silicium UEFI firmware I build for this tablet lives
in its own repository; I link to it below.

Why this tablet: it is the smaller sibling of the S7+ (`gts7xlwifi`) that
the upstream UniXNU work targets, same SoC, smaller 11-inch portrait
panel (1600×2560), 8 GiB RAM, no S Pen battery. Most of the SM8250 work
carries over; the board-specific parts — Novatek touch, NT36523 panel,
the portrait framebuffer, the DRAM window — are mine to verify on
hardware, one boot at a time.

## Where I am (2026-12-14)

Honest state, no claims beyond what I have seen on the panel:

- **UEFI reaches its boot menu.** I fixed a `NULL + 0x28` data abort in
  the stock PILDxe driver (`GetSectionFromAnySection` returned NULL and
  the caller dereferenced it unchecked, faulting at the `_FVH` signature
  check). The patch is a single `cbz` in the vendor binary; after it the
  tablet boots into the UEFI selection screen with a UniXNU entry
  instead of dying in DXE.
- **DarwinBoot hands off to the kernel.** With the iPadOS payload on
  my ESP, selecting UniXNU reaches `Exiting boot services` in
  DarwinBoot: the loader validates its inputs (kernel at
  `0xC007C000`, args window `0x28000000` bytes at `0xCA070000`, video
  `0x9C000000` 1600×2560) and branches to the kernel entry.
- **launchd reaches LIVE.** tzinit, usermanagerd, cryptexd and keybagd
  all came up clean once the sealed Data image carried the directory
  skeleton they need (`/var/keybags/`, `/var/run/`, the tzfix10–13
  lineage in [`docs/STATUS.md`](docs/STATUS.md)). SpringBoard starts
  and parks; the panel shows the LIVE boot-progress text.
- **One daemon still loops.** `containermanagerd` (user + system)
  faults at pref `0x187ec227c` in a CFRunLoopSource validator that
  dereferences `[obj+0x10]` without a NULL check. The chained-fixup
  slot and its descriptor are healthy at crash time (Probe-2/Probe-3
  evidence), so the failure is inside the CF init gates; my
  hardware-breakpoint probe never fired, and a Probe-4 redesign is
  being worked out. `backboardd` never starts while this loops. I do
  not claim an iPadOS desktop yet.
- **Build and flash record:** I keep it in [`docs/STATUS.md`](docs/STATUS.md)
  — image hashes, the decisions behind the firmware layout, and every
  boot result I have observed, in order.
- **Session handoff:** [`HANDOFF.md`](HANDOFF.md) — the current state of
  the port, the exact next steps, and the working-repo inventory, written
  for picking this up in a fresh session.

## What is in this repository

| Area | Where |
| --- | --- |
| Board definition | `board.toml`, `porting.toml`, `configs/gts7lwifi_defconfig` |
| Device tree | `dts/gts7lwifi.dts` |
| Board probes | `package/` (backlight, Novatek touch, NT36523 panel data, …) |
| Vendored drivers | `drivers/` (Adreno650, ArmCpu, GopFramebuffer, ShengUfs, …) |
| Kits | `kits/` (Adreno firmware/PM4, ArmSmmu4K, …) |
| Build scripts | `scripts/` |
| Boot menu | `docs/menu/unixnu.toml` |
| Build/flash log | `docs/STATUS.md` |

No Apple components (kernelcache, IPSW, trust caches) and no
Qualcomm/Samsung firmware are in this repository. I list what I pulled
from my own tablet in `proprietary-files.txt`; the GPU firmware blob is
generated locally by `scripts/gen-gpu-firmware-a650.py`.

## Build

I build against an upstream UniXNU `main` checkout whose
`unixnu.local.toml` points `device` at this repository, together with
the Mu-Silicium UEFI tree from my
[mu-silicium-gts7lwifi](https://github.com/randwardatake/mu-silicium-gts7lwifi)
repository (`UNIXNU_UEFI=<uefi tree>`). The exact sequence — host
patches, defconfig, payload build and the trust-cache flag I always pass
explicitly — is in [`docs/STATUS.md`](docs/STATUS.md); I would rather
keep one accurate record there than repeat it here and let the two
drift apart.

## Companion repository

- [randwardatake/mu-silicium-gts7lwifi](https://github.com/randwardatake/mu-silicium-gts7lwifi)
  — my Mu-Silicium changes for this board: the `gts7lwifiPkg` platform,
  the board config, the BootShim header fix, the framebuffer serial
  hardening, and the minimal exception-dump handler.

## Credits

I built on [UniXNU](https://github.com/UniXNU/UniXNU), the SM8250 layer
[FFT-infra/UniXNU-sm8250-common](https://github.com/FFT-infra/UniXNU-sm8250-common),
UniXNU-alioth (Adreno650, NativeUfs-alioth, QcomXnuUsbDebug),
UniXNU-sheng (MhiBoot, Wi-Fi probe), and
[RigoLigoRLC/unixnu-sm-t733](https://github.com/RigoLigoRLC/unixnu-sm-t733)
(display format policy, text repage, scheduler topology, perfcontrol
DVFS, battery service, PSCI power). Each vendored driver keeps its
LICENSE; origins are listed in `feeds.toml`.
