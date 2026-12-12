// SPDX-License-Identifier: BSD-2-Clause-Patent
// gts7lwifi touch: Novatek NT36523 at I2C 0x01 on i2c5 (mainline patches 0009/0010/0011).
//
//   bus        QUP5 pins GPIO 12 (SDA) and 13 (SCL), TLMM NORTH, driven here as a GPIO I2C master
//              at 100 kHz (the T970 FTS driver's transport, reused): no QUP clock/GPI/SMMU is touched
//   attention  GPIO 15, NORTH, edge falling in mainline; polled here as in T970FtsTouch
//   power      already on? NO: mainline enables the "vcc"/"iovcc" regulators, but the T870 DTS gives
//              those rails no names the driver here can see. The chip is left powered by whatever
//              the bootloader left on; params read is the probe: if 0x78 does not answer, the
//              worker stops at the "params" stage and says so (fail_step 4). Do NOT invent rails.
//              The RPMh windows are mapped anyway for the generic t970_rpmh_write service below
//              (as in T970FtsTouch); that service votes other probes' rails, never this chip's.
//   protocol   mainline drivers/input/touchscreen/novatek-nvt-ts.c (with 0010's NT36523 data):
//              params at reg 0x78 (15 bytes): width be16 @+4, height be16 @+6, max_touches @+9,
//              irq_type @+11, chip_id @+14 == 0x08. Events at reg 0x00, 6 bytes per slot,
//              max_touches slots: byte0 = slot<<3 | state (1 NEW, 2 UPDATE, 3 RELEASE, 0xFF invalid),
//              x = b1<<4 | b3>>4, y = b2<<4 | (b3 & 0x0f). Slot is 1-based on the wire.
//
// The finger set is published through the same native_touch_* seqlock ShengHidInput reads
// (x 0..30480, y 0..20320). t970-touch-xform=<bits>: 1 swap axes, 2 mirror x, 4 mirror y; sensor
// is read from params, frame buffer is 2800 x 1752 (1600x2560 panel, landscape GOP).
// Started from native_legacy_display_late_probe on native-touch=1, exactly as T970FtsTouch was.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include <machine/machine_routines.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>

// ---- platform shim for T970Rpmh.inc (same as in T970FtsTouch.cpp:27-61) ----------------------------------------------
// The generic t970_rpmh_write service below needs the RPMh windows mapped anyway (callers: Wi-Fi, GPU,
// haptics, audio probes). This touch core itself still votes no rails for the NT36523 (see header).
#define STATIC static
#define CONST const
#define VOID void
#define BIT0 (1U<<0)
#define BIT1 (1U<<1)
#define BIT2 (1U<<2)
#define BIT3 (1U<<3)
#define BIT8 (1U<<8)
#define BIT16 (1U<<16)
#define BIT24 (1U<<24)
#define MAX_UINT32 UINT32_MAX
#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif
typedef uint8_t UINT8;typedef uint16_t UINT16;typedef uint32_t UINT32;typedef uint64_t UINT64;
typedef uintptr_t UINTN;typedef bool BOOLEAN;typedef int EFI_STATUS;
enum {EFI_SUCCESS=0,EFI_TIMEOUT=1,EFI_DEVICE_ERROR=2,EFI_INVALID_PARAMETER=3,EFI_UNSUPPORTED=4,
 EFI_NOT_FOUND=5,EFI_ACCESS_DENIED=6,EFI_COMPROMISED_DATA=7,EFI_NOT_READY=8,EFI_ALREADY_STARTED=9};
#define EFI_ERROR(x) ((x)!=EFI_SUCCESS)
#define DEBUG_WARN 0
#define DEBUG(x) ((void)0)
static uint32_t MmioRead32(uintptr_t);
static uint16_t MmioRead16(uintptr_t);
static void MmioWrite32(uintptr_t,uint32_t);
static uint64_t frequency;
static inline uint64_t GetPerformanceCounter(void);
static inline uint64_t GetTimeInNanoSecond(uint64_t delta) {return delta/frequency*1000000000ULL+(delta%frequency)*1000000000ULL/frequency;}
static inline void MicroSecondDelay(unsigned us);
static inline void MemoryFence(void) {__asm__ volatile("dsb sy":::"memory");}
static inline bool SaveAndDisableInterrupts(void) {return ml_set_interrupts_enabled(false);}
static inline void SetInterruptState(bool state) {ml_set_interrupts_enabled(state);}

extern "C" {
// The interface ShengHidInput and LegacyDisplayProbe read (strong definitions; LinkStubs.c keeps
// weak zeros for builds without this file). Same names as T970FtsTouch.cpp so the display recipe
// and the HID publisher link unchanged.
volatile uint32_t native_touch_seq, native_touch_count;
volatile int native_touch_xs[12], native_touch_ys[12], native_touch_ids[12];
volatile uint32_t native_touch_fail_step;
volatile int native_touch_stage_result;
volatile unsigned native_touch_stage_value, native_touch_stage_total, native_touch_ready, native_touch_ready_ms;
char native_touch_stage_name[32];
volatile unsigned native_touch_irq_low, native_touch_irq_level;
volatile uint32_t native_touch_frames, native_touch_valid;
volatile int native_touch_last_x, native_touch_last_y;
volatile unsigned native_touch_app_id, native_touch_hdr0, native_touch_hdr1, native_touch_hdr2, native_touch_hdr3;
volatile unsigned native_touch_data0, native_touch_data1, native_touch_data2;
volatile unsigned native_touch_crc_expected, native_touch_crc_received;
volatile unsigned native_touch_pin_cfg[3], native_touch_pin_want[3], native_touch_tlmm_probe[3];
}

namespace {
struct Region {uintptr_t physical; unsigned length; IOMemoryMap *mapping;};
// TLMM NORTH GPIO 12..15, the AOSS IMEM word that points at the command DB, the command DB, APPS RSC.
// The RPMh windows are mapped for the generic t970_rpmh_write service (as in T970FtsTouch); the NT36523's
// own rails are still not voted from here (see header).
Region regions[] = {{0x0f90c000, 0x4000, nullptr}, {0x0c3f0000, 0x1000, nullptr}, {0x80860000, 0x20000, nullptr},
                    {0x18220000, 0x4000, nullptr}};
void (*gSink)(void *) = nullptr;
void *gSinkContext = nullptr;
}

static uintptr_t virtualAddress(uintptr_t physical, unsigned bytes) {
    for (auto &r : regions)
        if (r.mapping && physical >= r.physical && physical - r.physical <= r.length - bytes)
            return r.mapping->getVirtualAddress() + physical - r.physical;
    panic("Gts7 Novatek touch: unmapped MMIO %lx", (unsigned long)physical);
}
static uint32_t MmioRead32(uintptr_t address) {
    uint32_t value; uintptr_t mapped = virtualAddress(address, 4);
    __asm__ volatile("ldr %w0,[%1]" : "=&r"(value) : "r"(mapped) : "memory"); return value;
}
static uint16_t MmioRead16(uintptr_t address) {return (uint16_t)(MmioRead32(address & ~(uintptr_t)3) >> ((address & 2) * 8));}
static void MmioWrite32(uintptr_t address, uint32_t value) {
    uintptr_t mapped = virtualAddress(address, 4);
    __asm__ volatile("dsb sy\n\tstr %w0,[%1]\n\tdsb sy" ::"r"(value), "r"(mapped) : "memory");
}
static inline uint64_t GetPerformanceCounter(void) {uint64_t n; __asm__ volatile("isb\n\tmrs %0,cntpct_el0" : "=r"(n)); return n;}
static inline void MicroSecondDelay(unsigned us) {
    if (us > 50 || !frequency) {IODelay(us); return;}
    uint64_t start = GetPerformanceCounter(), ticks = (frequency * us + 999999) / 1000000;
    while (GetPerformanceCounter() - start < ticks) {}
}

namespace rpmh {
#include "T970Rpmh.inc"
}

// One lock for every writer of APPS RSC DRV2 (0x18220000), as in T970FtsTouch.cpp: this file's generic
// service, and the probes that weak-import t970_rpmh_lock/t970_rpmh_write (GPU, Wi-Fi, haptics, audio).
static volatile uint32_t gRpmhBusy;
extern "C" void t970_rpmh_lock(void) {
    for (uint32_t idle = 0; !__atomic_compare_exchange_n(&gRpmhBusy, &idle, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED); idle = 0) IOSleep(1);
}
extern "C" void t970_rpmh_unlock(void) {__atomic_store_n(&gRpmhBusy, 0u, __ATOMIC_RELEASE);}
static int lockedRpmhWrite(const char *name, uint32_t word, uint32_t value) {
    t970_rpmh_lock();
    const int rc = rpmh::T970RpmhWrite(name, word, value);
    t970_rpmh_unlock();
    return rc;
}
// Debug lines are staged (not printed from the poll loop): the stage() call below logs once.
static char gDebugLines[16][160];
static unsigned gDebugCount, gDebugDropped;
static void touchLogFlush(void) {
    if (!ml_get_interrupts_enabled() || ml_at_interrupt_context()) return;
    for (unsigned i = 0; i < gDebugCount; ++i) IOLog("%s", gDebugLines[i]);
    if (gDebugDropped) IOLog("Gts7 Novatek touch: %u debug lines dropped\n", gDebugDropped);
    gDebugCount = 0; gDebugDropped = 0;
}
namespace {
// ---- GPIO I2C (transport identical to T970FtsTouch.cpp; only the device address/protocol differ) ----
constexpr uintptr_t kTlmmNorth = 0x0f900000;
constexpr unsigned kSda = 12, kScl = 13, kAttn = 15, kAddr = 0x01;
constexpr uint32_t kCtlPullMask = 3, kCtlPullUp = 3, kCtlFuncMask = 0x3c, kCtlOe = 1U << 9, kIoIn = 1U << 0, kIoOut = 1U << 1;
uintptr_t ctl(unsigned pin) {return kTlmmNorth + pin * 0x1000;}
uintptr_t io(unsigned pin) {return ctl(pin) + 4;}
void release(unsigned pin) {MmioWrite32(ctl(pin), MmioRead32(ctl(pin)) & ~kCtlOe);}
void drive(unsigned pin) {MmioWrite32(io(pin), MmioRead32(io(pin)) & ~kIoOut); MmioWrite32(ctl(pin), MmioRead32(ctl(pin)) | kCtlOe);}
bool high(unsigned pin) {return MmioRead32(io(pin)) & kIoIn;}
constexpr unsigned kHalf = 5;
unsigned gBusErrors, gNacks, gStretchTimeouts;
bool sclUp() {release(kScl); for (unsigned i = 0; i < 2000; ++i) {if (high(kScl)) return true; MicroSecondDelay(1);} gStretchTimeouts++; return false;}
void configurePins() {
    const unsigned bus[2] = {kSda, kScl};
    for (unsigned pi = 0; pi < 2; ++pi) {
        unsigned pin = bus[pi];
        uint32_t c = MmioRead32(ctl(pin));
        c = (c & ~(kCtlFuncMask | kCtlPullMask | kCtlOe)) | kCtlPullUp;  // function 0 (GPIO), pull-up, input
        MmioWrite32(io(pin), MmioRead32(io(pin)) & ~kIoOut);
        MmioWrite32(ctl(pin), c);
        native_touch_pin_cfg[pi] = c;
        native_touch_tlmm_probe[pi] = MmioRead32(ctl(pin));
    }
    uint32_t a = MmioRead32(ctl(kAttn));
    MmioWrite32(ctl(kAttn), (a & ~(kCtlFuncMask | kCtlPullMask | kCtlOe)) | kCtlPullUp);
    native_touch_pin_cfg[2] = MmioRead32(ctl(kAttn));
}
void recover() {
    for (unsigned i = 0; i < 9 && !high(kSda); ++i) {drive(kScl); MicroSecondDelay(kHalf); sclUp(); MicroSecondDelay(kHalf);}
}
bool start() {
    release(kSda); if (!sclUp()) return false; MicroSecondDelay(kHalf);
    if (!high(kSda)) {recover(); if (!high(kSda)) {gBusErrors++; return false;}}
    drive(kSda); MicroSecondDelay(kHalf); drive(kScl); MicroSecondDelay(kHalf); return true;
}
void stop() {drive(kSda); MicroSecondDelay(kHalf); sclUp(); MicroSecondDelay(kHalf); release(kSda); MicroSecondDelay(kHalf);}
bool writeByte(uint8_t b) {
    for (int bit = 7; bit >= 0; --bit) {
        if (b & (1U << bit)) release(kSda); else drive(kSda);
        MicroSecondDelay(kHalf); if (!sclUp()) return false; MicroSecondDelay(kHalf); drive(kScl);
    }
    release(kSda); MicroSecondDelay(kHalf); if (!sclUp()) return false;
    bool ack = !high(kSda); MicroSecondDelay(kHalf); drive(kScl);
    if (!ack) gNacks++;
    return ack;
}
uint8_t readByte(bool ack) {
    uint8_t b = 0; release(kSda);
    for (int bit = 7; bit >= 0; --bit) {MicroSecondDelay(kHalf); sclUp(); if (high(kSda)) b |= 1U << bit; MicroSecondDelay(kHalf); drive(kScl);}
    if (ack) drive(kSda); else release(kSda);
    MicroSecondDelay(kHalf); sclUp(); MicroSecondDelay(kHalf); drive(kScl); release(kSda);
    return b;
}
bool i2cWrite(const uint8_t *w, unsigned wn) {
    bool ok = start() && writeByte((uint8_t)(kAddr << 1));
    for (unsigned i = 0; ok && i < wn; ++i) ok = writeByte(w[i]);
    stop(); return ok;
}
bool i2cWriteRead(const uint8_t *w, unsigned wn, uint8_t *r, unsigned rn) {
    bool ok = start() && writeByte((uint8_t)(kAddr << 1));
    for (unsigned i = 0; ok && i < wn; ++i) ok = writeByte(w[i]);
    if (ok) {release(kSda); MicroSecondDelay(kHalf); ok = sclUp(); MicroSecondDelay(kHalf);}
    ok = ok && start() && writeByte((uint8_t)((kAddr << 1) | 1));
    for (unsigned i = 0; ok && i < rn; ++i) r[i] = readByte(i + 1 < rn);
    stop(); return ok;
}

// ---- NT36523-TS (mainline novatek-nvt-ts.c + 0010) ---------------------------------------------------
constexpr unsigned kParamsStart = 0x78, kParamsSize = 0x0f, kTouchSize = 6, kMaxSlots = 10;
constexpr uint8_t kChipId = 0x08;  // 0010: nvt_nt36523_ts_data.chip_id
unsigned gWidth, gHeight, gMaxTouches = 10;
uint8_t gParams[kParamsSize];
uint8_t gEvents[kMaxSlots * kTouchSize];
struct Finger {bool down; int x, y;};
Finger gFinger[kMaxSlots];
unsigned gXform = 1;
uint64_t gEpoch;
unsigned msSince(uint64_t t) {return (unsigned)(((GetPerformanceCounter() - t) / (frequency ? frequency : 1)) * 1000);}

void stage(const char *name, unsigned value, int result) {
    strlcpy(native_touch_stage_name, name, sizeof native_touch_stage_name);
    native_touch_stage_value = value; native_touch_stage_result = result; native_touch_stage_total = native_touch_stage_total + 1;
    touchLogFlush();
    IOLog("Gts7 Novatek touch: %s value=%x result=%d nacks=%u bus=%u stretch=%u t=%ums\n", name, value, result, gNacks, gBusErrors,
          gStretchTimeouts, msSince(gEpoch));
}
bool readParams() {
    uint8_t reg = (uint8_t)kParamsStart;
    if (!i2cWriteRead(&reg, 1, gParams, kParamsSize)) return false;
    gWidth = (gParams[4] << 8) | gParams[5];
    gHeight = (gParams[6] << 8) | gParams[7];
    gMaxTouches = gParams[9];
    native_touch_hdr0 = gParams[0xb];  // irq_type
    native_touch_hdr1 = gParams[kParamsSize - 1];  // chip_id
    native_touch_data0 = gParams[0x0a];  // max buttons
    return gParams[kParamsSize - 1] == kChipId && gWidth && gWidth <= 4096 && gHeight && gHeight < 4096 &&
           gMaxTouches && gMaxTouches <= kMaxSlots && gParams[0xb] < 4;
}

void publish() {
    int ids[kMaxSlots], xs[kMaxSlots], ys[kMaxSlots]; unsigned count = 0;
    for (unsigned id = 0; id < kMaxSlots; ++id) {
        if (!gFinger[id].down) continue;
        int sx = gFinger[id].x, sy = gFinger[id].y, fx, fy;
        // Sensor (from params) is portrait W x H; the GOP frame buffer is 2800 x 1752 landscape.
        if (gXform & 1) {fx = sy; fy = sx;} else {fx = gHeight ? sx * 2800 / (int)gWidth : sx; fy = gWidth ? sy * 1752 / (int)gHeight : sy;}
        if (gXform & 2) fx = 2799 - fx;
        if (gXform & 4) fy = 1751 - fy;
        if (fx < 0) fx = 0; if (fx > 2799) fx = 2799; if (fy < 0) fy = 0; if (fy > 1751) fy = 1751;
        ids[count] = (int)id; xs[count] = fx * 30480 / 2800; ys[count] = fy * 20320 / 1752;
        native_touch_last_x = fx; native_touch_last_y = fy;
        ++count;
    }
    native_touch_seq = native_touch_seq + 1; __asm__ volatile("dmb ish" ::: "memory");
    for (unsigned i = 0; i < count; ++i) {native_touch_ids[i] = ids[i]; native_touch_xs[i] = xs[i]; native_touch_ys[i] = ys[i];}
    native_touch_count = count;
    __asm__ volatile("dmb ish" ::: "memory"); native_touch_seq = native_touch_seq + 1;
    native_touch_frames = native_touch_frames + 1;
    void (*sink)(void *) = __atomic_load_n(&gSink, __ATOMIC_ACQUIRE);
    if (sink) sink(gSinkContext);
}

void handleEvents() {
    uint8_t reg = 0x00;  // NVT_TS_TOUCH_START
    if (!i2cWriteRead(&reg, 1, gEvents, gMaxTouches * kTouchSize)) return;
    bool changed = false;
    for (unsigned i = 0; i < gMaxTouches; ++i) {
        const uint8_t *t = gEvents + i * kTouchSize;
        if (t[0] == 0xff) continue;  // NVT_TS_TOUCH_INVALID: empty slot
        unsigned slot = t[0] >> 3;
        if (slot < 1 || slot > gMaxTouches) continue;
        unsigned state = t[0] & 7;
        Finger &f = gFinger[slot - 1];
        native_touch_valid = native_touch_valid + 1;
        native_touch_data0 = t[1]; native_touch_data1 = t[2]; native_touch_data2 = t[3];
        if (state == 3) {  // RELEASE
            f.down = false;
        } else if (state == 1 || state == 2) {  // NEW / UPDATE
            f.down = true;
            f.x = (t[1] << 4) | (t[3] >> 4);
            f.y = (t[2] << 4) | (t[3] & 0x0f);
        } else {
            continue;
        }
        changed = true;
    }
    if (changed) publish();
}

bool bringUp() {
    gEpoch = GetPerformanceCounter();
    stage("worker", 0, 0);
    for (auto &r : regions) {
        IODeviceMemory *mem = IODeviceMemory::withRange(r.physical, r.length);
        r.mapping = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (mem) mem->release();
        if (!r.mapping) {native_touch_fail_step = 1; stage("map", (unsigned)r.physical, -1); return false;}
    }
    stage("mapped", 0, 0);
    stage("pins-begin", 0, 1);
    configurePins();
    IOSleep(20);
    stage("pins", (high(kSda) ? 1 : 0) | (high(kScl) ? 2 : 0) | (high(kAttn) ? 4 : 0), 0);
    // No reset GPIO on this chip (0010: optional) and no rail vote here; give it time to come up
    // powered as the bootloader left it, then read the parameters (mainline waits 100 ms after
    // enabling its regulators before the same read).
    IOSleep(100);
    for (unsigned tries = 0; tries < 20 && !readParams(); ++tries) IOSleep(10);
    stage("params", (gWidth << 16) | gHeight, gParams[kParamsSize - 1] == kChipId ? 0 : -1);
    if (!gWidth) {native_touch_fail_step = 4; return false;}
    native_touch_app_id = (gParams[0] << 16) | (gParams[1] << 8) | gParams[2];
    native_touch_ready = 1; native_touch_ready_ms = msSince(gEpoch);
    (void)i2cWrite(nullptr, 0);  // bus probe: a bare address write, ack recorded in gNacks
    return true;
}

void worker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "gts7-nvt-touch");
    if (!bringUp()) return;
    unsigned idle = 0;
    for (;;) {
        bool low = !high(kAttn);
        native_touch_irq_level = !low;
        if (low) {native_touch_irq_low = native_touch_irq_low + 1; handleEvents(); idle = 0; continue;}
        IOSleep(++idle < 200 ? 4 : 16);
    }
}
}  // namespace

extern "C" void native_touch_set_sink(void (*sink)(void *), void *context) {
    gSinkContext = context; __atomic_store_n(&gSink, sink, __ATOMIC_RELEASE);
}

bool touchProbeStart(void) {
    static bool started;
    if (started) return true;
    uint64_t f; __asm__ volatile("mrs %0,cntfrq_el0" : "=r"(f)); frequency = f;
    unsigned x = 1; if (PE_parse_boot_argn("t970-touch-xform", &x, sizeof x)) gXform = x & 7;
    stage("probe", x, 0);
    thread_t thread = nullptr;
    if (kernel_thread_start(worker, nullptr, &thread) != KERN_SUCCESS) {native_touch_fail_step = 9; return false;}
    thread_deallocate(thread); started = true; return true;
}

// One RPMh VRM vote for other board probes (T970WifiProbe.cpp, GpuProbe.cpp, haptics, audio): word 0 voltage
// mV, 4 enable, 8 mode. The touch worker maps the command DB and APPS RSC DRV2 windows and keeps them; until
// it has, the call answers -200. Callers are serialised here. The NT36523 itself votes no rails (see header).
extern "C" int t970_rpmh_write(const char *name, uint32_t word, uint32_t value) {
    for (unsigned i = 1; i < sizeof regions / sizeof regions[0]; ++i) if (!regions[i].mapping) return -200;
    return lockedRpmhWrite(name, word, value);
}
