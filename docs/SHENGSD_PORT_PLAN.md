# ShengSd port plan — Odin3 OdinSd → SM8250 (gts7xlwifi)

I port the Odin3 (SM8750) microSD driver to our SM8250 board. Source: `/tmp/opencode/upstream-check/odin3/drivers/OdinSd/` (OdinSd.cpp 652L, SdHost.h 1423L, GccSdcc.h, SdhciRegs.h 172L). I keep the transport, replace the platform layer and the root publication. **v1 is probe-only**: identify the card, type the diag log, write the boot log to the card's reserved area, publish nothing. The UFS root path stays untouched on the first boot that tries this.

## 1. What changes, what stays

Keep verbatim (only guard renames `ODIN_SD_*` → `SHENG_SD_*`, log prefix `OdinSd:` → `ShengSd:`):

- `SdhciRegs.h` — SDHCI v5 core register offsets. The SM8250 host is the same core version (`qcom,sdhci-msm-v5`), MMIO at `0x08804000`, size `0x100`.
- The host transport in `SdHost.h`: command engine, FIFO PIO, card identification (CMD0/8/ACMD41/2/3/9/7/16, ACMD6 4-bit), high-speed switch (CMD6 + GPT-header readback verify), PWRCTL handshake (`sdMsmPowerService`), `sdHostSetup` adopt/full-reset ladder, 32 KiB diag ring + card boot log (`XNSDLOG1`, last 8192 sectors).

Drop for v1:

- ADMA/DMA path (`sdDma*`, `sdProgramAdma`, `gSdDmaRequest`). PIO only; Odin runs PIO by default anyway (`odin-sd-dma=1` is opt-in there). `sdReadBlocks` chunk limit fixed at 512.
- UHS stage (`sdUhs*`, `sdVoltageSwitch`, `sdSetBusMode`, rail hook `gSdSignalHook`/`Rpmh.h`). Stays at 3.3 V, SDR12/SDR25. GNDIO/CAMIODEN rails of our board are unverified; I do not touch them.
- `OdinRuns.h` (UEFILog), `StackFold.h` (`sdStackMark` → no-op macro), BootProgress stage hook (`sdStageHook` → stub), `SdStore` Data store + `native_ufs_store_*` ABI (name collision with ShengUfs), write fence window `[1]` (window `[0]` = boot log only).
- Root publication: `OdinSdWindow`, `configureVerification`, `readVerified`, `doAsyncReadWrite`, GPT window scan for OS/SystemOS. These collide with ShengUfs by design (it owns `NativeUfs`, `native_ufs_block_reads`, `native_ufs_block_authenticates`).

Collision rules I follow: class name `ShengSd` (never `NativeUfs`), counters `native_sd_*` only (never `native_ufs_*`), no `native_ufs_block_authenticates` definition, no Data-store symbols. If a later version publishes SD windows, it extends ShengUfs's symbols rather than redefining them.

## 2. SM8250 GCC differences (the only hardware delta)

Source: Linux `drivers/clk/qcom/gcc-sm8250.c` (torvalds/linux, fetched 2026-12-14). GCC base `0x00100000`, SDCC2 window `+0x14000` size `0x1000` — same window Odin uses. Inside the window:

| Register | Odin (SM8750) | SM8250 | Evidence |
|---|---|---|---|
| BCR | `0x0000` | `0x0000` | `GCC_SDCC2_BCR = {0x14000}` |
| APPS enable (branch) | `0x0004` bit0 | `0x0004` bit0 | `gcc_sdcc2_apps_clk` enable_reg `0x14004` halt `0x14004` |
| AHB enable | `0x0014` bit0 | `0x0008` bit0 | `gcc_sdcc2_ahb_clk` enable_reg `0x14008` halt `0x14008` |
| RCG cmd | `0x001C` | `0x000C` | `gcc_sdcc2_apps_clk_src.cmd_rcgr = 0x1400c` |
| RCG cfg | `0x0020` | `0x0010` | cmd+4 |
| RCG M / N / D | `0x0024/28/2C` | `0x0014/18/1C` | cmd+8/+12/+16 |

Parent select encoding differs too. SM8750 uses `gcc_parent_map`: BI_TCXO=0, GPLL0_OUT_EVEN=6. SM8250 `gcc_parent_map_4`: BI_TCXO=0, GPLL0_OUT_MAIN=1, GPLL9_OUT_MAIN=2, GPLL4_OUT_MAIN=5, GPLL0_OUT_EVEN=**6**. GPLL0_OUT_EVEN stays 6, so 25/50/100 MHz plan `cfg` values survive unchanged. What changes is inside `gccEnableSdcc2` and the offsets above, plus the frequency table:

SM8250 `ftbl_gcc_sdcc2_apps_clk_src`:
`400000 P_BI_TCXO pre_div 12 m 1 n 4` · `19200000 P_BI_TCXO 1 0 0` · `25000000 P_GPLL0_OUT_EVEN 12 0 0` · `50000000 P_GPLL0_OUT_EVEN 6 0 0` · `100000000 P_GPLL0_OUT_MAIN 6 0 0` · `202000000 P_GPLL9_OUT_MAIN 4 0 0`.

So the three plans I use map 1:1 (400 kHz: div field 23 = pre_div 12 − 1, dual-edge, M/N/D 1/4/4; 25 MHz: 23|6<<8; 50 MHz: 11|6<<8). 100 MHz would need sel=1 on SM8250 — I drop that plan in v1 (never reached without UHS anyway). Units: Linux `pre_div` is the real divisor; the register field is `pre_div − 1` (Odin's 400 k entry: field 23 for pre_div 12). `clk_rcg2` writes M/N/D as `(m & 0xFF)`, `(~(n−m)) & 0xFF`, `(~d) & 0xFF` — same as Odin's `gccProgramSdcc2`.

One SM8250-specific duty Odin does not have: the 202 MHz row needs GPLL9, and U-Boot enables it via APCS vote (`0x52018` bit 9, status `0x1c000` bit 31). I never program 202/100 MHz in v1, so nothing to enable. `clk_rcg2_floor_ops` floors the requested rate to the table; my plans are exact table entries.

## 3. Enrollment (how the class gets instantiated)

ShengUfs works through two personalities in `UniXNU/patches/xnu/native-aes-personality.patch` (`KernelConfigTables.cpp`): `NativeUfs`/`IOPlatformDevice` score 1000 and `NativeUfs`/`IOMatchCategory=NativeUfsRoot`/`IOPlatformExpertDevice` score 500. The root personality makes `probe()` match the platform expert device, so `start()` runs hardware probing *before* AMFI starts — that ordering is load-bearing for our root boot.

I follow the same shape with a new, separate personality:

```
IOClass        = ShengSd
IOMatchCategory= ShengSdRoot
IOProviderClass= IOPlatformExpertDevice
IOProbeScore   = 490
```

Score 490 < 500 on purpose: ShengUfs root probing (and its UFS clock/GDSC work) runs first; the SD host is independent hardware, but there is no reason to race it. `probe()` returns `this` with score 490 when the provider is the platform expert device; for any other provider it checks the `compatible` property for `qcom,sm8250-sdhci` / `qcom,sdhci-msm-v5` (length ≥ 17 substring scan, same as Odin/ShengUfs) and scores 1000. The DTS node is created in our board DTS (`&soc`/root level, since the embedded `sm8250.dtsi` has no `sdhc` node — verified by grep, empty), so the compatible-match path exists, but the root personality is the one that will actually fire first.

I register it as `CONFIG_XNU_SHENG_SD=y` in `gts7lwifi_defconfig`, gated patch `patches/xnu/t970-sheng-sd-personality.patch` in repo A (copied from the UniXNU patch shape), plus the archive wired like ShengUfs:

- `board.toml`: add `component:ShengSd` is **not** used; instead a script archive `build-sheng-sd.py --object build/sheng-sd/ShengSd.o --archive libShengSd.a` after the ShengUfs storage-bindings line, then `build-storage-bindings.py --object build/sheng-sd/ShengSd.o --archive libShengSd2.a --provided-by build/sheng-ufs/bindings.json`. The `--provided-by` is required: every `IOBlockStorageDevice`/`IOMedia`/`IOStorage` symbol my object references is already defined by ShengUfs's bindings; without sharing, the second `.set` table duplicates them.
- `feeds.toml`: add `[[source]] name="ShengSd" kind="driver" local="drivers/ShengSd"` (documentation parity with ShengUfs; the build does not need a component spec because I use the script pattern).
- `drivers/ShengSd/Info.plist`: `CFBundleIdentifier org.blu-sharky.ShengSd`, `IOClass ShengSd`, `IOProviderClass IOPlatformExpertDevice`, probe score 490. Distinct class name — no collision with `NativeUfs`.

Boot arg: `sheng-sd-off=1` disables before identification (checked after mapping, Odin pattern), `sheng-sd-mode` is **not** added (no UHS modes in v1). The kernel command line is at the 1000-byte limit (board.toml note), so I add **no** new boot arg by default; `sheng-sd-off` is only parsed if someone passes it.

## 4. v1 start() flow (probe-only)

1. `probe()`: counter `native_sd_probe_calls++`; root personality or `qcom,sm8250-sdhci` match.
2. `start()`: allocate `gSd.lock`; map SDHCI window (`0x08804000`, `0x1000`) and GCC window (`0x100000+0x14000`, `0x1000`) with `kIOMapInhibitCache`. If `sheng-sd-off` → log, register nothing, return true (the mapping is harmless and logs stay out).
3. `IOLockLock(gSd.lock)` → `sdCardInit()` (adopt path, full-reset fallback) → set boot-log write window `[0] = {blocks−8192, +64}` → `sdLogAdoptPrevious()` → log `INIT` line with card geometry.
4. `IOLockUnlock(gSd.lock)` **before** `IOService::start(provider)` — Odin's comment is load-bearing: registering lets storage probe re-enter through the lock. v1 publishes no windows, but I keep the ordering so v2 does not inherit a deadlock.
5. Flush boot log at `sdFlushLog()` (writes only inside window `[0]`; the fence refuses everything else and counts `gSd.writesRefused`).

Success criterion on device: `ShengSd: INIT: SDHC ... sectors ...` in the kernel log plus a readable `XNSDLOG1` block 8192 sectors from the card end, with the UFS root boot completely unaffected.

## 5. Files

New: `drivers/ShengSd/SdhciRegs.h`, `drivers/ShengSd/GccSdcc.h` (SM8250 offsets from §2), `drivers/ShengSd/SdHost.h` (transport minus DMA/UHS/OdinRuns/StackFold/BootProgress), `drivers/ShengSd/ShengSd.cpp` (class + probe/start, no window publication), `drivers/ShengSd/Info.plist`, `scripts/build-sheng-sd.py`, `patches/xnu/t970-sheng-sd-personality.patch`, DTS `sdhc@8804000` node in `dts/gts7lwifi.dts`.
Edited: `board.toml` (archive lines), `configs/gts7lwifi_defconfig` (`CONFIG_XNU_SHENG_SD=y`), `feeds.toml` (source entry).
Not touched: ShengUfs, VerifiedRoot, root policies, UFS Data container, boot args.

Interrupt wiring: v1 polls (no IRQ handler), exactly like Odin. The DTS node carries `interrupts` for completeness but nothing registers it; adding an IRQ later is a separate step.

## 6. Build order after the plan

Write the driver files → wire board.toml/defconfig/DTS/patch → build with the UniXNU tree (`UNIXNU_UEFI=/mnt/nvme2/gts7lwifi-work/mu-silicium PYTHONPATH=scripts python3 -c "from unixnu import cli; cli.main()"`) → fix compile errors in the new driver only → deploy probe-only build → read boot log. If `sdCardInit` fails on hardware, the diag ring + `XNSDLOG1` tell me which stage (GCC branch, CMD0, ACMD41, CSD) broke before I guess.

Open objectives carried forward: Probe-4 Q1/Q2 + tzfix14 deploy; full-automation; boot-arg rename; diag sonu sda22 stock geri yükleme.
