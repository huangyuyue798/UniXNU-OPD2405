/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * OPD2405 (OPPO Pad 3 / MT6897) NT36532 touch board facts and pure geometry helpers.
 *
 * Nothing here touches hardware: every constant below is a board value with its source, and the
 * helpers are host-testable. The MMIO lives in Opd2405TouchProbe.cpp; the SPI2 controller lives in
 * MtkSpi2.{h,cpp}.
 *
 * Sources:
 *   [VENDOR-FDT]  repos/opd2405-mainline-src/.../mt6897.dtsi spi2@11012000, compat mediatek,mt6985-spi,
 *                 interrupts GIC_SPI 244, mediatek,pad-select=<0>, mediatek,tickdly=<3 0>
 *   [DTS]         unixnu-opd2405/dts/opd2405.dts touch@11012000: 1 MHz, reset GPIO60, irq GPIO9
 *   [MAINLINE]    nt36xxx.c nvt_gpio_config() / nvt_tp_reset_raw() raw pinctrl writes (verified on OPD2405)
 *   [PLATFORM]    pinctrl-mt6895.c register layout (same MTK pinctrl IP as MT6897): DIR 0x000, DOUT 0x100,
 *                 DIN 0x200, MODE 0x300, 32 pins per 0x10 block / 8 pins per 0x10 MODE block
 *   [MAINLINE]    nt36xxx.c CG238/CG239: IC natural frame 2000x2800 ("display-coords=<2000 2800>"),
 *                 screen 2800x2000 landscape, so X/Y swap; X not inverted; Y inverted
 *   [LIVE]        collected/OPD2405_live/touch/getevent.txt: ABS_MT_POSITION_X max 19999, Y max 27999,
 *                 ABS_MT_SLOT max 9 (10 slots), pen ABS_X max 19999 / ABS_Y max 27999 / pressure 16383
 *   [Sheng]       ShengNovatekTouch/NvtTouchCore.h: NVT_LONG_AXIS_MAX 30480, NVT_SHORT_AXIS_MAX 20320
 */
#ifndef OPD2405_TOUCH_BOARD_H
#define OPD2405_TOUCH_BOARD_H

#include <stdint.h>

/* ---- SPI2 controller (mtk_spi2) ------------------------------------------------------------- */
#define OPD_TOUCH_SPI2_BASE        0x11012000ULL   /* [VENDOR-FDT] reg size 0x100 */
#define OPD_TOUCH_SPI2_SIZE        0x100U
#define OPD_TOUCH_SPI2_GIC_SPI     244U            /* GIC_SPI 244 -> INTID 276 */
#define OPD_TOUCH_SPI2_INTID       (32U + OPD_TOUCH_SPI2_GIC_SPI)

/* Module clock is not described by a real clock driver: the dtsi clocks are clk26m placeholders.
 * [TB375FC] loopback measurement derived ~208 MHz; 208 MHz makes CFG2=0x000a000a (9.6 MHz request)
 * and CFG2=0x00670067 (1 MHz request). Both are overridable with boot args (see probe). */
#define OPD_TOUCH_SPI_SRC_HZ_DEFAULT  208000000U
#define OPD_TOUCH_SPI_HZ_DEFAULT      1000000U
#define OPD_TOUCH_SPI_HZ_MAX          9600000U     /* NT36532 datasheet max; vendor DTBO 0x927c00 */
#define OPD_TOUCH_SPI_TICK_DLY        3U           /* mediatek,tickdly = <0x03 0x00> */

/* ---- pinctrl / IOCFG ------------------------------------------------------------------------- */
#define OPD_TOUCH_PINCTRL_BASE     0x10005000ULL   /* GPIO base */
#define OPD_TOUCH_IOCFG_TM_BASE    0x11F20000ULL   /* touch pads live in iocfg_tm */

#define OPD_TOUCH_GPIO_IRQ         9U              /* INT  */
#define OPD_TOUCH_GPIO_SPI_CLK     11U             /* SPI2 CLK  (mode 1) */
#define OPD_TOUCH_GPIO_SPI_CS      12U             /* SPI2 CS   (mode 1) */
#define OPD_TOUCH_GPIO_SPI_MISO    13U             /* SPI2 MISO (mode 1) */
#define OPD_TOUCH_GPIO_SPI_MOSI    14U             /* SPI2 MOSI (mode 1) */
#define OPD_TOUCH_GPIO_RESET       60U             /* TDDI/touch reset, active high (drive 1 = run) */
#define OPD_TOUCH_GPIO_VDDIO18     63U             /* 1.8 V VDDIO rail enable (drive 1) */
#define OPD_TOUCH_GPIO_BIAS_N      186U            /* bias N enable (drive 1) */
#define OPD_TOUCH_GPIO_BIAS_P      187U            /* bias P enable (drive 1) */
#define OPD_TOUCH_GPIO_BIAS_IN     184U            /* bias input */

/* MTK pinctrl register groups (mt6895 pinctrl layout, same IP). */
static inline uint32_t opdPinDirOffset(unsigned gpio)  { return 0x0000U + 0x10U * (gpio / 32U); }
static inline uint32_t opdPinDoutOffset(unsigned gpio) { return 0x0100U + 0x10U * (gpio / 32U); }
static inline uint32_t opdPinDinOffset(unsigned gpio)  { return 0x0200U + 0x10U * (gpio / 32U); }
static inline uint32_t opdPinModeOffset(unsigned gpio){ return 0x0300U + 0x10U * (gpio / 8U); }
static inline unsigned opdPinBit(unsigned gpio)        { return gpio % 32U; }
static inline unsigned opdPinModeShift(unsigned gpio)  { return (gpio % 8U) * 4U; }

/* iocfg_tm registers used by nvt_gpio_config() (nt36xxx.c comments, verified on OPD2405). */
#define OPD_IOCFG_DRV_LOW     0x0020U   /* bits 15/18/21/24 = GPIO11/12/13/14 drive strength */
#define OPD_IOCFG_INT_IES     0x0080U   /* bit 19 = GPIO9 input enable */
#define OPD_IOCFG_SPI_IES     0x0090U   /* bits 15:12 = GPIO11..14 input enable */
#define OPD_IOCFG_INT_PU      0x00C0U   /* bit 19 = GPIO9 pull-up */

/* ---- touch report geometry ------------------------------------------------------------------- */
#define OPD_TOUCH_PANEL_WIDTH_PX      2800U
#define OPD_TOUCH_PANEL_HEIGHT_PX     2000U
#define OPD_TOUCH_SUPER_RES           10U          /* 1/10 px units */
/* Natural IC frame (portrait): short axis 0..19999 (screen height), long axis 0..27999 (screen width). */
#define OPD_TOUCH_IC_SHORT_MAX        19999
#define OPD_TOUCH_IC_LONG_MAX         27999
/* Landscape screen coordinate maxima reported to the HID layer, in 0.1 px. */
#define OPD_TOUCH_SCREEN_X_MAX        27999
#define OPD_TOUCH_SCREEN_Y_MAX        19999
/* Axis maxima the HID layer must normalise with (NativeHidInput: transformCoordinate). */
#define OPD_TOUCH_HID_X_RANGE         28000U
#define OPD_TOUCH_HID_Y_RANGE         20000U

/* NvtTouchCore matrix basis (unmodified upstream constants, see design doc 5.3). */
#define OPD_NVT_CORE_LONG_BASIS       30480
#define OPD_NVT_CORE_SHORT_BASIS      20320

/* Orientation switches: defaults copied from OPD2405 mainline nt36xxx.c CG238/CG239. */
#define OPD_TOUCH_DEFAULT_XY_SWAP     1
#define OPD_TOUCH_DEFAULT_INV_X       0
#define OPD_TOUCH_DEFAULT_INV_Y       1

/* Map one decoded NvtTouchCore contact to OPD2405 landscape screen coordinates in 0.1 px.
 * core_long  : NvtTouchCore x, 0..30479, running along the panel's long side (2800 px)
 * core_short : NvtTouchCore y, 0..20319, running along the panel's short side (2000 px)
 * Outputs are clamped to [0, SCREEN_X_MAX] / [0, SCREEN_Y_MAX]. */
static inline void opdTouchMapFromCore(int core_long, int core_short,
                                       int xy_swap, int inv_x, int inv_y,
                                       int *screen_x, int *screen_y)
{
    int ic_short, ic_long, x, y;
    if (core_long < 0) core_long = 0;
    if (core_short < 0) core_short = 0;
    if (core_long >= OPD_NVT_CORE_LONG_BASIS) core_long = OPD_NVT_CORE_LONG_BASIS - 1;
    if (core_short >= OPD_NVT_CORE_SHORT_BASIS) core_short = OPD_NVT_CORE_SHORT_BASIS - 1;
    /* NvtTouchCore is compiled for sheng's 30480x20320 basis; rescale uniformly to OPD2405's
     * 28000x20000 raw units so a touch at the physical edge reaches the reported maximum. */
    ic_long  = (core_long  * (OPD_TOUCH_IC_LONG_MAX  + 1)) / OPD_NVT_CORE_LONG_BASIS;
    ic_short = (core_short * (OPD_TOUCH_IC_SHORT_MAX + 1)) / OPD_NVT_CORE_SHORT_BASIS;
    if (ic_long  > OPD_TOUCH_IC_LONG_MAX)  ic_long  = OPD_TOUCH_IC_LONG_MAX;
    if (ic_short > OPD_TOUCH_IC_SHORT_MAX) ic_short = OPD_TOUCH_IC_SHORT_MAX;

    if (xy_swap) { x = ic_long; y = ic_short; }
    else         { x = ic_short; y = ic_long; }
    if (inv_x) x = OPD_TOUCH_SCREEN_X_MAX - x;
    if (inv_y) y = OPD_TOUCH_SCREEN_Y_MAX - y;
    if (x < 0) x = 0;
    if (x > OPD_TOUCH_SCREEN_X_MAX) x = OPD_TOUCH_SCREEN_X_MAX;
    if (y < 0) y = 0;
    if (y > OPD_TOUCH_SCREEN_Y_MAX) y = OPD_TOUCH_SCREEN_Y_MAX;
    *screen_x = x;
    *screen_y = y;
}

#endif /* OPD2405_TOUCH_BOARD_H */
