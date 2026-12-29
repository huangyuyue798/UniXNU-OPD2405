/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * OPD2405 (OPPO Pad 3 / MT6897) NT36532 touch bring-up probe: `touch=<1..4>`.
 *
 *   1  read-only snapshot of SPI2, pinctrl and iocfg_tm registers (no writes)
 *   2  pin mux / power rail / reset drive (raw MMIO), SPI2 controller init + 1 MHz clock
 *   3  TDDI reset release, stop CRC reboot loop, chip ID + FW info
 *   4  host-download the firmware (NvtProtocol.c), start scanning, peek/read THP frames,
 *      decode the 40x60 matrix with NvtTouchCore.c and publish contacts for NativeHidInput
 *
 * Replaces sheng's TouchProbe.cpp: same 4-stage convention, same native_touch_* globals and the
 * same nvt_bus contract, but the board layer is OPD2405 (MTK SPI2 via MtkSpi2.{h,cpp}, raw MTK
 * pinctrl writes from the OPD2405 mainline nt36xxx.c, GPIO9 level gating instead of Qualcomm TLMM
 * EINT). Firmware is embedded by scripts/gen-touch-firmware.py from novatek_ts_fw_24921.bin.
 *
 * Only mount this file after ShengNovatekTouch (NvtProtocol.c, NvtTouchCore.c) and a generated
 * NvtFirmware.c are part of the kernel archive; see README.md in this directory.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <libkern/c++/OSSharedPtr.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <stdint.h>

#include "Opd2405TouchBoard.h"
#include "MtkSpi2.h"

extern "C" {
#include "NvtProtocol.h"
#include "NvtTouchCore.h"
extern const uint8_t native_touch_firmware[] __attribute__((weak_import));
extern const uint32_t native_touch_firmware_size __attribute__((weak_import));
}

extern "C" {
/* LinkStubs.c / GopFramebuffer provide a zero-valued weak panel-off flag. */
extern volatile uint32_t native_legacy_panel_off __attribute__((weak_import));
/* ArmCpu.cpp: exclusive GIC SPI routing for the SPI2 engine interrupt (INTID 276). */
extern int armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                              uint32_t *readback, uint64_t *router) __attribute__((weak_import));

/* ---- native_touch_* contract consumed by ShengHidInput/NativeHidInput.cpp ------------------- */
char native_touch_rows[4][120];
volatile uint32_t native_touch_loop_step;
volatile uint32_t native_touch_stage_req, native_touch_stage_done, native_touch_step, native_touch_frames,
    native_touch_valid, native_touch_contacts, native_touch_hid_reports;
volatile int native_touch_error = 0;
volatile int native_touch_last_x = -1, native_touch_last_y = -1;
volatile uint32_t native_touch_seq;
volatile uint32_t native_touch_count;
volatile int native_touch_xs[NVT_SLOTS], native_touch_ys[NVT_SLOTS], native_touch_ids[NVT_SLOTS];
/* Diagnostics also referenced by SDK-side tools / BootLog; zero is a valid state. */
volatile uint32_t native_touch_hid_multi[3];
volatile uint32_t native_touch_edge_stats[4];
volatile uint32_t native_touch_irq_stats[4];   /* [0] armed, [1] irq count, [2] DI level changes, [3] last level */
volatile uint32_t native_touch_spi_wait[8];    /* [0] pending waits, [1] timeouts, [2] last status0, [3] chunks */
}

namespace {

struct Region { OSSharedPtr<IOMemoryMap> keep; uintptr_t va = 0; };

bool mapRegion(uint64_t phys, uint64_t length, Region &region)
{
    IODeviceMemory *memory = IODeviceMemory::withRange(phys, length);
    if (!memory) return false;
    region.keep = OSSharedPtr<IOMemoryMap>(memory->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
    memory->release();
    region.va = region.keep ? static_cast<uintptr_t>(region.keep->getVirtualAddress()) : 0;
    return region.va != 0;
}

inline uint32_t mmioRd(volatile uint32_t *base, uint32_t off) { return base[off >> 2]; }
inline void mmioWr(volatile uint32_t *base, uint32_t off, uint32_t value)
{
    base[off >> 2] = value;
    __asm__ volatile("dsb sy" ::: "memory");
}
inline void mmioUpdate(volatile uint32_t *base, uint32_t off, uint32_t mask, uint32_t bits)
{
    uint32_t v = mmioRd(base, off);
    mmioWr(base, off, (v & ~mask) | (bits & mask));
}

/* ---- pin helpers (raw pinctrl, same offsets as pinctrl-mt6895.c) ---------------------------- */
void pioSetMode(volatile uint32_t *pio, unsigned gpio, uint32_t mode)
{
    const uint32_t off = opdPinModeOffset(gpio);
    const unsigned sh = opdPinModeShift(gpio);
    mmioUpdate(pio, off, 0xFU << sh, (mode & 0xFU) << sh);
}
void pioSetDir(volatile uint32_t *pio, unsigned gpio, bool output)
{
    const uint32_t off = opdPinDirOffset(gpio);
    const uint32_t bit = 1U << opdPinBit(gpio);
    mmioUpdate(pio, off, bit, output ? bit : 0U);
}
void pioSetOut(volatile uint32_t *pio, unsigned gpio, bool high)
{
    const uint32_t off = opdPinDoutOffset(gpio);
    const uint32_t bit = 1U << opdPinBit(gpio);
    mmioUpdate(pio, off, bit, high ? bit : 0U);
}
bool pioReadIn(volatile uint32_t *pio, unsigned gpio)
{
    const uint32_t off = opdPinDinOffset(gpio);
    return ((mmioRd(pio, off) >> opdPinBit(gpio)) & 1U) != 0U;
}

/* ---- SPI2 plumbing --------------------------------------------------------------------------- */
struct SpiRegs { volatile uint32_t *base; };

uint32_t spiRegRd(void *ctx, uint32_t off) { return mmioRd(static_cast<SpiRegs *>(ctx)->base, off); }
void spiRegWr(void *ctx, uint32_t off, uint32_t value) { mmioWr(static_cast<SpiRegs *>(ctx)->base, off, value); }
void spiDelayUs(void *, unsigned us) { IODelay(us); }

struct Board {
    Region spi2, pio, iocfg;
    SpiRegs spiRegs;
    MtkSpi2 spi;
    MtkSpi2Info spiInfo;

    nvt_bus bus;
    nvt_chip chip;
    nvt_fw fw;
    nvt_fw_info info;
    nvt_touch_core *core;
    uint8_t *tx, *rx, *frame, *hdr;
    int16_t *matrix;

    int swap, invX, invY;
    bool pollMode;
    bool activeHigh;
    bool irqAttached;
    bool fwLoaded;

    uint32_t lastCounter;
    uint32_t peeks, reads, badHeaders, badBus, frames, contacts, irqLevelChanges;
    uint8_t lastId[6];
};

Board *gBoard;

int spiChunkWait(void *ctx, unsigned timeout_us)
{
    MtkSpi2 *self = static_cast<MtkSpi2 *>(ctx);
    if (self->pending()) return 0;
    uint64_t ticks = 0;
    nanoseconds_to_absolutetime((uint64_t)timeout_us * 1000ULL, &ticks);
    const uint64_t deadline = mach_absolute_time() + ticks;
    assert_wait_deadline((event_t)&native_touch_spi_wait[3], THREAD_UNINT, deadline);
    if (self->pending()) {
        /* An interrupt raced with assert_wait: pulse our own event so thread_block() returns. */
        thread_wakeup((event_t)&native_touch_spi_wait[3]);
    }
    (void)thread_block(THREAD_CONTINUE_NULL);
    return self->pending() ? 0 : 1;
}

void spiChunkWake(void *)
{
    thread_wakeup((event_t)&native_touch_spi_wait[3]);
}

void spi2Interrupt(void *)
{
    if (gBoard) gBoard->spi.onInterrupt();
}

int nvtBusXfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len)
{
    native_touch_spi_wait[0] = native_touch_spi_wait[0] + 1U;
    MtkSpi2 *spi = static_cast<MtkSpi2 *>(ctx);
    const int rc = spi->xfer(tx, rx, len);
    native_touch_spi_wait[2] = spi->lastStatus0();
    native_touch_spi_wait[3] = spi->chunks();
    if (rc) {
        native_touch_spi_wait[1] = native_touch_spi_wait[1] + 1U;
        return NVT_ERR_BUS;
    }
    return 0;
}

void nvtBusDelay(void *, unsigned ms) { IOSleep(ms); }

/* ---- diagnostics rows ------------------------------------------------------------------------ */
void publishRows(Board *b)
{
    snprintf(native_touch_rows[0], sizeof native_touch_rows[0],
             "TCH s%u/%u st%u e%d spi cmd%08x cfg2%08x act%u",
             (unsigned)native_touch_stage_done, (unsigned)native_touch_stage_req, (unsigned)native_touch_step,
             (int)native_touch_error, (unsigned)b->spiInfo.cmd, (unsigned)b->spi.cfg2Value(),
             (unsigned)b->spi.actualHz());
    snprintf(native_touch_rows[1], sizeof native_touch_rows[1],
             "TCH pio m%08x d%08x i%08x iocfg %08x %08x di%d",
             b->pio.va ? (unsigned)mmioRd((volatile uint32_t *)b->pio.va, 0x310) : 0U,
             b->pio.va ? (unsigned)mmioRd((volatile uint32_t *)b->pio.va, 0x0010) : 0U,
             b->pio.va ? (unsigned)mmioRd((volatile uint32_t *)b->pio.va, 0x0200) : 0U,
             b->iocfg.va ? (unsigned)mmioRd((volatile uint32_t *)b->iocfg.va, 0x0090) : 0U,
             b->iocfg.va ? (unsigned)mmioRd((volatile uint32_t *)b->iocfg.va, 0x0080) : 0U,
             b->pio.va ? (int)pioReadIn((volatile uint32_t *)b->pio.va, OPD_TOUCH_GPIO_IRQ) : -1);
    snprintf(native_touch_rows[2], sizeof native_touch_rows[2],
             "TCH id %02x%02x%02x%02x%02x%02x map %s v%02x pid%04x %ux%u fw%u",
             b->lastId[0], b->lastId[1], b->lastId[2], b->lastId[3], b->lastId[4], b->lastId[5],
             b->chip.map ? b->chip.map->name : "-", b->info.fw_ver, b->info.pid, b->info.x_num, b->info.y_num,
             (unsigned)native_touch_frames);
    snprintf(native_touch_rows[3], sizeof native_touch_rows[3],
             "TCH pk%u rd%u bad%u bus%u c%u hid%u x%d y%d wait%u/%u",
             b->peeks, b->reads, b->badHeaders, b->badBus, b->contacts, (unsigned)native_touch_hid_reports,
             (int)native_touch_last_x, (int)native_touch_last_y, (unsigned)native_touch_spi_wait[0],
             (unsigned)native_touch_spi_wait[1]);
}

void fail(Board *, unsigned step, int code)
{
    if (!native_touch_error) {
        native_touch_step = step;
        native_touch_error = code ? code : -1;
    }
}

/* ---- GPIO9 event detection: level polling instead of the missing MTK EINT driver ------------- */
bool touchIntActive(Board *b)
{
    if (!b->pio.va) return true;
    const bool level = pioReadIn(reinterpret_cast<volatile uint32_t *>(b->pio.va), OPD_TOUCH_GPIO_IRQ);
    if ((int)level != (int)native_touch_irq_stats[3]) {
        native_touch_irq_stats[3] = (uint32_t)level;
        b->irqLevelChanges = b->irqLevelChanges + 1U;
    }
    return level == b->activeHigh;
}

/* ---- raw board pin setup: mirrors OPD2405 mainline nt36xxx.c nvt_gpio_config() --------------- */
void initPins(Board *b)
{
    volatile uint32_t *pio = reinterpret_cast<volatile uint32_t *>(b->pio.va);
    volatile uint32_t *iocfg = reinterpret_cast<volatile uint32_t *>(b->iocfg.va);

    /* SPI2 CLK/CS/MISO/MOSI = GPIO11..14, mode 1 */
    for (unsigned g = OPD_TOUCH_GPIO_SPI_CLK; g <= OPD_TOUCH_GPIO_SPI_MOSI; ++g) pioSetMode(pio, g, 1U);
    /* INT = GPIO9, mode 0 (GPIO), input */
    pioSetMode(pio, OPD_TOUCH_GPIO_IRQ, 0U);
    pioSetDir(pio, OPD_TOUCH_GPIO_IRQ, false);

    /* iocfg_tm: INT input enable + pull-up; SPI pads input enable and drive level 2 */
    mmioUpdate(iocfg, OPD_IOCFG_INT_IES, 1U << 19, 1U << 19);
    mmioUpdate(iocfg, OPD_IOCFG_INT_PU, 1U << 19, 1U << 19);
    mmioUpdate(iocfg, OPD_IOCFG_SPI_IES, 0xFU << 12, 0xFU << 12);
    mmioUpdate(iocfg, OPD_IOCFG_DRV_LOW,
               (7U << 15) | (7U << 18) | (7U << 21) | (7U << 24),
               (2U << 15) | (2U << 18) | (2U << 21) | (2U << 24));

    /* TDDI rails: GPIO63 1.8 V VDDIO, GPIO186/187 bias N/P, GPIO184 bias input */
    pioSetMode(pio, OPD_TOUCH_GPIO_VDDIO18, 0U);
    pioSetDir(pio, OPD_TOUCH_GPIO_VDDIO18, true);
    pioSetOut(pio, OPD_TOUCH_GPIO_VDDIO18, true);
    pioSetMode(pio, OPD_TOUCH_GPIO_BIAS_IN, 0U);
    pioSetDir(pio, OPD_TOUCH_GPIO_BIAS_IN, false);
    pioSetMode(pio, OPD_TOUCH_GPIO_BIAS_N, 0U);
    pioSetMode(pio, OPD_TOUCH_GPIO_BIAS_P, 0U);
    pioSetDir(pio, OPD_TOUCH_GPIO_BIAS_N, true);
    pioSetDir(pio, OPD_TOUCH_GPIO_BIAS_P, true);
    pioSetOut(pio, OPD_TOUCH_GPIO_BIAS_N, true);
    pioSetOut(pio, OPD_TOUCH_GPIO_BIAS_P, true);

    /* TP reset GPIO60: mode 0, output, asserted LOW (released in stage 3/4). */
    pioSetMode(pio, OPD_TOUCH_GPIO_RESET, 0U);
    pioSetDir(pio, OPD_TOUCH_GPIO_RESET, true);
    pioSetOut(pio, OPD_TOUCH_GPIO_RESET, false);
}

void touchResetPulse(Board *b)
{
    volatile uint32_t *pio = reinterpret_cast<volatile uint32_t *>(b->pio.va);
    pioSetOut(pio, OPD_TOUCH_GPIO_RESET, false);
    IODelay(1000);
    pioSetOut(pio, OPD_TOUCH_GPIO_RESET, true);
    IOSleep(10);
}

/* ---- stop the FW CRC-failure self-reboot loop (mainline nvt_stop_crc_reboot) ----------------- */
int stopCrcReboot(nvt_chip *c)
{
    for (int attempt = 0; attempt < 5; ++attempt) {
        (void)nvt_write_byte(c, 0x1FB43E, 0xAA);
        (void)nvt_write_byte(c, 0x1FB43E, 0xAA);
        IODelay(1000);
        (void)nvt_write_byte(c, 0x1FB535, 0xA5);
        uint8_t v = 0;
        if (nvt_read(c, 0x1FB535, &v, 1) == 0 && v == 0xA5) return 0;
    }
    return -1;
}

void logDownloadDiag(Board *b, int rc)
{
    const nvt_chip &c = b->chip;
    IOLog("opd-touch: dl rc=%d attempt=%u stage=%u dl_rc=%d wait=%02x polls=%u rst=%02x%02x%02x%02x%02x\n",
          rc, c.dl_attempt, c.dl_stage, c.dl_rc, c.dl_wait_value, c.dl_polls,
          c.dl_reset_state[0], c.dl_reset_state[1], c.dl_reset_state[2], c.dl_reset_state[3], c.dl_reset_state[4]);
    if (c.crc_valid) {
        IOLog("opd-touch: dl crc flags=%02x bin=%08x/%08x golden=%08x/%08x result=%08x/%08x\n", c.crc_flags,
              c.crc_bin[0], c.crc_bin[1], c.crc_golden[0], c.crc_golden[1], c.crc_result[0], c.crc_result[1]);
    }
    if (c.sram_valid) {
        IOLog("opd-touch: dl sram ok=%u/%u/%u bad=%u/%u first=%d/%d\n", c.sram_ok[0], c.sram_ok[1], c.sram_ok[2],
              c.sram_bad[0], c.sram_bad[1], (int)c.sram_first_bad[0], (int)c.sram_first_bad[1]);
    }
}

bool downloadAndScan(Board *b)
{
    nvt_chip *chip = &b->chip;
    int rc = nvt_download_firmware(chip, &b->fw);
    if (rc) {
        logDownloadDiag(b, rc);
        (void)stopCrcReboot(chip);
        return false;
    }
    rc = nvt_start_scanning(chip, &b->info);
    if (rc && rc != NVT_ERR_FW) {
        IOLog("opd-touch: start_scanning rc=%d\n", rc);
        return false;
    }
    b->lastCounter = 0xFFFFFFFFU;
    return true;
}

/* ---- HID producer: seqlock snapshot consumed by ShengHidInput's NativeHidInput -------------- */
void (*gTouchSink)(void *);
void *gTouchSinkContext;

void publish(Board *b, unsigned count, const nvt_contact *c)
{
    int xs[NVT_SLOTS], ys[NVT_SLOTS], ids[NVT_SLOTS];
    if (count > NVT_SLOTS) count = NVT_SLOTS;
    for (unsigned i = 0; i < count; ++i) {
        int x = 0, y = 0;
        opdTouchMapFromCore(c[i].x, c[i].y, b->swap, b->invX, b->invY, &x, &y);
        xs[i] = x;
        ys[i] = y;
        ids[i] = c[i].tracking_id;
    }
    native_touch_seq = native_touch_seq + 1U;
    __asm__ volatile("dmb ish" ::: "memory");
    native_touch_count = count;
    for (unsigned i = 0; i < count; ++i) {
        native_touch_xs[i] = xs[i];
        native_touch_ys[i] = ys[i];
        native_touch_ids[i] = ids[i];
    }
    __asm__ volatile("dmb ish" ::: "memory");
    native_touch_seq = native_touch_seq + 1U;
    if (count) {
        native_touch_last_x = xs[0];
        native_touch_last_y = ys[0];
    }
    b->contacts = count;
    native_touch_contacts = count;
    if (void (*sink)(void *) = __atomic_load_n(&gTouchSink, __ATOMIC_ACQUIRE)) sink(gTouchSinkContext);
}

/* ---- one new frame from the event buffer, only after the header peek validated it ------------ */
bool readOneFrame(Board *b)
{
    nvt_chip *chip = &b->chip;
    uint8_t hdr[NVT_THP_PEEK_LEN];
    if (nvt_peek_frame_header(chip, hdr)) {
        b->badBus = b->badBus + 1U;
        return false;
    }
    b->peeks = b->peeks + 1U;
    if (!nvt_peek_valid(hdr)) {
        b->badHeaders = b->badHeaders + 1U;
        return false;
    }
    const uint32_t counter = nvt_peek_counter(hdr);
    if (counter == b->lastCounter) return false;
    if (nvt_peek_data_type(hdr) == NVT_DATA_TYPE_AUX) {   /* 0x1d stylus/aux frame: P4 */
        b->lastCounter = counter;
        return false;
    }
    if (nvt_read_frame(chip, b->frame)) {
        b->badBus = b->badBus + 1U;
        return false;
    }
    b->reads = b->reads + 1U;
    if (!nvt_frame_header_valid(b->frame)) {
        b->badHeaders = b->badHeaders + 1U;
        return false;
    }
    const unsigned type = nvt_frame_type(b->frame);
    b->lastCounter = nvt_frame_counter(b->frame);
    if (type != 2 && type != 4) return false;

    nvt_frame_matrix(b->frame, b->matrix);
    int mn = b->matrix[0], mx = b->matrix[0];
    for (unsigned i = 1; i < NVT_NODES; ++i) {
        if (b->matrix[i] < mn) mn = b->matrix[i];
        if (b->matrix[i] > mx) mx = b->matrix[i];
    }
    if (mn < 0 || mx > 25000) {
        b->badHeaders = b->badHeaders + 1U;
        return false;
    }
    nvt_contact out[NVT_SLOTS];
    const int n = nvt_touch_process(b->core, b->matrix, type, out, NVT_SLOTS);
    b->frames = b->frames + 1U;
    native_touch_frames = b->frames;
    if (n >= 0) {
        native_touch_valid = native_touch_valid + 1U;
        publish(b, (unsigned)n, out);
    }
    b->badBus = 0;
    b->badHeaders = 0;
    return true;
}

/* ---- thread body ----------------------------------------------------------------------------- */
void touchThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "touch");
    Board *b = static_cast<Board *>(IOMalloc(sizeof(Board)));
    if (!b) { fail(nullptr, 0, -12); return; }
    memset(b, 0, sizeof *b);
    gBoard = b;
    b->swap = OPD_TOUCH_DEFAULT_XY_SWAP;
    b->invX = OPD_TOUCH_DEFAULT_INV_X;
    b->invY = OPD_TOUCH_DEFAULT_INV_Y;
    b->activeHigh = false;
    b->pollMode = false;
    int activeArg = 0;
    if (PE_parse_boot_argn("touch-irq-active", &activeArg, sizeof activeArg)) b->activeHigh = activeArg != 0;
    unsigned pollArg = 0;
    if (PE_parse_boot_argn("touch-poll", &pollArg, sizeof pollArg)) b->pollMode = pollArg != 0;
    unsigned hz = OPD_TOUCH_SPI_HZ_DEFAULT;
    if (PE_parse_boot_argn("touch-hz", &hz, sizeof hz)) {
        if (hz < 100000U || hz > OPD_TOUCH_SPI_HZ_MAX) hz = OPD_TOUCH_SPI_HZ_DEFAULT;
    }
    unsigned srcHz = OPD_TOUCH_SPI_SRC_HZ_DEFAULT;
    PE_parse_boot_argn("touch-spi-src-hz", &srcHz, sizeof srcHz);
    unsigned forcedMode = 0;
    bool modeForced = PE_parse_boot_argn("touch-spi-mode", &forcedMode, sizeof forcedMode) && forcedMode <= 3U;
    unsigned stage = native_touch_stage_req;

    do {
        /* ---- stage 1: read-only register snapshot ---- */
        native_touch_step = 1;
        if (!mapRegion(OPD_TOUCH_SPI2_BASE, OPD_TOUCH_SPI2_SIZE, b->spi2) ||
            !mapRegion(OPD_TOUCH_PINCTRL_BASE, 0x1000, b->pio) ||
            !mapRegion(OPD_TOUCH_IOCFG_TM_BASE, 0x1000, b->iocfg)) { fail(b, 1, -12); break; }
        b->spiRegs.base = reinterpret_cast<volatile uint32_t *>(b->spi2.va);
        b->spiInfo.cmd = mmioRd(b->spiRegs.base, MTK_SPI2_CMD);
        b->spiInfo.cfg2 = mmioRd(b->spiRegs.base, MTK_SPI2_CFG2);
        publishRows(b);
        IOLog("opd-touch: stage1 spi2 cmd=%08x cfg1=%08x cfg2=%08x status=%08x pad=%08x mode310=%08x dir10=%08x di=%08x\n",
              mmioRd(b->spiRegs.base, MTK_SPI2_CMD), mmioRd(b->spiRegs.base, MTK_SPI2_CFG1),
              mmioRd(b->spiRegs.base, MTK_SPI2_CFG2), mmioRd(b->spiRegs.base, MTK_SPI2_STATUS0),
              mmioRd(b->spiRegs.base, MTK_SPI2_PAD_SEL), mmioRd((volatile uint32_t *)b->pio.va, 0x310),
              mmioRd((volatile uint32_t *)b->pio.va, 0x0010), mmioRd((volatile uint32_t *)b->pio.va, 0x0200));
        native_touch_stage_done = 1;
        if (stage < 2) break;

        /* ---- stage 2: pins, rails, reset drive, SPI2 controller @ 1 MHz ---- */
        native_touch_step = 2;
        initPins(b);
        MtkSpi2Io io = {&b->spiRegs, spiRegRd, spiRegWr, spiDelayUs};
        MtkSpi2Config cfg = {};
        cfg.src_hz = srcHz;
        cfg.speed_hz = hz;
        cfg.mode = modeForced ? forcedMode : 0U;
        cfg.tick_dly = OPD_TOUCH_SPI_TICK_DLY;
        cfg.pad_sel = 0U;
        int rc = b->spi.init(io, cfg, &b->spiInfo);
        if (rc) { fail(b, 2, rc); break; }
        if (!armcpu_spi_attach) { fail(b, 2, -38); break; }
        const int attach = armcpu_spi_attach(OPD_TOUCH_SPI2_INTID, false, spi2Interrupt, nullptr, nullptr, nullptr);
        native_touch_irq_stats[0] = attach ? 2U : 1U;
        if (attach) { fail(b, 2, attach); break; }
        b->irqAttached = true;
        MtkSpi2Wait wait = {&b->spi, spiChunkWait, spiChunkWake};
        b->spi.setWait(wait);
        publishRows(b);
        IOLog("opd-touch: stage2 cfg2=%08x cmd=%08x pad=%08x actual=%u Hz (src %u, div %u)\n",
              b->spiInfo.cfg2, b->spiInfo.cmd, b->spiInfo.pad_sel, b->spiInfo.actual_hz, srcHz, b->spiInfo.div);
        native_touch_stage_done = 2;
        if (stage < 3) break;

        /* ---- stage 3: chip identification ---- */
        native_touch_step = 3;
        touchResetPulse(b);
        b->bus.ctx = &b->spi;
        b->bus.xfer = nvtBusXfer;
        b->bus.delay_ms = nvtBusDelay;
        b->chip.bus = &b->bus;
        if (!b->tx) {
            b->tx = static_cast<uint8_t *>(IOMalloc(NVT_TRANSFER_LEN + 8));
            b->rx = static_cast<uint8_t *>(IOMalloc(NVT_READ_MAX + 2));
            if (!b->tx || !b->rx) { fail(b, 3, -12); break; }
            memset(b->tx, 0, NVT_TRANSFER_LEN + 8);
            memset(b->rx, 0, NVT_READ_MAX + 2);
        }
        b->chip.scratch = b->tx;
        b->chip.rxbuf = b->rx;
        const int stopped = stopCrcReboot(&b->chip);
        rc = nvt_identify(&b->chip);
        for (unsigned i = 0; i < 6; ++i) b->lastId[i] = b->chip.id[i];
        IOLog("opd-touch: stage3 stop_crc=%d identify rc=%d id=%02x%02x%02x%02x%02x%02x map=%s cascade=%d\n",
              stopped, rc, b->lastId[0], b->lastId[1], b->lastId[2], b->lastId[3], b->lastId[4], b->lastId[5],
              b->chip.map ? b->chip.map->name : "-", b->chip.cascade);
        if (rc) { fail(b, 3, rc); publishRows(b); break; }
        (void)nvt_get_fw_info(&b->chip, &b->info);
        publishRows(b);
        native_touch_stage_done = 3;
        if (stage < 4) break;

        /* ---- stage 4: firmware download, scan, frame loop ---- */
        native_touch_step = 4;
        if (!&native_touch_firmware || !&native_touch_firmware_size || !native_touch_firmware_size) {
            fail(b, 8, -2); break;
        }
        rc = nvt_fw_parse(&b->fw, native_touch_firmware, native_touch_firmware_size);
        if (rc) { fail(b, 8, rc); break; }
        IOLog("opd-touch: fw %u B parts=%u cascade=%d ilm=%u dlm=%u\n", (unsigned)native_touch_firmware_size,
              b->fw.count, b->fw.cascade_2nd_header, b->fw.part[0].size, b->fw.part[1].size);
        b->chip.reset_retries = 60;
        if (!downloadAndScan(b)) { fail(b, 9, NVT_ERR_FW); break; }
        b->fwLoaded = true;
        b->core = static_cast<nvt_touch_core *>(IOMalloc(sizeof(nvt_touch_core)));
        b->frame = static_cast<uint8_t *>(IOMalloc(NVT_THP_FRAME_LEN));
        b->matrix = static_cast<int16_t *>(IOMalloc(NVT_NODES * sizeof(int16_t)));
        if (!b->core || !b->frame || !b->matrix) { fail(b, 11, -12); break; }
        memset(b->core, 0, sizeof *b->core);
        nvt_touch_reset(b->core);
        native_touch_stage_done = 4;
        publishRows(b);

        bool hadContacts = false;
        for (;;) {
            native_touch_loop_step = 1;
            if (!b->pollMode && !touchIntActive(b)) {
                /* No announced edge. Polling the pin costs nothing and never reads the event buffer. */
                IOSleep(1);
                continue;
            }
            native_touch_loop_step = 2;
            const bool fresh = readOneFrame(b);
            native_touch_loop_step = 3;
            if (b->badBus >= 5 || b->badHeaders >= 20) {
                /* Bus/header storm: re-arm the chip once, like sheng's restoreScan(). */
                native_touch_step = 12;
                if (hadContacts) { publish(b, 0, nullptr); hadContacts = false; }
                (void)stopCrcReboot(&b->chip);
                if (!downloadAndScan(b)) { fail(b, 12, -5); break; }
                nvt_touch_reset(b->core);
                b->badBus = 0;
                b->badHeaders = 0;
                continue;
            }
            if (fresh) {
                const bool nowDown = native_touch_contacts != 0;
                if (nowDown != hadContacts) hadContacts = nowDown;
                if ((b->frames & 0x3FU) == 0U) publishRows(b);
            } else if (b->pollMode) {
                IOSleep(8);
            } else {
                IOSleep(1);   /* active line but no new frame: do not spin on the event buffer */
            }
        }
    } while (false);

    publishRows(b);
    if (native_touch_error) IOLog("opd-touch: stopped step=%u error=%d\n", (unsigned)native_touch_step, (int)native_touch_error);
}

}  // namespace

extern "C" void native_touch_set_sink(void (*sink)(void *), void *context);
extern "C" void native_touch_probe(void);

extern "C" void native_touch_set_sink(void (*sink)(void *), void *context)
{
    gTouchSinkContext = context;
    __atomic_store_n(&gTouchSink, sink, __ATOMIC_RELEASE);
}

extern "C" void native_touch_probe(void)
{
    unsigned stage = 0;
    if (!PE_parse_boot_argn("touch", &stage, sizeof stage) || stage < 1 || native_touch_stage_req) return;
    if (stage > 4) stage = 4;
    native_touch_stage_req = stage;
    thread_t thread = nullptr;
    if (kernel_thread_start(touchThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else native_touch_error = -12;
}
