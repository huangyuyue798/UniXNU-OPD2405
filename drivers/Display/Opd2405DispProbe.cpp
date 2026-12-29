/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * OPD2405 / MT6897 P4 Read-Only Display & Refresh-Rate Probe (disp=1).
 *
 * 移植自 UniXNU-tb375fc feat/display-120hz drivers/display/Tb375fcDispProbe.cpp
 * （结构、日志风格、只读约定保持一致），按 OPD2405 (OPPO Pad 3 / OP6159L1) 的
 * 面板与 framebuffer 实测值改写。
 *
 * 严格只读：对任何 display / DSI / mutex / MMSYS / OVL / DSC / PWM 寄存器
 * ZERO 写入，不置 shadow bypass，不发 DSI 命令。只做两件事：
 *   1. 测量 LK/UEFI 留下的 NT36532W 2800x2000 dual-DSI 面板当前物理刷新率；
 *   2. dump 接管前的寄存器现场（DSI0/1、mutex0、MMSYS0、FB 几何；disp>=2 再
 *      加 OVL0..3、DSC wrap0/1、disp_pwm0），作为 P4 交接前的证据基线。
 *
 * 取值来源（详见 drivers/Display/README.md）：
 *   DSI0/DSI1/MUTEX0/MMSYS0/OVL/DSC/PWM 基址  [VENDOR-FDT] OPD2405 boot FDT (mt6897.dtsi)
 *   FB 0xf93af000 / 0x6c50000 / 2800x2000 / scan 2816 / stride 11264 / 32bpp
 *                                             [MAINLINE] wsl-patch-opdfb.py (v18 内嵌 DTB)
 *   OVL 寄存器布局                             [MAINLINE] wsl-patch-opdfb.py opd_ovl_sweep()
 *   面板时序 120Hz(首选)/60Hz/144Hz clock      [MAINLINE] panel-opd2405-nt36532.c (厂商 .ko .rodata)
 *   DSI_DBG2(0x168) 行计数、VACT(0x2c) 偏移    [TB375FC] 沿用同代 DSI，OPD2405 未逐位复核 -> VERIFY
 *
 * 启用：boot-arg `disp=1`（基础探测）或 `disp=2`（追加 OVL/DSC/PWM 只读 dump）。
 * 与 Tb375fcDispProbe.cpp 共用同一 boot-arg 名 `disp`，两者不能同时编入同一内核。
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

namespace {

/* ------------------------------------------------------------------------- */
/* OPD2405 hardware constants                                                */
/* ------------------------------------------------------------------------- */

/* Display MMIO windows (each 0x1000 unless noted). GIC INTID = SPI + 32. */
constexpr uint64_t kDsi0Base   = 0x1400d000ULL;  /* DSI0   SPI 0x170(368) -> INTID 400 */
constexpr uint64_t kDsi1Base   = 0x1420d000ULL;  /* DSI1   SPI 0x19c(412) -> INTID 444 */
constexpr uint64_t kMutex0Base = 0x14001000ULL;  /* disp-mutex0 */
constexpr uint64_t kMmsys0Base = 0x14000000ULL;  /* dispsys-config (MMSYS0) */
constexpr uint64_t kOvlBase    = 0x14402000ULL;  /* disp-ovl0..3, stride 0x1000 */
constexpr uint64_t kDsc0Base   = 0x1400c000ULL;  /* disp-dsc-wrap0 */
constexpr uint64_t kDsc1Base   = 0x1420c000ULL;  /* disp-dsc-wrap1 */
constexpr uint64_t kPwm0Base   = 0x1100e000ULL;  /* disp_pwm0 (backlight, SPI 254) */

/* LK scanout framebuffer (OPD2405; tb375fc 是 0xfc16f000，不要混用). */
constexpr uint64_t kFbPhys   = 0xf93af000ULL;    /* [MAINLINE] v18 内嵌 DTB */
constexpr uint32_t kFbSize   = 0x6c50000U;       /* 预留区大小 (113,573,888 B = 108.3 MiB, 约 5 帧) */
constexpr uint32_t kFbVisW   = 2800;             /* 可见列 */
constexpr uint32_t kFbScanW  = 2816;             /* 扫描行宽（行尾 16 列补齐） */
constexpr uint32_t kFbH      = 2000;
constexpr uint32_t kFbBpp    = 32;
constexpr uint32_t kFbStride = kFbScanW * kFbBpp / 8;   /* 11264 */
constexpr uint32_t kFbActive = kFbStride * kFbH;        /* 22528000 = 0x157c000 */

/* disp-ovl register layout [MAINLINE] wsl-patch-opdfb.py opd_ovl_sweep(). */
constexpr uint32_t kOvlEn        = 0x00c;   /* bit0 = OVL enable, bit22 = BYPASS_SHADOW (write-only use) */
constexpr uint32_t kOvlRoiSize   = 0x020;
constexpr uint32_t kOvlSrcCon    = 0x02c;   /* bits 0..3 = layer L0..L3 enable */
constexpr uint32_t kOvlLayerBase = 0x030;   /* per-layer block: 0x20 bytes */
constexpr uint32_t kOvlLayerStep = 0x020;
constexpr uint32_t kOvlLSizeOff  = 0x008;   /* SRC_SIZE */
constexpr uint32_t kOvlLAddrOff  = 0x010;   /* ADDR */
constexpr uint32_t kOvlLPitchOff = 0x014;   /* PITCH */
constexpr uint32_t kOvlNum       = 4;

/* Panel modes [MAINLINE] panel-opd2405-nt36532.c (from vendor .ko .rodata). */
struct PanelMode {
    const char *name;
    uint32_t    clockKhz;
    uint32_t    htotal;
    uint32_t    vtotal;     /* 0 = porch 未经 .rodata 复核，不推算刷新率 */
    const char *note;
};

constexpr PanelMode kPanelModes[] = {
    /* preferred: H 2800/2970/2998/3024 (hskew=1), V 2000/2026/2028/2224 */
    { "120Hz", 807045u, 3024u, 2224u, "preferred, DSC 8bpp" },
    /* H same, V 2000/4250/4252/4448 */
    { "60Hz",  807045u, 3024u, 4448u, "fallback,  DSC 8bpp" },
    /* clock 931104 kHz 经 .rodata 复核；porch 未进主线驱动（CG345 弃用 144Hz） */
    { "144Hz", 931104u,    0u,    0u, "clock only; porch VERIFY; needs DVFSRC vcore bump" },
};

/* ------------------------------------------------------------------------- */
/* MMIO + timer helpers (same shape as Tb375fcDispProbe.cpp)                 */
/* ------------------------------------------------------------------------- */

struct MappedIo {
    IOMemoryDescriptor *desc = nullptr;
    IOMemoryMap        *map  = nullptr;
    uintptr_t           va   = 0;
};

static bool map_io(uint64_t pa, size_t len, MappedIo &out) {
    out.desc = IOMemoryDescriptor::withPhysicalAddress(pa, len, kIODirectionInOut);
    if (!out.desc) return false;
    out.map = out.desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
    if (!out.map) {
        out.desc->release();
        out.desc = nullptr;
        return false;
    }
    out.va = (uintptr_t)out.map->getVirtualAddress();
    return out.va != 0;
}

static void unmap_io(MappedIo &m) {
    if (m.map)  { m.map->release();  m.map = nullptr; }
    if (m.desc) { m.desc->release(); m.desc = nullptr; }
    m.va = 0;
}

static inline uint32_t rd32(uintptr_t base, uint32_t off) {
    uint32_t v = *(volatile uint32_t *)(base + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

static inline uint64_t read_cntpct(void) {
    uint64_t v;
    __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(v));
    return v;
}

static inline uint64_t read_cntfrq(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v ? v : 13000000ULL;
}

/* ------------------------------------------------------------------------- */
/* Static facts: panel modes + firmware framebuffer geometry                 */
/* ------------------------------------------------------------------------- */

static void dump_modes(void) {
    for (unsigned i = 0; i < sizeof(kPanelModes) / sizeof(kPanelModes[0]); ++i) {
        const PanelMode &m = kPanelModes[i];
        if (m.vtotal && m.htotal) {
            uint64_t centi_hz = ((uint64_t)m.clockKhz * 100000ULL) /
                                ((uint64_t)m.htotal * (uint64_t)m.vtotal);
            IOLog("Opd2405Disp[PANEL]: %s clock=%u kHz H=%u V=%u -> %llu.%02llu Hz (%s)\n",
                  m.name, m.clockKhz, m.htotal, m.vtotal,
                  (unsigned long long)(centi_hz / 100ULL),
                  (unsigned long long)(centi_hz % 100ULL), m.note);
        } else {
            IOLog("Opd2405Disp[PANEL]: %s clock=%u kHz (H/V porch not in mainline driver) (%s)\n",
                  m.name, m.clockKhz, m.note);
        }
    }
}

static void dump_fb(void) {
    PE_Video video = {};
    if (PE_current_console(&video) != 0 || !video.v_baseAddr) {
        IOLog("Opd2405Disp[FB]: PE_current_console failed (no GOP handoff; expect %ux%u stride=%u @ 0x%llx)\n",
              kFbVisW, kFbH, kFbStride, (unsigned long long)kFbPhys);
        return;
    }
    IOLog("Opd2405Disp[FB]: base=0x%llx rowBytes=%u %ux%u depth=%u rotate=%u display=%u\n",
          (unsigned long long)video.v_baseAddr, (unsigned)video.v_rowBytes,
          (unsigned)video.v_width, (unsigned)video.v_height, (unsigned)video.v_depth,
          (unsigned)video.v_rotate, (unsigned)video.v_display);
    if ((uint64_t)video.v_baseAddr != kFbPhys)
        IOLog("Opd2405Disp[FB]: WARN base 0x%llx != expected 0x%llx (LK moved scanout? re-measure before GOP handoff)\n",
              (unsigned long long)video.v_baseAddr, (unsigned long long)kFbPhys);
    if (video.v_rowBytes != kFbStride)
        IOLog("Opd2405Disp[FB]: WARN rowBytes %u != expected %u (scan width %u)\n",
              (unsigned)video.v_rowBytes, kFbStride, kFbScanW);
    if (video.v_width != kFbVisW || video.v_height != kFbH)
        IOLog("Opd2405Disp[FB]: WARN geometry %ux%u != expected %ux%u\n",
              (unsigned)video.v_width, (unsigned)video.v_height, kFbVisW, kFbH);
    if (video.v_depth != kFbBpp)
        IOLog("Opd2405Disp[FB]: WARN depth %u != expected %u\n", (unsigned)video.v_depth, kFbBpp);
}

/* ------------------------------------------------------------------------- */
/* DSI register dump (offsets follow the MTK DSI block; tb375fc-verified)    */
/* ------------------------------------------------------------------------- */

static void dump_dsi(const char *tag, uintptr_t va) {
    IOLog("Opd2405Disp[%s]: START=0x%x STA=0x%x INTEN=0x%x INTSTA=0x%x CON=0x%x MODE=0x%x TXRX=0x%x PSCON=0x%x\n",
          tag, rd32(va, 0x00), rd32(va, 0x04), rd32(va, 0x08), rd32(va, 0x0c),
          rd32(va, 0x10), rd32(va, 0x14), rd32(va, 0x18), rd32(va, 0x1c));
    IOLog("Opd2405Disp[%s]: V=(VSA=%u VBP=%u VFP=%u VACT=%u) H=(HSA=%u HBP=%u HFP=%u BLLP=%u)\n",
          tag, rd32(va, 0x20), rd32(va, 0x24), rd32(va, 0x28), rd32(va, 0x2c),
          rd32(va, 0x50), rd32(va, 0x54), rd32(va, 0x58), rd32(va, 0x5c));
    IOLog("Opd2405Disp[%s]: PHY_TIM=(0x%08x 0x%08x 0x%08x 0x%08x) DBG0..3=(0x%08x 0x%08x 0x%08x 0x%08x)\n",
          tag, rd32(va, 0x110), rd32(va, 0x114), rd32(va, 0x118), rd32(va, 0x11c),
          rd32(va, 0x160), rd32(va, 0x164), rd32(va, 0x168), rd32(va, 0x16c));
    IOLog("Opd2405Disp[%s]: DBG4..8=(0x%08x 0x%08x 0x%08x 0x%08x 0x%08x)\n",
          tag, rd32(va, 0x170), rd32(va, 0x174), rd32(va, 0x178), rd32(va, 0x17c), rd32(va, 0x180));
    /* Raw ranges only: offsets 0x60..0x6c / 0xa0..0xa4 are not yet verified on OPD2405. */
    IOLog("Opd2405Disp[%s]: RAW 0x60..0x6c=(0x%08x 0x%08x 0x%08x 0x%08x) 0xa0..0xa4=(0x%08x 0x%08x)\n",
          tag, rd32(va, 0x60), rd32(va, 0x64), rd32(va, 0x68), rd32(va, 0x6c),
          rd32(va, 0xa0), rd32(va, 0xa4));
}

/* Raw dump of 8 dwords: used for blocks whose offsets are not yet mapped.    */
static void dump_raw(const char *tag, uintptr_t va) {
    IOLog("Opd2405Disp[%s]: RAW[0x00..0x1c]=(0x%08x 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x)\n",
          tag, rd32(va, 0x00), rd32(va, 0x04), rd32(va, 0x08), rd32(va, 0x0c),
          rd32(va, 0x10), rd32(va, 0x14), rd32(va, 0x18), rd32(va, 0x1c));
}

/* ------------------------------------------------------------------------- */
/* Live refresh measurement                                                  */
/* ------------------------------------------------------------------------- */

static void measure_refresh(uintptr_t dsi0_va) {
    /* VACT = visible lines per frame (expect 2000). The live line counter
     * (DSI_DBG2[12:0] on tb375fc) wraps near VACT -> 0 once per physical frame.
     * [VERIFY] DSI_DBG2 offset 0x168 / 13-bit width on OPD2405; the min/max
     * values printed below show immediately whether it looks like a line counter. */
    uint32_t vact = rd32(dsi0_va, 0x2c) & 0x1fffu;
    if (vact < 400u || vact > 4096u) {
        IOLog("Opd2405Disp[RATE]: VACT read 0x%x implausible, using panel height %u for wrap detect\n",
              rd32(dsi0_va, 0x2c), kFbH);
        vact = kFbH;
    }
    const uint32_t wrap_hi = vact - (vact / 4u);   /* 2000 -> 1500 */
    const uint32_t wrap_lo = vact / 4u;            /* 2000 -> 500  */

    const uint64_t cntfrq = read_cntfrq();
    uint64_t t_start_ns = 0, now_ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &t_start_ns);
    const uint64_t duration_ns = 180000000ULL; /* 180 ms */

    uint32_t prev_d2 = rd32(dsi0_va, 0x168) & 0x1fffu;
    uint32_t min_d2 = prev_d2, max_d2 = prev_d2;
    uint64_t wrap_ticks[64];
    unsigned wrap_cnt = 0;
    unsigned samples = 0;

    for (;;) {
        IODelay(25);
        absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
        if (now_ns - t_start_ns >= duration_ns) break;
        ++samples;
        uint32_t d2 = rd32(dsi0_va, 0x168) & 0x1fffu;
        if (d2 < min_d2) min_d2 = d2;
        if (d2 > max_d2) max_d2 = d2;
        if (prev_d2 > wrap_hi && d2 < wrap_lo && wrap_cnt < 64u) {
            wrap_ticks[wrap_cnt++] = read_cntpct();
        }
        prev_d2 = d2;
    }

    uint64_t period_us = 0, hz_milli = 0;
    if (wrap_cnt >= 2u) {
        uint64_t total_ticks = wrap_ticks[wrap_cnt - 1u] - wrap_ticks[0];
        uint64_t ticks_per_frame = total_ticks / (uint64_t)(wrap_cnt - 1u);
        if (ticks_per_frame > 0) {
            period_us = (ticks_per_frame * 1000000ULL) / cntfrq;
            hz_milli  = (cntfrq * 1000ULL + ticks_per_frame / 2u) / ticks_per_frame;
        }
    }

    IOLog("Opd2405Disp[RATE]: elapsed=%llu ms samples=%u cntfrq=%llu vact=%u d2_line=[%u..%u] wraps=%u period=%llu us (%llu.%03llu Hz)\n",
          (unsigned long long)((now_ns - t_start_ns) / 1000000ULL), samples,
          (unsigned long long)cntfrq, vact, min_d2, max_d2, wrap_cnt,
          (unsigned long long)period_us,
          (unsigned long long)(hz_milli / 1000ULL), (unsigned long long)(hz_milli % 1000ULL));
    IOLog("Opd2405Disp[RATE]: expected 120.000 Hz (8333 us) or 144.000 Hz (6944 us); tb375fc was 120 Hz / 6958 us\n");
}

/* ------------------------------------------------------------------------- */
/* OVL scanout sweep (read-only equivalent of opd_ovl_sweep() in mainline)   */
/* ------------------------------------------------------------------------- */

static void dump_ovl_all(void) {
    for (uint32_t i = 0; i < kOvlNum; ++i) {
        MappedIo ovl;
        if (!map_io(kOvlBase + 0x1000ULL * i, 0x1000, ovl)) {
            IOLog("Opd2405Disp[OVL%u]: map 0x%llx failed\n", i,
                  (unsigned long long)(kOvlBase + 0x1000ULL * i));
            continue;
        }
        uint32_t en  = rd32(ovl.va, kOvlEn);
        uint32_t con = rd32(ovl.va, kOvlSrcCon);
        uint32_t roi = rd32(ovl.va, kOvlRoiSize);
        IOLog("Opd2405Disp[OVL%u]: EN=0x%08x SRC_CON=0x%08x ROI_SIZE=0x%08x\n", i, en, con, roi);
        if ((en & 1u) && (con & 0xfu)) {
            for (uint32_t l = 0; l < 4u; ++l) {
                if (!(con & (1u << l))) continue;
                uint32_t lb    = kOvlLayerBase + kOvlLayerStep * l;
                uint32_t addr  = rd32(ovl.va, lb + kOvlLAddrOff);
                uint32_t size  = rd32(ovl.va, lb + kOvlLSizeOff);
                uint32_t pitch = rd32(ovl.va, lb + kOvlLPitchOff) & 0xffffu;
                IOLog("Opd2405Disp[OVL%u]:   L%u ADDR=0x%08x size=0x%08x pitch=%u%s\n",
                      i, l, addr, size, pitch,
                      (addr == (uint32_t)kFbPhys) ? "  <== scanout of the OPD2405 framebuffer" : "");
            }
        }
        unmap_io(ovl);
    }
    IOLog("Opd2405Disp[OVL]: note LK may keep an extra OVL layer (unlock warning) over 0x%llx; "
          "OVL blends by alpha byte, so CPU copies must force alpha=0xFF\n", (unsigned long long)kFbPhys);
}

} // namespace

extern "C" void opd2405_disp_probe(void);
extern "C" void opd2405_disp_probe(void) {
    uint32_t stage = 0;
    if (!PE_parse_boot_argn("disp", &stage, sizeof(stage)) || stage == 0u) {
        return;
    }
    IOLog("Opd2405Disp: read-only probe start (disp=%u)\n", stage);

    /* Static facts first: they must appear before any register dump. */
    dump_modes();
    IOLog("Opd2405Disp[FB]: expected base=0x%llx size=0x%x %ux%u scan=%u stride=%u %ubpp active=%u\n",
          (unsigned long long)kFbPhys, kFbSize, kFbVisW, kFbH, kFbScanW, kFbStride, kFbBpp, kFbActive);
    dump_fb();

    MappedIo dsi0, dsi1, mutex0, mmsys0;
    if (map_io(kDsi0Base, 0x1000, dsi0)) {
        dump_dsi("DSI0", dsi0.va);
        measure_refresh(dsi0.va);
        unmap_io(dsi0);
    } else {
        IOLog("Opd2405Disp: failed to map DSI0 @ 0x%llx\n", (unsigned long long)kDsi0Base);
    }

    if (map_io(kDsi1Base, 0x1000, dsi1)) {
        dump_dsi("DSI1", dsi1.va);
        unmap_io(dsi1);
    } else {
        IOLog("Opd2405Disp: failed to map DSI1 @ 0x%llx\n", (unsigned long long)kDsi1Base);
    }

    if (map_io(kMutex0Base, 0x1000, mutex0)) {
        IOLog("Opd2405Disp[MUTEX0]: INTEN=0x%08x INTSTA=0x%08x M0_EN=0x%08x M0_SOF=0x%08x M0_MOD0=0x%08x M0_MOD1=0x%08x\n",
              rd32(mutex0.va, 0x00), rd32(mutex0.va, 0x04), rd32(mutex0.va, 0x20),
              rd32(mutex0.va, 0x2c), rd32(mutex0.va, 0x30), rd32(mutex0.va, 0x34));
        unmap_io(mutex0);
    }

    if (map_io(kMmsys0Base, 0x1000, mmsys0)) {
        IOLog("Opd2405Disp[MMSYS0]: CG0=0x%08x CG1=0x%08x CG2=0x%08x\n",
              rd32(mmsys0.va, 0x100), rd32(mmsys0.va, 0x110), rd32(mmsys0.va, 0x1a0));
        unmap_io(mmsys0);
    }

    if (stage >= 2u) {
        dump_ovl_all();

        MappedIo dsc0, dsc1, pwm0;
        if (map_io(kDsc0Base, 0x1000, dsc0)) { dump_raw("DSC0", dsc0.va); unmap_io(dsc0); }
        if (map_io(kDsc1Base, 0x1000, dsc1)) { dump_raw("DSC1", dsc1.va); unmap_io(dsc1); }
        if (map_io(kPwm0Base, 0x1000, pwm0)) { dump_raw("PWM0", pwm0.va); unmap_io(pwm0); }
    }

    IOLog("Opd2405Disp: read-only probe done\n");
}
