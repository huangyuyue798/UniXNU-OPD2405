/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Host unit test for MtkSpi2 PIO chunking / clock math and Opd2405TouchBoard mapping.
 * Build:  clang++ -std=c++17 -Wall -Wextra -I.. MtkSpi2HostTest.cpp ../MtkSpi2.cpp -o mtkspi2_test
 * It emulates the MTK SPI2 register bank in RAM (internal loopback: TX bytes come back on RX) and
 * drives the real MtkSpi2 state machine, including its per-chunk FINISH interrupt via onInterrupt().
 */
#include "MtkSpi2.h"
#include "Opd2405TouchBoard.h"

#include <cstdio>
#include <cstring>
#include <vector>

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

struct FakeSpi {
    uint32_t regs[0x50 / 4] = {};
    std::vector<uint8_t> tx_fifo, rx_fifo;
    MtkSpi2 *spi = nullptr;
    unsigned packets = 0;
    unsigned pause_after_32 = 0;
};
static FakeSpi *g_fake;

static uint32_t fakeRd(void *, uint32_t off)
{
    FakeSpi &f = *g_fake;
    if (off == MTK_SPI2_RX_DATA) {
        uint32_t w = 0;
        for (unsigned i = 0; i < 4 && !f.rx_fifo.empty(); ++i) {
            w |= (uint32_t)f.rx_fifo.front() << (8 * i);
            f.rx_fifo.erase(f.rx_fifo.begin());
        }
        return w;
    }
    return f.regs[off / 4];
}
static void fakeWr(void *, uint32_t off, uint32_t value)
{
    FakeSpi &f = *g_fake;
    f.regs[off / 4] = value;
    if (off == MTK_SPI2_TX_DATA) {
        for (unsigned i = 0; i < 4; ++i) f.tx_fifo.push_back((uint8_t)(value >> (8 * i)));
        return;
    }
    if (off != MTK_SPI2_CMD) return;
    if (value & MTK_SPI2_CMD_RST) { f.tx_fifo.clear(); f.rx_fifo.clear(); return; }
    if (!(value & (MTK_SPI2_CMD_ACT | MTK_SPI2_CMD_RESUME))) return;
    const uint32_t cfg1 = f.regs[MTK_SPI2_CFG1 / 4];
    const size_t chunk = ((cfg1 >> 16) & 0xFFFFU) + 1U;
    const uint32_t cfg3 = f.regs[MTK_SPI2_CFG3_IPM / 4];
    const bool tx_only = (cfg3 & MTK_SPI2_CFG3_HALF_DUPLEX_EN) && !(cfg3 & MTK_SPI2_CFG3_HALF_DUPLEX_DIR);
    /* internal loopback: return exactly the bytes queued for this packet (full duplex only) */
    if (!tx_only) {
        for (size_t i = 0; i < chunk; ++i) {
            uint8_t b = i < f.tx_fifo.size() ? f.tx_fifo[i] : 0;
            f.rx_fifo.push_back(b);
        }
    }
    if (f.tx_fifo.size() >= chunk) f.tx_fifo.erase(f.tx_fifo.begin(), f.tx_fifo.begin() + chunk);
    else f.tx_fifo.clear();
    ++f.packets;
    f.regs[MTK_SPI2_STATUS0 / 4] = (f.pause_after_32 && chunk == 32) ? MTK_SPI2_STATUS0_PAUSE_INT_STATUS : 0U;
    if (f.spi) f.spi->onInterrupt();   /* synchronous FINISH/PAUSE interrupt for the chunk */
}

static void testClockAndInit()
{
    FakeSpi f; g_fake = &f;
    MtkSpi2 spi;
    MtkSpi2Io io = {&f, fakeRd, fakeWr, nullptr};
    MtkSpi2Config cfg = {};
    cfg.src_hz = OPD_TOUCH_SPI_SRC_HZ_DEFAULT;
    cfg.speed_hz = OPD_TOUCH_SPI_HZ_DEFAULT;
    cfg.mode = 0;
    cfg.tick_dly = OPD_TOUCH_SPI_TICK_DLY;
    cfg.pad_sel = 0;
    MtkSpi2Info info = {};
    CHECK(spi.init(io, cfg, &info) == MTK_SPI2_OK);
    CHECK(info.actual_hz == 1000000U);
    CHECK(info.cfg2 == 0x00670067U);              /* 208 MHz / (2*104) = 1 MHz, field 103 = 0x67 */
    CHECK((info.cmd & MTK_SPI2_CMD_IPM_NONIDLE_MODE) != 0);
    CHECK((info.cmd & MTK_SPI2_CMD_TXMSBF) && (info.cmd & MTK_SPI2_CMD_RXMSBF));
    CHECK((info.cmd & MTK_SPI2_CMD_FINISH_IE) && (info.cmd & MTK_SPI2_CMD_PAUSE_IE));
    CHECK((info.cmd & MTK_SPI2_CMD_CS_POL) == 0);
    CHECK((info.cmd & MTK_SPI2_CMD_DEASSERT) == 0);
    CHECK((info.cmd & (MTK_SPI2_CMD_TX_DMA | MTK_SPI2_CMD_RX_DMA)) == 0);
    CHECK(((info.cmd >> MTK_SPI2_CMD_IPM_TICKDLY_SHIFT) & 7U) == 3U);
    CHECK(((info.cmd & (MTK_SPI2_CMD_CPHA | MTK_SPI2_CMD_CPOL))) == 0);
    CHECK(info.pad_sel == 0U);

    uint32_t actual = 0;
    CHECK(spi.setSpeed(9600000U, 208000000U, &actual) == MTK_SPI2_OK);
    CHECK(actual == 9454545U);                    /* div=22, sck_time=11 */
    CHECK(spi.cfg2Value() == 0x000a000aU);        /* tb375fc loopback-verified 9.6 MHz code */
    CHECK(spi.setSpeed(9600000U, 26000000U, &actual) == MTK_SPI2_OK);
    CHECK(actual == 6500000U);                    /* div=3, sck_time=2 -> CFG2 0x00010001 */
    CHECK(spi.cfg2Value() == 0x00010001U);
    CHECK(spi.setMode(3) == MTK_SPI2_OK);
    CHECK((f.regs[MTK_SPI2_CMD / 4] & (MTK_SPI2_CMD_CPHA | MTK_SPI2_CMD_CPOL)) ==
          (MTK_SPI2_CMD_CPHA | MTK_SPI2_CMD_CPOL));
    CHECK(spi.setMode(0) == MTK_SPI2_OK);
}

static void testTransfer(size_t len, bool expect_pause)
{
    FakeSpi f; g_fake = &f;
    f.pause_after_32 = expect_pause ? 1U : 0U;
    MtkSpi2 spi;
    f.spi = &spi;
    MtkSpi2Io io = {&f, fakeRd, fakeWr, nullptr};
    MtkSpi2Config cfg = {};
    cfg.speed_hz = 1000000U; cfg.src_hz = 208000000U;
    CHECK(spi.init(io, cfg, nullptr) == MTK_SPI2_OK);

    std::vector<uint8_t> tx(len), rx(len, 0);
    for (size_t i = 0; i < len; ++i) tx[i] = (uint8_t)(i * 37 + 11);
    int rc = spi.xfer(tx.data(), rx.data(), len);
    CHECK(rc == MTK_SPI2_OK);
    CHECK(rx == tx);
    CHECK(spi.xfers() == 1U);
    CHECK(spi.chunks() == (len + 31) / 32);
    CHECK(spi.timeouts() == 0U);
    const bool last_chunk_full = (len % 32) == 0;
    CHECK(spi.lastStatus0() == ((expect_pause && last_chunk_full) ? MTK_SPI2_STATUS0_PAUSE_INT_STATUS : 0U));

    /* TX-only (nvt writes use rx == nullptr) */
    f.tx_fifo.clear(); f.rx_fifo.clear();
    rc = spi.xfer(tx.data(), nullptr, len);
    CHECK(rc == MTK_SPI2_OK);
    CHECK(f.rx_fifo.empty());
    (void)spi.takePending();
}

static void testLoopbackAndTimeout()
{
    FakeSpi f; g_fake = &f;
    MtkSpi2 spi;
    f.spi = &spi;
    MtkSpi2Io io = {&f, fakeRd, fakeWr, nullptr};
    MtkSpi2Config cfg = {};
    cfg.loopback = 1;
    CHECK(spi.init(io, cfg, nullptr) == MTK_SPI2_OK);
    static const uint8_t pat[16] = {0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff,0x00};
    uint8_t echo[16] = {};
    f.tx_fifo.clear(); f.rx_fifo.clear();
    CHECK(spi.loopbackTest(pat, sizeof pat, echo) == MTK_SPI2_OK);
    CHECK(std::memcmp(pat, echo, sizeof pat) == 0);
    CHECK((f.regs[MTK_SPI2_CMD / 4] & MTK_SPI2_CMD_IPM_SPIM_LOOP) == 0);

    /* no interrupt at all: xfer must time out and reset the controller */
    f.spi = nullptr;
    f.tx_fifo.clear(); f.rx_fifo.clear();
    uint8_t tx[40] = {}, rx[40] = {};
    CHECK(spi.xfer(tx, rx, sizeof tx) == MTK_SPI2_ERR_TIMEOUT);
    CHECK(spi.timeouts() == 1U);
}

static void testGeometry()
{
    int x = -1, y = -1;
    /* IC top-left (short=0,long=0) -> (0,0) -> swap -> (0,0) -> inv_y -> (0,19999) */
    opdTouchMapFromCore(0, 0, 1, 0, 1, &x, &y);
    CHECK(x == 0 && y == 19999);
    /* IC bottom-right -> (27999,0) */
    opdTouchMapFromCore(OPD_NVT_CORE_LONG_BASIS - 1, OPD_NVT_CORE_SHORT_BASIS - 1, 1, 0, 1, &x, &y);
    CHECK(x == 27999 && y == 0);
    /* no swap/no inv: short -> x, long -> y, both inside limits */
    opdTouchMapFromCore(OPD_NVT_CORE_LONG_BASIS / 2, OPD_NVT_CORE_SHORT_BASIS / 2, 0, 0, 0, &x, &y);
    CHECK(x == 10000 && y == 14000);
    /* with swap/no inv: long -> x (14000), short -> y (10000) */
    opdTouchMapFromCore(OPD_NVT_CORE_LONG_BASIS / 2, OPD_NVT_CORE_SHORT_BASIS / 2, 1, 0, 0, &x, &y);
    CHECK(x == 14000 && y == 10000);
    /* HID ranges are 28000 x 20000 in 0.1 px */
    CHECK(OPD_TOUCH_HID_X_RANGE == 28000U && OPD_TOUCH_HID_Y_RANGE == 20000U);
}

int main()
{
    testClockAndInit();
    for (size_t len : {size_t(1), size_t(2), size_t(3), size_t(4), size_t(5), size_t(31), size_t(32), size_t(33),
                       size_t(64), size_t(65), size_t(66), size_t(100), size_t(109), size_t(5417)}) {
        testTransfer(len, false);
        testTransfer(len, true);
    }
    testLoopbackAndTimeout();
    testGeometry();
    if (g_failures) { std::printf("MtkSpi2HostTest: %d failure(s)\n", g_failures); return 1; }
    std::printf("MtkSpi2HostTest: all checks passed\n");
    return 0;
}
