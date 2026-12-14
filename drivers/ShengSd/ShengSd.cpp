// SPDX-License-Identifier: BSD-2-Clause-Patent
// ShengSd.cpp - SM8250 SDCC2 microSD probe driver (probe-only v1, port of OdinSd's SM8750 driver).
//
// v1 only identifies the card and keeps the card log at the end (blocks-8192). It publishes no block device and
// no windows, touches neither the UFS root nor any GPT area, and never writes outside the boot-log window.
#include <libkern/c++/OSObject.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IORegistryEntry.h>
#include <string.h>

#include "SdHost.h"
#include "ShengSd.h"

OSDefineMetaClassAndStructors (ShengSd, IOService)

IOService *ShengSd::probe (IOService *provider, SInt32 *score)
{
  native_sd_probe_calls++;
  if (!provider || !score) return nullptr;
  const void *compatible = provider->getProperty ("compatible");
  if (!compatible) return nullptr;
  const char *text = static_cast<const char *> (compatible);
  size_t length = strlen (text);
  bool match = false;
  for (size_t offset = 0; offset + 17 <= length; offset++) {
    if (!memcmp (text + offset, "qcom,sm8250-sdhci", 17) ||
        !memcmp (text + offset, "qcom,sdhci-msm-v5", 17)) { match = true; break; }
  }
  if (!match) return nullptr;
  *score = 1000;
  return this;
}

bool ShengSd::start (IOService *provider)
{
  if (!provider) return false;
  if (getProperty ("native-sd-off")) {
    sdLogf ("INIT: disabled by native-sd-off");
    return false;
  }
  OSDynamicCast (IOPlatformDevice, provider);

  // Map the controller and the SDCC2 GCC window.
  const OSData *reg = OSDynamicCast (OSData, provider->getProperty ("reg"));
  if (!reg || reg->getLength () < 0x100) { sdLogf ("INIT: no reg"); return false; }
  const uint32_t *cells = static_cast<const uint32_t *> (reg->getBytesNoCopy ());
  if (!cells) return false;
  gSd.base = 0x8804000ULL;
  // reg cells are <addr_hi addr_lo size_hi size_lo>; trust the DTS, but keep the Odin check.
  {
    uint64_t addr = (static_cast<uint64_t> (cells[0]) << 32) | cells[1];
    if (addr) gSd.base = addr;
  }
  // GCC phys: the DTS reg <0 0x8804000 ...> gives the controller only. The SM8250 GCC block is at
  // 0x00140000 (DT gcc node, gcc-sm8250.c offsets are relative to it): SDCC2 RCGR at +0x1400c.
  gSd.gcc = 0x00140000ULL;
  gSd.lock = IOLockAlloc ();
  if (!gSd.lock) return false;
  gSd.mapped = true;
  sdLogf ("INIT: ShengSd probe start");

  bool ok = sdCardInit ();
  if (ok) sdLogf ("IDENT: blocks=%llu clock=%u Hz", gSd.blocks, gSd.clockHz);
  else sdLogf ("INIT: card init failed: %s", gSd.reason);

  if (ok && gSd.blocks > SD_LOG_RESERVED + SD_LOG_SECTORS) {
    gLogFirstLba = gSd.blocks - SD_LOG_RESERVED;
    gSdWriteWindow[0].first = gLogFirstLba;
    gSdWriteWindow[0].end = gLogFirstLba + 64;
    gLogCardReady = true;
    sdLogAdoptPrevious ();
    sdFlushLog ();
    // One readback of LBA 1 for the log only (probe evidence, no publication).
    static uint8_t scratch[512];
    if (sdReadBlocks (1, 1, scratch)) {
      sdLogf ("PROBE: LBA1 %.8s", reinterpret_cast<const char *> (scratch));
    }
  }
  (void)ok;
  return IOService::start (provider);
}

void ShengSd::stop (IOService *provider)
{
  IOService::stop (provider);
}

bool ShengSd::terminate (IOOptionBits options)
{
  return IOService::terminate (options);
}

void ShengSd::free ()
{
  IOService::free ();
}
