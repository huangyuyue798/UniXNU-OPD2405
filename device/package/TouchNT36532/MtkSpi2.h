/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * MediaTek MT6897 SPI2 controller (0x11012000) PIO/FIFO master for the OPD2405 NT36532 touch path.
 *
 * Register model and sequences follow the OPD2405 mainline kernel/drivers/spi/spi-mt65xx.c study
 * (mt6985/mt6983 "ipm_design" compatible): SPI_CFG0/CFG1/CFG2/CFG3_IPM, SPI_CMD, SPI_STATUS0, a
 * 32-byte FIFO and chunked FINISH/PAUSE interrupts. No IOKit dependency here: MMIO and time are
 * injected through callbacks, so the same source compiles on the host for unit tests.
 *
 * One xfer() is one full-duplex (or TX-only / RX-only) chip-select-held SPI transfer. It splits the
 * buffer into 32-byte FIFO chunks; each chunk is armed with SPI_CMD.ACT (first) or RESUME (after a
 * paused chunk) and completed by the level interrupt on GIC SPI 244 (INTID 276), whose handler must
 * call onInterrupt(). With rx == nullptr the transfer is TX-only (CFG3_IPM half-duplex TX), matching
 * the nvt_bus.xfer() contract used by ShengNovatekTouch's NvtProtocol.c.
 */
#ifndef OPD2405_MTK_SPI2_H
#define OPD2405_MTK_SPI2_H

#include <stddef.h>
#include <stdint.h>

/* Register offsets (spi-mt65xx.c:25-96). */
#define MTK_SPI2_CFG0        0x0000U
#define MTK_SPI2_CFG1        0x0004U
#define MTK_SPI2_TX_SRC      0x0008U
#define MTK_SPI2_RX_DST      0x000CU
#define MTK_SPI2_TX_DATA     0x0010U
#define MTK_SPI2_RX_DATA     0x0014U
#define MTK_SPI2_CMD         0x0018U
#define MTK_SPI2_STATUS0     0x001CU
#define MTK_SPI2_PAD_SEL     0x0024U
#define MTK_SPI2_CFG2        0x0028U
#define MTK_SPI2_TX_SRC_64   0x002CU
#define MTK_SPI2_RX_DST_64   0x0030U
#define MTK_SPI2_CFG3_IPM    0x0040U

#define MTK_SPI2_CFG1_PACKET_LOOP_MASK      0x0000FF00U
#define MTK_SPI2_CFG1_PACKET_LOOP_SHIFT     8U
#define MTK_SPI2_CFG1_IPM_PACKET_LEN_MASK   0xFFFF0000U
#define MTK_SPI2_CFG1_PACKET_LEN_SHIFT      16U

#define MTK_SPI2_CMD_ACT        (1U << 0)
#define MTK_SPI2_CMD_RESUME     (1U << 1)
#define MTK_SPI2_CMD_RST        (1U << 2)
#define MTK_SPI2_CMD_PAUSE_EN   (1U << 4)
#define MTK_SPI2_CMD_DEASSERT   (1U << 5)
#define MTK_SPI2_CMD_SAMPLE_SEL (1U << 6)
#define MTK_SPI2_CMD_CS_POL     (1U << 7)
#define MTK_SPI2_CMD_CPHA       (1U << 8)
#define MTK_SPI2_CMD_CPOL       (1U << 9)
#define MTK_SPI2_CMD_RX_DMA     (1U << 10)
#define MTK_SPI2_CMD_TX_DMA     (1U << 11)
#define MTK_SPI2_CMD_TXMSBF     (1U << 12)
#define MTK_SPI2_CMD_RXMSBF     (1U << 13)
#define MTK_SPI2_CMD_RX_ENDIAN  (1U << 14)
#define MTK_SPI2_CMD_TX_ENDIAN  (1U << 15)
#define MTK_SPI2_CMD_FINISH_IE  (1U << 16)
#define MTK_SPI2_CMD_PAUSE_IE   (1U << 17)
#define MTK_SPI2_CMD_IPM_NONIDLE_MODE   (1U << 19)
#define MTK_SPI2_CMD_IPM_SPIM_LOOP      (1U << 21)
#define MTK_SPI2_CMD_IPM_TICKDLY_SHIFT  22U
#define MTK_SPI2_CMD_IPM_TICKDLY_MASK   (7U << 22)

#define MTK_SPI2_STATUS0_PAUSE_INT_STATUS (1U << 1)

#define MTK_SPI2_CFG3_HALF_DUPLEX_EN  (1U << 3)
#define MTK_SPI2_CFG3_HALF_DUPLEX_DIR (1U << 2)   /* 0 = TX, 1 = RX */

#define MTK_SPI2_MAX_FIFO  32U

/* nvt_bus / errno-style return codes. */
#define MTK_SPI2_OK            0
#define MTK_SPI2_ERR_PARAM   (-22)
#define MTK_SPI2_ERR_NODEV   (-19)
#define MTK_SPI2_ERR_TIMEOUT (-110)
#define MTK_SPI2_ERR_IO      (-5)

struct MtkSpi2Io {
    void *ctx;
    uint32_t (*rd32)(void *ctx, uint32_t reg);
    void (*wr32)(void *ctx, uint32_t reg, uint32_t value);
    void (*delay_us)(void *ctx, unsigned us);
};

/* Chunk completion hooks. wait() blocks in the caller context until onInterrupt() has run or
 * timeout_us expires (0 = woke, nonzero = timeout). wake() is called from interrupt context. */
struct MtkSpi2Wait {
    void *ctx;
    int  (*wait)(void *ctx, unsigned timeout_us);
    void (*wake)(void *ctx);
};

struct MtkSpi2Config {
    uint32_t src_hz;          /* module clock; 0 -> 208 MHz default */
    uint32_t speed_hz;        /* requested SCLK; 0 -> 1 MHz default */
    unsigned mode;            /* SPI mode 0..3 (bit0 CPHA, bit1 CPOL) */
    unsigned tick_dly;        /* CMD.IPM_GET_TICKDLY, DTS tickdly = 3 */
    unsigned pad_sel;         /* SPI_PAD_SEL, DTS pad-select = 0 */
    unsigned chunk_bytes;     /* FIFO chunk, <= 32; 0 -> 32 */
    unsigned chunk_timeout_us;/* per-chunk IRQ timeout; 0 -> 20000 us */
    int loopback;             /* 1 = set CMD.IPM_SPIM_LOOP for bring-up self test */
};

struct MtkSpi2Info {
    uint32_t cfg0, cfg1, cfg2, cmd, pad_sel, cfg3;
    uint32_t div, sck_time, actual_hz;
};

class MtkSpi2 {
public:
    /* Default member initialisers only: the class can live in zeroed IOMalloc'd kernel memory and be
     * brought up with init(); the kernel build does not run a constructor for plain C++ members. */

    /* Reset the controller, program CMD/CFG/timing and the requested clock. Safe to call again. */
    int init(const MtkSpi2Io &io, const MtkSpi2Config &cfg, MtkSpi2Info *out = nullptr);

    /* Change CPOL/CPHA (mode 0..3) without touching the rest of CMD. */
    int setMode(unsigned mode);

    /* Program the clock divider: div = ceil(src/speed), sck_time = (div+1)/2, CFG2 fields = sck_time-1.
     * Returns the resulting SCLK in *actual_hz when non-null. */
    int setSpeed(uint32_t speed_hz, uint32_t src_hz, uint32_t *actual_hz = nullptr);

    void setWait(const MtkSpi2Wait &wait) { wait_ = wait; }

    /* One chip-select-held transfer. rx may be nullptr (TX-only); tx may be nullptr (RX-only). */
    int xfer(const uint8_t *tx, uint8_t *rx, size_t len);

    /* Internal loopback: drives CMD.IPM_SPIM_LOOP around one xfer() and returns the echo. */
    int loopbackTest(const uint8_t *pattern, size_t len, uint8_t *echo);

    /* Call from the GIC SPI 244 (INTID 276) handler. Reads/acknowledges STATUS0, records the
     * paused/idle state and wakes the blocked xfer(). */
    void onInterrupt();

    /* The blocking wait helper polls pending() to win the race against an earlier interrupt; xfer()
     * consumes the flag once with takePending(). */
    bool pending() const { return __atomic_load_n(&irq_pending_, __ATOMIC_ACQUIRE) != 0U; }
    int takePending();

    uint32_t lastStatus0() const;
    uint32_t isrCount() const;
    uint32_t xfers() const { return xfers_; }
    uint32_t chunks() const { return chunks_; }
    uint32_t timeouts() const { return timeouts_; }
    uint32_t actualHz() const { return actual_hz_; }
    uint32_t cfg2Value() const { return cfg2_; }
    bool ready() const { return ready_; }

    /* Raw MMIO helpers for diagnostics (stage 1 / 2). */
    uint32_t readReg(uint32_t reg) const;
    void writeReg(uint32_t reg, uint32_t value) const;

private:
    void resetController();
    void hwInit(const MtkSpi2Config &cfg);
    void setupDirection(bool has_tx, bool has_rx);
    void setupPacket(size_t chunk);
    void writeTxFifo(const uint8_t *data, size_t len);
    void readRxFifo(uint8_t *data, size_t len);

    MtkSpi2Io io_{};
    MtkSpi2Wait wait_{};
    bool ready_ = false;
    unsigned mode_ = 0;
    unsigned chunk_ = MTK_SPI2_MAX_FIFO;
    unsigned timeout_us_ = 20000;
    unsigned state_ = 0;        /* 0 idle, 1 paused (from STATUS0 on the last interrupt) */
    uint32_t cfg2_ = 0;
    uint32_t actual_hz_ = 0;
    uint32_t div_ = 0;
    uint32_t sck_time_ = 0;
    volatile uint32_t irq_pending_ = 0;
    volatile uint32_t isr_count_ = 0;
    volatile uint32_t last_status_ = 0;
    uint32_t xfers_ = 0, chunks_ = 0, timeouts_ = 0;
};

#endif /* OPD2405_MTK_SPI2_H */
