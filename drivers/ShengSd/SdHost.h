// SPDX-License-Identifier: BSD-2-Clause-Patent
// SdHost.h - SDHCI v5 / Qualcomm SDCC2 host side of ShengSd (SM8250 port): boot log, controller access, SD
// card identification and PIO transfers. v1 is probe-only: no ADMA, no UHS voltage switch, no GPT window publication.
#ifndef SHENG_SD_HOST_H
#define SHENG_SD_HOST_H

#include "GccSdcc.h"
#ifndef XNU_SD_STANDALONE_TEST
#include <IOKit/IOService.h>
#include <libkern/c++/OSObject.h>
#include <kern/clock.h>
#include <mach/mach_types.h>
#endif
#include "SdhciRegs.h"
// ---------------------------------------------------------------- boot log on the card

#define SD_LOG_BYTES       (32 * 1024)
#define SD_LOG_SECTORS     (SD_LOG_BYTES / 512)
#define SD_LOG_MAGIC       "XNSDLOG1"
#define SD_LOG_HEADER      32
#define SD_LOG_RESERVED    8192          // sectors kept clear of the backup GPT at the end of the card

static char gLog[SD_LOG_BYTES];
static size_t gLogUsed = SD_LOG_HEADER;
static uint32_t gLogSeq = 0;
static bool gLogCardReady = false;
static bool gLogBusy = false;
static uint64_t gLogFirstLba = 0;

// The last lines of the log are also kept in a small ring the boot-progress panic page prints (BootProgress.c,
// "SD DRIVER"): the card log needs the card, the page does not.
#define SD_DIAG_LINES 6
#define SD_DIAG_COLS  88
extern "C" {
char native_sd_diag[SD_DIAG_LINES][SD_DIAG_COLS];
volatile uint32_t native_sd_diag_count = 0;
volatile uint32_t native_sd_probe_calls = 0;
// Throughput accounting of the PIO transport (shown by BootProgress): bytes moved and microseconds spent inside
// sdTransfer(), so two photos of the page give a measured MiB/s instead of an estimate.
volatile uint64_t native_sd_read_bytes = 0;
volatile uint64_t native_sd_read_us = 0;
volatile uint64_t native_sd_write_bytes = 0;
volatile uint64_t native_sd_write_us = 0;
volatile uint32_t native_sd_write_refused = 0;
}  // extern "C"
// Stack margin probe dropped in the SM8250 port (sdStackMark below is a no-op).
static inline void sdStackMark (unsigned site) { (void)site; }

#ifdef XNU_SD_STANDALONE_TEST
extern "C" uint64_t odinSdTestNowUs (void);
static inline uint64_t sdNowUs (void) { return odinSdTestNowUs (); }
#else
static inline uint64_t sdNowUs (void)
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds (mach_absolute_time (), &ns);
  return ns / 1000;
}
#endif

// Write fence of the transport. The card also holds p1-p3 (ESP, OS, SystemOS); nothing may reach them from here.
// Only one range is ever writable in v1: the 32 KiB boot log. sdTransfer() refuses every other write.
struct SdWriteWindow {
  uint64_t first = 0;
  uint64_t end = 0;            // exclusive
};
static SdWriteWindow gSdWriteWindow[2];   // [0] boot log, [1] unused in v1 (probe-only)

static bool sdWriteAllowed (uint64_t lba, uint32_t count)
{
  if (!count) return false;
  for (const SdWriteWindow &window : gSdWriteWindow) {
    if (window.end > window.first && lba >= window.first && lba < window.end && count <= window.end - lba) return true;
  }
  return false;
}

// Card log only: no ring slot. Same unlocked append as before, only moved out of sdLogText.
static void sdLogAppend (const char *text, size_t length)
{
  if (gLogUsed + length + 2 >= sizeof (gLog)) return;
  memcpy (gLog + gLogUsed, text, length);
  gLogUsed += length;
  gLog[gLogUsed++] = '\n';
  gLog[gLogUsed] = 0;
}

static void sdLogText (const char *text)
{
  if (!text) return;
  size_t length = strlen (text);
  uint32_t slot = native_sd_diag_count % SD_DIAG_LINES;
  size_t keep = length < SD_DIAG_COLS - 1 ? length : SD_DIAG_COLS - 1;
  memcpy (native_sd_diag[slot], text, keep);
  native_sd_diag[slot][keep] = 0;
  native_sd_diag_count = native_sd_diag_count + 1;
  sdLogAppend (text, length);
}

struct SdState;
static bool sdFlushLog (void);

// Other drivers may append to the same card log (NativeOdinPanel does). Same buffer, same flush points.
extern "C" void native_sd_log_text (const char *text)
{
  sdLogText (text);
}

extern "C" bool native_sd_log_flush (void)
{
  return sdFlushLog ();
}

// A line for the card log that must not displace the driver's own last lines on the panic page (the six-line ring):
// BootProgress's userland snapshots (odin-userland-log) use this one. Flush with native_sd_log_flush.
extern "C" void native_sd_log_note (const char *text)
{
  if (text) sdLogAppend (text, strlen (text));
}

#ifdef XNU_SD_STANDALONE_TEST
static inline void sdStageHook (const char *) {}
#else
extern "C" void boot_progress_stage (const char *);
// Mirrors the milestone lines into the boot-progress stage history (BootProgress.c) so they survive on the photographed page.
static void sdStageHook (const char *line)
{
  if (!line) return;
  static const char *const milestones[] = { "START:", "INIT:", "GPT:", "VERIFY:", "PUBLISH:", "PROBE:", "PWRCTL:", "IDENT: OCR", "IDENT: CSD", "IDENT: status", "RAIL:", "UHS:", "CLOCK:" };
  for (const char *m : milestones) {
    if (!strncmp (line, m, strlen (m))) {
      char text[80];
      snprintf (text, sizeof (text), "ShengSd %.68s", line);
      boot_progress_stage (text);
      return;
    }
  }
}
#endif

static void sdLogf (const char *format, ...) __attribute__ ((format (printf, 1, 2)));

static void sdLogf (const char *format, ...)
{
  char line[256];
  va_list arguments;
  va_start (arguments, format);
  vsnprintf (line, sizeof (line), format, arguments);
  va_end (arguments);
  sdLogText (line);
  IOLog ("ShengSd: %s\n", line);
  sdStageHook (line);
}

// ---------------------------------------------------------------- controller state

struct SdState {
  volatile uintptr_t base = 0;
  volatile uintptr_t gcc = 0;
  IOLock *lock = nullptr;
  bool mapped = false;
  bool identified = false;
  bool highCapacity = false;
  bool fourBit = false;
  bool started = false;
  uint32_t rca = 0;
  uint32_t ocr = 0;
  uint32_t csd[4] = {};
  uint64_t blocks = 0;
  uint32_t clockHz = 0;
  uint32_t lastStatus = 0;
  uint32_t cmdErrors = 0;
  uint32_t dataErrors = 0;
  uint32_t timeouts = 0;
  uint32_t writesRefused = 0;
  char reason[96] = {};
};

static SdState gSd;

// v1: 3.3 V signalling only. No UHS voltage switch, no ADMA (PIO only).
#ifdef XNU_SD_STANDALONE_TEST
extern "C" uint32_t odinSdTestRead (unsigned offset, unsigned width);
extern "C" void odinSdTestWrite (unsigned offset, unsigned width, uint32_t value);
static inline uint8_t sd8 (unsigned offset) { return static_cast<uint8_t> (odinSdTestRead (offset, 1)); }
static inline uint16_t sd16 (unsigned offset) { return static_cast<uint16_t> (odinSdTestRead (offset, 2)); }
static inline uint32_t sd32 (unsigned offset) { return odinSdTestRead (offset, 4); }
static inline void sdWrite8 (unsigned offset, uint8_t value) { odinSdTestWrite (offset, 1, value); }
static inline void sdWrite16 (unsigned offset, uint16_t value) { odinSdTestWrite (offset, 2, value); }
static inline void sdWrite32 (unsigned offset, uint32_t value) { odinSdTestWrite (offset, 4, value); }
#else
static inline uint8_t sd8 (unsigned offset)
{
  return *reinterpret_cast<volatile uint8_t *> (gSd.base + offset);
}

static inline uint16_t sd16 (unsigned offset)
{
  return *reinterpret_cast<volatile uint16_t *> (gSd.base + offset);
}

static inline uint32_t sd32 (unsigned offset)
{
  return *reinterpret_cast<volatile uint32_t *> (gSd.base + offset);
}

static inline void sdWrite8 (unsigned offset, uint8_t value)
{
  *reinterpret_cast<volatile uint8_t *> (gSd.base + offset) = value;
  __asm__ volatile ("dsb sy" ::: "memory");
}

static inline void sdWrite16 (unsigned offset, uint16_t value)
{
  *reinterpret_cast<volatile uint16_t *> (gSd.base + offset) = value;
  __asm__ volatile ("dsb sy" ::: "memory");
}

static inline void sdWrite32 (unsigned offset, uint32_t value)
{
  *reinterpret_cast<volatile uint32_t *> (gSd.base + offset) = value;
  __asm__ volatile ("dsb sy" ::: "memory");
}
#endif

// Polls the combined interrupt status (normal in the low half, error in the high half).
static uint32_t sdWaitInterrupt (uint32_t wanted, uint32_t timeoutMs, const char *step)
{
  for (uint32_t elapsed = 0; elapsed <= timeoutMs; ++elapsed) {
    uint32_t status = sd32 (SDHCI_INT_STATUS);
    gSd.lastStatus = status;
    if (status & SDHCI_INT_ERROR) {
      gSd.cmdErrors += (status & SDHCI_INT_CMD_ERRORS) ? 1 : 0;
      gSd.dataErrors += (status & SDHCI_INT_DATA_ERRORS) ? 1 : 0;
      sdLogf ("%s: error status 0x%08x", step, status);
      return status;
    }
    if (status & wanted) return status;
    IODelay (1000);
  }
  gSd.timeouts++;
  sdLogf ("%s: timeout after %u ms (status 0x%08x)", step, timeoutMs, sd32 (SDHCI_INT_STATUS));
  return sd32 (SDHCI_INT_STATUS);
}

static bool sdSoftReset (uint8_t bits, const char *step)
{
  sdWrite8 (SDHCI_SOFTWARE_RESET, bits);
  for (unsigned spin = 0; spin < 1000; ++spin) {
    if (!(sd8 (SDHCI_SOFTWARE_RESET) & bits)) return true;
    IODelay (100);
  }
  sdLogf ("%s: reset bits 0x%x never cleared", step, bits);
  return false;
}

static void sdClearInterrupts (void)
{
  sdWrite32 (SDHCI_INT_STATUS, 0xFFFFFFFF);
}

// Programmes the SDCC2 root generator and then the core's own clock gate. `plan` carries the encoded
// frequency selection; the caller logs the readback so a mismatch is visible in the boot log.
static bool sdSetClock (const SdccClockPlan &plan)
{
  sdWrite16 (SDHCI_CLOCK_CONTROL, 0);
  IODelay (1000);
  uint32_t cfg = gccProgramSdcc2 (gSd.gcc, plan);
  if ((cfg & (GCC_CFG_SRC_DIV_MASK | (0x7U << GCC_CFG_SRC_SEL_SHIFT) | GCC_CFG_MODE_MASK)) !=
      (plan.cfg & (GCC_CFG_SRC_DIV_MASK | (0x7U << GCC_CFG_SRC_SEL_SHIFT) | GCC_CFG_MODE_MASK))) {
    sdLogf ("clock %u Hz: GCC cfg read back 0x%08x, wanted 0x%08x", plan.hz, cfg, plan.cfg);
  }
  sdWrite16 (SDHCI_CLOCK_CONTROL, SDHCI_CLOCK_INT_EN);
  for (unsigned spin = 0; spin < 1000; ++spin) {
    if (sd16 (SDHCI_CLOCK_CONTROL) & SDHCI_CLOCK_INT_STABLE) break;
    IODelay (100);
  }
  if (!(sd16 (SDHCI_CLOCK_CONTROL) & SDHCI_CLOCK_INT_STABLE)) {
    sdLogf ("clock %u Hz: internal clock never stabilised (0x%04x)", plan.hz, sd16 (SDHCI_CLOCK_CONTROL));
    return false;
  }
  sdWrite16 (SDHCI_CLOCK_CONTROL, SDHCI_CLOCK_INT_EN | SDHCI_CLOCK_INT_STABLE | SDHCI_CLOCK_CARD_EN);
  gSd.clockHz = plan.hz;
  return true;
}

// One command. `response` receives the four SDHCI response words, most significant first (as mmc's
// cmd->response[] orders a 136-bit answer). Returns the combined interrupt status, with bit 0 set when
// the command completed without error.
static uint32_t sdCommand (uint8_t index, uint32_t argument, uint8_t responseType, bool crcCheck,
                           bool indexCheck, bool dataPresent, uint32_t timeoutMs, uint32_t response[4])
{
  sdStackMark (10);
  if (response) for (unsigned i = 0; i < 4; ++i) response[i] = 0;
  for (unsigned spin = 0; spin < 1000; ++spin) {
    if (!(sd32 (SDHCI_PRESENT_STATE) & (SDHCI_CMD_INHIBIT | SDHCI_DATA_INHIBIT))) break;
    IODelay (100);
  }
  sdClearInterrupts ();
  // sdhci_set_transfer_mode: a command without data must not inherit multi-block / auto-CMD12 bits of the previous transfer.
  if (!dataPresent) sdWrite16 (SDHCI_TRANSFER_MODE, 0);
  sdWrite32 (SDHCI_ARGUMENT, argument);
  uint16_t flags = responseType;
  if (crcCheck) flags |= SDHCI_CMD_CRC;
  if (indexCheck) flags |= SDHCI_CMD_INDEX;
  if (dataPresent) flags |= SDHCI_CMD_DATA;
  sdWrite16 (SDHCI_COMMAND, static_cast<uint16_t> ((index << 8) | flags));
  uint32_t status = sdWaitInterrupt (SDHCI_INT_RESPONSE, timeoutMs, "command");
  // A software deadline need not latch a hardware timeout bit. Never turn a
  // zero status into successful command completion (especially for writes).
  if (!(status & SDHCI_INT_RESPONSE)) status |= SDHCI_INT_ERROR | SDHCI_INT_TIMEOUT;
  if (responseType == SDHCI_CMD_RESP_SHORT_BUSY && (status & SDHCI_INT_RESPONSE) && !(status & SDHCI_INT_ERROR)) {
    // R1b: the card holds DAT0 low while busy; the host reports it as transfer complete.
    uint32_t busy = sdWaitInterrupt (SDHCI_INT_DATA_END, timeoutMs, "busy");
    status |= busy;
    if (!(busy & SDHCI_INT_DATA_END)) status |= SDHCI_INT_ERROR | SDHCI_INT_TIMEOUT;
  }
  if (response && !(status & (SDHCI_INT_ERROR | SDHCI_INT_TIMEOUT))) {
    if (responseType == SDHCI_CMD_RESP_LONG) {
      response[0] = sd32 (SDHCI_RESPONSE + 12);
      response[1] = sd32 (SDHCI_RESPONSE + 8);
      response[2] = sd32 (SDHCI_RESPONSE + 4);
      response[3] = sd32 (SDHCI_RESPONSE + 0);
      // The controller strips the CRC byte of a 136-bit response, so the register image is the answer shifted right by
      // eight bits. sdhci_read_rsp_136 (sdhci.c:1786-1791) shifts it back; without this every CSD field is read one byte off.
      for (unsigned i = 0; i < 4; ++i) {
        response[i] <<= 8;
        if (i != 3) response[i] |= response[i + 1] >> 24;
      }
    } else if (responseType != SDHCI_CMD_RESP_NONE) {
      response[3] = sd32 (SDHCI_RESPONSE);
    }
  }
  if (status & SDHCI_INT_ERROR) {
    sdClearInterrupts ();
    sdSoftReset (SDHCI_RESET_CMD, "command reset");
  }
  return status;
}

static inline uint8_t responseByte (const uint32_t response[4], unsigned at)
{
  return static_cast<uint8_t> ((response[at / 4] >> (8 * (3 - (at % 4)))) & 0xFF);
}

static void fifoRead (uint8_t *out, unsigned words)
{
  for (unsigned word = 0; word < words; ++word) {
    uint32_t value = sd32 (SDHCI_BUFFER);
    out[word * 4 + 0] = static_cast<uint8_t> (value);
    out[word * 4 + 1] = static_cast<uint8_t> (value >> 8);
    out[word * 4 + 2] = static_cast<uint8_t> (value >> 16);
    out[word * 4 + 3] = static_cast<uint8_t> (value >> 24);
  }
}

static void fifoWrite (const uint8_t *in, unsigned words)
{
  for (unsigned word = 0; word < words; ++word) {
    uint32_t value = static_cast<uint32_t> (in[word * 4 + 0]) |
                     (static_cast<uint32_t> (in[word * 4 + 1]) << 8) |
                     (static_cast<uint32_t> (in[word * 4 + 2]) << 16) |
                     (static_cast<uint32_t> (in[word * 4 + 3]) << 24);
    sdWrite32 (SDHCI_BUFFER, value);
  }
}

static uint32_t cardAddress (uint64_t lba)
{
  return gSd.highCapacity ? static_cast<uint32_t> (lba) : static_cast<uint32_t> (lba * 512);
}

// Waits for `wanted` in the latched interrupt status (it only latches because SDHCI_INT_ENABLE is written). Spins
// briefly and then polls every 10 us: a 512-byte block needs ~40 us at 25 MHz and ~10 ms at 400 kHz.
static uint32_t sdWaitBits (uint32_t wanted, uint32_t timeoutMs, const char *step)
{
  sdStackMark (11);
  for (uint32_t spin = 0; spin < timeoutMs * 100 + 64; ++spin) {
    uint32_t status = sd32 (SDHCI_INT_STATUS);
    gSd.lastStatus = status;
    if (status & SDHCI_INT_ERROR) {
      gSd.cmdErrors += (status & SDHCI_INT_CMD_ERRORS) ? 1 : 0;
      gSd.dataErrors += (status & SDHCI_INT_DATA_ERRORS) ? 1 : 0;
      sdLogf ("%s: error status 0x%08x", step, status);
      return status;
    }
    if (status & wanted) return status;
    if (spin >= 64) IODelay (10);
  }
  gSd.timeouts++;
  sdLogf ("%s: timeout (status 0x%08x, present 0x%08x)", step, sd32 (SDHCI_INT_STATUS), sd32 (SDHCI_PRESENT_STATE));
  return sd32 (SDHCI_INT_STATUS);
}

// Waits for a buffer-ready bit of PRESENT_STATE. Unlike the interrupt status, these bits are
// self-clearing: buffer-read-enable drops as the FIFO is drained and rises again with the next block,
// which is what a polling PIO loop needs. Any error interrupt ends the wait.

static void sdAbortData (const char *step)
{
  sdLogf ("%s: aborting the data transfer", step);
  sdSoftReset (SDHCI_RESET_DATA, "data reset");
  sdCommand (12, 0, SDHCI_CMD_RESP_SHORT_BUSY, true, true, false, 500, nullptr);
  sdClearInterrupts ();
}

static bool sdTransferCommand (bool read, uint64_t lba, uint32_t count, uint8_t *data, bool *usedDma);

// PIO transfer of `count` 512-byte blocks. `read` selects CMD18/CMD17 or CMD25/CMD24. Writes pass the write fence.
static bool sdTransfer (bool read, uint64_t lba, uint32_t count, uint8_t *data)
{
  sdStackMark (4);
  if (!count || count > 0xFFFF) return false;
  if (!data || lba >= gSd.blocks || count > gSd.blocks - lba ||
      lba > UINT32_MAX || count - 1 > UINT32_MAX - lba) return false;
  if (!read && !sdWriteAllowed (lba, count)) {
    gSd.writesRefused++;
    native_sd_write_refused = gSd.writesRefused;
    sdLogf ("WRITE refused: LBA %llu +%u is outside the boot-log window", lba, count);
    return false;
  }
  uint64_t began = sdNowUs ();
  bool usedDma = false;
  bool ok = sdTransferCommand (read, lba, count, data, &usedDma);
  uint64_t spent = sdNowUs () - began;
  if (read) {
    native_sd_read_us += spent;
    if (ok) native_sd_read_bytes += static_cast<uint64_t> (count) * 512;
  } else {
    native_sd_write_us += spent;
    if (ok) native_sd_write_bytes += static_cast<uint64_t> (count) * 512;
  }
  return ok;
}

static bool sdTransferCommand (bool read, uint64_t lba, uint32_t count, uint8_t *data, bool *usedDma)
{
  sdStackMark (5);
  if (usedDma) *usedDma = false;
  sdWrite16 (SDHCI_BLOCK_SIZE, 512);
  sdWrite16 (SDHCI_BLOCK_COUNT, static_cast<uint16_t> (count));
  // The Qualcomm core sets SDHCI_QUIRK_MULTIBLOCK_READ_ACMD12 (Linux sdhci-msm.c:2340): it wants the
  // controller to close a multi-block transfer itself, so AUTO_CMD12 travels in the transfer mode.
  uint16_t mode = SDHCI_TRNS_BLK_CNT_EN | (count > 1 ? (SDHCI_TRNS_MULTI | SDHCI_TRNS_AUTO_CMD12) : 0) |
                  (read ? SDHCI_TRNS_READ : 0);
  sdWrite16 (SDHCI_TRANSFER_MODE, mode);
  uint8_t index = static_cast<uint8_t> (read ? (count > 1 ? 18 : 17) : (count > 1 ? 25 : 24));
  uint32_t status = sdCommand (index, cardAddress (lba), SDHCI_CMD_RESP_SHORT, true, true, true, 500, nullptr);
  if (status & SDHCI_INT_ERROR) {
    sdWrite16 (SDHCI_BLOCK_COUNT, 0);
    return false;
  }
  const uint32_t ready = read ? SDHCI_INT_DATA_AVAIL : SDHCI_INT_SPACE_AVAIL;
  for (uint32_t block = 0; block < count; ++block) {
    uint32_t seen = sdWaitBits (ready, 2000, read ? "block read" : "block write");
    if ((seen & SDHCI_INT_ERROR) || !(seen & ready)) {
      sdAbortData (read ? "block read" : "block write");
      return false;
    }
    sdWrite32 (SDHCI_INT_STATUS, ready);   // write-1-to-clear just this buffer-ready bit
    if (read) fifoRead (data + static_cast<size_t> (block) * 512, 128);
    else fifoWrite (data + static_cast<size_t> (block) * 512, 128);
  }
  uint32_t done = sdWaitInterrupt (SDHCI_INT_DATA_END, 10000, read ? "transfer end" : "write end");
  if ((done & SDHCI_INT_ERROR) || !(done & SDHCI_INT_DATA_END)) {
    sdAbortData (read ? "transfer end" : "write end");
    return false;
  }
  sdClearInterrupts ();
  return true;
}

static bool sdReadBlocks (uint64_t lba, uint32_t count, uint8_t *data)
{
  sdStackMark (3);
  while (count) {
    uint32_t limit = 512;
    uint32_t chunk = count > limit ? limit : count;
    if (!sdTransfer (true, lba, chunk, data)) return false;
    lba += chunk;
    data += static_cast<size_t> (chunk) * 512;
    count -= chunk;
  }
  return true;
}

static bool sdWriteBlock (uint64_t lba, const uint8_t *data)
{
  return sdTransfer (false, lba, 1, const_cast<uint8_t *> (data));
}

// CMD6 (SWITCH_FUNC), group 1 only. `set` = 1 switches, 0 only checks. Support bits are status[13] (bit0 default/SDR12,
// bit1 high-speed/SDR25, bit2 SDR50, bit3 SDR104, bit4 DDR50); the selected function is status[16]'s low nibble, NOT
// another support bit. Linux sd.c @ c339f401:361,380-413 (mmc_sd_switch_hs, sd_set_bus_speed_mode).
// Sent at the host's current clock; the caller raises it only when the card selected the function.
static bool sdSwitchFunction (bool set, unsigned function, uint8_t status[64])
{
  for (unsigned i = 0; i < 64; ++i) status[i] = 0;
  sdWrite16 (SDHCI_BLOCK_SIZE, 64);
  sdWrite16 (SDHCI_BLOCK_COUNT, 1);
  sdWrite16 (SDHCI_TRANSFER_MODE, SDHCI_TRNS_BLK_CNT_EN | SDHCI_TRNS_READ);
  uint32_t command = sdCommand (6, (set ? 0x80FFFFF0U : 0x00FFFFF0U) | (function & 15U), SDHCI_CMD_RESP_SHORT, true, true, true, 1000, nullptr);
  if (command & SDHCI_INT_ERROR) {
    sdWrite16 (SDHCI_BLOCK_COUNT, 0);
    sdLogf ("SWITCH: CMD6 rejected (0x%08x)", command);
    return false;
  }
  uint32_t ready = sdWaitBits (SDHCI_INT_DATA_AVAIL, 2000, "switch status");
  if ((ready & SDHCI_INT_ERROR) || !(ready & SDHCI_INT_DATA_AVAIL)) {
    sdAbortData ("switch status");
    return false;
  }
  sdWrite32 (SDHCI_INT_STATUS, SDHCI_INT_DATA_AVAIL);
  fifoRead (status, 16);
  uint32_t done = sdWaitInterrupt (SDHCI_INT_DATA_END, 2000, "switch end");
  sdClearInterrupts ();
  if ((done & SDHCI_INT_ERROR) || !(done & SDHCI_INT_DATA_END)) {
    sdAbortData ("switch end");
    return false;
  }
  return true;
}

static bool sdSwitchHighSpeed (void)
{
  uint8_t status[64];
  if (!sdSwitchFunction (true, 1, status)) return false;
  sdLogf ("SWITCH: CMD6 group1 high-speed support %u selected %u", (status[13] >> 1) & 1U, status[16] & 15U);
  return (status[13] & 2U) && (status[16] & 15U) == 1U;
}

// ACMD51: the 8-byte SCR (SD Physical Layer spec 3.x, table 5-17). Read only.

// ---------------------------------------------------------------- card identification

// ---- Qualcomm power-control handshake (sdhci_msm_handle_pwr_irq, sdhci-msm.c:1594-1690), done by polling.
// A write of POWER_CONTROL, of HOST_CONTROL2 bit 3 or a RESET_ALL while powered makes the core latch
// PWRCTL_STATUS and wait for PWRCTL_CTL. The regulators are the firmware's, so the acknowledgement is only the
// success bits Linux writes after its (here already satisfied) regulator work.
static uint32_t sdMsmPowerService (unsigned waitMs, const char *why)
{
  uint32_t handled = 0;
  unsigned idle = 0;
  for (unsigned guard = 0; guard < 4096; ++guard) {
    uint32_t status = sd32 (SDHCI_MSM_PWRCTL_STATUS) & 0xF;
    if (status) {
      sdWrite32 (SDHCI_MSM_PWRCTL_CLEAR, status);
      for (unsigned retry = 0; retry < 10 && (sd32 (SDHCI_MSM_PWRCTL_STATUS) & status); ++retry) {
        sdWrite32 (SDHCI_MSM_PWRCTL_CLEAR, status);
        IODelay (10);
      }
      uint32_t ack = 0;
      if (status & (SDHCI_MSM_PWRCTL_BUS_ON | SDHCI_MSM_PWRCTL_BUS_OFF)) ack |= SDHCI_MSM_PWRCTL_BUS_SUCCESS | SDHCI_MSM_PWRCTL_IO_SUCCESS;
      if (status & (SDHCI_MSM_PWRCTL_IO_LOW | SDHCI_MSM_PWRCTL_IO_HIGH)) {
        ack |= SDHCI_MSM_PWRCTL_IO_SUCCESS;
      }
      sdWrite32 (SDHCI_MSM_PWRCTL_CTL, ack);
      sdLogf ("PWRCTL: %s status 0x%x ack 0x%x", why, status, ack);
      handled |= status;
      idle = 0;
      continue;
    }
    if (idle++ >= waitMs) break;
    IODelay (1000);
  }
  return handled;
}

// msm_hc_select_default (sdhci-msm.c:779-807): host clocking for the non-UHS modes this driver uses.
static void sdMsmSelectDefault (void)
{
  sdWrite32 (SDHCI_MSM_VENDOR_SPEC3, sd32 (SDHCI_MSM_VENDOR_SPEC3) & ~SDHCI_MSM_PWRSAVE_DLL);
  uint32_t config = sd32 (SDHCI_MSM_VENDOR_SPEC);
  config = (config & ~SDHCI_MSM_HC_MCLK_SEL_MASK) | SDHCI_MSM_HC_MCLK_SEL_DFLT;
  sdWrite32 (SDHCI_MSM_VENDOR_SPEC, config);
  config &= ~(SDHCI_MSM_HC_SELECT_IN_EN | SDHCI_MSM_HC_SELECT_IN_MASK);
  sdWrite32 (SDHCI_MSM_VENDOR_SPEC, config);
}

// Brings the host to "ready to talk at 400 kHz". `fullReset` chooses between adopting what the firmware left
// (command and data reset only: power, signalling voltage and vendor state untouched) and a RESET_ALL that
// restores the saved signalling bit and re-applies power through the handshake.
static bool sdHostSetup (bool fullReset)
{
  uint16_t control2 = sd16 (SDHCI_HOST_CONTROL2);
  uint8_t power = sd8 (SDHCI_POWER_CONTROL);
  sdLogf ("IDENT: setup %s: power 0x%02x hc2 0x%04x present 0x%08x pwrctl 0x%08x/0x%08x/0x%08x vendor 0x%08x",
          fullReset ? "full reset" : "adopt", power, control2, sd32 (SDHCI_PRESENT_STATE),
          sd32 (SDHCI_MSM_PWRCTL_STATUS), sd32 (SDHCI_MSM_PWRCTL_MASK), sd32 (SDHCI_MSM_PWRCTL_CTL), sd32 (SDHCI_MSM_VENDOR_SPEC));
  sdWrite32 (SDHCI_MSM_PWRCTL_MASK, 0xF);
  sdMsmPowerService (0, "pending");
  if (fullReset) {
    if (!sdSoftReset (SDHCI_RESET_ALL, "controller reset")) {
      strlcpy (gSd.reason, "controller reset", sizeof (gSd.reason));
      return false;
    }
    sdMsmPowerService (50, "reset");
    if (control2 & SDHCI_CTRL_VDD_180) {
      sdWrite16 (SDHCI_HOST_CONTROL2, control2 & SDHCI_CTRL_VDD_180);
      sdMsmPowerService (50, "signalling");
    }
  } else if (!sdSoftReset (SDHCI_RESET_CMD | SDHCI_RESET_DATA, "command/data reset")) {
    strlcpy (gSd.reason, "command/data reset", sizeof (gSd.reason));
    return false;
  }
  if (!(sd8 (SDHCI_POWER_CONTROL) & SDHCI_POWER_ON)) {
    if (!(power & SDHCI_POWER_ON)) power = ((control2 & SDHCI_CTRL_VDD_180) ? SDHCI_POWER_180 : SDHCI_POWER_330) | SDHCI_POWER_ON;
    sdWrite8 (SDHCI_POWER_CONTROL, power);
    sdMsmPowerService (100, "power");
  }
  sdWrite8 (SDHCI_TIMEOUT_CONTROL, 0x0E);
  sdWrite8 (SDHCI_HOST_CONTROL, 0);
  sdWrite32 (SDHCI_INT_ENABLE, SDHCI_INT_ENABLE_MASK);
  sdWrite32 (SDHCI_SIGNAL_ENABLE, 0);
  sdMsmSelectDefault ();
  sdClearInterrupts ();
  sdLogf ("IDENT: host ready: power 0x%02x hc2 0x%04x int-enable 0x%08x vendor 0x%08x",
          sd8 (SDHCI_POWER_CONTROL), sd16 (SDHCI_HOST_CONTROL2), sd32 (SDHCI_INT_ENABLE), sd32 (SDHCI_MSM_VENDOR_SPEC));
  return true;
}

static bool sdCardInitMode (bool fullReset)
{
  uint32_t response[4] = {};
  gSd.identified = false;
  gSd.reason[0] = 0;
  // The branch can report "halted" only because its root generator is still parked; the root is programmed below, so a
  // halted branch is checked again after the clock plan, not refused here.
  bool branchRunning = gccEnableSdcc2 (gSd.gcc);
  sdLogf ("IDENT: GCC branch 0x%08x (%s), AHB branch 0x%08x, root cmd 0x%08x cfg 0x%08x", gccSdcc2Branch (gSd.gcc),
          branchRunning ? "running" : "halted before programming", gccSdcc2Ahb (gSd.gcc), gccSdcc2Cmd (gSd.gcc), gccSdcc2Cfg (gSd.gcc));
  if (!sdHostSetup (fullReset)) return false;
  if (!sdSetClock (gSdccClock400k)) {
    strlcpy (gSd.reason, "no 400 kHz init clock", sizeof (gSd.reason));
    return false;
  }
  if (!branchRunning && !gccEnableSdcc2 (gSd.gcc)) {
    strlcpy (gSd.reason, "SDCC2 branch halted", sizeof (gSd.reason));
    sdLogf ("IDENT: SDCC2 branch still halted after the 400 kHz root plan (0x%08x)", gccSdcc2Branch (gSd.gcc));
    return false;
  }
  sdLogf ("IDENT: present 0x%08x caps 0x%08x/0x%08x version 0x%04x msm version 0x%08x status 0x%08x",
          sd32 (SDHCI_PRESENT_STATE), sd32 (SDHCI_CAPABILITIES), sd32 (SDHCI_CAPABILITIES_1),
          sd16 (SDHCI_HOST_VERSION), sd32 (SDHCI_MSM_MCI_VERSION), sd32 (SDHCI_MSM_MCI_STATUS));

  // CMD0: idle. A working command path returns the response bit even with no response body.
  uint32_t status = sdCommand (0, 0, SDHCI_CMD_RESP_NONE, false, false, false, 1000, nullptr);
  if (!(status & SDHCI_INT_RESPONSE) || (status & SDHCI_INT_ERROR)) {
    strlcpy (gSd.reason, "CMD0 did not complete", sizeof (gSd.reason));
    sdLogf ("IDENT: CMD0 failed (status 0x%08x present 0x%08x pwrctl 0x%08x)", status,
            sd32 (SDHCI_PRESENT_STATE), sd32 (SDHCI_MSM_PWRCTL_STATUS));
    return false;
  }
  // CMD8: interface condition. A timeout is an SD v1 card, which has no CMD8.
  bool v2 = false;
  status = sdCommand (8, 0x1AA, SDHCI_CMD_RESP_SHORT, true, true, false, 500, response);
  if (!(status & SDHCI_INT_ERROR) && (response[3] & 0xFF) == 0xAA) {
    v2 = true;
    sdLogf ("IDENT: CMD8 accepted (0x%08x)", response[3]);
  } else {
    sdLogf ("IDENT: CMD8 not accepted (0x%08x); SD v1 path", status);
  }
  // ACMD41 until the card leaves idle. v1 never asks S18R: plain 3.3 V identification.
  /* v1 never requests 1.8 V signalling */
  uint32_t ocr = 0;
  bool ready = false;
  for (unsigned attempt = 0; attempt < 100; ++attempt) {
    status = sdCommand (55, 0, SDHCI_CMD_RESP_SHORT, true, true, false, 500, nullptr);
    if (status & SDHCI_INT_ERROR) {
      strlcpy (gSd.reason, "CMD55 failed", sizeof (gSd.reason));
      return false;
    }
    status = sdCommand (41, 0x40FF8000U, SDHCI_CMD_RESP_SHORT, false, false, false, 500, response);
    if (!(status & SDHCI_INT_ERROR)) {
      ocr = response[3];
      if (ocr & 0x80000000U) {
        ready = true;
        break;
      }
    }
    IOSleep (20);
  }
  if (!ready) {
    strlcpy (gSd.reason, "ACMD41 never ready", sizeof (gSd.reason));
    return false;
  }
  gSd.ocr = ocr;
  gSd.highCapacity = (ocr & 0x40000000U) != 0;
  sdLogf ("IDENT: OCR 0x%08x (%s, %s)", ocr, gSd.highCapacity ? "SDHC/SDXC" : "SDSC",
          v2 ? "v2" : "v1");
  // CMD2: CID.
  status = sdCommand (2, 0, SDHCI_CMD_RESP_LONG, true, false, false, 1000, response);
  if (status & SDHCI_INT_ERROR) {
    strlcpy (gSd.reason, "CMD2 failed", sizeof (gSd.reason));
    return false;
  }
  sdLogf ("IDENT: CID %08x%08x%08x%08x", response[0], response[1], response[2], response[3]);
  // CMD3: relative address.
  status = sdCommand (3, 0, SDHCI_CMD_RESP_SHORT, true, true, false, 1000, response);
  if (status & SDHCI_INT_ERROR) {
    strlcpy (gSd.reason, "CMD3 failed", sizeof (gSd.reason));
    return false;
  }
  gSd.rca = response[3] & 0xFFFF0000U;
  sdLogf ("IDENT: RCA 0x%04x", gSd.rca >> 16);
  // CMD9: CSD, which carries the capacity.
  status = sdCommand (9, gSd.rca, SDHCI_CMD_RESP_LONG, true, false, false, 1000, response);
  if (status & SDHCI_INT_ERROR) {
    strlcpy (gSd.reason, "CMD9 failed", sizeof (gSd.reason));
    return false;
  }
  for (unsigned i = 0; i < 4; ++i) gSd.csd[i] = response[i];
  unsigned structure = responseByte (response, 0) >> 6;
  uint64_t capacityBlocks = 0;
  if (structure == 1) {
    uint32_t csize = ((responseByte (response, 7) & 0x3F) << 16) |
                     (responseByte (response, 8) << 8) | responseByte (response, 9);
    capacityBlocks = (static_cast<uint64_t> (csize) + 1) * 1024;
  } else if (structure == 0) {
    uint32_t readBlLen = responseByte (response, 5) & 0x0F;
    uint32_t csize = ((responseByte (response, 6) & 0x03) << 10) |
                     (responseByte (response, 7) << 2) | (responseByte (response, 8) >> 6);
    uint32_t csizeMult = ((responseByte (response, 9) & 0x03) << 1) | (responseByte (response, 10) >> 7);
    uint64_t bytes = (static_cast<uint64_t> (csize) + 1) << (csizeMult + 2 + readBlLen);
    capacityBlocks = bytes / 512;
  } else {
    strlcpy (gSd.reason, "unknown CSD structure", sizeof (gSd.reason));
    return false;
  }
  gSd.blocks = capacityBlocks;
  sdLogf ("IDENT: CSD %08x%08x%08x%08x structure %u blocks %llu (%llu MiB)",
          response[0], response[1], response[2], response[3], structure, capacityBlocks,
          capacityBlocks / 2048);
  // CMD7: select.
  status = sdCommand (7, gSd.rca, SDHCI_CMD_RESP_SHORT_BUSY, true, true, false, 1000, nullptr);
  if (status & SDHCI_INT_ERROR) {
    strlcpy (gSd.reason, "CMD7 failed", sizeof (gSd.reason));
    return false;
  }
  // CMD16: 512-byte blocks.
  status = sdCommand (16, 512, SDHCI_CMD_RESP_SHORT, true, true, false, 500, nullptr);
  if (status & SDHCI_INT_ERROR) {
    strlcpy (gSd.reason, "CMD16 failed", sizeof (gSd.reason));
    return false;
  }
  // ACMD6: four data lines, then the host side of the same change.
  status = sdCommand (55, gSd.rca, SDHCI_CMD_RESP_SHORT, true, true, false, 500, nullptr);
  if (!(status & SDHCI_INT_ERROR)) {
    status = sdCommand (6, 2, SDHCI_CMD_RESP_SHORT, true, true, false, 500, nullptr);
  }
  if (status & SDHCI_INT_ERROR) {
    sdLogf ("IDENT: four-bit bus not set (0x%08x); staying 1-bit", status);
  } else {
    sdWrite8 (SDHCI_HOST_CONTROL, SDHCI_CTRL_4BITBUS);
    gSd.fourBit = true;
  }
  // A card-status read proves the selected card answers as itself.
  status = sdCommand (13, gSd.rca, SDHCI_CMD_RESP_SHORT, true, true, false, 500, response);
  sdLogf ("IDENT: status %08x (CMD13 0x%08x)", response[3], status);
  gSd.identified = true;
  // Service clock: 25 MHz is the SD default speed and inside every card's identification-free range.
  if (!sdSetClock (gSdccClock25m)) {
    sdLogf ("IDENT: staying at 400 kHz");
    return true;
  }
  // High-speed: CMD6 at 25 MHz, then the 50 MHz root plan and the host's high-speed bit. The GPT
  // header at LBA 1 is read back at the new clock; any failure returns to 25 MHz instead of risking
  // the root mount on a marginal link.
  if (!sdSwitchHighSpeed ()) return true;
  if (!sdSetClock (gSdccClock50m)) {
    sdSetClock (gSdccClock25m);
    sdLogf ("CLOCK: 50 MHz plan failed; staying at 25 MHz");
    return true;
  }
  sdWrite8 (SDHCI_HOST_CONTROL, (gSd.fourBit ? SDHCI_CTRL_4BITBUS : 0) | SDHCI_CTRL_HISPD);
  {
    uint8_t header[512];
    if (sdReadBlocks (1, 1, header) && !memcmp (header, "EFI PART", 8)) {
      sdLogf ("CLOCK: 50 MHz high-speed verified by GPT header read");
    } else {
      sdWrite8 (SDHCI_HOST_CONTROL, gSd.fourBit ? SDHCI_CTRL_4BITBUS : 0);
      sdSetClock (gSdccClock25m);
      sdLogf ("CLOCK: 50 MHz readback failed; back to 25 MHz");
    }
  }
  return true;
}

// Tries the least invasive path first. A failure of the adopted state (clock gated, power dropped at ExitBootServices,
// stale transfer) falls back to a full controller reset with the power handshake.
static bool sdCardInit (void)
{
  if (sdCardInitMode (false)) return true;
  char first[96];
  strlcpy (first, gSd.reason, sizeof (first));
  sdLogf ("INIT: adopt failed (%s); retrying with a full controller reset", first);
  if (sdCardInitMode (true)) return true;
  sdLogf ("INIT: full reset failed too (%s)", gSd.reason);
  return false;
}

// ---------------------------------------------------------------- boot log persistence

static bool sdFlushLog (void)
{
  if (!gLogCardReady || gLogBusy || !gSd.identified || !gSd.lock) return false;
  IOLockLock (gSd.lock);
  if (!gLogCardReady || gLogBusy || !gSd.identified) {
    IOLockUnlock (gSd.lock);
    return false;
  }
  gLogBusy = true;
  memcpy (gLog, SD_LOG_MAGIC, 8);
  uint32_t length = static_cast<uint32_t> (gLogUsed);
  memcpy (gLog + 8, &gLogSeq, 4);
  memcpy (gLog + 12, &length, 4);
  uint64_t blocks = gSd.blocks;
  uint32_t capacity = static_cast<uint32_t> (blocks);
  memcpy (gLog + 16, &capacity, 4);
  bool ok = true;
  for (unsigned sector = 0; sector < SD_LOG_SECTORS; ++sector) {
    if (!sdWriteBlock (gLogFirstLba + sector, reinterpret_cast<const uint8_t *> (gLog) + sector * 512)) {
      ok = false;
      break;
    }
  }
  gLogBusy = false;
  IOLockUnlock (gSd.lock);
  return ok;
}

// Increments the sequence of the log left by the previous boot so several boots can be told apart.
static void sdLogAdoptPrevious (void)
{
  static uint8_t previous[SD_LOG_BYTES];
  if (!gSd.identified || !gSd.blocks) return;
  if (!sdReadBlocks (gLogFirstLba, SD_LOG_SECTORS, previous)) return;
  if (memcmp (previous, SD_LOG_MAGIC, 8) != 0) {
    gLogSeq = 1;
    return;
  }
  uint32_t seq = 0;
  memcpy (&seq, previous + 8, 4);
  gLogSeq = seq + 1;
}



#endif
