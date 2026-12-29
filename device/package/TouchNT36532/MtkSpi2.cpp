/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * MTK MT6897 SPI2 PIO/FIFO master (see MtkSpi2.h). No IOKit dependency.
 */
#include "MtkSpi2.h"

#include <string.h>

namespace {
constexpr uint32_t kDefaultSrcHz    = 208000000U;
constexpr uint32_t kDefaultSpeedHz  = 1000000U;
constexpr unsigned kDefaultTimeout  = 20000U;   /* 20 ms per 32-byte chunk: 32 B @ 1 MHz = 256 us */
constexpr unsigned kStateIdle       = 0U;
constexpr unsigned kStatePaused     = 1U;

inline uint32_t cfg1PacketLen(uint32_t chunk) { return ((chunk - 1U) & 0xFFFFU) << MTK_SPI2_CFG1_PACKET_LEN_SHIFT; }
}


uint32_t MtkSpi2::readReg(uint32_t reg) const
{
    return io_.rd32 ? io_.rd32(io_.ctx, reg) : 0U;
}

void MtkSpi2::writeReg(uint32_t reg, uint32_t value) const
{
    if (io_.wr32) io_.wr32(io_.ctx, reg, value);
}

void MtkSpi2::resetController()
{
    uint32_t cmd = readReg(MTK_SPI2_CMD);
    writeReg(MTK_SPI2_CMD, cmd | MTK_SPI2_CMD_RST);
    (void)readReg(MTK_SPI2_CMD);
    /* Drop any stale ACT/RESUME left in the readback (the hardware self-clears them after a packet). */
    writeReg(MTK_SPI2_CMD, (cmd & ~(MTK_SPI2_CMD_RST | MTK_SPI2_CMD_ACT | MTK_SPI2_CMD_RESUME)) |
                           0U);
    state_ = kStateIdle;
}

void MtkSpi2::hwInit(const MtkSpi2Config &cfg)
{
    /* spi-mt65xx.c mtk_spi_hw_init(), ipm_design branch (mt6985/mt6983 compatible):
     *   - IPM_NONIDLE_MODE: keep the bus busy until the programmed packet length is done
     *   - MSB first, little-endian words, no DMA, no DEASSERT, active-low CS (CS_POL clear)
     *   - FINISH_IE | PAUSE_IE always on; tick delay in CMD[24:22] for IPM designs */
    uint32_t cmd = MTK_SPI2_CMD_IPM_NONIDLE_MODE | MTK_SPI2_CMD_TXMSBF | MTK_SPI2_CMD_RXMSBF |
                   MTK_SPI2_CMD_FINISH_IE | MTK_SPI2_CMD_PAUSE_IE;
    if (cfg.mode & 1U) cmd |= MTK_SPI2_CMD_CPHA;
    if (cfg.mode & 2U) cmd |= MTK_SPI2_CMD_CPOL;
    if (cfg.loopback)  cmd |= MTK_SPI2_CMD_IPM_SPIM_LOOP;
    cmd |= (cfg.tick_dly & 0x7U) << MTK_SPI2_CMD_IPM_TICKDLY_SHIFT;
    writeReg(MTK_SPI2_CMD, cmd);
    writeReg(MTK_SPI2_PAD_SEL, cfg.pad_sel & 0x3U);
    /* Clear any stale direction/packet state; PAD_SEL and tickdly are re-applied above. */
    writeReg(MTK_SPI2_CFG3_IPM, 0U);
    writeReg(MTK_SPI2_CFG1, 0U);
}

int MtkSpi2::setMode(unsigned mode)
{
    if (!io_.rd32 || !io_.wr32) return MTK_SPI2_ERR_NODEV;
    if (mode > 3U) return MTK_SPI2_ERR_PARAM;
    mode_ = mode;
    uint32_t cmd = readReg(MTK_SPI2_CMD) & ~(MTK_SPI2_CMD_CPHA | MTK_SPI2_CMD_CPOL);
    if (mode & 1U) cmd |= MTK_SPI2_CMD_CPHA;
    if (mode & 2U) cmd |= MTK_SPI2_CMD_CPOL;
    writeReg(MTK_SPI2_CMD, cmd);
    return MTK_SPI2_OK;
}

int MtkSpi2::setSpeed(uint32_t speed_hz, uint32_t src_hz, uint32_t *actual_hz)
{
    if (!io_.wr32) return MTK_SPI2_ERR_NODEV;
    if (!speed_hz || !src_hz) return MTK_SPI2_ERR_PARAM;
    /* spi-mt65xx.c mtk_spi_prepare_transfer() with enhance_timing:
     *   div = ceil(src / speed) (or 1 when speed >= src/2), sck_time = (div + 1) / 2,
     *   CFG2.SCK_HIGH/SCK_LOW (16 bit each) = sck_time - 1, SCLK = src / (2 * sck_time). */
    uint32_t div;
    if (speed_hz >= src_hz / 2U) div = 1U;
    else div = (src_hz + speed_hz - 1U) / speed_hz;
    if (div == 0U) div = 1U;
    uint32_t sck_time = (div + 1U) / 2U;
    if (sck_time == 0U) sck_time = 1U;
    uint32_t field = (sck_time - 1U) & 0xFFFFU;
    uint32_t cfg2 = (field << 16) | field;
    writeReg(MTK_SPI2_CFG2, cfg2);
    cfg2_ = cfg2;
    div_ = div;
    sck_time_ = sck_time;
    actual_hz_ = src_hz / (2U * sck_time);
    if (actual_hz) *actual_hz = actual_hz_;
    return MTK_SPI2_OK;
}

int MtkSpi2::init(const MtkSpi2Io &io, const MtkSpi2Config &cfg, MtkSpi2Info *out)
{
    if (!io.rd32 || !io.wr32) return MTK_SPI2_ERR_PARAM;
    ready_ = false;
    io_ = io;
    wait_ = MtkSpi2Wait{};
    irq_pending_ = 0;
    isr_count_ = 0;
    last_status_ = 0;
    xfers_ = 0;
    chunks_ = 0;
    timeouts_ = 0;
    state_ = kStateIdle;
    mode_ = cfg.mode & 3U;
    chunk_ = cfg.chunk_bytes ? cfg.chunk_bytes : MTK_SPI2_MAX_FIFO;
    if (chunk_ > MTK_SPI2_MAX_FIFO) chunk_ = MTK_SPI2_MAX_FIFO;
    timeout_us_ = cfg.chunk_timeout_us ? cfg.chunk_timeout_us : kDefaultTimeout;

    resetController();
    MtkSpi2Config applied = cfg;
    if (!applied.src_hz) applied.src_hz = kDefaultSrcHz;
    if (!applied.speed_hz) applied.speed_hz = kDefaultSpeedHz;
    hwInit(applied);
    int rc = setSpeed(applied.speed_hz, applied.src_hz, nullptr);
    if (rc != MTK_SPI2_OK) return rc;
    ready_ = true;
    if (out) {
        out->cfg0 = readReg(MTK_SPI2_CFG0);
        out->cfg1 = readReg(MTK_SPI2_CFG1);
        out->cfg2 = readReg(MTK_SPI2_CFG2);
        out->cmd = readReg(MTK_SPI2_CMD);
        out->pad_sel = readReg(MTK_SPI2_PAD_SEL);
        out->cfg3 = readReg(MTK_SPI2_CFG3_IPM);
        out->div = div_;
        out->sck_time = sck_time_;
        out->actual_hz = actual_hz_;
    }
    return MTK_SPI2_OK;
}

void MtkSpi2::setupDirection(bool has_tx, bool has_rx)
{
    uint32_t cfg3 = 0;
    if (has_tx && has_rx) {
        cfg3 = 0U;                                          /* full duplex */
    } else if (has_tx) {
        cfg3 = MTK_SPI2_CFG3_HALF_DUPLEX_EN;                /* TX only */
    } else if (has_rx) {
        cfg3 = MTK_SPI2_CFG3_HALF_DUPLEX_EN | MTK_SPI2_CFG3_HALF_DUPLEX_DIR;   /* RX only */
    }
    writeReg(MTK_SPI2_CFG3_IPM, cfg3);
}

void MtkSpi2::setupPacket(size_t chunk)
{
    /* IPM designs use CFG1[31:16] as the packet length and CFG1[15:8] as PACKET_LOOP.
     * FIFO mode transfers one <=32-byte packet per activation: packet_size = chunk, loop = 1. */
    uint32_t cfg1 = readReg(MTK_SPI2_CFG1);
    cfg1 &= ~(MTK_SPI2_CFG1_IPM_PACKET_LEN_MASK | MTK_SPI2_CFG1_PACKET_LOOP_MASK);
    cfg1 |= cfg1PacketLen((uint32_t)chunk) | (0U << MTK_SPI2_CFG1_PACKET_LOOP_SHIFT);
    writeReg(MTK_SPI2_CFG1, cfg1);
}

void MtkSpi2::writeTxFifo(const uint8_t *data, size_t len)
{
    size_t words = len / 4U;
    for (size_t i = 0; i < words; ++i) {
        uint32_t w = (uint32_t)data[i * 4U] | ((uint32_t)data[i * 4U + 1U] << 8) |
                     ((uint32_t)data[i * 4U + 2U] << 16) | ((uint32_t)data[i * 4U + 3U] << 24);
        writeReg(MTK_SPI2_TX_DATA, w);
    }
    size_t rem = len % 4U;
    if (rem) {
        uint32_t w = 0;
        memcpy(&w, data + words * 4U, rem);   /* host is little-endian (arm64) */
        writeReg(MTK_SPI2_TX_DATA, w);
    }
}

void MtkSpi2::readRxFifo(uint8_t *data, size_t len)
{
    size_t words = len / 4U;
    for (size_t i = 0; i < words; ++i) {
        uint32_t w = readReg(MTK_SPI2_RX_DATA);
        data[i * 4U] = (uint8_t)w;
        data[i * 4U + 1U] = (uint8_t)(w >> 8);
        data[i * 4U + 2U] = (uint8_t)(w >> 16);
        data[i * 4U + 3U] = (uint8_t)(w >> 24);
    }
    size_t rem = len % 4U;
    if (rem) {
        uint32_t w = readReg(MTK_SPI2_RX_DATA);
        memcpy(data + words * 4U, &w, rem);
    }
}

int MtkSpi2::xfer(const uint8_t *tx, uint8_t *rx, size_t len)
{
    if (!ready_) return MTK_SPI2_ERR_NODEV;
    if (!len) return MTK_SPI2_OK;
    if (!tx && !rx) return MTK_SPI2_ERR_PARAM;
    const bool has_tx = tx != nullptr;
    const bool has_rx = rx != nullptr;

    /* Each nvt_bus.xfer is one message: reset the packet engine (like mtk_spi_set_cs(enable=true)
     * does in spi-mt65xx.c), then keep CS asserted through every chunk of this transfer. */
    resetController();
    setupDirection(has_tx, has_rx);

    size_t done = 0;
    while (done < len) {
        size_t chunk = len - done;
        if (chunk > chunk_) chunk = chunk_;
        setupPacket(chunk);
        if (has_tx) writeTxFifo(tx + done, chunk);

        __atomic_store_n(&irq_pending_, 0U, __ATOMIC_RELEASE);
        uint32_t cmd = readReg(MTK_SPI2_CMD) & ~(MTK_SPI2_CMD_ACT | MTK_SPI2_CMD_RESUME);
        cmd |= (state_ == kStatePaused) ? MTK_SPI2_CMD_RESUME : MTK_SPI2_CMD_ACT;
        writeReg(MTK_SPI2_CMD, cmd);

        int woken = 0;
        if (wait_.wait) woken = wait_.wait(wait_.ctx, timeout_us_);
        /* The wait callback only observes pending(); consume it here exactly once. */
        const int fired = takePending();
        if (woken != 0 || !fired) {
            timeouts_ = timeouts_ + 1U;
            resetController();
            return MTK_SPI2_ERR_TIMEOUT;
        }
        if (has_rx) readRxFifo(rx + done, chunk);
        done += chunk;
        chunks_ = chunks_ + 1U;
    }
    xfers_ = xfers_ + 1U;
    return MTK_SPI2_OK;
}

void MtkSpi2::onInterrupt()
{
    uint32_t status = readReg(MTK_SPI2_STATUS0);
    last_status_ = status;
    state_ = (status & MTK_SPI2_STATUS0_PAUSE_INT_STATUS) ? kStatePaused : kStateIdle;
    isr_count_ = isr_count_ + 1U;
    __atomic_store_n(&irq_pending_, 1U, __ATOMIC_RELEASE);
    if (wait_.wake) wait_.wake(wait_.ctx);
}

uint32_t MtkSpi2::lastStatus0() const { return last_status_; }
uint32_t MtkSpi2::isrCount() const { return isr_count_; }

int MtkSpi2::takePending()
{
    return __atomic_exchange_n(&irq_pending_, 0U, __ATOMIC_ACQ_REL) != 0U;
}

int MtkSpi2::loopbackTest(const uint8_t *pattern, size_t len, uint8_t *echo)
{
    if (!pattern || !echo || !len) return MTK_SPI2_ERR_PARAM;
    uint32_t cmd = readReg(MTK_SPI2_CMD);
    writeReg(MTK_SPI2_CMD, cmd | MTK_SPI2_CMD_IPM_SPIM_LOOP);
    int rc = xfer(pattern, echo, len);
    cmd = readReg(MTK_SPI2_CMD);
    writeReg(MTK_SPI2_CMD, cmd & ~MTK_SPI2_CMD_IPM_SPIM_LOOP);
    return rc;
}
