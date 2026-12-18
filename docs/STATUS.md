# Status

I keep this file as the build/flash record for the SM-T870 (gts7lwifi) UniXNU port. It records both host-side builds and verified on-device flashes; each round notes what I actually observed, and later rounds supersede earlier state.

## Build record (2026-12-12)

| Artifact | Path | SHA-256 |
| --- | --- | --- |
| boot.img | `UniXNU/out/gts7lwifi/ipados-17.7.11-21H461/gts7lwifi/boot/boot.img` (538,066,944 bytes) | `20fc5645bf0e8e182ff2b27a35121d13fcb1e7ec0c87a195bd738273e17c244e` |
| boot.json | same dir | — |
| payload.img | `UniXNU/out/gts7lwifi/ipados-17.7.11-21H461/gts7lwifi/payload/payload.img` (512 MiB) | `f784aaf8456bb834a0fcefc1a15bf69578748fc9ea7ce25d876d2e8286eeabdc` |
| UEFI FD | `mu-silicium/Build/gts7lwifiPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd` (3,145,728 bytes) | `b661caa3928ccf990084c1e805cb232322e6f0d095a5cfa5d4d78bf3d2521101` |
| trust bundle | `inputs/trust/original.bundle` (61,356 bytes, 2478 static + 76 system entries) | `7416ca4f8377146626bb284e2133c76bee6cb4e3ee0af5d648b186235a7323a7` |

boot.json reports: kernel `ad4c9d54…`, `header_version 1`, `kernel_address 0x8000`, `tags_address 0x1e00000`, `ramdisk_encoding none`, `dtb_sha256 7e321f39…`, `shim_bytes 112`, `hardware_tested false`. I verified the Android boot image round-trip locally (the packer's own unpack + re-verify passed); there is no hardware test yet.

## Firmware decision

I use the Mu-Silicium/CLANGPDB layout for this device, not the Renegade GCC5 schema of the T970 reference (`board.toml [firmware]`). The Mu-Silicium config I wrote is `Resources/Configs/gts7lwifi.toml` (FD base `0x9FC00000`, size `0x300000`, `requires_kernel_header = true`, header version 1, identical to pipa/alioth), and the platform is `Platforms/Samsung/gts7lwifiPkg`, adapted from pipaPkg (SM8250). The FD was built for SM-T870 (gts7lwifi), not copied from a T970 build.

## BootShim header fix

I found the UniXNU packer's ARM64 header check (`scripts/unixnu/bootimg.py compile_shim`) failed against upstream Mu-Silicium `BootShim.S`: the shim wrote `.quad FD_SIZE` as image size, while the checker wants `len(shim) + FD_SIZE`. I patched `BootShim.S` to `.quad FD_SIZE + 112` (the compiled shim is 112 bytes, `_Payload` at offset 112). The `image_size` field then matches what the bootloader expects for the shim+FD blob, so the check passes with `requires_kernel_header = true`. I also improved the error message in the local UniXNU checkout to print `got (base, image_size)` vs `want (base, len(shim)+size)` on failure.

## Data-seed verdict

This device needs no external data-seed `.dbr`: the kernel config has both `CONFIG_XNU_OWNER_DATA_MOUNT=y` and `CONFIG_XNU_STORAGE_DATA_VOLUME=y`, and the host patch (0001) exempts storage-Data boards from the `--data-ramdisk` requirement. Data is the APFS image on `sda40`, mounted by the own patch. The trust cache passed at pack time is the bundle above; `unixnu.local.toml` still points at the raw `.dmg.trustcache` so payload/bootimg must always pass `--trust-cache inputs/trust/original.bundle` explicitly.

## dtb_node

The bootimg packer accepts an optional `[[bootimg.dtb_node]]` table in board.toml to add stock-bootloader-expected nodes to the DTB via `fdtput`/`fdtget`. The T870 board.toml has none — the DTB shipped is the compiled `hardware.dtb` (3583 bytes, `compatible = samsung,gts7lwifi qcom,sm8250`, single-span memory `0x80000000 / 0x180000000`, 8 CPU nodes) with no patches. If the stock bootloader later needs a node, add it under `[[bootimg.dtb_node]]`.

## Known risks / TODO

- **Panel/touch pinctrl**: drive-strength/pull for GPIOs 93/135/82 are unset in the probe — verify on device.
- **`t970-dram-holes` length**: the ADT carries 256 bytes (16 pairs) parsed from a 426-char board.toml hex string (213 bytes raw). The kernel patch rejects sizes not divisible by 16 — recheck the exact byte length against the 426-char value before flashing.
- **Hardware untested**: `hardware_tested: false`. First boot may fail on panel, touch, or DRAM windows — the DRAM extent beyond the UEFI window is handled by DarwinBoot + `t970-dram-holes` + `memory-outside`, same as T970, but the T870 panel (NT36523) and touch (Novatek) paths are new code.

## Flash instructions (not performed)

`boot.img` is an Android boot image meant for `fastboot boot` first, not a permanent flash:

```sh
# 1) Unlock bootloader and confirm the device serial (fastboot devices)
# 2) Temporary boot test (does not modify the boot partition):
fastboot boot UniXNU/out/gts7lwifi/ipados-17.7.11-21H461/gts7lwifi/boot/boot.img
# 3) Only if the temporary boot reaches the UniXNU menu and is stable:
fastboot flash boot UniXNU/out/gts7lwifi/ipados-17.7.11-21H461/gts7lwifi/boot/boot.img
fastboot reboot
```

I have not run any of these commands. Do the temporary `fastboot boot` first and report the result (menu reached? panic screen? serial log?) before any permanent flash.

## Selector: A-path (outer selector skipped, 2026-12-12)

I decided against cloning the T970 outer Android selector (`wrap-raw.py` + GP_0x8000, absent from the reference repo) and use the Mu-Silicium inner UniXNU menu instead. The boot image suspends via PSCI into UEFI; the FD already contains UniXNUDxe + the UniXNU app, which reads `\EFI\UniXNU\unixnu.toml` and publishes `linux,initrd-start/end` to DarwinBoot. Returning means reset from that menu — there is no TWRP/recovery handoff, and this UniXNUPkg build only accepts `reset`/`shutdown`/`exit` actions, so any `recovery` entry would fail config parse.

I rewrote `docs/menu/unixnu.toml` to the `payload.py` convention for this board: `default = "xnu"`, entries `xnu`/`reset`/`shutdown`, `path = "Payloads/kernel.macho"`, and the 880-character `kernel_args` line copied exactly from `board.toml [payload]` (`t970-dram-end=0x200000000` for the 8 GiB panel, `cpufreq=3 cpufreq-cap=2000`). I dropped the T970-only extras the reference menu carried (`t970-wifi=4`, `t970-qud-resume`, `t970-qud-retry`, `t970-battery`, `cpufreq=4`, `0x280000000`) — the probes exist in `package/` but are not in this board's `kernel_args`, so I treat them as unverified opt-ins for SM-T870, not defaults.

## ESP layout and the boot image to flash

`payload.img` (512 MiB FAT, volume `UNIXNU`) already matches that menu: `\EFI\UniXNU\unixnu.toml` (1199 bytes) with `Payloads/kernel.macho` (127,340,544 bytes), `kernel.macho.trustcache` (61,356), `kernel.macho.adt` (16,392). The relative path resolves under the config directory, so this goes to the physical ESP partition (planned 512 MiB at LBA 22567931..22699002 in the 32 GiB `windows` geometry), not embedded in `boot.img`.

That means the flash target is `boot-noramdisk.img` (1,196,032 bytes, `ramdisk_bytes 0`, `ramdisk_encoding uefi-chunks`, sha `24c55669…`), which fits the stock 68 MiB `sda22` boot partition (71,303,168 bytes). The 514 MiB `boot.img` with the ramdisk inside exceeds that partition and must not be flashed to `boot` as-is; it stays a host-side artifact. The stock `boot_stock.img` backup is preserved under `backup-stock/` for rollback.

Rebuild order I will use from here: `payload.py` for the ESP image, `bootimg.py --ramdisk none` (or the noramdisk variant) for the boot image, then GPT + `windows`/`winre` writes only after the temporary `fastboot boot` reaches the inner menu.

## Checkpoint: framebuffer reaches UEFI DEBUG text (2026-12-12)

I now have a bootable framebuffer path again: the device boots Android boot images through the bootloader (adb reboot bootloader → fastboot → fastbootd via `fastboot reboot fastboot`) and the UEFI DEBUG-to-framebuffer log is readable on the panel. Recovery rescue works (Power+VolDown ~20s → Power+VolUp → Recovery); stock boot restore is `backup-stock/boot_stock.img`. I confirm the device in recovery via `adb devices` (SM-T870 / gts7lwifi) and read `boot` back by sha256.

What flashed and what it did:

- `test-imgs/boot-unixnu-magisk-style.img` (sha `888c9787…`): reached the framebuffer with unreadable/garbled text — horizontal UI text on the vertical panel — then rebooted into a bootloop. I took it back via Recovery.
- `test-imgs/boot-unixnu-portrait-magisk.img` (sha `1792a7f6…`): flashing OKAY via fastbootd, reboot OKAY, then a UEFI exception dump on screen — "data abort, translation fault, third level" (`CpuExceptionHandlerLib.c(438)`). No USB/adb/fastboot for ~80 s; the CPU sits in `CpuDeadLoop()` after `ASSERT(FALSE)` (line 438–439). The user got the device back to Recovery; I verified `boot` still contains the portrait image (sha matches) and the device is healthy in Recovery with root adb.

Keyframebuffer settings, so I do not re-derive them:

- `Platforms/Samsung/gts7lwifiPkg/gts7lwifi.dsc:54-56` → `PcdFrameBufferWidth|1600`, `PcdFrameBufferHeight|2560`, `PcdFrameBufferColorDepth|32`. The portrait image is this DSC build as-is (FD sha `54e2273d…`, identical to `mu-silicium/Build/gts7lwifiPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd`); no new W/H was written for the test. `SimpleFbDxe` (`Silicon/Silicium/SiliciumPkg/Drivers/SimpleFbDxe/SimpleFb.c`): `FrameBufferBase` = "Display Reserved" region (`0x9C000000`, 36 MiB, `MemoryMapLib.c:17`), `HorizontalResolution=Width`, `VerticalResolution=Height`, `PixelsPerScanLine=Width`, 32bpp → `PixelBlueGreenRedReserved8BitPerColor`. In the current build's disassembly the mode write is `mov w10,#0x640` (1600) → Horizontal and `mov w11,#0xa00` (2560) → Vertical, so both FDs are portrait-ordered.
- uniLoader: `repos/uniLoader/configs/gts7lwifi_defconfig` has NO framebuffer settings at all (no `CONFIG_SIMPLE_FB`, no WIDTH/HEIGHT) and there is no `board-gts7lwifi.c` — gts7lwifi is absent from uniLoader's board list. Reference tablets: `board-gts8wifi.c` uses `2560x1600, rotate=1` with `rotate` doing `location = (height-1-y)*stride + x*height*stride` in `lib/simplefb/simplefb.c:32-37`; `gta3xl`/`gta4xl` use portrait `1200x1920` / `1200x2000` without rotate. mu-silicium's SimpleFbDxe has no rotate path, so a portrait GOP on a landscape-scanning panel garbles text even when it does not fault.

Fault reading (L3 = DFSC 0x7, `CpuExceptionHandlerLib.c:82`): the exception handler dumps `SP/ELR/SPSR/FPSR/ESR/FAR` (line 413) and the stack, then `ASSERT(FALSE)` + `CpuDeadLoop()`. I now have the values from the exception photo (re-read at full resolution, `the photo`): `SP 0x000000009FFCE9F0`, `ELR 0x0000000098DE3954`, `FAR 0x0000000000000028`, `ESR 0x96000007` (EC 0x25, IL 0x1, ISS 0x7), `SPSR 0xA0000005`. **FAR = 0x28 is the load-bearing finding: the faulting access is at address 0x28 — a NULL base plus a 0x28 struct offset — not the unmapped FB hole (`0x9E400000..0x9FC00000`) and not the FB-tail cursor (`0x9E3FFFF8`).** An L3 translation fault is NOT a stride/resolution bug — it means an access to an address with no valid level-3 (4 KiB) page-table entry, and 0x28 has none because it is effectively a NULL-pointer dereference. The framebuffer itself fits (`1600*2560*4 = 0xFA0000` < 36 MiB reserved), so the stale-cursor and hole-write suspects from round 2 below are demoted: the real suspect is a driver/protocol dereferencing a NULL pointer at offset 0x28 on the portrait-GOP path. Until the owning module is pinned: do not re-flash the portrait image over a working boot without a Recovery rescue plan.

Next steps, in order:

1. Capture FAR/ELR/ESR from the exception screen (photo), then decide: FB-write fault → fix cursor/Blt bounds; hole fault → fix `MemoryMapLib` mapping.
2. Keep the device in Recovery / stock-restorable state; `backup-stock/boot_stock.img` is the rollback.
3. The progress that matters: UEFI DEBUG text now reaches the panel and can be read — the next debug session should be driven by what the screen says, not by guessing resolution.

## Root-cause round 2: host-side investigation (2026-12-12, after checkpoint)

I read the framebuffer debug path end to end and compared this board against pipa (the platform it was adapted from). Findings, in the order I checked them:

**Stock DTB confirms the FB base.** Decompiling the stock DTB (`test-imgs/portrait-build/stock-dtb.bin`, 1,415,367 bytes) gives `cont_splash_region@9c000000 { reg = <0x00 0x9c000000 0x00 0x2300000> }` (35 MiB) in `/reserved-memory`, and `disp_rdump_region@9c000000` (8 MiB) at the same base. So `0x9C000000` is the right framebuffer base — our MemoryMap's 36 MiB "Display Reserved" (`0x9C000000..0x9E400000`) covers the stock splash plus the 1 MiB `dfps_data_region@9e300000` right after it. The panel (NT36523) is not described in the stock DTB — Samsung's ABL initializes MDSS directly, so there is no DTB panel node to copy from. Good news: the base address is not the bug.

**The framebuffer serial cursor lives at the end of the region.** `FrameBufferSerialPortLib.c` (`mu-silicium/Silicon/.../FrameBufferSerialPortLib/FrameBufferSerialPortLib.c`, mapped in DEBUG builds by `SiliciumPkg.dsc.inc:162-163`) keeps its X/Y cursor as an `EFI_FRAME_BUFFER_POSITION` stored in the last 8 bytes of the FB region: `*CurrentPosition = (EFI_FRAME_BUFFER_POSITION *)(FbBase + FbLength - sizeof(EFI_FRAME_BUFFER_POSITION))` (`GetFbPositions`, line 146). `WriteFrameBuffer` reads that cursor from memory and trusts it — there is no bounds check before computing `Pixels`. A cursor left over from a previous boot (or from the stock splash image, whose last bytes are not zero) goes straight into the draw offset.

**Our MemoryMapLib is byte-identical to pipa's.** `diff` between `Platforms/Xiaomi/pipaPkg/.../MemoryMapLib.c` and our `Platforms/Samsung/gts7lwifiPkg/.../MemoryMapLib.c` is empty, and `cmp` confirms IDENTICAL_TO_PIPA (the whole `gts7lwifiPkg/` tree is untracked — our own creation, copied from pipa). The full map matches pipa exactly: HYP `0x80000000`, PIL Reserved `0x86200000..0x92700000`, DXE Heap `0x98900000..0x9BC00000`, Display Reserved `0x9C000000..0x9E400000`, UEFI FD at `0x9FC00000` (3 MiB), UEFI Stack `0x9FF90000`. DSC diff is only the board name, SMBIOS strings, 1600x2560 (vs pipa 1800x2880) and the UniXNU library mappings; the `.fdf` differs by two lines (ACPI table install disabled, UniXNU INFs added). `Resources/Configs/gts7lwifi.toml` is identical to pipa's (FD base `0x9FC00000`, size `0x300000`).

**What this means.** An `AddMem` region without page-table entries created for it faults with exactly this L3 error, and every region in our map is pipa-frozen. The fault does not have to be the framebuffer base — it can be any address whose L3 entry was never populated. The surviving suspects, ranked:

1. **Stale cursor in the FB tail.** The 8-byte cursor at `FbBase+FbLength-8` = `0x9E3FFFF8` is read without validation. If the stock splash left non-zero bytes there, the first `SerialPortWrite` draws at a wild offset — and an out-of-window offset lands in the unmapped hole between Display end (`0x9E400000`) and the FD (`0x9FC00000`), which is exactly an L3 fault. This also explains why text DID reach the screen before faulting: DEBUG prints succeeded until the cursor ran off.
2. **A pipa region that our board's early code touches but whose mapping differs on SM8250/Samsung.** All regions are page-aligned and non-overlapping, so this is a mapping-population question, not a hole-overlap question.
3. **UniXNU FDF additions** (UniXNUDxe/UniXNURamDiskDxe/DarwinBoot) activating a code path pipa's FD exercised differently (e.g. ACPI table install disabled on ours).

**What I could not verify from the FD alone.** A raw scan of the current FD for `movz` immediates 1600/2560 and the raw LE32 of `0x9C000000` finds 0/0/1 hits — the FD's FV code is compressed/XOR-folded, so immediate-hunting is unreliable. The disassembly evidence from before (mov w10,#0x640 → Horizontal, mov w11,#0xa00 → Vertical) still stands; I am not re-deriving it from raw bytes.

**Decision inputs for the next flash.** The FAR/ELR lines are now captured: `FAR 0x28`, `ELR 0x98DE3954` (inside the DXE Heap `0x98900000..0x9BC00000`). FAR 0x28 rules out the cursor/hole classification above — suspect 1 (stale FB-tail cursor at `0x9E3FFFF8`) and the out-of-window write are both inconsistent with an address of 0x28, so I demote them. Host-side, I scanned every DEBUG `.efi` in this build tree for a page-aligned load base that (a) puts ELR on a load/store other than `[sp`/`[x29`, and (b) puts ≥2 of the stack return addresses (`0x98DE3C88`, `0x98DE4220`, `0x98DEA6F0`, `0x98DD7050`, `0x98DDAAB8`, `0x98DDD7E4`, `0x989D7060`, `0x98F51A98`) one instruction after a `bl`/`blr` in the same module. **No module satisfied (a)+(b) together**, and a second scan requiring only an ELR offset ending in `0x954` with a `#0x28]` operand (non-SP) also found nothing — the only `#0x28]` hit in the whole candidate table was the SP-relative `ldp x29,x30,[sp,#0x28]` epilog in `GraphicsConsoleControllerDriverStop`, which cannot fault at FAR 0x28 (SP+0x28 is valid stack). The `.map` files are relative (module `.text` at `0x1000`), so without the DxeCore load addresses the ELR cannot be pinned from the maps alone; `FD_REPORT.HTML` lists module sizes/offsets but no runtime load bases, and `BUILD_REPORT.TXT` has `PcdLoadModuleAtFixAddressEnable=0`. The portrait FD is byte-identical to this build tree's `SILICIUM_UEFI.fd` (sha `54e2273d…`), so the scanned binaries are the right ones — the failure to pin is a page-alignment/load-address unknown, not a wrong-tree problem. Ranked next steps: (1) serial/UART DEBUG log or DxeCore load report on device to get real module bases; (2) landscape FD (2560x1600) re-test as a bisect — landscape garbled but did not abort, portrait does, so the path is portrait-GOP-dependent; (3) `GraphicsConsoleDxe` disable / GOP `SetMode` bisect; (4) trace `SimpleFbDxe`'s `x22` in `BasePrintLibSPrintMarker` (the candidate at base `0x98DE1000`/`off 0x2954` is `ldrb w8,[x22]`, and `x22` is assigned from `sp+0x88`, `0x4000+0x730/0x958/0x968/0x978`, `x8`, `x9`, or `x29-0x7e` depending on the format-path — if `x22` were 0x28-derived this would fault at exactly FAR 0x28, but x22=0 would fault at FAR 0x0). Until then: do not re-flash the portrait image, keep the device in Recovery with stock boot restorable (`backup-stock/boot_stock.img`).

## Root-cause round 3: audits (2026-12-12, host-side, no flash)

I ran three parallel audits: ELR/FAR static mapping , SimpleFb/GraphicsConsole NULL audit (`(host-side notes)`), and MemoryMap/FDF/DSC audit (`(host-side notes)`). A fourth audit followed. Device stayed in Recovery, root adb, `boot` sha `1792a7f6…` = portrait host image, stock `backup-stock/boot_stock.img` intact; no flash or reboot in this round.

**MemoryMap ruled out .** `MemoryMapLib.c` is `cmp`-identical / SHA `625e48a7…` in `gts7lwifiPkg` and `pipaPkg` (`MemoryMapLib.c:9-47`). PEI installs page tables for every non-`HobOnlyNoCacheSetting` region (`MemoryInitPeiLib/MemoryInitPei.c:125-146` via `ArmConfigureMmu`); DXE GCD only changes attributes, it does not create missing mappings on demand. `FAR 0x28` is below every region (lowest MMIO `0x400000`), so it is a NULL deref by construction, not an unmapped `AddMem`/hole. `WRITE_THROUGH_XN` (Display Reserved) vs `WRITE_BACK_XN` (heap) cannot explain it. FB fits: `0xFA0000 &lt; 0x2400000`.

**SimpleFb NULL-Mode install ruled out .** `GetFrameBufferInfos` failure returns at `SimpleFb.c:269-272` with no GOP installed. `AllocateGopMemory:125-151` allocates+zeroes `Mode` and `Mode->Info`; `SetFrameBufferModeDetails:153-207` fills them; install only at `SimpleFb.c:293`. `FrameBufferGopBlt`/`FrameBufferBltLib` is NULL-guarded (`cbz x28` + `Configure==NULL`) and never loads `PixelMasks.ReservedMask@40`, so no `[NULL+40]` path. `QueryMode`/`SetFrameBufferModeDetails` deref `Mode/Info` unchecked but at offsets `+0..+32` (FAR would be `0x0`/`0x8`), never `0x28`. `GetFrameBufferInfos` reads an uninitialized `FrameBufferRegion` if neither region name matches (`SimpleFb.c:94-104`) — real bug, orientation-independent, not this fault.

**UniXNU/DarwinBoot modules ruled out as the NULL-GOP source .** FDF additions only `gts7lwifi.fdf:88-91`; ACPI-tables line commented at `:102`. APRIORI order `SimpleFbDxe:59` then `GraphicsConsoleDxe:107`; no UniXNU/DarwinBoot in APRIORI. `UniXNU` is a BDS-launched UEFI app; `UniXNUDxe` Depex waits for Variable; `UniXNURamDiskDxe` entry (`UniXNURamDiskDxe.c:319-346`) is GOP-free; `DarwinBootEntry` (`DarwinBoot.c:1465-1483`) is GOP-free. Later GOP reads are guarded: `UniXNULib/Ui.c:669-672` checks `Mode != NULL && Info != NULL`, `DarwinBootPkg/Driver/BootVideo.h:18-29` checks `Mode/Info/SizeOfInfo`. `AdvancedLogDxe` uses `Gop->Blt` but is not in the FDF.

**DSC has no console/GOP PCD diff besides resolution .** Only material change is `1600x2560` (`gts7lwifi.dsc:54-55`) vs pipa `1800x2880`; no `PcdConOutColumn/Row`/`PcdVideo*` overrides in either DSC/FDF. Both inherit Video `0x0` (`SiliciumPkg.dsc.inc:108-109`) and ConOut `80x25` defaults. `GraphicsConsoleControllerDriverStart` (`GraphicsConsole.c:426-502`) takes the highest-GOP branch; portrait arithmetic (`:239-250`) is scalar-only.

**GraphicsConsole/ConSplitter `#40` paths eliminated as NULL sources .** `EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE` is `0x28` bytes total (`GraphicsOutput.h:223-250`: `MaxMode@0, Mode@4, Info*@8, SizeOfInfo@16, FrameBufferBase@24, FrameBufferSize@32`) — there is **no field at +0x28**; a NULL GOP Mode deref lands at `+0/+4/+8/+12/+32`, never `0x28` . `EFI_DRIVER_BINDING_PROTOCOL.DriverBindingHandle@40 (0x28)` is real (`DriverBinding.h:189`), loaded at `GraphicsConsole.c` DriverBinding Supported/Start/Stop (`ldr x3,[x0,#40]` @0x22d8/0x2870) and ConSplitter equivalents — but `This` is never NULL through DxeCore dispatch, so those cannot fault at `0x28`. `PcdVideo*=0` makes the `CheckModeSupported` user branch dead code (`GraphicsConsole.c:460-502, 711, 724-725`), refuting the PCD-match hypothesis. FB-tail cursor (`FrameBufferSerialPortLib.c:146`) has no `+0x28` access and faults in the FB range if wild — eliminated. `DisplayReEnablerDxe` never touches GOP/FB — eliminated.

**Remaining ELR picture.** All 47 `.efi` scanned: 52 load/stores at `...954` offsets, **none with explicit `#40`**; only data-derived `[reg]` load is SimpleFbDxe `0x2954 ldrb w8,[x22]` (SPrintMarker), but every `x22` assignment traced (`.rdata` literal / stack / va_list) — none can be `0x28`; `%s` NULL falls back to a literal. GraphicsConsole `0x2954` is the SP-relative epilogue `ldp x29,x30,[sp,#40]` (cannot fault at `0x28`); ConSplitter `0x2954` is a `mov` error-code construct. So within the three console modules there is no instruction satisfying ELR-low-12 `==0x954` AND FAR `0x28` reachable. The audits converge: the faulting instruction is most probably **outside** SimpleFb/GraphicsConsole/ConSplitter — next suspects BdsDxe/HiiDatabase/MsGraphicsPkg/BootGraphicsResourceTableDxe or a binary Qcom DXE driver branching on `VerticalResolution &gt; HorizontalResolution`. On-device resolution: fault-time X0–X28 dump (early dump photo shows SP/ELR/FAR only; full register dump needs serial/UART or a re-flash that hits the same abort with the handler's register dump visible).

**BdsDxe/HiiDatabase/MsGraphicsPkg/binary Qcom audit .** Packaged graphics set is small (FDF order `gts7lwifi.fdf:82-111`): APRIORI+DXE.inc contain only ConPlatformDxe, ConSplitterDxe, GraphicsConsoleDxe, HiiDatabaseDxe, BdsDxe, PrintDxe, DevicePathDxe — plus SimpleFbDxe (Qcom DisplayDxe gated OFF: `USE_CUSTOM_DISPLAY_DRIVER=0`, `gts7lwifi.dsc:19`). FontDxe absent from DXE.inc entirely. Correction to earlier DSC-based assumption: MsBootPolicyDxe, BootGraphicsResourceTableDxe, SetupBrowserDxe are in DSC `[Components]` (`SiliciumPkg.dsc.inc:473-498`) but have **no FDF INF in any reachable file** (Common.fdf.inc is rules-only) — DSC-compiled ≠ FD-packaged, so they cannot execute on device; MsBootPolicy's GraphicsConsoleHelperLib path eliminated (also struct offsets: GOP+0x18/Mode+0/+8/Info+4/+8, never 0x28; `...954` reqbases 36/69 implausible). BdsDxe: no `[reg,#40]` protocol-field load, GOP Mode ends at FrameBufferSize@+32 (0x20), no Vertical&gt;Horizontal branch. HiiDatabase candidates with disasm context: `@7954 str x27,[x20]` (string cursor, x20==0x28 implausible), `@8954 ldr x19,[x19]` after `add x19,x23,#8` (list walk; needs x23==0x20 — no such node) — both eliminated, no portrait specificity. ConSplitter `@5954 ldr x8,[x19]` (x19=arg0, error path): needs arg0==0x28, no caller passes that — eliminated. UniXNU `@6954 ldr x2,[x21,#16]` (x21=arg0, guarded `cbz x22` above): needs x21==24 — eliminated. Qcom binaries: all `...954` sites negative/implausible required bases; DisplayDxe/FontDxe not in this FD anyway. **No suspect in scope survives.** Highest-value host next step: base-independent LR-delta co-location check — find the single module containing fault offset `0x954+k·0x1000` **and** LR returns just after `bl` sites at LR offsets (deltas from ELR: +0x334, +0x8CC, +0x6D9C, −0xC904, −0x8E9C, −0x6158). On-device discriminator: X19==0x28⇒HiiDatabase list walk, X22==0x28⇒SimpleFbDxe, X0==0x28⇒ConSplitter, X21==0x18⇒UniXNU; full X29 chain pins module+offset per frame regardless of photo legibility. Caveats: build-tree `.efi` path is `&lt;Module&gt;/&lt;Module&gt;/DEBUG/&lt;name&gt;.efi`; MdeModulePkg sources under `Mu_Basecore/`; Qcom binaries have no symbols; offsets from current `Build/` tree — verify against the flashed FD if possible.

**LR-delta co-location check.** I re-ran it to verify the result. 53 modules, 36 `...954` fault-load candidates, forward+inverse merged (inverse-only = ∅). Tier A (explicit `[reg,#0x28]` non-SP) = **0**. Max-score candidate UniXNU @`0x98DD3000` `0x10954 ldp x19,x20,[sp],#0x60` (DrawText.205) scores 2 (w5,w6 VALID) but is Tier X SP-relative — SP `0x9FFCE9F0` is valid stack in the photo, so closed/disproven as owner (max-score artifact only). **Max score among FAR-plausible (non-SP) candidates = 1 (&lt;2):** HiiDatabase @`0x98DD5000` `0xE954 ldrb w8,[x25,#1]` score 1 but trace-disproven (`[x25,#2]` reload succeeds 0x2C earlier); VariableRuntimeDxe @`0x98DD2000` `0x11954 ldr x0,[x19,#8]` score 1 (w1), Tier B x19=0x20, ASSERT-path/SOI coverage artifact, weak; HiiDatabase @`0x98DDB000` `0x8954 ldr x19,[x19]` (HiiSetString) score 1 (w7 VALID), Tier B (x19=0x28 ⇒ x23=0x20), only survivor with nonzero delta score; DxeCore @`0x98DD8000` `0xB954 ldr x8,[x8,#0xb8]` score 1 (w3) Tier C — imm 0xB8 needs x8=−0x90, arithmetically disproven. Earlier survivors under delta scoring: SimpleFbDxe `0x2954 ldrb w8,[x22]` score **0** (doubly unsupported: no co-location + x22 trace has no 0x28 path; doesn't reach ≥3 under single-digit perturbation); ConSplitterDxe `0x5954 ldr x8,[x19]` score **0** (eliminated); HiiDatabase `0x8954` score 1 (weak, FAR needs x23=0x20 behind entry `cbz` guard, no portrait specificity); UniXNU `0x6954 ldr x2,[x21,#0x10]` score **0** (eliminated). Perturbation: no candidate reaches ≥3 from a single shared digit perturbation; every ≥3 case requires ≥2 independent word nudges (overfit signature) — no LEAD promoted; full spelled-out values in report + JSON. Discriminators for next capture: X19==0x28 (+X23==0x20)⇒HiiDatabase `0x8954` list-walk; X22==0x28⇒SimpleFbDxe `0x2954` (now doubly unlikely); X0/X19(arg0)==0x28⇒ConSplitter `0x5954`; X21==0x18⇒UniXNU `0x6954`.

**Round-3 verdict.** All host-side static paths (MemoryMap, SimpleFb, GraphicsConsole, ConSplitter, UniXNU/DarwinBoot, BdsDxe, HiiDatabase, Ms* graphics, binary Qcom) are eliminated for a NULL+0x28 deref reachable at ELR `0x98DE3954`. The The ELR owner cannot be pinned from host binaries alone. Definitive resolution needs one on-device boot capturing either (a) DxeCore DEBUG `LoadImage` bases, or (b) the ASSERT handler's X0–X28 register dump at fault. Until then: do not re-flash the portrait image; keep device in Recovery with stock boot restorable (`backup-stock/boot_stock.img`). Device verified in Recovery at end of round (adb `R52R602Z32V`, boot sha `1792a7f6…`).

**On-device capture readiness.** Handler already dumps X0–X28+FP+LR — no patch needed: real file `mu-silicium/Mu_Basecore/UefiCpuPkg/Library/CpuExceptionHandlerLib/AArch64/CpuExceptionHandlerLib.c` (`SiliciumPkg.dsc.inc:149`; ArmPkg path absent in this tree), `DumpCpuContext` 288–440, GP block 385–392, V0–V31 396–411, SP/ELR/FAR 413, stack 419–431, all `DEBUG(DEBUG_ERROR)` mask-on. Previous photo framed below the X block; no hidden second page. GP-first patch sketch kept as fallback only (§1.4 — FD change shifts ELR offsets, do not apply now). DxeCore LoadImage bases already printed: `MdeModulePkg/Core/Dxe/Image/Image.c:867-913` `DEBUG_INFO|DEBUG_LOAD` "Loading driver at 0x… EntryPoint=0x…"; `PcdDebugPrintErrorLevel=0x8007EE0F` (LOAD 0x04 ON, INFO 0x40 OFF) but `BaseDebugLibSerialPort/DebugLib.c:115` `(ErrorLevel & Mask)!=0` ⇒ lines print; lost to FB 88-col × 71-row wrap-clear, not gating. Transport is FB-serial only (`SiliciumPkg.dsc.inc:161-163`); no PL011/QUP-UART/SerialDxe HW driver in DSC/FDF/DXE.inc — UART needs hardware+driver work, not a build flag. Portrait FD is the current DEBUG build byte-identical (`54e2273d…`); rebuild cmd `python3 build_uefi.py -d gts7lwifi`; do not use `-u`. **ONE-boot plan (rank 1, zero binary change):** flashed portrait image (`1792a7f6…`) already in `boot` → reboot → abort reproduces deterministically (high confidence, STATUS.md:75) → full-panel photo (GP block ~28 rows above SP line; two overlapping frames if needed; second shot 10 s later) → rescue Power+VolDown ~20 s → Power+VolUp Recovery → verify sha. If it does NOT abort, that falsifies determinism and is itself decisive. Bisect order: (1) unchanged portrait + full-frame photo, (2) handler-dump-only patch, (3) landscape FD, (4) GraphicsConsole-disabled. **Cross-module LR-delta scan.** Verdict INCONCLUSIVE-CROSS. Phase 1 reproduced all 36 `...954` candidates exactly (11 FAR tier A/B, 0 tier A) and grouped 21,786 caller groups (27,209 pair hits) by exact pair-delta. Phase 2 applied page-aligned base + heap `0x98900000–0x9BC00000` + FAR tier A/B + A-score ≥ 1 + SizeOfImage non-overlap: **only 11 PA+heap B groups exist**, max size 3 (DxeCore @`0x98DD3000`, words w0/w7/w10); all larger delta groups (up to size 6, BdsDxe @`0x98DDF51C`) are non-page-aligned ⇒ physically impossible DXE placements. **Survivors = 0:** all 112 FAR-ok × PA combinations overlap (every implied base sits in the same `0x98DD0000–0x98DE7000` cluster). Best PA combined = 4 (HiiDatabase @0xE954 sc1 + DxeCore, or VariableRuntimeDxe @0x11954 sc1 + DxeCore) — both rejected on overlap alone. Tier X/C does no better (best 5, UniXNU @0x10954 SP-relative + DxeCore, still overlapping). Without the PA filter the ceiling is only combined 7 (FAR-ok) / 8 (any tier) at the non-PA BdsDxe base — delta-matching alone has no discriminating power on this pool. Perturbation: no LEAD — fixed-base and free-base single-digit searches (PA+heap, non-overlap, FAR-ok) → 0 hits reaching ≥ 4; the 640 hits with overlap ignored sit at impossible placements and need ≥ 2 nudges to exceed 4 (overfit per criterion). Least-disproven remains HiiDatabase @0x8954 (X19==0x28, behind it X23==0x20). Host-side delta approaches are now exhausted : resolution requires the on-device capture above.

**Second one-boot capture + ordered frame chain .** User approved physical reboot; device reproduced the identical abort deterministically (`SP 0x9FFCE9F0`, `ELR 0x98DE3954`, `FAR 0x28`; USB silent in DeadLoop). New full-panel photo `the photo` (900×1600): V0–V31 block visible (V0 `0x92D7B21D7FE74B8C 4C159C729E21FD93`, V1 `0x98F51398`, V3/V19 all-F, V7 `0x3B5EC49B44BCEC5D 5E427188DCCA7608`, V20–V22 float-ish), stack dump fully legible, but GP X0–X28 block (~28 rows above SP line, above V0) scrolled off the top of this frame — still not captured; needs a higher framing on a third boot if registers are wanted. Ordered FP chain walked from `0x9FFCE978` (SP frame non-standard: `[SP]=0x9AF87000` is not a next-FP): FP 978 → LR0 `0x9AF672AC` (0x9AF6xxxx cluster, outside heap, weak); FP 9B0 → LR1 `0x98DDAAB8` (−0x8E9C); FP 9D0 → LR2 `0x98DE3C88` (+0x334); FP A30 → LR3 `0x98DE4220` (+0x8CC); FP AD0 → broken tail (`[AD0]=0x98DEA000` code address, not stack). Ordered scoring (ELR-relative, FAR=0x28 filter): SimpleFbDxe `0x2954` → 0; HiiDatabase `0x8954` → 0; UniXNU `0x6954` → 0; ConSplitter `0x5954` → 0; HiiDatabase `0xE954` → 1 (LR1 VALID, CopyRgbToGopPixel+0x4C); VariableRuntimeDxe `0x11954` → 1 (LR3 VALID, StrnCmp+0x8C); UniXNU DrawText `0x10954` and DxeCore `0x15954` → 1 but X-sp tier, FAR-disproven. LR2 (`0x98DE3C88`) VALID under no placement. `98..D7060/64` words ambiguous (`9899D7060`/`989D7060`); either reading gives 0 bl-return hits. Verdict INCONCLUSIVE (ordered): no FAR-plausible candidate explains ≥2 ordered LRs; sequence constraint does not break the tie. Device rescued to Recovery by user afterwards; verified adb `R52R602Z32V`, boot sha `1792a7f6…` (portrait intact). Remaining discriminators unchanged: runtime DxeCore LoadImage bases (DEBUG `Image.c:867-913`, already emitted but FB wrap-clears them) or X0–X28 dump from a higher-framed photo.

**GP-reprint patch built, not yet flashed .** Root cause of missing GP confirmed host-side: `FrameBufferSerialPortLib.c:115-122` `AdvanceNewLine` `ZeroMem`s the whole framebuffer on Y wrap, erasing the GP lines printed first in `DumpCpuContext`. Minimal patch to that single file `/home/randward/gts7lwifi-work/mu-silicium/Mu_Basecore/UefiCpuPkg/Library/CpuExceptionHandlerLib/AArch64/CpuExceptionHandlerLib.c`: after the stack-dump loop, the GP block is reprinted verbatim (8 `DEBUG()` lines X0–X28+FP+LR, lines 433–441); original prints untouched, no other module changed. Backup `(host-side notes)` sha `75d72c96…`. Rebuild needs fdvenv Python + `-r DEBUG`: `fdvenv/bin/python build_uefi.py -d gts7lwifi -r DEBUG` (bare command produces RELEASE, wrong; `build_uefi.py` exits 1 at final DTB-packaging but DEBUG compile reports `PROGRESS - Success`). New FD sha `04a9d09c…` (was `54e2273d…`, same 3145728 B). New boot image `/home/randward/gts7lwifi-work/test-imgs/boot-unixnu-portrait-gpdump.img` sha `fcf2762412fd2c31a895d121f9b8d9edae6e0c5488ed33edebf2f39cf0ec75af`, 71303168 B = sda22 fit verified; embedded FD == new FD verified; DSC 1600×2560 untouched. Old `boot-unixnu-portrait-magisk.img` (`1792a7f6…`) untouched. Device still in Recovery, currently flashed sha `1792a7f6…` (re-verified). GP now prints at dump end → next photo targets bottom half of panel. Flash + reboot await explicit user approval (per user constraint m06284). Restore: copy backup back over handler + rebuild `-r DEBUG` .

**Open objectives carried forward:**

**GP-reprint flash attempt result + minimal-dump rebuild .** User-approved flash of `boot-unixnu-portrait-gpdump.img` (sha `fcf27624…`) done; reboot reproduced the identical abort (deterministic). 18.03.30 photo (`the photo`): stack dump ends at `ASSERT`, GP reprint not visible in frame. Binary audit (fresh objdump of `ArmCpuDxe.efi`, `(host-side notes)`, `dumpctx_dis.txt`) **proves** the reprint IS in the flashed build: after the stack loop (`0x514c`) 8 GP print calls (`0x5194–0x5250`, offsets `[x19,#0..232]`) execute, then ASSERT with line immediate `0x1c0` = **448** (`mov w1,#0x1c0` at `0x5280`, file string rdata `0x7e28`) — the photo's `(438)` reading was a misread (same class as the earlier ELR misread). So the reprint ran but its 8 lines were FB wrap-cleared again (dump total ~50 lines + boot output vs 71-row capacity; `AdvanceNewLine` `ZeroMem` erases everything on wrap). Embedded FD extraction from the flashed image confirms patched FD `04a9d09c…` is the one in the image (gzip@4096, FD = out[112:112+3145728]). Fix : handler reduced to a **minimal dump** — V0–V31 block (16 lines) and stack-dump loop (16 lines) removed, leaving GP block first + SP/ELR/ESR/Describe (~13 lines total), so no wrap-clear can occur mid-dump. File `/home/randward/gts7lwifi-work/mu-silicium/Mu_Basecore/UefiCpuPkg/Library/CpuExceptionHandlerLib/AArch64/CpuExceptionHandlerLib.c` (522 lines; `(VOID)Offset; // ` at line 400; ASSERT now line 406). Rebuilt with `(host-side notes)` (bare = RELEASE; post-build DTB-packaging exit 1 is pre-existing/unrelated; compile `PROGRESS - Success`). New FD sha `34d0068809a9ca8dfd726d7d2be2723eb3d94e40f468044397ca382e1a88c9c3` (was `04a9d09c…`), 3145728 B. New boot `/home/randward/gts7lwifi-work/test-imgs/boot-unixnu-portrait-mindump.img` sha `277d182e311a2d5e798e64502f97c845fe127560faf5acca8c5dc6d69d7b4119`, 71303168 B = sda22 fit; packager verified round-trip + appended-DTB. Old magisk image `1792a7f6…` untouched. Device currently in Recovery (adb `R52R602Z32V` recovery) after the user's rescue. Flash of mindump image + photo capture await explicit user approval. Restore: copy `(host-side notes)` (sha `75d72c96…`) back + rebuild `-r DEBUG`.

**Open objectives carried forward:** capture GP X0–X28/FP/LR on next boot with minimal-dump image (m06435); identify NULL+0x28 driver owner of ELR `0x98DE3954` (m05909, m06366); diagnose UEFI data-abort (m05249); install iPadOS on device (m02798); wipe device completely (m02835); complete all goals then prepare flashable file (m00327).

**Upstream research + enuma workaround applied .** User asked for GitHub/opensource research on the FAR 0x28 abort and a workaround. Comparison against `Tlrenhb/uefi-enuma` (SM8250-AC, Mu-Silicium, booted to UniXNU menu; README §0 platform fixes) and `xVanTuring/uefi-pipa` MemoryMapLib. Enuma's three proven fixes: (0.1) add Ramoops 0xB0000000 row (their FrameBufferSerialPortLib called RamLogWrite to 0xB0000000, which was unmapped because their Kernel row ended exactly there); (0.2) `PcdDebugPropertyMask|0x0E` so ASSERTs print+continue instead of CpuDeadLoop; (0.3) pipeline hardening of FrameBufferSerialPortLib: static cursor (not FB tail), cached FB geometry, no RamLogWrite dependency. Local findings: our FrameBufferSerialPortLib does NOT call RamLogWrite (no RamoopsLogLib anywhere in tree), so enuma §0.1's mechanism does not apply here and stock T870 DTB (`test-imgs/portrait-build/stock-dtb.bin`, dtc-grepped) has NO ramoops node either — Ramoops row deliberately NOT added (unverified for SM-T870). Applied locally: (1) MemoryMapLib.c `{"Kernel", 0xA0000000, 0x10000000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK_XN}` (pipa/enuma pattern: ABL loads kernel 0xA0080000; without the row 0xA0000000..DRAM-high is unmapped and RamManagerDxe could hand it out); (2) `gts7lwifi.dsc` `gEfiMdePkgTokenSpaceGuid.PcdDebugPropertyMask|0x0000000E`; (3) FrameBufferSerialPortLib.c: cursor moved to lib-static (`STATIC EFI_FRAME_BUFFER_POSITION Cursor` in GetFbPositions, was `FbBase+FbLength-8` tail), GetFrameBufferMemory now caches Base/Length once and checks the LocateMemoryRegionByName return values (was: ignored return + uninitialized FbRegion read on name miss). Mindump handler patch still active in tree. Rebuilt `(host-side notes)` PROGRESS-Success; new FD sha `4ac7f8bff3676c101fcb9504fed89e84acbcbbf952ffe284fbc642f0a920de7d`; new boot `/home/randward/gts7lwifi-work/test-imgs/boot-unixnu-portrait-enuma.img` sha `e45ee8e5bdced0cbf160b243224fc5ab863c106b0abbc19570f32e8ca0c816e2`, 71303168 B; embedded FD sha re-verified == new FD, gzip roundtrip OK. Device NOT yet reflashed (awaits approval; currently flashed = mindump 277d182e...). Hypothesis: none of these explains FAR 0x28 directly (still unowned per -); they remove the serial-path NULL risk class, convert silent deadloop into visible progress, and close the unmapped 0xA0000000 window. Next flash discriminates: (a) abort gone -> serial/cursor path was causal; (b) abort persists with new ELR -> new owner to identify from photo (mask 0x0E may also change behavior: ASSERT prints and continues instead of deadlooping, so boot may proceed past the former hang).

**Open objectives carried forward:** flash enuma image + capture GP X0-X28/FP/LR (approval pending, m06721); identify NULL+0x28 driver owner of ELR 0x98DE3954 (m05909, m06366); diagnose UEFI data-abort (m05249); install iPadOS on device (m02798); wipe device completely (m02835); complete all goals then prepare flashable file (m00327).

### Round 14 — PILDxe NULL-FV fix verified on device (2026-12-12 19:04)
- 18.53.36 photo (ramlog build) showed GP2 reprint works; ELR 0x98EE7954 = PILDxe.dll (base 0x98ED8000) +0xF954. Backtrace frames all PIL internal (+0x10220, +0x3050, 0x1A5C, 0x15C0, 0x1214) then DxeCore, then "Loading driver PILProxyDxe.efi EntryPoint=0x98EF1000" AFTER the abort — i.e. abort happened inside PILs own APriori entry path, before its own loading line.
- Disasm of Binaries/gts7lwifi/QcomPkg/Drivers/PILDxe/PILDxe.efi (.text VA==fileoff): 0xF954 = ldr w8,[x19,#0x28] inside ValidateFirmwareVolumeHeader (checks _FVH signature 0x4856465F at FV+0x28); x19=FvImage arg. Only caller of 0xF930 is 0x1021C, right after [sp,#16] load from GetSectionFromAnySection-equivalent (0xFC08) whose success is NOT checked by caller — GetSection returns NULL on Samsung ABL FV (no matching section type), caller derefs NULL+0x28.
- Fix: binary patch PILDxe.efi @0xF954: 682a40b9 (ldr w8,[x19,#40]) -> f31400b4 (cbz x19, 0xFBF0-epilog), branch-to-epilog encoding verified by assembler + objdump. New sha 95f2d63f2f75e80e07ffe0e58030bd9578cc74f91a6c87c47d1a185372a0b8a6 (file 110592B; original 6f9b5722...).
- Rebuilt -d gts7lwifi -r DEBUG (FD sha 066ed87cd0e0ede76be05a434fd2353eb10bca1d2be11ed9bf7a44a11dc948ed, packed via portrait-build/build-portrait.py -> boot-unixnu-portrait-pilfix.img sha 59c3e041331dbf72b47f80d36d0b81cca6aaa5ed36296bffbe3867c5fd9d0ddb). Embedded FD verified in image.
- Flashed DIRECTLY to /dev/block/sda22 (symlink pitfall from round 13 applies: by-name push writes symlink target path weirdly — direct node write + sha verify both nodes). Device sda22 sha verified 59c3e041... , adb reboot sent.
- RESULT: device booted into stock Recovery (uptime 17s, no Data abort screen). ===>> PIL null-deref FIXED. BUT UniXNU kernel did not take over: device fell back to stock Recovery partition. ESP (sda36, FAT32 label UNIXNU, via raw dd in Recovery since kernel vfat mount of ESP returned I/O error) contains user-installed iPadOS payloads from prior session: EFI/UNIXNU/PAYLOADS/KERNEL~1MAC (127340544B, Mach-O 64 magic cffaedfe = real iPadOS kernelcache), KERNEL~1TRU (kernel~1adt/trustcache+adt ~61KB/16KB), UNIXNU~1TOM (atom/stub 1200B). So ESP side is populated; boot fallback is a boot-order/ABL-validation issue (likely stock ABL rejects unsigned shim/boot image -> recovery, or boot_reason), NOT a PIL problem anymore.
- Next steps: (1) check with user whether they want ESP payload validation or boot-from-ESP path tested; (2) investigate ABL boot rejection (misc/bootreason, why recovery chosen over boot partition); (3) macOS-kernelcache-in-ESP is user data — never wipe sda36 without explicit ask.

### Round 15 — sda37 window corruption repaired (2026-12-12 23:04)

I verified both root-policy windows on the live device against the `VROOT01` manifests (544 B header, 32 B SHA-256 per 4 KiB block). Image-side hashes were correct; two contiguous ranges on `sda37` were corrupt while their neighbours were intact: SystemOS blocks 238993–239501 (509 blocks, device offset 7058558976) and OS blocks 573533–608324 (34792 blocks, device offset 2350239744). The OS last-block flag was a verification artefact: the manifest hashes only the final 1536 bytes (`image_bytes % 4096 == 1536`), and the device block matches the zero-padded raw tail. The launchd failure (`shared_region failed`, `libSystem ... not loaded`, `apfs_vnop_read ... disk2s1 retval 13`) is explained by the SystemOS range: `NativeUfs` per-block verification returns `kIOReturnNotPrivileged` on a hash mismatch, so dyld could not read its libraries. Signature search showed the source images healthy (`userdata-root.img` holds the expected raw blocks at the right offsets; the corrupt device signatures are absent), so the damage happened during the device write.

I repaired only those two ranges in Recovery (user-approved, no reboot): extracted from `rootpol-stage/systemos.raw`/`os.raw`, `adb push` to `/tmp`, local `dd` on the device to `seek=1723281` (SYS) and `seek=573789` (OS), `sync`. Live range hashes now match the raw sources exactly (SYS `a08769c9…`, OS `cf4965f0…`). A full-window live re-verification against both manifests is running to confirm zero bad ranges before the next boot test.

Trap recorded: `adb exec-out` stdin hangs in this Recovery (even `cat` blocks on the tty; the device `dd` sits in `n_tty_read`). `adb push` + on-device `dd` is the reliable write path; stream stdin is not.

### Repo hygiene pass (2026-12-12 19:10)

I removed every `AGENTS.md` agent-instruction file from this tree (root plus the per-driver/per-kit copies) — agent prompts do not belong in a public source repository, and nothing here needs them: the README and this file carry the instructions a human needs. I rewrote `README.md` in the first person for this tablet (it still described the S7+ reference board). I stripped host-local paths and internal audit labels out of this file; the technical record is unchanged. Both companion repositories (`unixnu-gts7lwifi` here, `mu-silicium-gts7lwifi` for the firmware) are published public under `randwardatake`.

### Checkpoint — DarwinBoot hands off to the kernel (2026-12-12 19:13)

I selected UniXNU in the UEFI boot menu. The panel shows DarwinBoot completing its handoff over the still-visible UEFI menu: its quiet `DARWINBOOT: inputs validated; exiting boot services` prints appear mid-panel, and the large-type handoff block reads `kernel va 0xFFFFFFFF00427C000 pa 0x0C007C000`, `entry pa 0xC785D488`, `args pa 0xCA070000 window 0x28000000 bytes`, `video base 0x9C000000 1600x2560 row 6400 bytes 32 bpp`, entry words `1400011E 00000000 00000000 00000000`, `CurrentEL 1 SCTLR_EL1 0xC0180D TCR_EL1 0x280803518`, `ID_AA64MMFR0_EL1 0x101122 (PARange 2, 4 KiB granule supported)`, `ID_AA64PFR0_EL1 0x11112222`, ending in `Exiting boot services. A green square in the bottom-right corner marks the loader handoff before the kernel branch.` That text is the `DEBUG(DEBUG_ERROR)` block in `DarwinBoot.c` printed just before `ExitBootServices`, and the green square is painted by `DarwinEnter` in `Entry.S` — so the loader validated its inputs, exited boot services, and branched to the kernel entry. The board note in `board.toml` about an earlier build stopping after "exiting boot services" with nothing drawn no longer describes this boot: this time the handoff block drew, and the visible colour bars plus `-DT_EXIT` at the top are the next thing to identify (kernel-side or firmware-side residue).

What I do **not** claim yet: an iPadOS desktop. The photo proves the handoff, not kernel progress past the branch. Next discriminator is a photo focused on the small kernel-side text under the menu ("inputs validated; exiting boot services" region, `darwinboot` at `0xC007C000`) plus a wait-and-observe pass — if the kernel draws, I will see its boot lines; if the panel freezes on the handoff, the failure is inside the kernel's first instructions (entry PA `0xC785D488`, window `0x28000000` at `0xC007C000`) and I will bisect from there.

### Round 16 — launchd reaches LIVE; three daemons fixed, one remains (2026-12-13)

- tzfix8 fixed tzinit (zoneinfo overlay into Data); launchd then reached the LIVE boot-progress panel. Three daemons looped on missing Data paths, each fixed by adding the missing directory to the sealed Data image: `usermanagerd` needed `/var/keybags/` (tzfix10), `cryptexd` needed `/var/run/` (tzfix11/12 skeleton: `tmp 1777`, `vm/`, `protected/`, `log/`, `hardware/`, `preferences/`, `empty/`), `containermanagerd` was seeded with MCM migration markers (tzfix13) — that last seed did **not** stop its loop.
- After tzfix13 the remaining crash is `containermanagerd` (user + system) at pref `0x187ec227c` (`ldar x8,[x8]`, FAR=8): a CFRunLoopSource object whose validator dereferences `[obj+0x10]` (NULL) without checking. Cryptexd, usermanagerd, keybagd and tzinit are clean; SpringBoard starts and parks; `backboardd` never starts. The failure is inside the CF init gates (E1 `0x187f4d6c8` / E2 `0x187f4d824`), not at allocation: Probe-2 read the chained-fixup slot `[slide+0x1e66e9320]` as `0x401f4854ce8`, Probe-3 read the same address as `0x20296dac0` with a healthy descriptor (`desc[1]=0x1a4665338`), so the slot and descriptor are sound at crash time.
- Fallback patches are drafted but not applied: E1/E2 fallthrough (`01-e1e2-fallthrough.patch`), alloc-slot repair (`02-alloc-slot-repair.patch`), combined (`03-combined.patch`) — all dry-run clean in `/tmp/opencode/fallback-fix/`. Which one applies depends on the Probe-3/Probe-4 gate verdict.
- Deploy lessons that are now load-bearing: Recovery has no `python`/`perl`, and `adb exec-out` stdin hangs in `n_tty_read` — `adb push` plus on-device `dd` to the direct node `/dev/block/sdaNN` (never the by-name symlink) with a full-region SHA-256 verify is the only trustworthy write path. The TWRP `apply` ZERO mode loses blocks; the separate `zero` binary in 1 MiB chunks is the safe zeroing path.
- `tools/read-boot-log.py` defaults fixed for this tablet: winre is `sda38`, first_lba `31087611`, skip `122880` (the old `sda40`/254203 defaults named a GPT that never existed here). `pull-bootlog.sh` accepts adb state `recovery` as well as `device`.

### Round 17 — Probe-3 kernel built, deployed, booted; HW breakpoints never fired (2026-12-14 01:08)

- I rebuilt the kernel with Probe-3 end to end (`UNIXNU_UEFI=/mnt/nvme2/gts7lwifi-work/mu-silicium`, `BUILD_RC:0`): kernel.macho 127352832 B, sha256 `3e8a5d5d…`; payload.img 536870912 B, sha256 `a39cda13…` (payload_kernel_sha256 `56b96359…`, adt `10522747…`, trust_cache `7416ca4f…`). Deployed to the ESP (`sda36`) via the push + on-device `dd` path; full-region SHA-256 matches the host.
- Boot verdict from the pulled BootLog (`/tmp/opencode/bootlog-probe3boot1/`): every crash row now carries live PF evidence — `x0=0`, `slot=0x20296dac0`, `desc=0,1a4665338,0`, `ctrl=0x20296f7f0` — but all P3 fields are zero (`vE1=vE2=vW=0`, `seq=0`, empty ring) despite `installs=12, installed=1`. The hardware breakpoints never fired. Slot and descriptor are healthy at crash time, so the fault is inside the init gates, unreachable by the current probe. `backboardd` still never starts; DISPLAY stays `owned=0`.
- A Probe-4 redesign analysis was started (why the HW breakpoints did not fire; software-breakpoint and backtrace alternatives). It produced no report before this checkpoint; the questions are recorded in `HANDOFF.md` (kept outside this repository in my work directory) for the next session. No fallback patch is applied yet.
- tzfix14 (locale `.GlobalPreferences.plist` seed, 360 entries, image sha256 `ff073216…`) is built but **not deployed** — it is bundled with the next boot so the result reads cleanly.

### Partition layout (SHNGROOT, as verified on device)

| Partition | Node | Role |
| --- | --- | --- |
| ESP | `/dev/block/sda36` (FAT32 `UNIXNU`) | user payloads — never wipe without an explicit ask |
| OS | `sda37` @1048576 (6077580800 B) | sealed OS root (VROOT) |
| SystemOS | `sda37` @6079643648 (3303014400 B) | sealed system root (VROOT) |
| Data | `sda37` @9382658048 (24977080320 B) | APFS Data (tzfix lineage) |
| boot | `/dev/block/sda22` | boot image |
| winre | `sda38` | persistent BootLog window |

Stock `userdata` (`sda35`) is untouched.

### Round 18 — checkpoint, device testing paused (2026-12-14)

- I stopped device testing for this checkpoint. The tablet is not attached
  (`adb devices` empty) and the running analysis produced no report, so I
  recorded the full state in `HANDOFF.md` (kept outside this repository):
  what boots, what loops, the Probe-3 evidence (`PF x0=0`, slot
  `0x20296dac0`, `seq=0`), the deploy path, and the exact next steps for a
  new session.
- Documentation pass: `docs/STATUS.md` Rounds 16–18, `README.md` state
  section, `HANDOFF.md` (new). Context7-verified `read-boot-log.py` API use
  (`struct.pack`/`unpack`, `argparse`) — no code change needed.
- Repo state at the checkpoint: this repository is committed and pushed to
  `publish` (`randwardatake/unixnu-gts7lwifi`). The three upstream working
  copies (`UniXNU`, `apfs-writer`, `mu-silicium` under the work dir) carry
  uncommitted board work; their dirty files are inventoried in
  `HANDOFF.md` and were left unpushed — there are no forks for `UniXNU` or
  `apfs-writer` to push to, and the `mu-silicium-gts7lwifi` fork needs a
  three-way decision (local HEAD `0842714` vs fork `5946f733`) before any
  push.

### Round 19 — Boot 9 HID halt localized; Android restored; static work (2026-12-15)

- Boot 8 (old kernel `14970f95…`) ran about 182 seconds. After the HID
  probe logged `creating interfaces`, IOHIDInterface and IOHIDEventDriver
  started, touch and UFS mounted, and launchd reached LIVE. The remaining
  crash loop is `containermanagerd` (240 crash rows), with `backboardd`
  absent and DISPLAY `owned=0`.
- I built and deployed the SetFreq kernel (`A650GmuSetFreq` added to
  `kits/pipa/A650Gmu.c/.h`, sha `3024fdf4…`) using adb push plus on-device
  `dd` and full-region on-device SHA readback. Boot 9 stopped after about
  24.75 seconds. The earlier "cpu 7 online" interpretation was a log-reading
  artifact: msgbuf shows the kernel reached the late display/HID probe and
  logged `NativeHidInput:... start` and `[ElementContainer] Report ID: 3
  input:496 output:8 feature:8`, then never logged `creating interfaces`.
- The D-1 kernel (`7f61baad…`, Boot 3 and Boot 4) stopped at the same HID
  point. Boot 4 had all CPUs online and still stopped there, so the
  CPU-online/SMP wall is not the root cause. The next task is host-side
  analysis of the original `IOHIDDevice::start` path in the linked kernel
  (slot 86 `0xfffffff004ad98ec`, after the ElementContainer walk and before
  `creating interfaces` at xref `0xfffffff004ade8fc`), then one fix and one
  boot variable at a time.
- Before working statically I restored the tablet's Android boot image from
  the binary-safe backup, verifying the full-region on-device readback SHA
  against the backup. The ESP still holds the SetFreq kernel. No device
  writes, flashes, or reboots were made during the static hygiene pass.
- I cleaned up the working repositories: committed and pushed the device
  repository changes plus this status; published the board changes to the
  `UniXNU` and `apfs-writer` forks; and refreshed the `mu-silicium-gts7lwifi`
  patch-set snapshot with the RAM log ring and `RamLogDumpDxe`. Working
  notes remain outside all repositories.

### Session record — USB shell on device, Boot41/Boot42, control REBOOT wiring (2026-12-17)

- The muxed GTS7 USB shell is now integrated and live on the tablet. The
  kernel side (`QcomUsbShell.c`, `Gts7UsbFrame.c`) creates `/dev/gts7usb`
  on the existing CDC ACM port; the userland daemon runs the custom
  `gts7sh` through a PTY. Boot40 confirmed the interactive shell prompt and
  auto-return; Boot41 removed automatic recovery return and ran the shell
  plus `SCREENSHOT`/`REBOOT` control socket for 3521 s (`BootLog`
  00000000263e536a, 1752 rounds, slots 1752/509, state 2), proving the
  interface persists once booted. The common launchd argv bug
  (`/dev/gts7usb` passed as the shell executable) and the first-boot
  launchd cache deferral were fixed before Boot39/40.
- Boot41 ESP image:
  `images/boot41-persistent-20261217/esp-boot41.img`, sha256
  `19766a10bf00f17c7ab4ad7ff5240877caeb98feeefbffd54a35487899e48868`.
  Boot41 boots with `gts7usb-shell=1`, `qcom-usb-ctl=1`, display and radio
  probes enabled and no `autoreset`/`reset-recovery`; it stays in XNU.
  The display is owned (`DISPLAY owned=1`) and reaches direct scanout
  preparation, but SpringBoard (pid 27) is parked waiting with no first
  frame offered, `mobileactivationd` traps on missing containers
  (`/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobileactivationd/Library/...`
  absent), and `PerfPowerServices` aborts. The SW-BRK `text_fixups` probes
  were removed before this series and no `Text page corruption` appears in
  Boot39-Boot41.
- Boot42 (ESP sha256 `656cff9805237f9e7983690fb5862a7bed3b66838a18899d55b57fd34c898756`,
  kernel sha256 `83ac8b73f6331623cb996840565d5c9a1be53db99625b0fe9e708202337fc6e0`)
  was built, flash-verified on device (sda36, full-region readback sha256),
  and booted live. It contains one variable: `package/BootWatchdogPolicy.c`
  `sheng_mobileactivation_dirs()` creates the ordered idempotent
  `MobileActivationDirs.h` mkdir list (12 paths, 0755) before launchd.
  Live Boot42 result: `/private/var/hardware/MobileActivation` exists (it was
  missing on Boot41), but
  `/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobileactivationd`
  is still missing (`cd` returns ENOENT; earlier `Data`/parent paths were
  present), and `mobileactivationd` still SIGTRAP-loops (`EXITCRASH ... sig5
  PC==LR`, e.g. pid 233). The Boot42 mkdir change did not produce the expected
  container tree; the cause is under separate investigation. I do not record
  this as fixed.
- Recovery now survives handoffs without a physical rescue key combo:
  `recovery-reboot-fix-20261217/recovery-rebootfix.img` (sda23, sha256
  `1c5a4ef22f949b532865e6313d7efa730626cdf44a35455a7d1f5850a41db2e9`)
  replaces `/system/bin/reboot` with a binary that maps no-arg/`system` to
  `sys.powerctl=reboot,userrequested`. `adb reboot system` from recovery
  enters XNU as intended; recovery adb auto-auth is enabled via
  `ro.adb.secure.recovery=0`. The data script and artifacts stay outside
  the repository in `recovery-reboot-fix-20261217/`.
- Boot41 control `REBOOT` returned `ERR state=nohook` because
  `ShengPlatformPower.c` already owns `PE_halt_restart` when `pmgr=2`.
  The control worker itself resets directly and does not need that hook.
  Repo code now gates control reset on the compiled PSCI reset capability and
  calls `boot_reset_recovery` first, falling back to `boot_reset_bootloader`.
  Boot42 also exposed a wiring gap: the handler queued REBOOT, but
  `qcom_usb_start_reboot_once()` only ran in the XNU bsd_init worker
  (`patches/xnu/t970-qcom-usb-debug-worker.patch`), which exits early because
  USB is not ACTIVE at bsd_autoconf; the actual control poll runs in
  `package/T970WifiProbe.cpp` `usbRetryThread`. On Boot42 the first REBOOT
  returned `OK state=queued` but the CPU never reset, and the next REBOOT
  returned `ERR state=busy`. Repo fix (not built/flashed as of this update):
  `qcom_usb_start_reboot_once()` is non-static in the worker patch and fixture
  copies, and `usbRetryThread` weak-imports and calls it after each
  `qcom_usb_debug_poll()`; the existing `control_reboot_requested/taken`
  atomics and `qcom_usb_reboot_state` keep it one-shot/safe and the handler
  reply is unchanged. Host `check.py` 28 checks passed after the reset-gate
  change. Boot43 (control worker wiring + dirs anomaly follow-up) kernel
  rebuild is in progress; do not treat Boot43 as deployed.
  Reports, handoff notes and host-only measurements stay outside this
  repository.

### Session record — Boot44 reset-recovery early mark (2026-12-17)

- Boot43 (ESP sha256 `22ed25e6…`) integrated the control worker wiring and the
  Boot42 mobileactivation dirs patch. Its first control `REBOOT` at 17:32
  appeared to land in XNU, while its second at 17:49 reached recovery. The
  BootLog from the recovered boot showed no early `[reset]` mark because
  `BootLog.c` gated the early mark on `autoreset` + `reset-recovery=1`, and
  Boot43's command line omitted both. Runtime `BootReset.c:do_reset()` writes
  IMEM + PMON spare but its return/text is lost when the reset succeeds.
- Boot44 decoupled the early mark from the deadline: `package/BootLog.c`
  now runs `boot_reset_probe()` + `boot_reset_mark_recovery()` when
  `reset-recovery=1` OR `autoreset` is present (no watchdog deadline unless
  `autoreset` is set), and emits a serial `BRESET` row when the USB writer is
  available. `board.toml` adds `reset-recovery=1` (no `autoreset`), keeping
  kernel args at 974 bytes / 53 args (`debug=0x8`,
  `gts7usb-shell=1`, `t970-wifi-svc=1`, `reset-recovery=1`).
- Boot44 artifacts live under
  `/mnt/nvme2/gts7lwifi-work/images/boot44-resetmark-20261217/`: raw kernel
  `1094cb7543af5a206fb55bbb84cfc71befb2e1c7fe8e35d088603744ae7ccf98`,
  processed kernel `9faafec7cd4a2a5623c9a87152d2ac83df0c030f446ede2820d905300998cb9f`,
  payload `27ad2593d40948e2dd01e6ef2a106d66625a5fc5b90d754a44187a390505f49c`,
  ESP `a4c6ac4a31f4bd46f55b24f1866eb5ecfa054cc460f98b35386bd4acdcfb69ca`.
  The ESP was written to `sda36` and verified with on-device full-region
  SHA-256 readback.
- Two fresh Boot44 runs were tested. Both BootLogs showed the early mark
  with `pon_rc=0` (trial 1 boot_id `0x264c272d`: `05660090 -> 77665502`;
  trial 2 boot_id `0x151e6f6b`: `04440092 -> 77665502`). On both boots,
  control `STATUS` succeeded and `REBOOT` returned `state=queued`; recovery
  ADB (`R52R602Z32V recovery`) appeared about 23-25 seconds later. This
  confirms deterministic reset-to-recovery from XNU debug without physical
  intervention. The runtime-reset path did not leave a captured refusal log;
  the persistent BootLog early mark is the authoritative evidence.
- The mobileactivationd dirs anomaly remains open: a fresh Boot44 boot still
  returned ENOENT for
  `/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobileactivationd`
  while `SystemGroup` and `/private/var/hardware/MobileActivation` existed.
  `mobileactivationd` still SIGTRAP-loops and SpringBoard still does not
  present a first frame; the next bring-up work is fixing that directory
  creation/UI blocker.

### Session record — Boot45 MCM UUID container dirs (2026-12-17)

- Boot44 live probe showed MCM resolves
  `systemgroup.com.apple.mobileactivationd` to the UUID container
  `83B39DBF-09DC-4D26-BADB-D4D81C169317`, which already had `Library/ucrt`
  but lacked `Library/dcrt` and `Library/internal`. The name-based path was
  absent (an unregistered duplicate likely removed by MCM/dirs_cleaner).
- Boot45 adds the five authoritative UUID paths (container root, `Library`,
  `Library/ucrt`, `Library/dcrt`, `Library/internal`) to
  `package/MobileActivationDirs.h` while preserving the 12 earlier paths
  (17 total, still ordered parent-first, mode 0755). BootWatchdogPolicy now
  records per-index mkdir/copyout errno in
  `sheng_mobileactivation_dir_errno[]` / `sheng_mobileactivation_dir_first_fail`
  and prints `sheng madir[%u]=%d` plus a summary line; behaviour on errors is
  unchanged. Host test checks 17 entries, order and parents
  (`PASS mobileactivation dirs (17 entries)`).
- Boot45 artifacts live under
  `/mnt/nvme2/gts7lwifi-work/images/boot45-uuid-dirs-20261217/`: raw kernel
  `72f47c473d2d533f1ecb4ce53ebbb40a97d7964d34853b186ef7753b19b72215`,
  processed kernel `295a82451cc7a3058627cb7a1306f1f8ca444adeb40008873781f81a21041d24`,
  payload `d166140f40253796735001ca63afb51d33c13f81d084ab08a655eff3b3bfe595`,
  ESP `1939d3f60f74164a3e5ce584abe52586ba7c71fb079059c3671d9831ffb9a633`.
  The ESP was written to `sda36` and verified with on-device full-region
  SHA-256 readback (`VERIFY_OK`).
- Boot45 fresh XNU boot: live USB shell probes confirmed
  `.../83B39DBF-.../Library/dcrt` and `Library/internal` now resolve
  (`cd && pwd` succeeds); `/private/var/hardware/MobileActivation` still
  exists; the unregistered name-based path remains ENOENT. However
  `mobileactivationd` still repeats the identical SIGTRAP sig5 crash
  (`PC==LR`, `Ef2000001`, constant `pc-bt1` delta `0x198704`, e2loc bt2
  `0x1b69da228`; BootLog boot_id `0x25676b0f`, uptime 92s), and SpringBoard
  still produces no frames. Creating the UUID dirs is therefore necessary
  but not sufficient; the next single-variable target is activation
  migration/data_ark state (see tzfix17 migration error 354 notes).
- Boot45 runtime control `REBOOT` at 18:36:28 returned `queued`
  (`session=4c46fee59868c71b`); recovery ADB returned at 18:37:02 (~34s).
  BootLog `[reset]` line again showed `mark: 04608090 -> 77665502 rc=0 |
  pon: ... spare 00 -> 02 want 02 rc=0 ok pon_rc=0`, confirming the early
  reset-recovery mark survives the Boot45 rebuild.
- On-device live shell debugging is now an explicit working rule (handoff):
  use the XNU USB `gts7sh` shell for crash-log/path/service probes alongside
  serial and BootLog.

### Session record — Boot46 failure and host script consolidation (2026-12-17)

- I kept the verified pre-Boot46 Data backup at
  `/mnt/vaultSECDISK/gts7lwifi-boot46-pre-data-20261217/data-pre-boot46.img`
  (24,977,080,320 bytes, SHA-256 `7554b82f…0340ccb0`).  A full
  ContainerBuilder rebuild (`data-boot46-mad.img`, 12791 entries, SHA-256
  `a0e6c7f2…2dbfad8`) passed the on-device full-region readback but hung XNU
  early: the USB serial log stopped after 50 bytes and never reached a shell.
  The rebuild had dropped other Data volumes/snapshots, sockets and xattrs, so
  full Data rebuilds are now banned.
- I restored the backup and verified the on-device Data SHA-256 again
  (`7554b82f…0340ccb0`).  Boot47 with that restored Data booted to the USB
  shell and confirmed `/private/var/mobile/Library/mad` is still absent; I then
  restored the four runtime-changed chunks and re-verified the full backup
  hash.
- Extracted `mobileactivationd` logs show the actual migration gate:
  `Upgrade from  () to 21H461 (17.7.11) detected` followed by sydro keychain /
  certificate copy error 5.  The next single variable is a minimal six-block
  in-place APFS patch adding `mobile/Library/mad/data_ark.plist` with matching
  `BuildVersion=21H461` and `ProductVersion=17.7.11` (no full image rewrite).
- I moved the verified host methods into `scripts/host/`:
  `build_xnu_payload.sh`, `build_xnu_esp.py`, `deploy_esp.sh`,
  `deploy_data_chunks.sh`, `backup_data_chunks.sh`, `xnu_session_ctl.py`, and
  `README.md`.  They keep runtime logs/sockets outside the repo, require
  recovery for every write, refuse `sda35`, and finish every write with an
  on-device full-region SHA-256 check.
- Added `apply_block_delta.sh`, `boot_cycle.py`, and `xnu_logs.py` (with tests
  in `test_xnu_logs.py`) to `scripts/host/`.  They automate block-delta deploys
  with on-device SHA verification, recovery → XNU → shell/control health
  cycles, and BootLog/session log archiving and parsing.

### Session record — Boot48 in-place mad/data_ark patch (2026-12-17)

- I audited the six-block in-place APFS patch and fixed three findings before
  deployment: `data_ark.plist` uses decmpfs type 1 (uncompressed, 93-byte
  payload) rather than unverified inline zlib; inode lookup keys use the
  type-shifted `<Q` key; and the new drecs reuse a nonzero catalog timestamp.
  A follow-up audit returned GO.
- The patch tool in `apfs-writer` generated `boot48-mad-delta-v2` (six 4 KiB
  blocks plus `manifest.tsv`) against the verified pre-Boot46 backup, with
  expected patched Data SHA-256
  `32820cbeffc9307adb8657c4ad2893247f6402c3e067e8e52c703ab7a6301a36`.
- `apply_block_delta.sh` wrote the six blocks, verified each block, and matched
  the on-device full-region readback (`DELTA_VERIFY_OK`).  `boot_cycle.py`
  rebooted to XNU, confirmed the USB shell prompt `gts7sh:/#`, passed the FIFO
  smoke command, and got control `HELLO`/`STATUS` OK.
- Live shell probes on Boot48 confirmed `/private/var/mobile/Library/mad`
  exists now, but
  `/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobileactivationd`
  and its `Library/ucrt` remain ENOENT.  `mobileactivationd` still loops the
  same SIGTRAP sig5 crash (`PC==LR`, `Ef2000001`), PerfPowerServices sig6
  loops, and SpringBoard still presents no frame.  Creating mad/data_ark is
  necessary but not sufficient; the open blocker is the SystemGroup container
  path/activation state.
- Control `REBOOT` returned recovery ADB in ~18 s; `xnu_logs.py collect`
  archived logs and BootLog boot_id `0x256c65b7` (uptime 88 s, 45/509 slots,
  reset mark PON ok) under `runs/boot48-mad-20261217/`.

### Session record — original boot image restored (2026-12-18)

- At the user's request I restored the original LineageOS boot image from the
  4TB backup (`gts7lwifi-fullbackup-20261214/partitions/boot.img`, SHA-256
  `a226edf7b38b7b95959d25b53d7c9372c48110cb3084cb46b60bea009c2e1ad9`) to
  `/dev/block/sda22`.  The on-device 68 MiB readback matched that SHA-256.
- The tablet was rebooted to system from recovery.  It did not enumerate over
  USB on the host within the following ~80 seconds; sda36 XNU ESP and sda37
  Boot48 patched Data were left unchanged.
