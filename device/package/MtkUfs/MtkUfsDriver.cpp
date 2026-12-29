// SPDX-License-Identifier: BSD-2-Clause-Patent
// MtkUfs / NativeUfs — OPD2405 MT6897 的 IOKit 驱动骨架（P2 初始版本）。
//
// 当前阶段只实现“只读探针 + 接管 HCE/DME 状态诊断”，不发布 IOMedia、不提交命令队列：
//   native-ufs-probe=1 只读快照（CAP/VER/HCPID/IP_VER/IS/IE/HCS/HCE）
//   native-ufs-probe=2 追加 HCE 使能（XOUFS_CTRL |= 0x80 → HCE=1 → HCS.UCRDY）+ DME 链路状态读取 + 完成中断挂接
//   native-ufs-probe=3 追加在链路非 FAST/FASTAUTO 时显式尝试 DME_LINKSTARTUP（带 VS_SAVEPOWERCONTROL bit6 清零）
//   mtk-ufs-linkstartup=1 允许 probe=2 也尝试 LINKSTARTUP
//   mtk-ufs-refclk=1      链路 DME 读失败时尝试 REFCLK_CTRL 请求/应答握手
//   native-ufs-root=1     预留给根设备路径（本骨架只做 HCE + 链路诊断，随后返回）
// 默认（无上述参数）不触碰任何 MMIO，与 ShengUfs 的 default-off 行为一致。
//
// 约束（reports/p2-ufs-design.md §3）：禁 MCQ、禁 Hibern8/电源切换/复位、不碰 vemc 供电轨、不写 AHCI/AHIT。
// 命名 NativeUfs 是为了直接匹配 native-aes-personality.patch 在 XNU_NATIVE_UFS=1 时注册的 personality。
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/debug.h>
#include <machine/machine_routines.h>

#include "MtkUfsPlatform.h"

extern "C" IOReturn armcpu_spi_attach (uint32_t intid, bool edge, void (*handler) (void *), void *context,
                                       uint32_t *readback, uint64_t *router) __attribute__((weak_import));
extern "C" IOReturn armcpu_spi_mask (uint32_t intid, bool masked) __attribute__((weak_import));

// 诊断导出（与 ShengUfs 的 native_ufs_* 风格一致，供后续串口/进度页读取）
extern "C" {
volatile uint32_t native_ufs_probe_calls = 0;
volatile uint32_t native_ufs_mapped = 0;
volatile uint32_t native_ufs_status = 0;      // MtkUfs::Status 数值
volatile uint32_t native_ufs_ip_ver = 0;      // 归一后的 IP_VER（期望 0x10440000）
volatile uint32_t native_ufs_hce_before = 0;
volatile uint32_t native_ufs_hce_after = 0;
volatile uint32_t native_ufs_hcs_after = 0;
volatile uint32_t native_ufs_link_pwr = 0;    // DME_GET PA_PWRMODE
volatile uint32_t native_ufs_link_state = 0;  // MTK probe[31:28]
volatile uint32_t native_ufs_link_ready = 0;  // 1 = TX/RX FAST|FASTAUTO
volatile uint32_t native_ufs_irq_count = 0;
volatile uint32_t native_ufs_hcs_final = 0;
volatile uint32_t native_ufs_refclk_before = 0;
volatile uint32_t native_ufs_refclk_after = 0;
volatile uint32_t native_ufs_refclk_status = 0;
volatile uint32_t native_ufs_cap = 0;
volatile uint32_t native_ufs_mtk_probe = 0;
volatile uint32_t native_ufs_phy_map_ok = 0;
volatile uint32_t native_ufs_phy_8c_before = 0;
volatile uint32_t native_ufs_phy_8c_after = 0;
volatile uint32_t native_ufs_phy_b44_before = 0;
volatile uint32_t native_ufs_phy_b44_after = 0;
// wpfix19 step-by-step clean diagnostics
volatile uint32_t native_ufs_ahit_before = 0, native_ufs_ie_before = 0, native_ufs_is_before = 0;
volatile uint32_t native_ufs_t1_st = 0, native_ufs_t1_res = 0, native_ufs_t1_arg2 = 0, native_ufs_t1_is = 0, native_ufs_t1_sawerr = 0;
volatile uint32_t native_ufs_rst_st = 0, native_ufs_rst_res = 0, native_ufs_en_st = 0, native_ufs_en_res = 0;
volatile uint32_t native_ufs_t2_st = 0, native_ufs_t2_res = 0, native_ufs_t2_is = 0;
volatile uint32_t native_ufs_peer_st = 0, native_ufs_peer_res = 0, native_ufs_peer_val = 0, native_ufs_peer_is = 0;
volatile uint32_t native_ufs_e48_final = 0, native_ufs_e38_final = 0;
// wpfix20 SMC power-up + link tracking
volatile uint32_t native_ufs_smc_x0[10] = {0};
volatile uint32_t native_ufs_smc_x1[10] = {0};
volatile uint32_t native_ufs_phy8c_pre = 0, native_ufs_phy8c_post = 0, native_ufs_phyb44_post = 0;
volatile uint32_t native_ufs_hcs_init2 = 0;
// wpfix21 GPT panel data (C-linkage, read by pcb.c fbcon panel)
volatile uint32_t opd_gpt_line_count = 0;
char opd_gpt_lines[24][128];
volatile uint32_t opd_gpt_reached = 0;
volatile uint32_t opd_utrl_hcs = 0;
}

class NativeUfs : public IOService {
  OSDeclareDefaultStructors (NativeUfs)
  OSSharedPtr<IOMemoryMap> fMap;
  MtkUfs::UfsPort fPort{};
  uintptr_t fBase = 0;
  bool fIrqAttached = false;

  bool mapController (void);
  void buildPort (void);
  void runProbe (unsigned probe, unsigned rootMode);

  static uint32_t mmioRead32 (void *ctx, uint32_t offset);
  static void mmioWrite32 (void *ctx, uint32_t offset, uint32_t value);
  static uint64_t ticks (void *ctx);
  static void delayUs (void *ctx, uint32_t us);
  static void interruptEntry (void *ctx);

public:
  IOService *probe (IOService *provider, SInt32 *score) override;
  bool start (IOService *provider) override;
  void stop (IOService *provider) override;
};

OSDefineMetaClassAndStructors (NativeUfs, IOService)

uint32_t NativeUfs::mmioRead32 (void *ctx, uint32_t offset)
{
  const uintptr_t base = reinterpret_cast<uintptr_t> (ctx);
  return *reinterpret_cast<volatile uint32_t *> (base + offset);
}

void NativeUfs::mmioWrite32 (void *ctx, uint32_t offset, uint32_t value)
{
  const uintptr_t base = reinterpret_cast<uintptr_t> (ctx);
  *reinterpret_cast<volatile uint32_t *> (base + offset) = value;
  __asm__ volatile ("dsb sy" ::: "memory"); // 保证寄存器写入对控制器可见（与 Linux writel 的屏障语义一致）
}

uint64_t NativeUfs::ticks (void *)
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds (mach_absolute_time (), &ns);
  return ns;
}

void NativeUfs::delayUs (void *, uint32_t us)
{
  // 平台胶水只在启动/接管阶段使用，时间很短（10 µs 级轮询、总计数 ms）；直接用 IODelay，
  // 不依赖调度器/定时器是否就绪。传输阶段再按 CompletionWait.h 的 hybrid polling 替换。
  IODelay (us);
}

void NativeUfs::interruptEntry (void *ctx)
{
  NativeUfs *self = static_cast<NativeUfs *> (ctx);
  if (!self || !self->fBase) return;
  const uint32_t is = self->fPort.read32 (self->fPort.ctx, MtkUfs::kRegIs);
  if (!is) return;
  // 骨架阶段尚无传输槽：确认并清除全部已置位状态，避免 level 中断风暴。
  // 注意：不能吞掉错误证据 —— 记录到计数/导出变量，后续由传输层在命令上下文里消费。
  self->fPort.write32 (self->fPort.ctx, MtkUfs::kRegIs, is);
  __atomic_add_fetch (&native_ufs_irq_count, 1U, __ATOMIC_RELAXED);
}

/* Pure MMIO UFS MPHY wake-up, copied from Linux drivers/phy/mediatek/phy-mtk-ufs.c
 * ufs_mtk_phy_set_active() (mainline on this board maps ufsphy@112a0000 64KB and has no
 * clock/reset framework gates: phy_power_on() IS these register writes). No SMC. */

extern "C" void opd_smc_trace_update(uint32_t idx, uint32_t stage, uint32_t x0v, uint32_t x1v);

// SiP SMC64 Fast call: MTK_SIP_UFS_CONTROL = 0xC2000276.
// Clobbers x0-x17 so compiler never reuses caller-saved regs modified by ATF.
static void opdUfsSmcCall(uint64_t subCmd, uint64_t arg2, uint64_t arg3, uint32_t slot)
{
  if (slot < 10) opd_smc_trace_update(slot, 0, 0, 0);
  register uint64_t r0 __asm__("x0") = 0xC2000276ULL;
  register uint64_t r1 __asm__("x1") = subCmd;
  register uint64_t r2 __asm__("x2") = arg2;
  register uint64_t r3 __asm__("x3") = arg3;
  __asm__ volatile (
      "smc #0\n\t"
      : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3)
      :
      : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory", "cc");
  uint64_t x0v = r0, x1v = r1;
  if (slot < 10) {
    native_ufs_smc_x0[slot] = static_cast<uint32_t>(x0v);
    native_ufs_smc_x1[slot] = static_cast<uint32_t>(x1v);
    opd_smc_trace_update(slot, 1, native_ufs_smc_x0[slot], native_ufs_smc_x1[slot]);
  }
}

// Clean UIC command helper for diagnostics: clears ALL IS bits before issue, never lets a
// stale UIC_ERROR bit poison subsequent commands, waits for UCCS (like Linux), records full UCMDARG2.
struct DiagUicOut {
  uint32_t st;       // 0=UCCS&r0, 1=UCCS&r!=0, 2=timeout(no err seen), 3=UIC_ERROR>10ms without UCCS, 4=timeout after UIC_ERROR
  uint32_t res;      // UCMDARG2[7:0] at completion/exit
  uint32_t arg2;     // full UCMDARG2
  uint32_t is;       // raw IS at exit (before final clear)
  uint32_t val;      // UCMDARG3 at exit
  uint32_t sawerr;   // whether IS.UIC_ERROR (0x4) was observed during wait
  uint32_t e48;      // REG_UIC_ERROR_CODE_DME (0x48) read at exit
};

static uint32_t stDmeGetRaw (const MtkUfs::UfsPort &port, uint32_t attr);
static uint32_t stDmeSetRaw (const MtkUfs::UfsPort &port, uint32_t attr, uint32_t val);

static DiagUicOut diagUic (const MtkUfs::UfsPort &port, uint32_t cmd, uint32_t arg1, uint32_t arg2, uint32_t arg3, uint32_t timeoutUs)
{
  DiagUicOut o = {};
  using namespace MtkUfs;
  port.write32 (port.ctx, kRegIs, 0xffffffffU);
  port.delayUs (port.ctx, 10U);
  port.write32 (port.ctx, kRegUicArg1, arg1);
  port.write32 (port.ctx, kRegUicArg2, arg2);
  port.write32 (port.ctx, kRegUicArg3, arg3);
  port.write32 (port.ctx, kRegUicCmd, cmd & 0xFFU);
  __asm__ volatile ("dsb sy" ::: "memory");

  const uint64_t start = port.ticks (port.ctx);
  uint64_t errStart = 0;
  uint32_t isNow = 0;
  uint32_t exitReason = 4; // 4 = timeout initially
  for (;;) {
    isNow = port.read32 (port.ctx, kRegIs);
    if (isNow & kIsUccs) {
      o.sawerr = (isNow & kIsUicError) ? 1U : o.sawerr;
      exitReason = 0; // completed
      break;
    }
    if (isNow & kIsUicError) {
      if (!o.sawerr) {
        o.sawerr = 1U;
        errStart = port.ticks (port.ctx);
      } else if (port.ticks (port.ctx) - errStart > 10000000ULL) {
        exitReason = 3; // hard UIC error, no UCCS after 10ms
        break;
      }
    }
    const uint64_t elapsedUs = (port.ticks (port.ctx) - start) / 1000ULL;
    if (elapsedUs >= timeoutUs) {
      exitReason = 4; // timeout
      break;
    }
    port.delayUs (port.ctx, 20U);
  }

  o.is = isNow;
  o.arg2 = port.read32 (port.ctx, kRegUicArg2);
  o.res = o.arg2 & 0xFFU;
  o.val = port.read32 (port.ctx, kRegUicArg3);
  o.e48 = port.read32 (port.ctx, 0x48U);
  // Always clear IS completely so next command starts clean.
  port.write32 (port.ctx, kRegIs, 0xffffffffU);

  if (exitReason == 0) o.st = (o.res == 0U) ? 0U : 1U;
  else if (exitReason == 3) o.st = 3U;
  else o.st = (o.sawerr || exitReason == 3) ? 4U : 2U;
  return o;
}

static uint32_t stDmeGetRaw (const MtkUfs::UfsPort &port, uint32_t attr)
{
  DiagUicOut r = diagUic (port, MtkUfs::kUicCmdDmeGet, (attr & 0xFFFFU) << 16, 0, 0, 100000U);
  return (r.st == 0U) ? r.val : 0xdead0000U;
}
static uint32_t stDmeSetRaw (const MtkUfs::UfsPort &port, uint32_t attr, uint32_t val)
{
  DiagUicOut r = diagUic (port, MtkUfs::kUicCmdDmeSet, (attr & 0xFFFFU) << 16, 0, val, 100000U);
  return r.st;
}

struct StPmcRes { uint32_t dmeRes, upmcrs, pwrAfter, msWait, sawUpms; };
static StPmcRes stPmcSetMode (const MtkUfs::UfsPort &port, uint32_t mode)
{
  StPmcRes out = {0xffU, 0xffU, 0U, 0U, 0U};
  using namespace MtkUfs;
  port.write32 (port.ctx, kRegIs, 0xffffffffU);
  __asm__ volatile ("dsb sy" ::: "memory");
  port.write32 (port.ctx, kRegUicArg1, 0x15710000U);
  port.write32 (port.ctx, kRegUicArg2, 0U);
  port.write32 (port.ctx, kRegUicArg3, mode);
  __asm__ volatile ("dsb sy" ::: "memory");
  port.write32 (port.ctx, kRegUicCmd, 0x02U); // UIC_CMD_DME_SET
  __asm__ volatile ("dsb sy" ::: "memory");

  uint64_t t0 = 0, hz = 0;
  __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t0));
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
  if (hz < 1000000ULL || hz > 100000000ULL) hz = 13000000ULL;
  auto nowTicks = []() -> uint64_t { uint64_t v; __asm__ volatile("mrs %0, cntpct_el0" : "=r"(v)); return v; };
  bool gotUccs = false;
  for (;;) {
    uint32_t is = port.read32 (port.ctx, kRegIs);
    if ((is & kIsUccs) && !gotUccs) {
      gotUccs = true;
      out.dmeRes = port.read32 (port.ctx, kRegUicArg2) & 0xFFU;
      port.write32 (port.ctx, kRegIs, kIsUccs); // clear ONLY UCCS, never wipe UPMS bit 0x10
      __asm__ volatile ("dsb sy" ::: "memory");
      if (out.dmeRes != 0U) break;             // synchronous ConfigResultCode error: no UPMS coming
    }
    if (is & 0x10U) {                          // IS.UPMS: UIC Power Mode Status change completed
      uint32_t hcs = port.read32 (port.ctx, kRegHcs);
      out.upmcrs = (hcs >> 8) & 0x7U;
      out.sawUpms = 1U;
      port.write32 (port.ctx, kRegIs, 0x10U);
      __asm__ volatile ("dsb sy" ::: "memory");
      break;
    }
    uint64_t elMs = (nowTicks () - t0) * 1000ULL / hz;
    if (elMs >= 1500ULL) break;
    port.delayUs (port.ctx, 2000U);
  }
  out.msWait = (uint32_t)((nowTicks () - t0) * 1000ULL / hz);
  out.pwrAfter = stDmeGetRaw (port, 0x1571U);
  return out;
}

bool NativeUfs::mapController (void)
{
  IODeviceMemory *memory = IODeviceMemory::withRange (MtkUfs::kUfshciBase, MtkUfs::kUfshciSize);
  if (!memory) return false;
  fMap = OSSharedPtr<IOMemoryMap> (memory->map (kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
  memory->release ();
  if (!fMap) return false;
  fBase = static_cast<uintptr_t> (fMap->getVirtualAddress ());
  return fBase != 0;
}

void NativeUfs::buildPort (void)
{
  fPort.ctx = reinterpret_cast<void *> (fBase);
  fPort.read32 = &NativeUfs::mmioRead32;
  fPort.write32 = &NativeUfs::mmioWrite32;
  fPort.ticks = &NativeUfs::ticks;
  fPort.delayUs = &NativeUfs::delayUs;
}

static IOMemoryMap *s_phyMap20 = nullptr;

// ============================================================================
// wpfix22: Read-only UTP/SCSI multi-LUN capacity + GPT reader
// Fixes from wpfix21:
//  - UPIU header byte 6 = response (0 ok), byte 7 = SCSI status (0 GOOD, 2 CHECK COND)
//  - PRD segment length rounded up to 64-byte multiple (tiny 8B RDCAP now DMA-safe)
//  - Automatic retry (up to 4x) on CHECK CONDITION / BUSY; record 1st sense key/ASC
//  - REPORT LUNS + probe LUN 0..3; locate userdata/super/boot_a on whichever LUN
// 100% read-only on storage (only NOP, INQUIRY, REPORT LUNS, RDCAP10, READ(10)).
// ============================================================================
extern "C" uint64_t opd_kvtophys (unsigned long va) __asm__ ("_kvtophys");
extern "C" void *opd_IOMallocAligned (unsigned long size, unsigned long align) __asm__ ("_IOMallocAligned");
extern "C" int opd_k_snprintf (char *buf, unsigned long sz, const char *fmt, ...) __asm__ ("_snprintf");
extern "C" void opd_draw_gpt_panel (void);
extern "C" int opd_csr_check (unsigned int mask) __asm__("_csr_check");
extern volatile int opd_sysos_mnt_status;

namespace {

enum : uint32_t {
  kStBufBytes   = 0x20000U,
  kStUcdOff     = 0x4000U,
  kStDataOff    = 0x8000U,
  kStRspOff     = 512U,
  kStPrdtOff    = 1024U,
  kStMaxData    = 65536U,
  kStMaxPrds    = 32U,
  kUtrlDoorbell = 0x58U,
  kUtrlClr      = 0x5CU,
  kUtrlRsr      = 0x60U,
  kHcsUtrlrdy   = 0x2U,
  kFatalIs      = 0x00071880U
};

struct StResult {
  uint32_t ok, ocs, rt, b6, b7, b8;
  uint32_t skey, asc, ascq;
  uint32_t fkey, fasc, tries;   // first-attempt sense key / ASC and total attempts
  uint32_t isLast, dbSeen, polls;
};

struct PInfo {
  uint32_t lun, idx, bs, rank;
  uint64_t first, last;
  char nm[20];
};

static PInfo s_parts[192];
static unsigned s_nparts = 0;

// Shared UTRL slot-0 DMA region & serialization lock (UTRLBA is programmed to s_gDmaVa once).
static uint8_t *s_gDmaVa = nullptr;
static uint64_t s_gUcdPa = 0;
static MtkUfs::UfsPort *s_gPort = nullptr;
static IOLock *s_ioLock = nullptr;
volatile uint32_t opd_blk_scsi_reads = 0;
volatile uint32_t opd_blk_scsi_fails = 0;
volatile uint32_t opd_blk_last_status = 0;
extern "C" {
extern volatile uint64_t native_ufs_block_reads;
extern volatile uint64_t native_ufs_block_failures;
}

static inline uint64_t stCntPct (void)
{
  uint64_t v;
  __asm__ volatile ("mrs %0, cntpct_el0" : "=r" (v));
  return v;
}
static inline uint64_t stFrqHz (void)
{
  uint64_t f;
  __asm__ volatile ("mrs %0, cntfrq_el0" : "=r" (f));
  return (f < 1000000ULL || f > 100000000ULL) ? 13000000ULL : f;
}

extern "C" {
volatile uint64_t opd_ufs_rd_cnt = 0;
volatile uint64_t opd_ufs_rd_us_sum = 0;
volatile uint64_t opd_ufs_rd_us_max = 0;
volatile uint64_t opd_ufs_tot_us_sum = 0;
volatile uint64_t opd_ufs_lk_us_sum = 0;
volatile uint64_t opd_ufs_cp_us_sum = 0;
volatile uint32_t opd_ufs_pwr_pre = 0, opd_ufs_pwr_post = 0;
volatile uint32_t opd_ufs_gear_tx_pre = 0, opd_ufs_gear_rx_pre = 0;
volatile uint32_t opd_ufs_gear_tx_post = 0, opd_ufs_gear_rx_post = 0;
volatile uint32_t opd_ufs_sw_res = 0xdeadbeefU;
volatile uint32_t opd_ufs_spc_pre = 0;
volatile uint32_t opd_ufs_e48_last = 0;
volatile uint32_t opd_ufs_cfg_nib = 0;
volatile uint32_t opd_ufs_upmcrs = 0;
volatile uint32_t opd_ufs_ms_wait = 0;
volatile uint32_t opd_ufs_dme_res = 0;
}

static void stDcCivac (const void *p, size_t len)
{
  uintptr_t a = reinterpret_cast<uintptr_t> (p) & ~uintptr_t (63);
  uintptr_t end = reinterpret_cast<uintptr_t> (p) + len;
  for (; a < end; a += 64) __asm__ volatile ("dc civac, %0" :: "r" (a) : "memory");
  __asm__ volatile ("dsb sy" ::: "memory");
}

static void stDcIvac (const void *p, size_t len)
{
  __asm__ volatile ("dsb sy" ::: "memory");
  uintptr_t a = reinterpret_cast<uintptr_t> (p) & ~uintptr_t (63);
  uintptr_t end = reinterpret_cast<uintptr_t> (p) + len;
  for (; a < end; a += 64) __asm__ volatile ("dc ivac, %0" :: "r" (a) : "memory");
  __asm__ volatile ("dsb sy" ::: "memory");
}

static void stPutBe32 (uint8_t *p, uint32_t v)
{
  p[0] = static_cast<uint8_t> (v >> 24);
  p[1] = static_cast<uint8_t> (v >> 16);
  p[2] = static_cast<uint8_t> (v >> 8);
  p[3] = static_cast<uint8_t> (v);
}

static uint32_t stBe32 (const uint8_t *p)
{
  return (static_cast<uint32_t> (p[0]) << 24) | (static_cast<uint32_t> (p[1]) << 16) |
         (static_cast<uint32_t> (p[2]) << 8) | static_cast<uint32_t> (p[3]);
}

static uint64_t stLe64 (const uint8_t *p)
{
  uint64_t v = 0;
  for (unsigned i = 0; i < 8; ++i) v |= static_cast<uint64_t> (p[i]) << (8U * i);
  return v;
}

static uint32_t stLe32 (const uint8_t *p)
{
  return static_cast<uint32_t> (p[0]) | (static_cast<uint32_t> (p[1]) << 8) |
         (static_cast<uint32_t> (p[2]) << 16) | (static_cast<uint32_t> (p[3]) << 24);
}

extern "C" {
volatile uint64_t g_opd_ufs_lk_enter_pct = 0;
volatile uint32_t g_opd_ufs_lk_owner_kind = 0;
volatile uint32_t g_opd_ufs_lk_lba = 0;
volatile uint32_t g_opd_ufs_lk_blocks = 0;
volatile uint32_t g_opd_ufs_lk_lun = 0;
volatile uint64_t g_opd_ufs_cur_start_pct = 0;
volatile uint32_t g_opd_ufs_cur_lba = 0;
volatile uint32_t g_opd_ufs_cur_blocks = 0;
volatile uint32_t g_opd_ufs_cur_lun = 0;
volatile uint64_t g_opd_ufs_cur_op = 0;
volatile uint32_t g_opd_ufs_fail_fast_cnt = 0;
volatile uint32_t g_opd_ufs_timeout_cnt = 0;
volatile uint32_t g_opd_ufs_ok_cnt = 0;
volatile uint32_t g_opd_ufs_scsi_err_cnt = 0;
volatile uint32_t g_opd_ufs_last_is = 0;
volatile uint32_t g_opd_ufs_last_db = 0;
volatile uint32_t g_opd_ufs_last_ocs = 15;
volatile uint32_t g_opd_ufs_last_polls = 0;
volatile uint32_t g_opd_ufs_to_lba = 0;
volatile uint32_t g_opd_ufs_to_op = 0;
}

extern "C" void opd_ufs_mmio_diag(uint32_t *out)
{
  if (!out) return;
  out[0] = 0xffffffffU;
  out[1] = 0xffffffffU;
  if (!s_gPort) return;
  out[0] = s_gPort->read32 (s_gPort->ctx, kUtrlDoorbell);
  out[1] = s_gPort->read32 (s_gPort->ctx, 0x20U);
}

static volatile uint32_t s_utp_lock = 0;
static StResult stRunCmdOnce_locked (MtkUfs::UfsPort &port, uint8_t *dmaVa, uint64_t ucdPa,
                              bool isNop, uint8_t lun, const uint8_t *cdb, unsigned cdbLen,
                              uint32_t direction, uint32_t dataBytes, uint32_t timeoutMs)
{
  StResult r{};
  r.ocs = 15;
  r.b6 = r.b7 = r.b8 = 0xff;
  r.skey = r.asc = r.ascq = 0xff;
  r.fkey = r.fasc = 0xff;
  r.tries = 1;
  if (dataBytes > kStMaxData || (dataBytes & 3U) || cdbLen > 16U || (!dataBytes && direction != 0)) return r;
  if (direction && !dataBytes) return r;
  __atomic_store_n (&g_opd_ufs_cur_start_pct, stCntPct (), __ATOMIC_RELAXED);
  __atomic_store_n (&g_opd_ufs_cur_lun, (uint32_t)lun, __ATOMIC_RELAXED);
  __atomic_store_n (&g_opd_ufs_cur_op, isNop ? 3ULL : (direction == 1U ? 2ULL : 1ULL), __ATOMIC_RELAXED);
  if (!isNop && (cdb[0] == 0x28U || cdb[0] == 0x2AU)) {
    __atomic_store_n (&g_opd_ufs_cur_lba, ((uint32_t)cdb[2] << 24) | ((uint32_t)cdb[3] << 16) | ((uint32_t)cdb[4] << 8) | (uint32_t)cdb[5], __ATOMIC_RELAXED);
    __atomic_store_n (&g_opd_ufs_cur_blocks, ((uint32_t)cdb[7] << 8) | (uint32_t)cdb[8], __ATOMIC_RELAXED);
  } else {
    __atomic_store_n (&g_opd_ufs_cur_lba, 0U, __ATOMIC_RELAXED);
    __atomic_store_n (&g_opd_ufs_cur_blocks, 0U, __ATOMIC_RELAXED);
  }

  uint8_t *utrd = dmaVa;
  uint8_t *ucd = dmaVa + kStUcdOff;
  uint8_t *data = dmaVa + kStDataOff;

  uint32_t db0 = port.read32 (port.ctx, kUtrlDoorbell);
  uint32_t is0 = port.read32 (port.ctx, 0x20U);
  r.isLast = is0;
  if ((db0 & 1U) || (is0 & kFatalIs)) {
    __atomic_store_n (&g_opd_ufs_last_db, db0, __ATOMIC_RELAXED);
    __atomic_store_n (&g_opd_ufs_last_is, is0, __ATOMIC_RELAXED);
    __atomic_store_n (&g_opd_ufs_last_ocs, 15U, __ATOMIC_RELAXED);
    __atomic_fetch_add (&g_opd_ufs_fail_fast_cnt, 1U, __ATOMIC_RELAXED);
    return r;
  }

  volatile uint32_t *uw = reinterpret_cast<volatile uint32_t *> (utrd);
  for (unsigned i = 0; i < 8; ++i) uw[i] = 0;
  volatile uint32_t *cw = reinterpret_cast<volatile uint32_t *> (ucd);
  for (unsigned i = 0; i < (kStPrdtOff + kStMaxPrds * 16U) / 4U; ++i) cw[i] = 0;
  if (dataBytes && direction != 1U && direction != 2U) { /* WP52: NEVER zero write(H2D) buffer pre-filled by caller; skip pure reads too */
    volatile uint32_t *dw = reinterpret_cast<volatile uint32_t *> (data);
    uint32_t words = (dataBytes + 3U) / 4U;
    for (uint32_t i = 0; i < words; ++i) dw[i] = 0;
  }

  if (isNop) {
    ucd[0] = 0x00U;
    ucd[3] = 0x01U;
  } else {
    ucd[0] = 0x01U;
    ucd[1] = direction == 2 ? 0x40U : (direction == 1 ? 0x20U : 0x00U);
    ucd[2] = lun;
    ucd[3] = 0x01U;
    ucd[4] = 0x00U;
    stPutBe32 (ucd + 12, dataBytes);
    for (unsigned i = 0; i < cdbLen; ++i) ucd[16 + i] = cdb[i];
  }

  uw[0] = 0x10000000U | (direction << 25);
  uw[2] = 0x0fU;
  uw[4] = static_cast<uint32_t> (ucdPa);
  uw[5] = static_cast<uint32_t> (ucdPa >> 32);
  uw[6] = (512U >> 2) | ((kStRspOff >> 2) << 16);

  uint32_t prdCount = 0;
  if (dataBytes) {
    uint32_t off = 0;
    uint32_t *prd = reinterpret_cast<uint32_t *> (ucd + kStPrdtOff);
    while (off < dataBytes) {
      uint32_t rem = dataBytes - off;
      uint32_t seg = rem > 4096U ? 4096U : rem;
      uint32_t segPrd = (seg + 63U) & ~63U;      // PRD size rounded up to 64B (buffer has 64 KiB)
      if (segPrd > 4096U) segPrd = 4096U;
      if (off + segPrd > kStMaxData || !seg || prdCount >= kStMaxPrds) return r;
      uint64_t pa = opd_kvtophys (reinterpret_cast<unsigned long> (data) + off);
      if (!pa || (pa & 3ULL)) return r;
      uint32_t idx = prdCount * 4U;
      prd[idx] = static_cast<uint32_t> (pa);
      prd[idx + 1] = static_cast<uint32_t> (pa >> 32);
      prd[idx + 2] = 0;
      prd[idx + 3] = segPrd - 1U;
      ++prdCount;
      off += seg;
    }
  }
  uw[7] = prdCount | ((kStPrdtOff >> 2) << 16);

  stDcCivac (utrd, 64);
  stDcCivac (ucd, kStPrdtOff + (prdCount ? prdCount * 16U : 16U));
  if (dataBytes) stDcCivac (data, dataBytes + (dataBytes < 64U ? (64U - dataBytes) : 0U));

  port.write32 (port.ctx, 0x20U, 1U);
  __asm__ volatile ("dsb sy" ::: "memory");
  port.write32 (port.ctx, kUtrlDoorbell, 1U);
  __asm__ volatile ("dsb sy" ::: "memory");

  uint32_t maxIter = timeoutMs * 50U;
  if (maxIter > 200000U) maxIter = 200000U;
  uint32_t isAcc = 0, dbAcc = 0;
  bool done = false;
  /* WP45: pure cntpct spin of ~20us per poll instead of IODelay(20) which blocks thread on timer */
  uint64_t spinStep = stFrqHz () / 50000ULL;
  if (spinStep < 32ULL) spinStep = 32ULL;
  uint64_t nextTick = stCntPct () + spinStep;
  for (uint32_t it = 0; it < maxIter; ++it) {
    uint32_t db = port.read32 (port.ctx, kUtrlDoorbell);
    uint32_t is = port.read32 (port.ctx, 0x20U);
    isAcc |= is;
    dbAcc |= db;
    r.polls = it + 1U;
    r.isLast = is;
    if (is & kFatalIs) break;
    if (!(db & 1U)) {
      stDcIvac (utrd, 64);
      uint32_t ocs = *reinterpret_cast<volatile uint32_t *> (utrd + 8) & 0xffU;
      if (ocs != 15U) { r.ocs = ocs; done = true; break; }
    }
    uint64_t nowp = stCntPct ();
    if (nextTick > nowp) {
      while (stCntPct () < nextTick) { __asm__ volatile ("nop"); }
    }
    nextTick += spinStep;
    if (nextTick < nowp) nextTick = nowp + spinStep;
  }
  r.dbSeen = dbAcc;
  r.isLast = isAcc;
  __atomic_store_n (&g_opd_ufs_last_db, dbAcc, __ATOMIC_RELAXED);
  __atomic_store_n (&g_opd_ufs_last_is, isAcc, __ATOMIC_RELAXED);
  __atomic_store_n (&g_opd_ufs_last_polls, r.polls, __ATOMIC_RELAXED);
  if (!done) {
    __atomic_store_n (&g_opd_ufs_to_lba, __atomic_load_n (&g_opd_ufs_cur_lba, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
    __atomic_store_n (&g_opd_ufs_to_op, (uint32_t)__atomic_load_n (&g_opd_ufs_cur_op, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
    __atomic_fetch_add (&g_opd_ufs_timeout_cnt, 1U, __ATOMIC_RELAXED);
    return r;
  }

  stDcIvac (ucd, kStUcdOff);
  if (dataBytes) stDcIvac (data, dataBytes + 64U);

  const uint8_t *rsp = ucd + kStRspOff;
  r.rt = rsp[0];
  r.b6 = rsp[6];    // UPIU response field: 0 = success
  r.b7 = rsp[7];    // SCSI status byte: 0 = GOOD, 2 = CHECK CONDITION
  r.b8 = rsp[8];    // EHS length
  uint32_t slen = (static_cast<uint32_t> (rsp[32]) << 8) | rsp[33];
  if (slen >= 3U && slen <= 64U) {
    const uint8_t *sense = rsp + 34;
    uint8_t st0 = static_cast<uint8_t> (sense[0] & 0x7fU);
    if (st0 == 0x70U || st0 == 0x71U) {
      r.skey = sense[2] & 0x0fU;
      if (slen >= 14U) { r.asc = sense[12]; r.ascq = sense[13]; }
    } else if (st0 == 0x72U || st0 == 0x73U) {
      r.skey = sense[1] & 0x0fU;
      r.asc = sense[2];
      if (slen >= 4U) r.ascq = sense[3];
    }
  }
  r.ok = (r.ocs == 0U) && (r.b6 == 0U) && (isNop ? (r.rt == 0x20U) : (r.rt == 0x21U && r.b7 == 0U));
  __atomic_store_n (&g_opd_ufs_last_ocs, (uint32_t)r.ocs, __ATOMIC_RELAXED);
  if (r.ok) __atomic_fetch_add (&g_opd_ufs_ok_cnt, 1U, __ATOMIC_RELAXED);
  else __atomic_fetch_add (&g_opd_ufs_scsi_err_cnt, 1U, __ATOMIC_RELAXED);
  return r;
}

// Wrap with CHECK CONDITION / BUSY retry (handles UNIT ATTENTION after RST_n/DME_RESET)
static StResult stRunCmdOnce (MtkUfs::UfsPort &port, uint8_t *dmaVa, uint64_t ucdPa,
                              bool isNop, uint8_t lun, const uint8_t *cdb, unsigned cdbLen,
                              uint32_t direction, uint32_t dataBytes, uint32_t timeoutMs)
{
  return stRunCmdOnce_locked (port, dmaVa, ucdPa, isNop, lun, cdb, cdbLen, direction, dataBytes, timeoutMs);
}

extern "C" void opd_logbuf_raw_write(const char *);
static volatile uint32_t s_opd_scsi_err_log_cnt = 0;

static void opd_scsi_log_fail (uint32_t lun, uint32_t lba, uint32_t blks, const StResult &r, uint32_t attempt)
{
  uint32_t idx = __atomic_fetch_add (&s_opd_scsi_err_log_cnt, 1U, __ATOMIC_RELAXED);
  if (idx >= 80U) return;
  uint32_t vals[10] = { lun, lba, blks, attempt, r.ocs, r.b6, r.b7, r.asc, r.ascq, r.isLast };
  char line[220];
  static const char hex[] = "0123456789abcdef";
  char *p = line;
  const char *tag = "OPD_SCSI_FAIL ";
  while (*tag) *p++ = *tag++;
  for (unsigned f = 0; f < 10; ++f) {
    uint32_t v = vals[f];
    *p++ = (f < 3U || f == 3U) ? 'd' : 'h';
    if (f < 4U) {
      char tmp[12]; int n = 0;
      if (!v) tmp[n++] = '0';
      while (v) { tmp[n++] = (char)('0' + (v % 10U)); v /= 10U; }
      while (n) *p++ = tmp[--n];
    } else {
      *p++ = '0'; *p++ = 'x';
      bool started = false; for (int s = 7; s >= 0; --s) { uint8_t nn = (v >> (s * 4)) & 0xFU; if (nn || s == 0 || started) { started = true; *p++ = hex[nn]; } }
    }
    *p++ = ' ';
  }
  *p++ = '\n'; *p = 0;
  opd_logbuf_raw_write (line);
}

static StResult stRetry (MtkUfs::UfsPort &port, uint8_t *dmaVa, uint64_t ucdPa,
                         uint8_t lun, const uint8_t *cdb, unsigned cdbLen,
                         uint32_t dataBytes, uint32_t timeoutMs)
{
  StResult last{};
  last.fkey = last.fasc = 0xff;
  last.tries = 0;
  uint32_t fk = 0xff, fa = 0xff, ft = 0;
  for (unsigned attempt = 1; attempt <= 10U; ++attempt) {
    StResult r = stRunCmdOnce (port, dmaVa, ucdPa, false, lun, cdb, cdbLen, 2U, dataBytes, timeoutMs);
    ft = attempt;
    if (attempt == 1U) { fk = r.skey; fa = r.asc; }
    last = r;
    if (r.ok) break;
    uint32_t lba = ((uint32_t)cdb[2] << 24) | ((uint32_t)cdb[3] << 16) | ((uint32_t)cdb[4] << 8) | (uint32_t)cdb[5];
    uint32_t blks = ((uint32_t)cdb[7] << 8) | (uint32_t)cdb[8];
    opd_scsi_log_fail (lun, lba, blks, r, attempt);
    /* Clear latched fatal UFS error interrupt status bits (write-1-to-clear) before retrying. */
    port.write32 (port.ctx, 0x20U, kFatalIs);
    uint32_t delayUs = 5000U * attempt;
    if (delayUs > 40000U) delayUs = 40000U;
    IODelay (delayUs);
  }
  last.fkey = fk;
  last.fasc = fa;
  last.tries = ft;
  return last;
}

static StResult stScsiReadBlocks (MtkUfs::UfsPort &port, uint8_t *dmaVa, uint64_t ucdPa,
                                  uint8_t lun, uint32_t lba, uint32_t blocks, uint32_t bs)
{
  uint8_t cdb[10] = {0x28U, 0, 0, 0, 0, 0, 0, 0, 0, 0};
  cdb[2] = static_cast<uint8_t> (lba >> 24);
  cdb[3] = static_cast<uint8_t> (lba >> 16);
  cdb[4] = static_cast<uint8_t> (lba >> 8);
  cdb[5] = static_cast<uint8_t> (lba);
  cdb[7] = static_cast<uint8_t> (blocks >> 8);
  cdb[8] = static_cast<uint8_t> (blocks);
  uint32_t bytes = blocks * bs;
  if (bytes > kStMaxData) bytes = kStMaxData;
  return stRetry (port, dmaVa, ucdPa, lun, cdb, 10, bytes, 1000);
}

// Serialized 4 KiB sector read on a LUN (bs must be 4096) into a plain RAM buffer.
// Used by MtkUfsBlock (IOBlockStorageDevice) and the SHNGROOT manifest probe.
static void stSetLine (unsigned idx, const char *s);
static IOReturn opd_mtk_scsi_read4k_mode (uint32_t lun, uint32_t lba4k, uint32_t blocks4k, uint8_t *outBuf, int lmode)
{
  if (!outBuf || !blocks4k || blocks4k > (kStMaxData / 4096U) || !s_gDmaVa || !s_ioLock || !s_gPort) {
    return kIOReturnNotReady;
  }
  IOReturn ret = kIOReturnIOError;
  uint32_t stWord = 0xdead0000U;
  uint64_t tEntry = stCntPct ();
  {
    uint32_t exp = 0;
    uint64_t t0u = stCntPct (), limu = stFrqHz () / 100ULL;
    while (!__atomic_compare_exchange_n (&s_utp_lock, &exp, 1U, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
      if (stCntPct () - t0u > limu) return kIOReturnBusy;
      exp = 0; __asm__ volatile ("nop");
    }
  }
  if (lmode == 2) {
    if (!IOTryLock (s_ioLock)) { __atomic_store_n (&s_utp_lock, 0U, __ATOMIC_RELEASE); return kIOReturnBusy; }
  } else {
    IOLockLock (s_ioLock);
  }
  __atomic_store_n (&g_opd_ufs_lk_lba, lba4k, __ATOMIC_RELAXED);
  __atomic_store_n (&g_opd_ufs_lk_blocks, blocks4k, __ATOMIC_RELAXED);
  __atomic_store_n (&g_opd_ufs_lk_lun, lun, __ATOMIC_RELAXED);
  __atomic_store_n (&g_opd_ufs_lk_owner_kind, (uint32_t)(lmode == 0 ? 1 : (lmode == 1 ? 3 : 4)), __ATOMIC_RELAXED);
  __atomic_store_n (&g_opd_ufs_lk_enter_pct, stCntPct (), __ATOMIC_RELEASE);

  StResult r{};
  if (lmode == 2) {
    uint8_t cdb[10] = {0x28U, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    cdb[2] = static_cast<uint8_t> (lba4k >> 24);
    cdb[3] = static_cast<uint8_t> (lba4k >> 16);
    cdb[4] = static_cast<uint8_t> (lba4k >> 8);
    cdb[5] = static_cast<uint8_t> (lba4k);
    cdb[7] = static_cast<uint8_t> (blocks4k >> 8);
    cdb[8] = static_cast<uint8_t> (blocks4k);
    r = stRunCmdOnce (*s_gPort, s_gDmaVa, s_gUcdPa, false, static_cast<uint8_t> (lun), cdb, 10U, 2U, blocks4k * 4096U, 300U);
  } else {
    r = stScsiReadBlocks (*s_gPort, s_gDmaVa, s_gUcdPa, static_cast<uint8_t> (lun), lba4k, blocks4k, 4096U);
  }
  if (r.ok) {
    uint8_t *src = s_gDmaVa + kStDataOff;
    uint32_t bytes = blocks4k * 4096U;
    memcpy (outBuf, src, bytes);
    ret = kIOReturnSuccess;
    __atomic_fetch_add (&opd_blk_scsi_reads, 1U, __ATOMIC_RELAXED);
  } else {
    __atomic_fetch_add (&opd_blk_scsi_fails, 1U, __ATOMIC_RELAXED);
  }
  stWord = (r.ok << 24) | ((r.ocs & 0xffU) << 16) | ((r.b7 & 0xffU) << 8) | (r.asc & 0xffU);
  opd_blk_last_status = stWord;
  __atomic_store_n (&g_opd_ufs_lk_enter_pct, 0ULL, __ATOMIC_RELEASE);
  IOLockUnlock (s_ioLock);
  __atomic_store_n (&s_utp_lock, 0U, __ATOMIC_RELEASE);
  uint64_t tExit = stCntPct ();
  __atomic_fetch_add (&opd_ufs_tot_us_sum, (tExit > tEntry) ? ((tExit - tEntry) * 1000000ULL / stFrqHz ()) : 0ULL, __ATOMIC_RELAXED);
  return ret;
}
extern "C" IOReturn opd_mtk_scsi_read4k (uint32_t lun, uint32_t lba4k, uint32_t blocks4k, uint8_t *outBuf)
{
  return opd_mtk_scsi_read4k_mode (lun, lba4k, blocks4k, outBuf, 0);
}

// Write 1..16 4KiB sectors from a plain RAM buffer using WRITE(10) (direction = 1 H2D).
static bool opd_mtk_scsi_write4k_mode (uint32_t lun, uint32_t lba4k, uint32_t blocks4k, const uint8_t *inBuf, int lmode)
{
  if (!inBuf || !blocks4k || blocks4k > 16U || !s_gDmaVa || !s_ioLock || !s_gPort) return false;
  bool ok = false;
  {
    uint32_t exp = 0;
    uint64_t t0u = stCntPct (), limu = stFrqHz () / 100ULL;
    while (!__atomic_compare_exchange_n (&s_utp_lock, &exp, 1U, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
      if (stCntPct () - t0u > limu) return false;
      exp = 0; __asm__ volatile ("nop");
    }
  }
  if (lmode == 2) {
    if (!IOTryLock (s_ioLock)) { __atomic_store_n (&s_utp_lock, 0U, __ATOMIC_RELEASE); return false; }
  } else {
    IOLockLock (s_ioLock);
  }
  __atomic_store_n (&g_opd_ufs_lk_lba, lba4k, __ATOMIC_RELAXED);
  __atomic_store_n (&g_opd_ufs_lk_blocks, blocks4k, __ATOMIC_RELAXED);
  __atomic_store_n (&g_opd_ufs_lk_lun, lun, __ATOMIC_RELAXED);
  __atomic_store_n (&g_opd_ufs_lk_owner_kind, (uint32_t)(lmode == 0 ? 2 : (lmode == 1 ? 5 : 6)), __ATOMIC_RELAXED);
  __atomic_store_n (&g_opd_ufs_lk_enter_pct, stCntPct (), __ATOMIC_RELEASE);

  uint8_t *dst = s_gDmaVa + kStDataOff;
  uint8_t cdb[10] = {0x2AU, 0, 0, 0, 0, 0, 0, 0, 0, 0};
  cdb[1] = 0x08U; /* WP64 FUA */
  cdb[2] = static_cast<uint8_t> (lba4k >> 24);
  cdb[3] = static_cast<uint8_t> (lba4k >> 16);
  cdb[4] = static_cast<uint8_t> (lba4k >> 8);
  cdb[5] = static_cast<uint8_t> (lba4k);
  cdb[7] = static_cast<uint8_t> (blocks4k >> 8);
  cdb[8] = static_cast<uint8_t> (blocks4k);
  unsigned maxAtt = (lmode == 2) ? 1U : 3U;
  uint32_t tmoMs = (lmode == 2) ? 300U : 2000U;
  for (unsigned attempt = 0; attempt < maxAtt; ++attempt) {
    memcpy (dst, inBuf, blocks4k * 4096U);
    StResult r = stRunCmdOnce (*s_gPort, s_gDmaVa, s_gUcdPa, false, static_cast<uint8_t> (lun),
                              cdb, 10U, 1U, blocks4k * 4096U, tmoMs);
    if (r.ok) { ok = true; break; }
    if (lmode != 2) IODelay (20000);
  }
  __atomic_store_n (&g_opd_ufs_lk_enter_pct, 0ULL, __ATOMIC_RELEASE);
  IOLockUnlock (s_ioLock);
  __atomic_store_n (&s_utp_lock, 0U, __ATOMIC_RELEASE);
  return ok;
}
static __attribute__((unused)) bool opd_mtk_scsi_write4k_internal (uint32_t lun, uint32_t lba4k, uint32_t blocks4k, const uint8_t *inBuf)
{
  return opd_mtk_scsi_write4k_mode (lun, lba4k, blocks4k, inBuf, 0);
}

// ---- WP52: persistent log tail dump into boot_b last 64 x 4K sectors (256 KiB) ----
extern "C" uint32_t opd_logbuf_snapshot (uint8_t *out, uint32_t maxBytes);
extern "C" uint32_t opd_logbuf_total (void);
extern "C" unsigned int opd_shclean_snapshot (unsigned char *out, unsigned int maxBytes);

static uint8_t s_logEntBuf[16384];
static uint8_t s_logStage[262144];   // 64 * 4096 = 256 KiB total (4 KiB header + 258048 bytes text)
static uint8_t s_logVfy[8192];
static uint32_t s_logStartLba = 462528U;
static uint32_t s_logLun = 2U;
static uint8_t s_sec60_shadow[4096];
static uint8_t s_sec61_shadow[4096];
static uint8_t s_sec62_shadow[4096];

static void stPutLe32 (uint8_t *p, uint32_t v)
{
  p[0] = static_cast<uint8_t> (v);
  p[1] = static_cast<uint8_t> (v >> 8);
  p[2] = static_cast<uint8_t> (v >> 16);
  p[3] = static_cast<uint8_t> (v >> 24);
}

static bool stIsBootBEntry (const uint8_t *ep)
{
  static const char nm[6] = {'b', 'o', 'o', 't', '_', 'b'};
  for (unsigned i = 0; i < 6U; ++i) {
    if (ep[56 + 2 * i] != static_cast<uint8_t> (nm[i]) || ep[57 + 2 * i] != 0U) return false;
  }
  return ep[68] == 0U && ep[69] == 0U;
}

static bool stBufHasLogMagic (const uint8_t *p)
{
  static const char mg[8] = {'O', 'P', 'D', 'L', 'O', 'G', '0', '1'};
  for (unsigned i = 0; i < 8U; ++i) if (p[i] != static_cast<uint8_t> (mg[i])) return false;
  return true;
}

static int opd_log_dump_to_bootb_impl (int tryMode)
{
  if (!tryMode) printf ("WP52 LOGDUMP begin total_log_bytes=%u\n", (unsigned int)opd_logbuf_total ());
  for (uint32_t lun = 0; lun < 4U; ++lun) {
    if (opd_mtk_scsi_read4k_mode (lun, 1U, 1U, s_logStage, tryMode ? 2 : 1) != kIOReturnSuccess) continue;
    if (s_logStage[0] != 'E' || s_logStage[1] != 'F' || s_logStage[2] != 'I' || s_logStage[3] != ' ' ||
        s_logStage[4] != 'P' || s_logStage[5] != 'A' || s_logStage[6] != 'R' || s_logStage[7] != 'T') continue;
    uint32_t partEntLba = stLe32 (s_logStage + 72);
    uint32_t nent = stLe32 (s_logStage + 80);
    uint32_t esz = stLe32 (s_logStage + 84);
    if (esz != 128U || nent == 0U || nent > 128U || partEntLba < 2U) continue;
    if (opd_mtk_scsi_read4k_mode (lun, partEntLba, 4U, s_logEntBuf, tryMode ? 2 : 1) != kIOReturnSuccess) continue;
    for (uint32_t e = 0; e < nent; ++e) {
      const uint8_t *ep = s_logEntBuf + e * 128U;
      if (!stIsBootBEntry (ep)) continue;
      uint64_t firstL = stLe64 (ep + 32);
      uint64_t lastL = stLe64 (ep + 40);
      if (lastL <= firstL || lastL > 0xFFFFFFFFULL) return -11;
      uint64_t partBytes = (lastL - firstL + 1ULL) * 4096ULL;
      if (partBytes < 48ULL * 1024ULL * 1024ULL || partBytes > 2048ULL * 1024ULL * 1024ULL) return -11;
      uint32_t startLba = static_cast<uint32_t> (lastL) - 63U;
      uint32_t seq = 1U;
      if (opd_mtk_scsi_read4k_mode (lun, startLba, 1U, s_logVfy, tryMode ? 2 : 1) == kIOReturnSuccess && stBufHasLogMagic (s_logVfy)) {
        seq = stLe32 (s_logVfy + 8) + 1U;
        if (seq == 0U || seq > 1000000U) seq = 1U;
      }

      __builtin_memset (s_logStage, 0, sizeof (s_logStage));
      s_logStage[0] = 'O'; s_logStage[1] = 'P'; s_logStage[2] = 'D'; s_logStage[3] = 'L';
      s_logStage[4] = 'O'; s_logStage[5] = 'G'; s_logStage[6] = '0'; s_logStage[7] = '1';
      stPutLe32 (s_logStage + 8, seq);
      uint32_t n = opd_logbuf_snapshot (s_logStage + 4096, 238000U);
      const char *csep1 = "\n=== OPD_SHCLEAN_BEGIN ===\n";
      for (unsigned ci = 0; csep1[ci] && n < 258020U; ++ci) s_logStage[4096 + n++] = (uint8_t)csep1[ci];
      uint32_t cn = opd_shclean_snapshot (s_logStage + 4096 + n, 16384U);
      if (cn > (258020U - n)) cn = 258020U - n;
      n += cn;
      const char *csep2 = "\n=== OPD_SHCLEAN_END ===\n";
      for (unsigned ci = 0; csep2[ci] && n < 258048U; ++ci) s_logStage[4096 + n++] = (uint8_t)csep2[ci];
      stPutLe32 (s_logStage + 12, n);
      uint32_t sum = 0U;
      for (uint32_t i = 0; i < n; ++i) sum += s_logStage[4096 + i];
      stPutLe32 (s_logStage + 16, sum);
      stPutLe32 (s_logStage + 20, static_cast<uint32_t> (partBytes & 0xFFFFFFFFULL));
      stPutLe32 (s_logStage + 40, lun);
      stPutLe32 (s_logStage + 44, startLba);
      s_logStage[48] = 'W'; s_logStage[49] = 'P'; s_logStage[50] = '5'; s_logStage[51] = '2';

      s_logStartLba = startLba; s_logLun = lun;
      if (!tryMode) memcpy (s_logStage + 60U * 4096U, s_sec60_shadow, 4096U);
      memcpy (s_logStage + 61U * 4096U, s_sec61_shadow, 4096U);
      memcpy (s_logStage + 62U * 4096U, s_sec62_shadow, 4096U);
      for (uint32_t k = 0; k < 4U; ++k) {
        if (!opd_mtk_scsi_write4k_mode (lun, startLba + k * 16U, 16U, s_logStage + k * 65536U, tryMode ? 2 : 1)) {
          if (!tryMode) printf ("WP52 LOGDUMP write fail chunk=%u lba=%u\n", k, (unsigned int)(startLba + k * 16U));
          return -12 - static_cast<int> (k);
        }
      }
      if (opd_mtk_scsi_read4k_mode (lun, startLba, 2U, s_logVfy, tryMode ? 2 : 1) != kIOReturnSuccess) return -20;
      bool match = stBufHasLogMagic (s_logVfy) && stLe32 (s_logVfy + 8) == seq && stLe32 (s_logVfy + 12) == n;
      if (match) {
        for (unsigned i = 0; i < 64U && i < n; ++i) {
          if (s_logVfy[4096 + i] != s_logStage[4096 + i]) { match = false; break; }
        }
      }
      if (!match) return -21;
      if (!tryMode) printf ("WP52 LOGDUMP OK seq=%u n=%u sum=%x lun=%u partMB=%u start4k=%u\n",
              (unsigned int)seq, (unsigned int)n, (unsigned int)sum, (unsigned int)lun,
              (unsigned int)(partBytes >> 20), (unsigned int)startLba);
      return static_cast<int> (seq);
    }
  }
  return -10;
}

static int opd_log_dump_to_bootb_run (int tryMode)
{
  static volatile int s_dumpBusy = 0;
  if (__atomic_exchange_n (&s_dumpBusy, 1, __ATOMIC_ACQ_REL)) return -98;
  int rc = opd_log_dump_to_bootb_impl (tryMode);
  __atomic_store_n (&s_dumpBusy, 0, __ATOMIC_RELEASE);
  return rc;
}

extern "C" int opd_log_dump_to_bootb (void)
{
  return opd_log_dump_to_bootb_run (0);
}
extern "C" int opd_log_dump_to_bootb_try (void)
{
  return opd_log_dump_to_bootb_run (1);
}


extern "C" int opd_ufs_timer_sec60_write (const uint8_t *buf4096)
{
  if (!buf4096 || !s_gDmaVa || !s_gPort || !s_logStartLba) return -1;
  uint32_t db = s_gPort->read32 (s_gPort->ctx, kUtrlDoorbell);
  if (db & 1U) return -2;
  uint32_t exp = 0;
  if (!__atomic_compare_exchange_n (&s_utp_lock, &exp, 1U, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return -3;

  uint8_t *dst = s_gDmaVa + kStDataOff;
  memcpy (dst, buf4096, 4096U);
  uint32_t lba = s_logStartLba + 60U;
  uint8_t cdb[10] = {0x2AU, 0x08U, 0, 0, 0, 0, 0, 0, 1U, 0};
  cdb[2] = static_cast<uint8_t> (lba >> 24);
  cdb[3] = static_cast<uint8_t> (lba >> 16);
  cdb[4] = static_cast<uint8_t> (lba >> 8);
  cdb[5] = static_cast<uint8_t> (lba);
  StResult r = stRunCmdOnce_locked (*s_gPort, s_gDmaVa, s_gUcdPa, false, static_cast<uint8_t> (s_logLun),
                                   cdb, 10U, 1U, 4096U, 5U);
  if (r.ok) memcpy (s_sec60_shadow, buf4096, 4096U);
  __atomic_store_n (&s_utp_lock, 0U, __ATOMIC_RELEASE);
  return r.ok ? 1 : -100;
}

// ---- WP64 command slot & one-pass A/B switch (independent buffers, zero shared s_log* with logdump) ----
struct StCmdLoc { uint32_t lun; uint32_t cmdLba; uint64_t partBytes; };

static uint32_t stSlotCrc32 (const uint8_t *p, uint32_t n)
{
  uint32_t crc = 0xFFFFFFFFU;
  for (uint32_t i = 0; i < n; ++i) {
    crc ^= p[i];
    for (unsigned b = 0; b < 8U; ++b) crc = (crc & 1U) ? ((crc >> 1) ^ 0xEDB88320U) : (crc >> 1);
  }
  return ~crc;
}

static int stIsUtf16Name (const uint8_t *ep, const char *nm, uint32_t len)
{
  for (uint32_t i = 0; i < len; ++i) {
    if (ep[56 + 2 * i] != static_cast<uint8_t> (nm[i]) || ep[57 + 2 * i] != 0U) return 0;
  }
  if (ep[56 + 2 * len] != 0U || ep[57 + 2 * len] != 0U) return 0;
  return 1;
}

static int stFindPartGpt (const char *nm, uint32_t nmLen, uint32_t minLastBlocks, uint32_t *outLun, uint64_t *outFirstL, uint64_t *outLastL)
{
  static uint8_t s_gptHdr[4096];
  uint8_t *ents = static_cast<uint8_t *> (IOMalloc (16384));
  if (!ents) return -2;
  for (uint32_t lun = 0; lun < 4U; ++lun) {
    __builtin_memset (s_gptHdr, 0, 4096);
    if (opd_mtk_scsi_read4k (lun, 1U, 1U, s_gptHdr) != kIOReturnSuccess) continue;
    if (s_gptHdr[0] != 'E' || s_gptHdr[1] != 'F' || s_gptHdr[2] != 'I' || s_gptHdr[3] != ' ') continue;
    uint32_t partEntLba = stLe32 (s_gptHdr + 72);
    uint32_t nent = stLe32 (s_gptHdr + 80);
    uint32_t esz = stLe32 (s_gptHdr + 84);
    if (esz != 128U || nent == 0U || nent > 128U || partEntLba < 2U) continue;
    __builtin_memset (ents, 0, 16384);
    if (opd_mtk_scsi_read4k (lun, partEntLba, 4U, ents) != kIOReturnSuccess) continue;
    for (uint32_t e = 0; e < nent; ++e) {
      const uint8_t *ep = ents + e * 128U;
      if (!stIsUtf16Name (ep, nm, nmLen)) continue;
      uint64_t firstL = stLe64 (ep + 32);
      uint64_t lastL = stLe64 (ep + 40);
      if (firstL < 2ULL || lastL <= firstL || lastL - firstL + 1ULL < minLastBlocks || lastL > 0xFFFFFFFFULL) continue;
      IOFree (ents, 16384);
      *outLun = lun;
      *outFirstL = firstL;
      *outLastL = lastL;
      return 1;
    }
  }
  IOFree (ents, 16384);
  return -10;
}

extern "C" int opd_cmdslot_read (uint8_t *out256k)
{
  if (!out256k) return -1;
  static int s_cachedLun = -1;
  static uint32_t s_cachedLastL = 0;
  uint32_t lun = 0;
  uint32_t cmdLba = 0;
  if (s_cachedLun >= 0 && s_cachedLastL > 127U) {
    lun = static_cast<uint32_t> (s_cachedLun);
    cmdLba = s_cachedLastL + 1U - 128U;
  } else {
    uint64_t fL = 0, lL = 0;
    int r = stFindPartGpt ("boot_b", 6U, 1024U, &lun, &fL, &lL);
    if (r < 0) return r;
    uint64_t bytes = (lL - fL + 1ULL) * 4096ULL;
    if (bytes != 67108864ULL || lL - fL + 1ULL != 16384ULL) {
      printf ("WP64 cmdslot unexpected boot_b size bytes=%llu (expect 64MiB)\n", (unsigned long long)bytes);
      return -3;
    }
    s_cachedLun = static_cast<int> (lun);
    s_cachedLastL = static_cast<uint32_t> (lL);
    cmdLba = static_cast<uint32_t> (lL) + 1U - 128U;
  }
  for (uint32_t k = 0; k < 4U; ++k) {
    if (opd_mtk_scsi_read4k (lun, cmdLba + k * 16U, 16U, out256k + k * 65536U) != kIOReturnSuccess) {
      printf ("WP64 cmdslot read chunk %u failed lun=%u lba=%u\n", k, lun, cmdLba + k * 16U);
      return -20 - static_cast<int> (k);
    }
  }
  printf ("WP64 cmdslot read OK lun=%u cmdLba=%u\n", lun, cmdLba);
  return 1;
}

extern "C" int opd_bootslot_switch_to_a (void)
{
  static int s_miscLun = -1;
  static uint64_t s_miscFirstL = 0;
  uint32_t lun = 0;
  uint64_t firstL = 0;
  if (s_miscLun >= 0) { lun = static_cast<uint32_t> (s_miscLun); firstL = s_miscFirstL; }
  else {
    uint64_t lastL = 0;
    int r = stFindPartGpt ("misc", 4U, 64U, &lun, &firstL, &lastL);
    if (r < 0) { printf ("OPD64 misc GPT lookup fail %d\n", r); return r; }
    s_miscLun = static_cast<int> (lun);
    s_miscFirstL = firstL;
  }
  uint8_t *buf = static_cast<uint8_t *> (IOMalloc (4096));
  uint8_t *vfy = static_cast<uint8_t *> (IOMalloc (4096));
  if (!buf || !vfy) {
    if (buf) IOFree (buf, 4096);
    if (vfy) IOFree (vfy, 4096);
    return -5;
  }
  int rc = -20;
  for (int attempt = 0; attempt < 2; ++attempt) {
    __builtin_memset (buf, 0, 4096);
    if (opd_mtk_scsi_read4k (lun, static_cast<uint32_t> (firstL), 1U, buf) != kIOReturnSuccess) { rc = -21; continue; }
    uint8_t *bc = buf + 0x800;
    if (bc[4] != 'B' || bc[5] != 'C' || bc[6] != 'A' || bc[7] != 'B' || bc[8] != 1U) {
      printf ("OPD64 misc BCAB magic/version mismatch: %02x %02x %02x %02x ver=%u\n", bc[4], bc[5], bc[6], bc[7], bc[8]);
      rc = -22;
      break; /* never write if structure not recognized */
    }
    uint32_t oldCrc = stSlotCrc32 (bc, 28);
    uint32_t diskCrc = stLe32 (bc + 28);
    if (oldCrc != diskCrc) { printf ("OPD64 misc BCAB pre-crc mismatch %x vs %x\n", oldCrc, diskCrc); rc = -23; break; }

    bc[0] = '_'; bc[1] = 'a'; bc[2] = 0; bc[3] = 0;
    bc[12] = 0xffU; /* slot _a: priority 15, tries 7, successful_boot 1 */
    bc[13] = 0x00U; /* verity_corrupted 0 */
    bc[14] = 0x7eU; /* slot _b: priority 14, tries 7, successful_boot 0 (lower than _a, still bootable) */
    bc[15] = 0x00U;
    uint32_t nc = stSlotCrc32 (bc, 28);
    stPutLe32 (bc + 28, nc);

    if (!opd_mtk_scsi_write4k_internal (lun, static_cast<uint32_t> (firstL), 1U, buf)) { rc = -24; continue; }
    __builtin_memset (vfy, 0, 4096);
    if (opd_mtk_scsi_read4k (lun, static_cast<uint32_t> (firstL), 1U, vfy) != kIOReturnSuccess) { rc = -25; continue; }
    uint8_t *vb = vfy + 0x800;
    if (vb[0] == '_' && vb[1] == 'a' && vb[12] == 0xffU && vb[14] == 0x7eU &&
        stSlotCrc32 (vb, 28) == stLe32 (vb + 28) && stLe32 (vb + 28) == nc) {
      rc = 1;
      break;
    }
    rc = -26;
  }
  IOFree (buf, 4096);
  IOFree (vfy, 4096);
  printf ("OPD64 MISC switch to slot _a result=%d\n", rc);
  return rc;
}

// Plan A: write standard Android BCB command="boot-fastboot" into misc partition first 4K sector
// so that on the NEXT reboot after _b finishes/panics, bootloader enters fastbootd instead of _a Recovery.
static __attribute__((unused)) void planAWriteBootFastbootBcb (uint8_t lun, uint32_t miscLba)
{
  char line[128];
  uint8_t *orig = static_cast<uint8_t *> (IOMalloc (4096));
  uint8_t *vfy = static_cast<uint8_t *> (IOMalloc (4096));
  if (!orig || !vfy) {
    if (orig) IOFree (orig, 4096);
    if (vfy) IOFree (vfy, 4096);
    return;
  }
  IOReturn rr = opd_mtk_scsi_read4k (lun, miscLba, 1U, orig);
  if (rr != kIOReturnSuccess) {
    opd_k_snprintf (line, sizeof (line), "A! misc read fail LBA=%x rr=%d (skip)", miscLba, rr);
    stSetLine (23, line);
    opd_draw_gpt_panel ();
    IOFree (orig, 4096);
    IOFree (vfy, 4096);
    return;
  }
  uint8_t mod[4096];
  for (unsigned i = 0; i < 4096U; ++i) mod[i] = orig[i];
  for (unsigned i = 0; i < 64U; ++i) mod[i] = 0;
  const char *cmd = "boot-fastboot";
  for (unsigned i = 0; i < 13U; ++i) mod[i] = static_cast<uint8_t> (cmd[i]);

  bool wrOk = opd_mtk_scsi_write4k_internal (lun, miscLba, 1U, mod);
  bool rdOk = false;
  bool match = false;
  if (wrOk) {
    rr = opd_mtk_scsi_read4k (lun, miscLba, 1U, vfy);
    rdOk = (rr == kIOReturnSuccess);
    if (rdOk) {
      match = true;
      for (unsigned i = 0; i < 13U; ++i) {
        if (vfy[i] != static_cast<uint8_t> (cmd[i])) { match = false; break; }
      }
    }
  }
  opd_k_snprintf (line, sizeof (line), "A BCB boot-fastboot miscLBA=%x wr=%u rd=%u match=%u", miscLba, wrOk ? 1U : 0U, rdOk ? 1U : 0U, match ? 1U : 0U);
  stSetLine (13, line);
  IOLog ("MtkUfs PlanA: %s\n", line);
  opd_draw_gpt_panel ();
  IOFree (orig, 4096);
  IOFree (vfy, 4096);
}

static void stSetLine (unsigned idx, const char *s)
{
  if (idx >= 24U) return;
  unsigned j = 0;
  for (; s[j] && j < 120U; ++j) {
    char c = s[j];
    opd_gpt_lines[idx][j] = (c >= 32 && c <= 126) ? c : '.';
  }
  while (j < 120U) opd_gpt_lines[idx][j++] = ' ';
  opd_gpt_lines[idx][120] = '\0';
}

static uint32_t stNameRank (const char *nm)
{
  // rank 0: critical root/super/boot targets; rank 1: important fs/metadata; rank 2: others
  const char *r0[] = {"userdata", "super", "boot_a"};
  for (unsigned i = 0; i < 3U; ++i) {
    unsigned k = 0;
    while (r0[i][k] && nm[k] == r0[i][k]) ++k;
    if (!r0[i][k] && !nm[k]) return 0U;
  }
  const char *r1[] = {"metadata", "misc", "vbmeta_a", "boot_b", "persist", "recovery_a"};
  for (unsigned i = 0; i < 6U; ++i) {
    unsigned k = 0;
    while (r1[i][k] && nm[k] == r1[i][k]) ++k;
    if (!r1[i][k] && !nm[k]) return 1U;
  }
  return 2U;
}

// ---- Minimal FIPS 180-4 SHA-256 (for SHNGROOT 4096-byte manifest header integrity check) ----
static uint32_t stRor32 (uint32_t x, unsigned n) { return (x >> n) | (x << (32U - n)); }

static void stSha256Compress (uint32_t h[8], const uint8_t *blk)
{
  static const uint32_t K[64] = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
    0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
    0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
    0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
    0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
    0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U
  };
  uint32_t w[64];
  for (unsigned i = 0; i < 16U; ++i) w[i] = stBe32 (blk + 4U * i);
  for (unsigned i = 16U; i < 64U; ++i) {
    uint32_t s0 = stRor32 (w[i - 15U], 7U) ^ stRor32 (w[i - 15U], 18U) ^ (w[i - 15U] >> 3U);
    uint32_t s1 = stRor32 (w[i - 2U], 17U) ^ stRor32 (w[i - 2U], 19U) ^ (w[i - 2U] >> 10U);
    w[i] = w[i - 16U] + s0 + w[i - 7U] + s1;
  }
  uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
  for (unsigned i = 0; i < 64U; ++i) {
    uint32_t S1 = stRor32 (e, 6U) ^ stRor32 (e, 11U) ^ stRor32 (e, 25U);
    uint32_t ch = (e & f) ^ ((~e) & g);
    uint32_t t1 = hh + S1 + ch + K[i] + w[i];
    uint32_t S0 = stRor32 (a, 2U) ^ stRor32 (a, 13U) ^ stRor32 (a, 22U);
    uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    uint32_t t2 = S0 + maj;
    hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
  }
  h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

static void stSha256 (const uint8_t *data, uint32_t len, uint8_t out[32])
{
  uint32_t h[8] = {0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU, 0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};
  uint32_t off = 0;
  while (off + 64U <= len) { stSha256Compress (h, data + off); off += 64U; }
  uint8_t tail[128]{};
  uint32_t rem = len - off;
  for (uint32_t i = 0; i < rem; ++i) tail[i] = data[off + i];
  tail[rem] = 0x80U;
  uint32_t totalBlocks = (rem < 56U) ? 64U : 128U;
  uint64_t bits = (uint64_t) len * 8ULL;
  for (unsigned i = 0; i < 8U; ++i) tail[totalBlocks - 1U - i] = static_cast<uint8_t> (bits >> (8U * i));
  stSha256Compress (h, tail);
  if (totalBlocks == 128U) stSha256Compress (h, tail + 64U);
  for (unsigned i = 0; i < 8U; ++i) {
    out[4U * i] = static_cast<uint8_t> (h[i] >> 24);
    out[4U * i + 1U] = static_cast<uint8_t> (h[i] >> 16);
    out[4U * i + 2U] = static_cast<uint8_t> (h[i] >> 8);
    out[4U * i + 3U] = static_cast<uint8_t> (h[i]);
  }
}

static bool stMemEq (const uint8_t *a, const uint8_t *b, uint32_t n)
{
  for (uint32_t i = 0; i < n; ++i) if (a[i] != b[i]) return false;
  return true;
}

// WP60b: full-partition streaming SHA-256 of physical init_boot_a (8 MiB) for exact stock backup proof.
// Only READS init_boot_a; touches nothing. Returns 1 on success, negative error code on failure.
extern "C" int opd_calc_init_boot_a_sha256 (char hexOut[65])
{
  if (!hexOut) return -1;
  hexOut[0] = 0;
  static const uint8_t kNameU16[22] = {
    'i',0,'n',0,'i',0,'t',0,'_',0,'b',0,'o',0,'o',0,'t',0,'_',0,'a',0
  };

  uint64_t firstL = 0, lastL = 0;
  uint32_t foundLun = 0;
  bool found = false;
  for (uint32_t lun = 0; lun < 4U && !found; ++lun) {
    uint8_t hdr[4096];
    if (opd_mtk_scsi_read4k (lun, 1U, 1U, hdr) != kIOReturnSuccess) continue;
    if (hdr[0] != 'E' || hdr[1] != 'F' || hdr[2] != 'I' || hdr[3] != ' ' ||
        hdr[4] != 'P' || hdr[5] != 'A' || hdr[6] != 'R' || hdr[7] != 'T') continue;
    uint32_t partEntLba = stLe32 (hdr + 72);
    uint32_t nent = stLe32 (hdr + 80);
    uint32_t esz = stLe32 (hdr + 84);
    if (esz != 128U || nent == 0U || nent > 128U || partEntLba < 2U) continue;
    uint8_t *ents = static_cast<uint8_t *> (IOMalloc (16384));
    if (!ents) return -2;
    bool rd = (opd_mtk_scsi_read4k (lun, partEntLba, 4U, ents) == kIOReturnSuccess);
    if (rd) {
      for (uint32_t e = 0; e < nent; ++e) {
        const uint8_t *ep = ents + e * 128U;
        if (!stMemEq (ep + 56, kNameU16, 22)) continue;
        if (ep[56 + 22] != 0U || ep[56 + 23] != 0U) continue;
        firstL = stLe64 (ep + 32);
        lastL = stLe64 (ep + 40);
        foundLun = lun;
        found = true;
        break;
      }
    }
    IOFree (ents, 16384);
    if (found) {
      uint64_t bytes = (lastL - firstL + 1ULL) * 4096ULL;
      printf ("WP60b IBSHA found init_boot_a lun=%u firstL=%llu lastL=%llu bytes=%llu\n",
              (unsigned int)lun, (unsigned long long)firstL, (unsigned long long)lastL, (unsigned long long)bytes);
      if (bytes != 8388608ULL || firstL == 0ULL || lastL < firstL) return -3;
    }
  }
  if (!found) return -4;

  uint8_t *stage = static_cast<uint8_t *> (IOMalloc (65536));
  if (!stage) return -5;
  uint32_t h[8] = {0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU, 0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};
  uint8_t tailBuf[64];
  uint32_t tailLen = 0;
  uint64_t totalRead = 0;
  for (uint32_t offBlk = 0; offBlk < 2048U; offBlk += 16U) {
    if (opd_mtk_scsi_read4k (foundLun, static_cast<uint32_t> (firstL) + offBlk, 16U, stage) != kIOReturnSuccess) {
      IOFree (stage, 65536);
      return -6;
    }
    uint32_t n = 65536U;
    totalRead += n;
    for (uint32_t i = 0; i < n; ++i) {
      tailBuf[tailLen++] = stage[i];
      if (tailLen == 64U) {
        stSha256Compress (h, tailBuf);
        tailLen = 0U;
      }
    }
  }
  IOFree (stage, 65536);

  tailBuf[tailLen++] = 0x80U;
  if (tailLen > 56U) {
    while (tailLen < 64U) tailBuf[tailLen++] = 0U;
    stSha256Compress (h, tailBuf);
    tailLen = 0U;
  }
  while (tailLen < 56U) tailBuf[tailLen++] = 0U;
  uint64_t bits = totalRead * 8ULL;
  for (unsigned i = 0; i < 8U; ++i) tailBuf[56 + i] = static_cast<uint8_t> (bits >> (56U - 8U * i));
  stSha256Compress (h, tailBuf);

  static const char hexd[] = "0123456789abcdef";
  for (unsigned i = 0; i < 8U; ++i) {
    uint32_t v = h[i];
    for (unsigned j = 0; j < 4U; ++j) {
      uint8_t byte = static_cast<uint8_t> (v >> (24U - 8U * j));
      hexOut[8U * i + 2U * j] = hexd[byte >> 4];
      hexOut[8U * i + 2U * j + 1U] = hexd[byte & 15U];
    }
  }
  hexOut[64] = 0;
  return 1;
}

// MtkUfsBlock.cpp C interfaces
extern "C" {
bool opd_mtk_storage_classes_init (void);
void *opd_mtk_block_new (const char *name, uint32_t lun, uint64_t absLunByte, uint64_t sizeBytes, IOService *provider);
bool opd_mtk_block_start (void *dev, IOService *provider);
uint32_t opd_mtk_media_for_uuid (const char *uuidStr, IOService *window, char *firstBsd, uint32_t firstBsdSize);
uint32_t opd_mtk_total_iomedia_count (void);
}

extern "C" void opd_mtk_note_root_matched (const char *bsdName)
{
  char line[128];
  opd_k_snprintf (line, sizeof (line), "ROOT MEDIA MATCHED! bsd=%s uuid=84581E99 (entering vfs_mountroot)",
                  bsdName ? bsdName : "?");
  stSetLine (13, line);
  opd_gpt_line_count = 24U;
  opd_draw_gpt_panel ();
  IOLog ("MtkUfs WP24: %s\n", line);
}

// SHNGROOT base byte offset INSIDE userdata partition (relative to userdata first byte).
// 0x2000000000ULL = 128 GiB; with 4096-byte logical blocks the 4K LBA offset inside userdata is 0x2000000.
// Manifest and all windows are read at (userdata_start + kShngRootUdByteBase), so formatting /data at LBA 0
// or booting ColorOS _a does not overwrite offset-0 metadata.
#ifndef OPD_SHNGROOT_UD_BASE_BYTES
#define OPD_SHNGROOT_UD_BASE_BYTES 0x2000000000ULL
#endif
static constexpr uint64_t kShngRootUdByteBase = OPD_SHNGROOT_UD_BASE_BYTES;

static void runShngRootProbe (uint8_t lun, uint64_t udFirst, uint64_t udLast, uint32_t bs)
{
  char line[128];
  for (unsigned r = 14U; r < 23U; ++r) stSetLine (r, "");
uint64_t udCap = (udLast - udFirst + 1ULL) * (uint64_t) bs;
  uint64_t rootCap = (udCap > kShngRootUdByteBase) ? (udCap - kShngRootUdByteBase) : 0ULL;
  uint64_t manifestLba = udFirst + (kShngRootUdByteBase / 4096ULL);
  stSetLine (14, "B0 SHNGROOT @ud+128GiB (LBA+0x2000000)");

  if (bs != 4096U || manifestLba > 0xffffffffULL || (kShngRootUdByteBase & 4095ULL) != 0 || rootCap == 0ULL) {
    opd_k_snprintf (line, sizeof (line), "B0 bad geom bs=%u udFirst=%x", bs, static_cast<unsigned> (udFirst));
    stSetLine (14, line);
    opd_draw_gpt_panel ();
    return;
  }

  // 1. Verify window class metaclasses can bind to prelinked IOBlockStorageDevice right now.
  bool classesOk = opd_mtk_storage_classes_init ();
  int csrRc800 = opd_csr_check (0x800U);
  opd_k_snprintf (line, sizeof (line), "B0 init=%u symFix=%u csr800=%d", classesOk ? 1U : 0U, classesOk ? 1U : 0U, csrRc800);
  stSetLine (14, line);
  opd_draw_gpt_panel ();

  uint8_t *b4k = static_cast<uint8_t *> (IOMalloc (4096));
  if (!b4k) {
    stSetLine (15, "B1 IOMalloc(4096) failed");
    opd_draw_gpt_panel ();
    return;
  }
  IOReturn rr = opd_mtk_scsi_read4k (lun, static_cast<uint32_t> (manifestLba), 1U, b4k);
  uint32_t m0 = stLe32 (b4k);
  opd_k_snprintf (line, sizeof (line), "B1 rd4k=%d LUN%u lba=%x m0=%08x baseOK=%u",
                  rr == kIOReturnSuccess ? 1 : 0, lun, static_cast<unsigned> (manifestLba), m0,
                  kShngRootUdByteBase == 0x2000000000ULL ? 1U : 0U);
  stSetLine (15, line);
  opd_draw_gpt_panel ();

  bool isShng = stMemEq (b4k, reinterpret_cast<const uint8_t *> ("SHNGROOT"), 8U);
  if (rr != kIOReturnSuccess || !isShng) {
    stSetLine (16, "B2 No SHNGROOT magic at ud+128GiB (not migrated yet)");
    opd_k_snprintf (line, sizeof (line), "B3 scsi reads=%u fails=%u st=%08x (boot_b OK)",
                    opd_blk_scsi_reads, opd_blk_scsi_fails, opd_blk_last_status);
    stSetLine (17, line);
    stSetLine (18, "Next: flash ud_parts_hi (base 0x2000000000) to userdata");
    stSetLine (19, "Dry-run only: no fake IOMedia published; clean auto-reset follows");
    IOFree (b4k, 4096);
    opd_draw_gpt_panel ();
    return;
  }

  uint32_t ver = stLe32 (b4k + 8);
  uint32_t count = stLe32 (b4k + 12);
  uint64_t imgBytes = stLe64 (b4k + 16);
  uint8_t digest[32]{};
  stSha256 (b4k, 4064U, digest);
  bool shaOk = stMemEq (digest, b4k + 4064U, 32U);
  opd_k_snprintf (line, sizeof (line), "B2 SHNGROOT ver=%u cnt=%u shaOK=%u img=%lluMB capOK=%u",
                  ver, count, shaOk ? 1U : 0U, static_cast<unsigned long long> (imgBytes >> 20),
                  imgBytes <= rootCap ? 1U : 0U);
  stSetLine (16, line);
  opd_draw_gpt_panel ();

  if (!shaOk || (ver != 1U && ver != 2U) || !count || count > 8U || imgBytes > rootCap || 24ULL + (uint64_t) count * 128ULL > 4064ULL) {
    stSetLine (17, "B3 Manifest header rejected - refusing to publish windows");
    IOFree (b4k, 4096);
    opd_draw_gpt_panel ();
    return;
  }

  struct WinSlot {
    char name[32];
    uint64_t off, size;
    void *dev;
    bool attached, started;
  };
  WinSlot slots[8]{};
  unsigned nSlots = 0;
  for (uint32_t i = 0; i < count && nSlots < 8U; ++i) {
    const uint8_t *e = b4k + 24U + i * 128U;
    uint64_t off = stLe64 (e + 32);
    uint64_t size = stLe64 (e + 40);
    uint32_t bsize = stLe32 (e + 48);
    uint32_t flags = stLe32 (e + 52);
    if (flags != 1U || bsize != 512U || !size || (off & 4095ULL) || (size & 4095ULL) || off < 4096ULL || off + size > imgBytes) {
      continue;
    }
    WinSlot &ws = slots[nSlots++];
    unsigned c = 0;
    for (; c < 31U && e[c]; ++c) {
      char ch = static_cast<char> (e[c]);
      ws.name[c] = (ch >= 32 && ch <= 126) ? ch : '?';
    }
    ws.name[c] = '\0';
    ws.off = off;
    ws.size = size;
  }
  IOFree (b4k, 4096);

  IOService *provider = IOService::getPlatform ();
  if (!provider || !nSlots) {
    stSetLine (17, "B3 provider null or zero valid windows");
    opd_draw_gpt_panel ();
    return;
  }

  // Attach all windows first (never freed while boot continues).
  for (unsigned i = 0; i < nSlots && i < 3U; ++i) {
    WinSlot &ws = slots[i];
    uint64_t absByte = udFirst * (uint64_t) bs + kShngRootUdByteBase + ws.off;
    ws.dev = opd_mtk_block_new (ws.name, lun, absByte, ws.size, provider);
    ws.attached = (ws.dev != nullptr);
    opd_k_snprintf (line, sizeof (line), "W%u %-9s off=%llx sz=%lluMB attach=%u",
                    i, ws.name, static_cast<unsigned long long> (ws.off),
                    static_cast<unsigned long long> (ws.size >> 20), ws.attached ? 1U : 0U);
    stSetLine (17U + i, line);
    opd_draw_gpt_panel ();
  }
  for (unsigned i = 3U; i < nSlots; ++i) {
    WinSlot &ws = slots[i];
    ws.dev = opd_mtk_block_new (ws.name, lun, udFirst * (uint64_t) bs + kShngRootUdByteBase + ws.off, ws.size, provider);
    ws.attached = (ws.dev != nullptr);
    IOLog ("MtkUfs: extra window %s attach=%u\n", ws.name, ws.attached ? 1U : 0U);
  }

  // Start in upstream order: SystemOS -> App -> OS -> others (SystemOS must exist before root mounts).
  const char *order[4] = {"SystemOS", "App", "OS", nullptr};
  for (unsigned phase = 0; phase < 4U; ++phase) {
    for (unsigned i = 0; i < nSlots; ++i) {
      WinSlot &ws = slots[i];
      if (ws.started || !ws.attached) continue;
      bool want = (phase < 3U) ? (strcmp (ws.name, order[phase]) == 0) : true;
      if (!want) continue;
      bool ok = opd_mtk_block_start (ws.dev, provider);
      ws.started = ok;
      if (i < 3U) {
        opd_k_snprintf (line, sizeof (line), "W%u %-9s attach=1 start=%u reads=%u",
                        i, ws.name, ok ? 1U : 0U, opd_blk_scsi_reads);
        stSetLine (17U + i, line);
        opd_draw_gpt_panel ();
      }
      IOSleep (150);
    }
  }

  // Poll briefly for APFS volume media UUIDs so panel shows whether AppleAPFSContainerScheme found them.
  const char *uOs = "84581E99-85BE-4957-AC53-2947E887B3E4";
  const char *uSy = "6678E466-2F88-4C56-9408-DC7361BAA0BA";
  const char *uAp = "F2AEA010-C8EB-4AF8-92A9-4B90781CD668";
  char bOs[24], bSy[24], bAp[24];
  uint32_t cOs = 0, cSy = 0, cAp = 0, totM = 0;
  for (unsigned tick = 0; tick < 60U; ++tick) {
    cOs = opd_mtk_media_for_uuid (uOs, nullptr, bOs, sizeof (bOs));
    cSy = opd_mtk_media_for_uuid (uSy, nullptr, bSy, sizeof (bSy));
    cAp = opd_mtk_media_for_uuid (uAp, nullptr, bAp, sizeof (bAp));
    totM = opd_mtk_total_iomedia_count ();
    opd_k_snprintf (line, sizeof (line), "U-OS 84581E99.. media=%u bsd=%s", cOs, bOs[0] ? bOs : "-");
    stSetLine (20, line);
    opd_k_snprintf (line, sizeof (line), "U-SYS=%u(%s) U-APP=%u(%s) t=%u", cSy, bSy[0] ? bSy : "-",
                    cAp, bAp[0] ? bAp : "-", tick);
    stSetLine (21, line);
    opd_k_snprintf (line, sizeof (line), "totIOMedia=%u blkReads=%llu blkFail=%llu scsiOK=%u fail=%u",
                    totM, static_cast<unsigned long long> (native_ufs_block_reads),
                    static_cast<unsigned long long> (native_ufs_block_failures),
                    opd_blk_scsi_reads, opd_blk_scsi_fails);
    stSetLine (22, line);
    opd_k_snprintf (line, sizeof (line), "SysOS mnt status=%d (-999=notyet)", opd_sysos_mnt_status);
    stSetLine (23, line);
    if (tick % 5U == 0U) opd_draw_gpt_panel ();
    if (cOs && tick >= 2U) break;
    IOSleep (200);
  }
  opd_draw_gpt_panel ();
  IOLog ("MtkUfs WP23 SHNGROOT publish done: OS media=%u SYS=%u APP=%u totM=%u scsiReads=%u fails=%u\n",
         cOs, cSy, cAp, totM, opd_blk_scsi_reads, opd_blk_scsi_fails);
  // PlanA misc BCB write disabled (ineffective and not needed).
}

static void runStorageProbe (MtkUfs::UfsPort &port)
{
  opd_gpt_reached = 2U;
  for (unsigned i = 0; i < 24U; ++i) stSetLine (i, "");
  opd_gpt_line_count = 24U;
  s_nparts = 0U;

  uint8_t *dmaVa = static_cast<uint8_t *> (opd_IOMallocAligned (kStBufBytes, 0x4000UL));
  char line[128];
  if (!dmaVa) { stSetLine (0, "GPT22: DMA alloc FAILED"); opd_draw_gpt_panel (); return; }
  uint64_t utrdPa = opd_kvtophys (reinterpret_cast<unsigned long> (dmaVa));
  uint64_t ucdPa  = opd_kvtophys (reinterpret_cast<unsigned long> (dmaVa + kStUcdOff));
  uint8_t *data = dmaVa + kStDataOff;

  port.write32 (port.ctx, 0x24U, 0U);
  port.write32 (port.ctx, kUtrlRsr, 0U);
  __asm__ volatile ("dsb sy" ::: "memory");
  uint32_t stopOk = 0;
  for (unsigned i = 0; i < 5000U; ++i) {
    if (!(port.read32 (port.ctx, kUtrlRsr) & 1U)) { stopOk = 1; break; }
    IODelay (20);
  }
  if (stopOk) {
    port.write32 (port.ctx, kUtrlClr, 0xffffffffU);
    IODelay (50);
    port.write32 (port.ctx, 0x50U, static_cast<uint32_t> (utrdPa));
    port.write32 (port.ctx, 0x54U, static_cast<uint32_t> (utrdPa >> 32));
    port.write32 (port.ctx, 0x20U, 0xffffffffU);
    port.write32 (port.ctx, kUtrlRsr, 1U);
    __asm__ volatile ("dsb sy" ::: "memory");
  }
  uint32_t rdyOk = 0;
  uint32_t hcs = port.read32 (port.ctx, MtkUfs::kRegHcs);
  if (stopOk) {
    for (unsigned i = 0; i < 10000U; ++i) {
      hcs = port.read32 (port.ctx, MtkUfs::kRegHcs);
      if (hcs & kHcsUtrlrdy) { rdyOk = 1; break; }
      IODelay (20);
    }
  }
  opd_utrl_hcs = hcs;
  opd_k_snprintf (line, sizeof (line), "G0 UTRL st=%u/%u hcs=%04x pa=%x", stopOk, rdyOk, hcs & 0xffffU,
                  static_cast<unsigned> (utrdPa & 0xffffffffU));
  stSetLine (0, line);
  if (!stopOk || !rdyOk) {
    stSetLine (1, "UTRL init failed; stopping read-only probe");
    opd_draw_gpt_panel ();
    return;
  }
  s_gDmaVa = dmaVa;
  s_gUcdPa = ucdPa;
  s_gPort = &port;
  if (!s_ioLock) s_ioLock = IOLockAlloc ();

  // INQUIRY LUN 0 (identify)
  uint8_t inqCdb[6] = {0x12U, 0, 0, 0, 96U, 0};
  StResult inq = stRetry (port, dmaVa, ucdPa, 0, inqCdb, 6, 96U, 500);
  char vend[9], prod[17];
  for (unsigned i = 0; i < 8U; ++i) vend[i] = (data[8 + i] >= 32 && data[8 + i] <= 126) ? static_cast<char> (data[8 + i]) : '.';
  vend[8] = '\0';
  for (unsigned i = 0; i < 16U; ++i) prod[i] = (data[16 + i] >= 32 && data[16 + i] <= 126) ? static_cast<char> (data[16 + i]) : '.';
  prod[16] = '\0';
  opd_k_snprintf (line, sizeof (line), "G1 INQ ok=%u V=[%s] P=[%s]", inq.ok, vend, prod);
  stSetLine (1, line);

  // REPORT LUNS (opcode 0x88, 12-byte CDB, alloc len 128 at bytes 6..9)
  uint8_t rlCdb[12] = {0x88U, 0, 0, 0, 0, 0, 0, 0, 0, 0x80U, 0, 0};
  StResult rl = stRetry (port, dmaVa, ucdPa, 0, rlCdb, 12, 128U, 500);
  uint32_t lunListBytes = stBe32 (data);
  uint8_t lunIds[8] = {0, 1, 2, 3, 0, 0, 0, 0};
  unsigned nLunIds = 4U;
  if (rl.ok && lunListBytes >= 8U) {
    unsigned cnt = lunListBytes / 8U;
    if (cnt > 16U) cnt = 16U;
    for (unsigned i = 0; i < cnt && nLunIds < 8U; ++i) {
      uint8_t lid = static_cast<uint8_t> (data[8 + 8U * i]);
      if (lid >= 8U) continue;
      bool dup = false;
      for (unsigned j = 0; j < nLunIds; ++j) if (lunIds[j] == lid) dup = true;
      if (!dup) lunIds[nLunIds++] = lid;
    }
  }
  opd_k_snprintf (line, sizeof (line), "G2 RLUNS ok=%u b7=%02x len=%u nL=%u [%u,%u,%u,%u] s1=%x/%x",
                  rl.ok, rl.b7, lunListBytes, nLunIds, lunIds[0], lunIds[1], lunIds[2], lunIds[3], rl.fkey, rl.fasc);
  stSetLine (2, line);
  IOLog ("MtkUfs WP22 REPORT LUNS: ok=%u lunListBytes=%u nLunIds=%u\n", rl.ok, lunListBytes, nLunIds);

  // Per-LUN capacity (up to 6 LUNs -> rows 3..5 pair 2 LUNs per row? Better: one compact line per LUN for LUNs 0..3)
  struct LunInfo { uint32_t lun, capOk, lastLba, bs, gptOk, inuse; uint64_t udFirst, udLast; int hasUd; };
  LunInfo li[6]{};
  unsigned nScan = nLunIds > 6U ? 6U : nLunIds;

  for (unsigned k = 0; k < nScan; ++k) {
    uint8_t lun = lunIds[k];
    li[k].lun = lun;
    uint8_t rcCdb[10] = {0x25U, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    StResult rc = stRetry (port, dmaVa, ucdPa, lun, rcCdb, 10, 8U, 500);
    uint32_t lastLba = stBe32 (data);
    uint32_t bs = stBe32 (data + 4);
    li[k].capOk = rc.ok ? 1U : 0U;
    li[k].lastLba = lastLba;
    li[k].bs = bs;
    opd_k_snprintf (line, sizeof (line), "L%u RDCAP ok=%u bs=%u last=%x s1/asc=%x/%x t=%u",
                    lun, rc.ok, bs, lastLba, rc.fkey, rc.fasc, rc.tries);
    stSetLine (3U + k, line);
    IOLog ("MtkUfs WP22 LUN%u RDCAP: ok=%u bs=%u last=%u fkey=%u fasc=%u tries=%u\n",
           lun, rc.ok, bs, lastLba, rc.fkey, rc.fasc, rc.tries);

    if (!rc.ok || (bs != 512U && bs != 1024U && bs != 2048U && bs != 4096U) || lastLba < 4U) continue;
    // GPT header is always logical block LBA 1 (1 block of bs bytes holds the 92-byte header)
    StResult gh = stScsiReadBlocks (port, dmaVa, ucdPa, lun, 1U, 1U, bs);
    bool sigOk = (data[0] == 'E' && data[1] == 'F' && data[2] == 'I' && data[3] == ' ' &&
                  data[4] == 'P' && data[5] == 'A' && data[6] == 'R' && data[7] == 'T');
    uint64_t elba = stLe64 (data + 72);
    uint32_t nent = stLe32 (data + 80);
    uint32_t esz = stLe32 (data + 84);
    if (!gh.ok || !sigOk || esz != 128U || !nent || nent > 128U || elba < 2ULL || elba > 0x10000ULL) {
      opd_k_snprintf (line, sizeof (line), "   L%u GPT hdr bad: ok=%u sig=%u elba=%x n=%u", lun, gh.ok, sigOk ? 1U : 0U, static_cast<unsigned> (elba), nent);
      if (3U + k < 7U) { /* keep rows 3..5 clean */ }
      continue;
    }
    li[k].gptOk = 1U;
    uint32_t totalBytes = nent * esz;
    uint32_t nb = (totalBytes + bs - 1U) / bs;
    if (nb * bs > kStMaxData) nb = kStMaxData / bs;
    StResult ge = stScsiReadBlocks (port, dmaVa, ucdPa, lun, static_cast<uint32_t> (elba), nb, bs);
    if (!ge.ok) continue;
    for (uint32_t e = 0; e < nent && s_nparts < 192U; ++e) {
      const uint8_t *ep = data + e * esz;
      bool used = false;
      for (unsigned b = 0; b < 16U; ++b) if (ep[b]) { used = true; break; }
      if (!used) continue;
      PInfo &pi = s_parts[s_nparts++];
      pi.lun = lun;
      pi.idx = e + 1U;
      pi.bs = bs;
      pi.first = stLe64 (ep + 32);
      pi.last = stLe64 (ep + 40);
      unsigned c2 = 0;
      for (unsigned c = 0; c < 36U && c2 < 19U; ++c) {
        uint16_t u = static_cast<uint16_t> (ep[56 + 2 * c]) | (static_cast<uint16_t> (ep[57 + 2 * c]) << 8);
        if (!u) break;
        pi.nm[c2++] = (u >= 32 && u <= 126) ? static_cast<char> (u) : '?';
      }
      pi.nm[c2] = '\0';
      pi.rank = stNameRank (pi.nm);
      bool nmIsUd = true;
      for (unsigned q = 0; q < 9U; ++q) {
        char want = "userdata"[q];
        if (pi.nm[q] != want) { nmIsUd = false; break; }
      }
      if (nmIsUd) {
        li[k].hasUd = 1;
        li[k].udFirst = pi.first;
        li[k].udLast = pi.last;
      }
    }
    li[k].inuse = (nent < 9999U) ? nent : 0U;
  }

  // Compact LUN GPT summary lines (rows 7..9)
  unsigned sumRow = 7U;
  for (unsigned k = 0; k < nScan && k < 3U; ++k) {
    unsigned nOnLun = 0;
    for (unsigned i = 0; i < s_nparts; ++i) if (s_parts[i].lun == li[k].lun) ++nOnLun;
    opd_k_snprintf (line, sizeof (line), "S L%u gpt=%u parts=%u ud=%d udf=%x",
                    li[k].lun, li[k].gptOk, nOnLun, li[k].hasUd, static_cast<unsigned> (li[k].udFirst));
    stSetLine (sumRow++, line);
  }

  // Priority-sorted partition rows (fill remaining rows 10..19 -> 10 partitions; or start at row 10)
  // Actually rows 7..9 used for summaries -> use rows 10..19 (10 rows) + ensure userdata always in them.
  unsigned outRow = 10U;
  for (unsigned rank = 0; rank < 3U && outRow < 14U; ++rank) {
    for (unsigned i = 0; i < s_nparts && outRow < 14U; ++i) {
      const PInfo &pi = s_parts[i];
      if (pi.rank != rank) continue;
      uint64_t sizeBytes = (pi.last - pi.first + 1ULL) * pi.bs;
      uint32_t miB = static_cast<uint32_t> (sizeBytes >> 20);
      opd_k_snprintf (line, sizeof (line), "P L%u#%03u %-13s %x..%x %uM",
                      pi.lun, pi.idx, pi.nm, static_cast<unsigned> (pi.first),
                      static_cast<unsigned> (pi.last), miB);
      stSetLine (outRow++, line);
    }
  }

  // userdata summary + fs signature (rows 20, 21)
  int udLunIdx = -1;
  for (unsigned k = 0; k < nScan; ++k) if (li[k].hasUd) { udLunIdx = static_cast<int> (k); break; }
  if (udLunIdx >= 0) {
    const LunInfo &ul = li[udLunIdx];
    uint32_t udBlocks = (4096U / ul.bs) ? (4096U / ul.bs) : 1U;
    if (udBlocks > 16U) udBlocks = 16U;
    StResult ub = stScsiReadBlocks (port, dmaVa, ucdPa, static_cast<uint8_t> (ul.lun),
                                    static_cast<uint32_t> (ul.udFirst), udBlocks, ul.bs);
    uint32_t f2fs = stLe32 (data + 1024);
    uint32_t ext4 = static_cast<uint32_t> (data[1080]) | (static_cast<uint32_t> (data[1081]) << 8);
    uint32_t m0 = stLe32 (data);
    uint32_t gb = static_cast<uint32_t> (((ul.udLast - ul.udFirst + 1ULL) * ul.bs) >> 30);
    opd_k_snprintf (line, sizeof (line), "UD LUN%u first=%x last=%x size=%uGB", ul.lun,
                    static_cast<unsigned> (ul.udFirst), static_cast<unsigned> (ul.udLast), gb);
    stSetLine (20, line);
    opd_k_snprintf (line, sizeof (line), "UDfs r=%u m0=%08x f2fs=%08x ext4=%04x (1=f2fs,53ef=ext4)",
                    ub.ok, m0, f2fs, ext4);
    stSetLine (21, line);
    IOLog ("MtkUfs WP23 USERDATA: LUN%u first=%llu last=%llu bs=%u f2fs=%x ext4=%x\n",
           ul.lun, static_cast<unsigned long long> (ul.udFirst), static_cast<unsigned long long> (ul.udLast),
           ul.bs, f2fs, ext4);
    runShngRootProbe (static_cast<uint8_t> (ul.lun), ul.udFirst, ul.udLast, ul.bs);
  } else {
    stSetLine (20, "userdata not found in scanned LUN GPTs (check S L lines above)");
    opd_k_snprintf (line, sizeof (line), "scanned=%u totalParts=%u s_nparts=%u", nScan, nLunIds, s_nparts);
    stSetLine (21, line);
  }
  opd_draw_gpt_panel ();
}

}  // namespace

void NativeUfs::runProbe (unsigned probe, unsigned rootMode)
{
  using namespace MtkUfs;
  // Pure read of PHY 0x8C before power SMCs (expected 0 if power-gated)
  volatile uint32_t *phyBase = nullptr;
  if (!s_phyMap20) {
    IODeviceMemory *pmem = IODeviceMemory::withRange(0x112a0000ULL, 0x10000U);
    if (pmem) {
      IOMemoryMap *m = pmem->map (kIOMapAnywhere | kIOMapInhibitCache);
      pmem->release ();
      if (m) { m->retain (); s_phyMap20 = m; }
    }
  }
  if (s_phyMap20) phyBase = reinterpret_cast<volatile uint32_t *>(s_phyMap20->getVirtualAddress ());
  uint32_t p8cPre = 0;
  if (phyBase) p8cPre = phyBase[0x08C / 4];
  native_ufs_phy8c_pre = p8cPre;

  if (probe == 0 && rootMode == 0) return;

  // Step 0: read-only GET_VCC_NUM (SMC sanity + capability probe)
  // slot 0: GET_VCC_NUM (sub=BIT(6)=0x40, args=0,0)
  opdUfsSmcCall(0x40ULL, 0, 0, 0);

  // Step 1: VA09_PWR_CTRL(on=1): sub=BIT(0)=0x1, v1=on(1)
  opdUfsSmcCall(0x01ULL, 1, 0, 1);
  IODelay (250); // let VA09 stabilize

  // Step 2: MTCMOS power cycle if supported: MT off then on (sub=BIT(9)=0x200, v1=on/off)
  opdUfsSmcCall(0x200ULL, 0, 0, 2);
  IODelay (1000);
  opdUfsSmcCall(0x200ULL, 1, 0, 3);
  IODelay (2000);

  // Read PHY 0x8C / 0xB044 AFTER VA09+MTCMOS power-up (did PHY power domain come alive?)
  uint32_t p8cPost = 0, pb44Post = 0;
  if (phyBase) {
    p8cPost = phyBase[0x08C / 4];
    pb44Post = phyBase[0xB044 / 4];
  }
  native_ufs_phy8c_post = p8cPost;
  native_ufs_phyb44_post = pb44Post;

  // Step 3: MPHY set_active pure MMIO writes (now PHY is powered!) - only if not reading all zeros
  if (phyBase && (p8cPost != 0 || pb44Post != 0)) {
    volatile uint32_t *r8c = phyBase + 0x08C / 4;
    volatile uint32_t *rb44 = phyBase + 0xB044 / 4;
    volatile uint32_t *rac = phyBase + 0xA0AC / 4;
    volatile uint32_t *r9c = phyBase + 0xA09C / 4;
    uint32_t v = *r8c | (1U << 11);
    *r8c = v;
    v &= ~((1U << 10) | (1U << 9) | (1U << 8));
    *r8c = v;
    uint32_t vb = *rb44 | (1U << 18);
    *rb44 = vb;
    vb &= ~((1U << 17) | (1U << 20) | (1U << 19));
    *rb44 = vb;
    uint32_t vac = *rac | (1U << 1);
    *rac = vac;
    vac &= ~(1U << 0);
    *rac = vac;
    IODelay (10);
    *r9c = (*r9c) & ~(1U << 18);
    __asm__ volatile ("dsb sy" ::: "memory");
    IODelay (2000);
  }

  // Step 4: UFS device RST_n pulse via ATF (Linux ufs_mtk_device_reset exact order):
  // device_reset_ctrl(0): sub=BIT(1)=0x2, high=0
  opdUfsSmcCall(0x02ULL, 0, 0, 4);
  fPort.write32 (fPort.ctx, kRegHce, 0); // disable HBA in middle of reset pulse
  IODelay (20); // >=10us low pulse
  opdUfsSmcCall(0x02ULL, 1, 0, 5); // release RST_n high
  IODelay (12000); // 12ms for device to respond to rst_n

  // Step 5: refclk notify PRE + REFCLK_CTRL handshake + POST
  // ref_clk_notify(on=1, stage=PRE_CHANGE=0): sub=BIT(3)=0x8, on=1, stage=0
  opdUfsSmcCall(0x08ULL, 1, 0, 6);
  native_ufs_refclk_before = fPort.read32 (fPort.ctx, MtkReg::kRefclkCtrl);
  fPort.write32 (fPort.ctx, MtkReg::kRefclkCtrl, 1);
  for (unsigned i = 0; i < 30U; ++i) {
    uint32_t rv = fPort.read32 (fPort.ctx, MtkReg::kRefclkCtrl);
    if (((rv & 2U) >> 1) == (rv & 1U)) break;
    IODelay (100);
  }
  native_ufs_refclk_after = fPort.read32 (fPort.ctx, MtkReg::kRefclkCtrl);
  IODelay (32);
  // POST_CHANGE=1
  opdUfsSmcCall(0x08ULL, 1, 1, 7);

  // Step 6: clean HCI state, HCE enable per Linux
  fPort.write32 (fPort.ctx, kRegIe, 0);
  fPort.write32 (fPort.ctx, kRegIs, 0xffffffffU);
  fPort.write32 (fPort.ctx, kRegAhit, 0);
  uint32_t xo = fPort.read32 (fPort.ctx, MtkReg::kXoufsCtrl);
  fPort.write32 (fPort.ctx, MtkReg::kXoufsCtrl, xo | kXoufsCtrlClkCg);
  fPort.write32 (fPort.ctx, kRegHce, kHceEnable);
  fPort.delayUs (fPort.ctx, 600U);
  uint32_t hceNow = fPort.read32 (fPort.ctx, kRegHce);
  for (unsigned i = 0; i < 50U; ++i) {
    hceNow = fPort.read32 (fPort.ctx, kRegHce);
    if (hceNow & kHceEnable) break;
    fPort.delayUs (fPort.ctx, 1000U);
  }
  fPort.delayUs (fPort.ctx, 2000U);
  native_ufs_hce_after = fPort.read32 (fPort.ctx, kRegHce);
  native_ufs_hcs_after = fPort.read32 (fPort.ctx, kRegHcs);

  uint32_t pwrLocal = 0;
  dmeGet (fPort, kAttrPaPwrMode, &pwrLocal, 20000U, 10U);
  native_ufs_link_pwr = pwrLocal;

  // Step 7: pure LINKSTARTUP (T1)
  DiagUicOut t1 = diagUic (fPort, kUicCmdDmeLinkStartup, 0, 0, 0, 300000U);
  native_ufs_t1_st = t1.st;
  native_ufs_t1_res = t1.res;
  native_ufs_t1_arg2 = t1.arg2;
  native_ufs_t1_is = t1.is;
  fPort.delayUs (fPort.ctx, 20000U);
  uint32_t prb1 = readMtkProbe (fPort, true);
  uint32_t hcs1 = fPort.read32 (fPort.ctx, kRegHcs);

  // T2 fallback: DME_RESET -> DME_ENABLE -> LINKSTARTUP if not up
  native_ufs_t2_st = 0xFF; native_ufs_t2_res = 0xFF;
  if ((hcs1 & 1U) == 0 && ((prb1 >> 28) & 0xFU) != 2U) {
    (void)diagUic (fPort, kUicCmdDmeReset, 0, 0, 0, 200000U);
    fPort.delayUs (fPort.ctx, 5000U);
    (void)diagUic (fPort, kUicCmdDmeEnable, 0, 0, 0, 200000U);
    fPort.delayUs (fPort.ctx, 5000U);
    DiagUicOut t2 = diagUic (fPort, kUicCmdDmeLinkStartup, 0, 0, 0, 300000U);
    native_ufs_t2_st = t2.st; native_ufs_t2_res = t2.res;
    fPort.delayUs (fPort.ctx, 20000U);
  }

  // Step 8: DME_PEER_GET PA_MaxRxHSGear (0x1587) proof of remote chip
  DiagUicOut pg = diagUic (fPort, kUicCmdDmePeerGet, (0x1587U << 16), 0, 0, 100000U);
  native_ufs_peer_st = pg.st;
  native_ufs_peer_res = pg.res;
  native_ufs_peer_val = pg.val;

  // WP51: MediaTek ufs-mediatek.c pre_pwr_change + FASTAUTO bridge (0x44)
  {
    uint32_t tx0 = stDmeGetRaw (fPort, 0x1568U);
    uint32_t rx0 = stDmeGetRaw (fPort, 0x1583U);
    uint32_t pwr0 = stDmeGetRaw (fPort, 0x1571U);
    uint32_t hs0 = stDmeGetRaw (fPort, 0x156AU);
    uint32_t txL = stDmeGetRaw (fPort, 0x1561U);
    uint32_t rxL = stDmeGetRaw (fPort, 0x1581U);
    if (txL < 1U || txL > 4U || txL == 0xdead0000U) txL = 1U;
    if (rxL < 1U || rxL > 4U || rxL == 0xdead0000U) rxL = 1U;
    if (hs0 < 1U || hs0 > 2U || hs0 == 0xdead0000U) hs0 = 2U;
    opd_ufs_gear_tx_pre = tx0; opd_ufs_gear_rx_pre = rx0; opd_ufs_pwr_pre = pwr0;

    (void)stDmeSetRaw (fPort, 0xD0A8U, 0U);
    (void)stDmeSetRaw (fPort, 0x155EU, 0U);
    uint32_t spc = stDmeGetRaw (fPort, 0xD0A6U);
    if (spc != 0xdead0000U) (void)stDmeSetRaw (fPort, 0xD0A6U, spc & ~0x40U);

    const uint32_t tgtPwrs[2] = {0x44U, 0x11U};
    uint32_t okFlag = 0U, nib = 0U;
    for (int ti = 0; ti < 2 && !okFlag; ++ti) {
      struct AttrSet { uint32_t attr; uint32_t val; } attrs[8] = {
        {0x1569U, 1U}, {0x1584U, 1U}, {0x1568U, 1U}, {0x1583U, 1U},
        {0x1560U, txL}, {0x1580U, rxL}, {0x156AU, hs0}, {0x15D4U, 0x03U}
      };
      for (int ai = 0; ai < 8; ++ai) {
        DiagUicOut sr = diagUic (fPort, MtkUfs::kUicCmdDmeSet, (attrs[ai].attr << 16), 0, attrs[ai].val, 100000U);
        uint32_t rc = (sr.st == 0U) ? 0U : sr.res;
        if (ti == 0) nib |= ((rc & 0xFU) << (ai * 4));
      }
      (void)stDmeSetRaw (fPort, 0x15B0U, 8191U);
      (void)stDmeSetRaw (fPort, 0x15B1U, 65535U);
      (void)stDmeSetRaw (fPort, 0x15B2U, 32767U);
      (void)stDmeSetRaw (fPort, 0x15B3U, 8191U);
      (void)stDmeSetRaw (fPort, 0x15B4U, 65535U);
      (void)stDmeSetRaw (fPort, 0x15B5U, 32767U);

      StPmcRes pr = stPmcSetMode (fPort, tgtPwrs[ti]);
      opd_ufs_dme_res = pr.dmeRes;
      opd_ufs_upmcrs = pr.upmcrs;
      opd_ufs_ms_wait = pr.msWait;
      uint32_t hcsN = fPort.read32 (fPort.ctx, kRegHcs);
      if ((pr.pwrAfter == tgtPwrs[ti]) && (pr.upmcrs == 1U || pr.upmcrs == 0U) && (hcsN & 1U)) {
        okFlag = 1U;
      } else if (!(hcsN & 1U)) {
        (void)diagUic (fPort, kUicCmdDmeLinkStartup, 0, 0, 0, 300000U);
        fPort.delayUs (fPort.ctx, 30000U);
      }
    }
    if (!okFlag) {
      (void)stDmeSetRaw (fPort, 0x1568U, tx0);
      (void)stDmeSetRaw (fPort, 0x1583U, rx0);
      (void)stDmeSetRaw (fPort, 0x1571U, pwr0);
      uint32_t hcsN = fPort.read32 (fPort.ctx, kRegHcs);
      if (!(hcsN & 1U)) {
        (void)diagUic (fPort, kUicCmdDmeLinkStartup, 0, 0, 0, 300000U);
        fPort.delayUs (fPort.ctx, 30000U);
      }
      opd_ufs_cfg_nib = nib | 0x80000000U;
    } else {
      opd_ufs_cfg_nib = nib;
    }
    opd_ufs_gear_tx_post = stDmeGetRaw (fPort, 0x1568U);
    opd_ufs_gear_rx_post = stDmeGetRaw (fPort, 0x1583U);
    native_ufs_link_pwr = stDmeGetRaw (fPort, 0x1571U);
    opd_ufs_pwr_post = native_ufs_link_pwr;
    printf ("OPD2405 WP51 UFS LINK pwr %x->%x g=%u/%u dmer=%x up=%u ms=%u cfg=%08x\n",
        (unsigned int)opd_ufs_pwr_pre, (unsigned int)opd_ufs_pwr_post,
        (unsigned int)opd_ufs_gear_tx_post, (unsigned int)opd_ufs_gear_rx_post,
        (unsigned int)opd_ufs_dme_res, (unsigned int)opd_ufs_upmcrs,
        (unsigned int)opd_ufs_ms_wait, (unsigned int)opd_ufs_cfg_nib);
  }

  native_ufs_hcs_final = fPort.read32 (fPort.ctx, kRegHcs);
  native_ufs_hce_after = fPort.read32 (fPort.ctx, kRegHce);
  native_ufs_mtk_probe = readMtkProbe (fPort, true);
  native_ufs_e48_final = fPort.read32 (fPort.ctx, 0x48U);
  native_ufs_e38_final = fPort.read32 (fPort.ctx, 0x38U) & 0xFFFFU;

  IOLog ("MtkUfs WP20: P8C %08x->%08x HCS=%08x DEV=%u PRB=%08x T1(%u,%u) T2(%u,%u) PE(%u,%u,val=%08x)\n",
         p8cPre, p8cPost, native_ufs_hcs_final, native_ufs_hcs_final & 1U, native_ufs_mtk_probe,
         t1.st, t1.res, native_ufs_t2_st, native_ufs_t2_res, pg.st, pg.res, pg.val);

  // wpfix21: once link is UP (HCS bit0 DEV present and our link state ready), run read-only UTP/SCSI GPT probe
  static bool s_storage_done = false;
  if (!s_storage_done && (native_ufs_hcs_final & 1U)) {
    s_storage_done = true;
    runStorageProbe (fPort);
  }
}

IOService *NativeUfs::probe (IOService *provider, SInt32 *score)
{
  if (!provider) return nullptr;
  if (score) *score = 1000;
  return this;
}

bool NativeUfs::start (IOService *provider)
{
  unsigned probe = 0, rootMode = 0;
  PE_parse_boot_argn (MtkUfs::kBootArgProbe, &probe, sizeof (probe));
  PE_parse_boot_argn (MtkUfs::kBootArgRoot, &rootMode, sizeof (rootMode));
  ++native_ufs_probe_calls;
  if ((probe == 0 && rootMode == 0) || !OSDynamicCast (IOPlatformExpertDevice, provider)) return false;
  if (!mapController ()) {
    IOLog ("MtkUfs: cannot map UFSHCI 0x%llx/0x%x\n", static_cast<unsigned long long> (MtkUfs::kUfshciBase),
           MtkUfs::kUfshciSize);
    return false;
  }
  buildPort ();
  runProbe (probe, rootMode);
  return rootMode != 0 || probe != 0;
}

void NativeUfs::stop (IOService *provider)
{
  if (fIrqAttached) {
    armcpu_spi_mask (MtkUfs::kUfsIntId, true);
    if (fBase) fPort.write32 (fPort.ctx, MtkUfs::kRegIe, 0);
    fIrqAttached = false;
  }
  fMap.reset ();
  fBase = 0;
  IOService::stop (provider);
}


extern "C" int opd_ufs_timer_sec61_write (const uint8_t *buf4096)
{
  if (!buf4096 || !s_gDmaVa || !s_gPort || !s_logStartLba) return -1;
  uint32_t db = s_gPort->read32 (s_gPort->ctx, kUtrlDoorbell);
  if (db & 1U) return -2;
  uint32_t exp = 0;
  if (!__atomic_compare_exchange_n (&s_utp_lock, &exp, 1U, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return -3;

  uint8_t *dst = s_gDmaVa + kStDataOff;
  memcpy (dst, buf4096, 4096U);
  uint32_t lba = s_logStartLba + 61U;
  uint8_t cdb[10] = {0x2AU, 0x08U, 0, 0, 0, 0, 0, 0, 1U, 0};
  cdb[2] = static_cast<uint8_t> (lba >> 24);
  cdb[3] = static_cast<uint8_t> (lba >> 16);
  cdb[4] = static_cast<uint8_t> (lba >> 8);
  cdb[5] = static_cast<uint8_t> (lba);
  StResult r = stRunCmdOnce_locked (*s_gPort, s_gDmaVa, s_gUcdPa, false, static_cast<uint8_t> (s_logLun),
                                   cdb, 10U, 1U, 4096U, 5U);
  if (r.ok) memcpy (s_sec61_shadow, buf4096, 4096U);
  __atomic_store_n (&s_utp_lock, 0U, __ATOMIC_RELEASE);
  return r.ok ? 1 : -100;
}

extern "C" int opd_ufs_panic_ev_write (const uint8_t *buf4096)
{
  if (!buf4096 || !s_gDmaVa || !s_gPort || !s_logStartLba) return -1;
  uint32_t db = s_gPort->read32 (s_gPort->ctx, kUtrlDoorbell);
  if (db & 1U) return -2;
  uint32_t exp = 0;
  if (!__atomic_compare_exchange_n (&s_utp_lock, &exp, 1U, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return -3;

  uint8_t *dst = s_gDmaVa + kStDataOff;
  memcpy (dst, buf4096, 4096U);
  uint32_t lba = s_logStartLba + 62U;
  uint8_t cdb[10] = {0x2AU, 0x08U, 0, 0, 0, 0, 0, 0, 1U, 0};
  cdb[2] = static_cast<uint8_t> (lba >> 24);
  cdb[3] = static_cast<uint8_t> (lba >> 16);
  cdb[4] = static_cast<uint8_t> (lba >> 8);
  cdb[5] = static_cast<uint8_t> (lba);
  StResult r = stRunCmdOnce_locked (*s_gPort, s_gDmaVa, s_gUcdPa, false, static_cast<uint8_t> (s_logLun),
                                   cdb, 10U, 1U, 4096U, 5U);
  if (r.ok) memcpy (s_sec62_shadow, buf4096, 4096U);
  __atomic_store_n (&s_utp_lock, 0U, __ATOMIC_RELEASE);
  return r.ok ? 1 : -100;
}
