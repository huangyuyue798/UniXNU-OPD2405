// SPDX-License-Identifier: BSD-2-Clause-Patent
// MtkUfs — MT6897 UFSHCI platform glue implementation (no IOKit dependency).
#include "MtkUfsPlatform.h"

extern "C" {
volatile uint32_t native_ufs_uic_last_is = 0;
volatile uint32_t native_ufs_uic_err_dme = 0;
volatile uint32_t native_ufs_ls_result = 0;
volatile uint32_t native_ufs_ls_timedout = 0;
}

namespace MtkUfs {
namespace {

inline uint32_t rd(const UfsPort &p, uint32_t offset) { return p.read32(p.ctx, offset); }
inline void wr(const UfsPort &p, uint32_t offset, uint32_t value) { p.write32(p.ctx, offset, value); }
inline uint64_t nowNs(const UfsPort &p) { return p.ticks ? p.ticks(p.ctx) : 0; }
inline void waitUs(const UfsPort &p, uint32_t us)
{
  if (p.delayUs && us) p.delayUs(p.ctx, us);
}
inline uint64_t elapsedNs(uint64_t start, uint64_t now)
{
  return now >= start ? now - start : 0;
}
inline bool timeoutReached(uint64_t start, uint64_t now, uint32_t timeoutUs)
{
  return elapsedNs(start, now) >= static_cast<uint64_t>(timeoutUs) * 1000ULL;
}

inline bool portValid(const UfsPort &p)
{
  return p.read32 != nullptr && p.write32 != nullptr;
}

uint32_t pollRegister(const UfsPort &p, uint32_t offset, uint32_t mask, uint32_t value,
                      uint32_t startDelayUs, uint32_t timeoutUs, uint32_t pollIntervalUs,
                      bool *timedOut)
{
  uint64_t start = nowNs(p);
  if (startDelayUs) waitUs(p, startDelayUs);
  for (;;) {
    const uint32_t v = rd(p, offset);
    if ((v & mask) == value) {
      if (timedOut) *timedOut = false;
      return v;
    }
    if (timeoutReached(start, nowNs(p), timeoutUs)) {
      if (timedOut) *timedOut = true;
      return v;
    }
    waitUs(p, pollIntervalUs ? pollIntervalUs : 10U);
  }
}

} // namespace

uint32_t normalizeIpVer(uint32_t raw)
{
  return (raw & 0xFF000000U) == 0x01000000U ? ((raw & 0x00FFFFFFU) | 0x10000000U) : raw;
}

bool isMt6897IpVer(uint32_t normalized) { return normalized == kIpVerMt6897; }

Capabilities decodeCapabilities(uint32_t cap, uint32_t mcqCap)
{
  Capabilities c;
  c.cap = cap;
  c.mcqCap = mcqCap;
  c.nutrs = (cap & kCapNutrsMask) + 1U;
  c.nutmrs = ((cap >> kCapNutmrsShift) & kCapNutmrsMask) + 1U;
  c.addr64 = (cap & kCap64BitAddr) != 0;
  c.autoHibern8Cap = (cap & kCapAutoHibern8) != 0;
  c.mcqCapable = mcqCap != 0;
  return c;
}

HostState probeOnce(const UfsPort &port)
{
  HostState s;
  if (!portValid(port)) return s;
  s.cap = rd(port, kRegCap);
  s.ver = rd(port, kRegVer);
  s.hcpid = rd(port, kRegHcpid);
  s.ipVerRaw = rd(port, MtkReg::kIpVer);
  s.ipVer = normalizeIpVer(s.ipVerRaw);
  s.ipVerMt6897 = isMt6897IpVer(s.ipVer);
  s.is = rd(port, kRegIs);
  s.ie = rd(port, kRegIe);
  s.hcs = rd(port, kRegHcs);
  s.hce = rd(port, kRegHce);
  s.hceEnabled = (s.hce & kHceEnable) != 0;
  return s;
}

Status enableHostController(const UfsPort &port, const HceOptions &options, HceReport *report)
{
  if (!portValid(port)) return Status::BadArgument;
  HceReport r;
  const uint64_t start = nowNs(port);
  r.hceBefore = rd(port, kRegHce);
  r.hcsBefore = rd(port, kRegHcs);
  r.xoufsBefore = rd(port, MtkReg::kXoufsCtrl);
  r.wasEnabled = (r.hceBefore & kHceEnable) != 0;

  if (!r.wasEnabled) {
    // Linux ufs_mtk_hce_enable_notify(PRE_CHANGE)：CLK_CG early，绕开异常 ERR_CHK 防止 host hang。
    // 只置位不清除；不 pulse reset（XNU 没有 MTK 时钟/复位归属，复位线留在 LK 交棒状态）。
    if (options.setXoufsClkCg && !(r.xoufsBefore & kXoufsCtrlClkCg)) {
      wr(port, MtkReg::kXoufsCtrl, r.xoufsBefore | kXoufsCtrlClkCg);
      r.clkCgWritten = true;
    }
    r.xoufsAfter = rd(port, MtkReg::kXoufsCtrl);
    // 与 Linux ufshcd_hba_start() 一致：只写 CONTROLLER_ENABLE(=1)，不合并其它位。
    wr(port, kRegHce, kHceEnable);
    if (options.initialDelayUs) waitUs(port, options.initialDelayUs);
  } else {
    r.xoufsAfter = r.xoufsBefore;
  }

  // 初始化期间 HCE 会 1→0→1；完成时硬件把 HCE 置回 1。与 Linux ufshcd_hba_execute_hce 一致：
  // 只等 REG_CONTROLLER_ENABLE(HCE) 回 1。HCS bit0 是 DEVICE_PRESENT，要等 LINKSTARTUP 后才置位。
  const uint32_t hceTimeout = options.timeoutUs ? options.timeoutUs : 50000U;
  const uint32_t pollUs = options.pollIntervalUs ? options.pollIntervalUs : 10U;
  uint32_t hce = rd(port, kRegHce);
  uint32_t hcs = rd(port, kRegHcs);
  uint64_t deadlineStart = nowNs(port);
  for (;;) {
    hce = rd(port, kRegHce);
    hcs = rd(port, kRegHcs);
    if (hce & kHceEnable) {
      break;
    }
    if (timeoutReached(deadlineStart, nowNs(port), hceTimeout)) {
      break;
    }
    waitUs(port, pollUs);
  }
  r.hceAfter = hce;
  r.hcsAfter = hcs;
  r.elapsedUs = elapsedNs(start, nowNs(port)) / 1000ULL;
  if (report) *report = r;
  return (hce & kHceEnable) ? Status::Ok : Status::HceTimeout;
}

uint32_t acknowledgeInterrupts(const UfsPort &port, uint32_t mask)
{
  if (!portValid(port)) return 0;
  const uint32_t pending = rd(port, kRegIs);
  const uint32_t clear = pending & mask;
  if (clear) wr(port, kRegIs, clear);
  return pending;
}

uint32_t readMtkProbe(const UfsPort &port, bool rewriteSelectors)
{
  if (!portValid(port)) return 0;
  if (rewriteSelectors) {
    // 与 ufs_mtk_dbg_sel() 的 ip_ver >= MT6983 / 非 legacy 分支一致（MT6897 走这里）。
    wr(port, MtkReg::kDebugSel, 0x00820820U);
    wr(port, MtkReg::kDebugSelB0, 0x00000000U);
    wr(port, MtkReg::kDebugSelB1, 0x55555555U);
    wr(port, MtkReg::kDebugSelB2, 0xAAAAAAAAU);
    wr(port, MtkReg::kDebugSelB3, 0xFFFFFFFFU);
  }
  return rd(port, MtkReg::kProbe);
}

Status uicCommand(const UfsPort &port, uint32_t command, uint32_t arg1, uint32_t arg2, uint32_t arg3,
                  uint32_t timeoutUs, uint32_t pollIntervalUs, UicResult *result)
{
  UicResult r;
  if (result) *result = r;
  if (!portValid(port)) return Status::BadArgument;
  // 在最低层强制项目硬约束：休眠/电源切换/复位类 UIC 命令一律拒绝（见 README §不变量）。
  // 同时禁止 DME_SET(PA_PWRMODE)：保持 LK 留下的 FAST/gear/lane，不做运行时链路电源切换。
  const uint32_t attr = (arg1 >> 16) & 0xFFFFU;
  if (isForbiddenUicCommand(command) || (command == kUicCmdDmeSet && isForbiddenDmeSet(attr))) {
    r.forbidden = true;
    if (result) *result = r;
    return Status::Forbidden;
  }
  // 清掉遗留的 UCCS（写 1 清），避免把上一次完成误判成本次。
  const uint32_t stale = rd(port, kRegIs) & kIsUccs;
  if (stale) wr(port, kRegIs, stale);
  wr(port, kRegUicArg1, arg1);
  wr(port, kRegUicArg2, arg2);
  wr(port, kRegUicArg3, arg3);
  wr(port, kRegUicCmd, command & 0xFFU);

  const uint64_t start = nowNs(port);
  uint32_t is_now = rd(port, kRegIs);
  for (;;) {
    is_now = rd(port, kRegIs);
    if (is_now & kIsUccs) {
      r.completed = true;
      break;
    }
    if (is_now & kIsUicError) {
      /* UIC reported an error flag without UCCS: stop early and keep real status */
      r.result = static_cast<uint8_t>(rd(port, kRegUicArg2) & 0xFFU);
      native_ufs_uic_last_is = is_now;
      native_ufs_uic_err_dme = rd(port, 0x48U);
      if (result) *result = r;
      return Status::UicError;
    }
    if (timeoutReached(start, nowNs(port), timeoutUs)) {
      r.timedOut = true;
      break;
    }
    waitUs(port, pollIntervalUs ? pollIntervalUs : 10U);
  }
  if (r.timedOut) {
    native_ufs_uic_last_is = is_now;
    native_ufs_uic_err_dme = rd(port, 0x48U);
    if (result) *result = r;
    return Status::UicTimeout;
  }
  r.result = static_cast<uint8_t>(rd(port, kRegUicArg2) & 0xFFU);
  r.value = rd(port, kRegUicArg3);
  wr(port, kRegIs, kIsUccs); // 写 1 清 UCCS
  if (result) *result = r;
  return r.result == 0 ? Status::Ok : Status::UicError;
}

Status dmeGet(const UfsPort &port, uint32_t attr, uint32_t *value, uint32_t timeoutUs, uint32_t pollIntervalUs)
{
  if (!value) return Status::BadArgument;
  UicResult r;
  const Status s = uicCommand(port, kUicCmdDmeGet, makeMib(attr), 0, 0, timeoutUs, pollIntervalUs, &r);
  if (s != Status::Ok) return s;
  *value = r.value;
  return Status::Ok;
}

Status dmeSet(const UfsPort &port, uint32_t attr, uint32_t value, uint32_t timeoutUs, uint32_t pollIntervalUs)
{
  if (isForbiddenDmeSet(attr)) return Status::Forbidden;
  UicResult r;
  return uicCommand(port, kUicCmdDmeSet, makeMib(attr), 0, value, timeoutUs, pollIntervalUs, &r);
}

Status readLinkState(const UfsPort &port, LinkState *state, uint32_t timeoutUs)
{
  if (!state) return Status::BadArgument;
  *state = LinkState{};
  if (!portValid(port)) return Status::BadArgument;
  LinkState s;
  const uint32_t pollUs = 10U;
  Status st = dmeGet(port, kAttrPaTxGear, &s.txGear, timeoutUs, pollUs);
  if (st != Status::Ok) return Status::LinkStateReadFailed;
  st = dmeGet(port, kAttrPaRxGear, &s.rxGear, timeoutUs, pollUs);
  if (st != Status::Ok) return Status::LinkStateReadFailed;
  st = dmeGet(port, kAttrPaHsSeries, &s.hsSeries, timeoutUs, pollUs);
  if (st != Status::Ok) return Status::LinkStateReadFailed;
  st = dmeGet(port, kAttrPaPwrMode, &s.pwrMode, timeoutUs, pollUs);
  if (st != Status::Ok) return Status::LinkStateReadFailed;
  // 可选字段：读失败不影响 valid（不同器件/固件对 lane 属性的可见性可能不同）。
  (void)dmeGet(port, kAttrPaConnectedTxDataLanes, &s.txLanes, timeoutUs, pollUs);
  (void)dmeGet(port, kAttrPaConnectedRxDataLanes, &s.rxLanes, timeoutUs, pollUs);
  s.probeRaw = readMtkProbe(port, true);
  s.stateMachine = s.probeRaw & 0x1FU;
  s.linkState = (s.probeRaw >> 28) & 0xFU;
  s.valid = true;
  *state = s;
  return Status::Ok;
}

bool isFastActive(const LinkState &state)
{
  if (!state.valid) return false;
  const uint32_t tx = state.pwrMode & kPaPwrModeMask;
  const uint32_t rx = (state.pwrMode >> 4) & kPaPwrModeMask;
  const bool txFast = tx == kPaPwrModeFast || tx == kPaPwrModeFastAuto;
  const bool rxFast = rx == kPaPwrModeFast || rx == kPaPwrModeFastAuto;
  return txFast && rxFast;
}

Status ensureLinkActive(const UfsPort &port, const LinkStartOptions &options, LinkStartReport *report)
{
  LinkStartReport r;
  if (report) *report = r;
  if (!portValid(port)) return Status::BadArgument;

  Status st = readLinkState(port, &r.before, 20000U);
  if (report) *report = r;
  if (st == Status::Ok && isFastActive(r.before)) return Status::Ok;
  if (!options.allowLinkStartup) return Status::LinkNotActive;

  // Linux ufs_mtk_pre_link()：清 UniPro LPM / 关 deep stall（尽力而为，失败不阻断 LINKSTARTUP）
  if (options.clearUniproPowerDown) {
    if (dmeSet(port, kAttrVsUniproPowerDownControl, 0, 20000U, 10U) == Status::Ok) {
      r.powerDownCleared = true;
    }
  }
  /* Linux ufshcd_disable_host_tx_lcc(): PA_LOCAL_TX_LCC_ENABLE (0x155E) <- 0 */
  (void)dmeSet(port, 0x155EU, 0, 20000U, 10U);
  if (options.disableDeepStall) {
    uint32_t v = 0;
    if (dmeGet(port, kAttrVsSavePowerControl, &v, 20000U, 10U) == Status::Ok) {
      if (!(v & (1U << 6)) ||
          dmeSet(port, kAttrVsSavePowerControl, v & ~(1U << 6), 20000U, 10U) == Status::Ok) {
        r.deepStallCleared = true;
      }
    }
  }
  if (report) *report = r;

  // Linux ufshcd_link_startup：最多 DME_LINKSTARTUP_RETRIES(3) 次；inactive 器件允许多次 LINKSTARTUP。
  // 以起链后实际是否 FAST/FASTAUTO 判定成功（部分固件 UIC result 非 0 但链路已通）。
  const uint32_t settle = options.settleUs ? options.settleUs : 10000U;
  for (unsigned attempt = 0; attempt < 3U; ++attempt) {
    waitUs(port, 100U);
    r.startedLink = true;
    Status ls_st = uicCommand(port, kUicCmdDmeLinkStartup, 0, 0, 0, options.uicTimeoutUs, 10U, &r.startup);
    waitUs(port, settle);
    LinkState after;
    Status rd_st = readLinkState(port, &after, 20000U);
    if (rd_st == Status::Ok) {
      r.after = after;
      if (report) *report = r;
      if (isFastActive(after)) {
        return Status::Ok;
      }
    } else {
      r.after.valid = false;
    }
    native_ufs_ls_result = r.startup.result;
    native_ufs_ls_timedout = r.startup.timedOut ? 1U : 0U;
    if (ls_st == Status::Forbidden) {
      if (report) *report = r;
      return Status::Forbidden;
    }
  }
  native_ufs_ls_result = r.startup.result;
  native_ufs_ls_timedout = r.startup.timedOut ? 1U : 0U;
  if (report) *report = r;
  return Status::LinkStartupFailed;
}

Status requestRefclk(const UfsPort &port, uint32_t timeoutUs, uint32_t pollIntervalUs)
{
  if (!portValid(port)) return Status::BadArgument;
  wr(port, MtkReg::kRefclkCtrl, kRefclkRequest);
  const uint64_t start = nowNs(port);
  for (;;) {
    const uint32_t v = rd(port, MtkReg::kRefclkCtrl);
    // Linux 判据：((value & ACK) >> 1) == (value & REQUEST)，即 ACK 跟随 REQUEST。
    if (((v & kRefclkAck) >> 1) == (v & kRefclkRequest)) break;
    if (timeoutReached(start, nowNs(port), timeoutUs)) return Status::RefclkTimeout;
    waitUs(port, pollIntervalUs ? pollIntervalUs : 10U);
  }
  waitUs(port, kRefclkDefaultWaitUs); // ref_clk_ungating_wait_us
  return Status::Ok;
}

Status releaseRefclk(const UfsPort &port, uint32_t gatingWaitUs)
{
  if (!portValid(port)) return Status::BadArgument;
  waitUs(port, gatingWaitUs); // ref_clk_gating_wait_us
  wr(port, MtkReg::kRefclkCtrl, 0); // REFCLK_RELEASE = 0x0
  const uint64_t start = nowNs(port);
  for (;;) {
    const uint32_t v = rd(port, MtkReg::kRefclkCtrl);
    if (((v & kRefclkAck) >> 1) == (v & kRefclkRequest)) return Status::Ok;
    if (timeoutReached(start, nowNs(port), kRefclkTimeoutUs)) return Status::RefclkTimeout;
    waitUs(port, 10U);
  }
}

Status stopTransferQueue(const UfsPort &port, uint32_t timeoutUs)
{
  if (!portValid(port)) return Status::BadArgument;
  // 与 ShengUfs hostStopQueue 一致：先屏蔽完成中断，再停 transfer request list。
  // 调用者要先确认 UTRLDBR==0（无固件请求在途）再调用本函数。
  wr(port, kRegIe, 0);
  wr(port, kRegUtrlrsr, 0);
  bool timedOut = false;
  (void)pollRegister(port, kRegUtrlrsr, 0x1U, 0U, 0U, timeoutUs ? timeoutUs : 100000U, 10U, &timedOut);
  return timedOut ? Status::QueueTimeout : Status::Ok;
}

Status startTransferQueue(const UfsPort &port, uint64_t utrlPhys, uint32_t timeoutUs)
{
  if (!portValid(port) || (utrlPhys & 0x7FULL)) return Status::BadArgument; // UTRLBA 128 B 对齐
  wr(port, kRegUtrlba, static_cast<uint32_t>(utrlPhys));
  wr(port, kRegUtrlbau, static_cast<uint32_t>(utrlPhys >> 32));
  if (rd(port, kRegUtrlba) != static_cast<uint32_t>(utrlPhys) ||
      rd(port, kRegUtrlbau) != static_cast<uint32_t>(utrlPhys >> 32)) {
    return Status::QueueTimeout; // 回读不一致：拒绝启动
  }
  wr(port, kRegIs, rd(port, kRegIs)); // 清遗留状态（写 1 清）
  wr(port, kRegUtrlrsr, 1U);
  const uint64_t start = nowNs(port);
  const uint32_t timeout = timeoutUs ? timeoutUs : 100000U;
  for (;;) {
    const uint32_t rsr = rd(port, kRegUtrlrsr) & 1U;
    const uint32_t hcs = rd(port, kRegHcs);
    if (rsr && (hcs & kHcsUtrlrdy)) return Status::Ok;
    if (timeoutReached(start, nowNs(port), timeout)) return Status::QueueTimeout;
    waitUs(port, 10U);
  }
}

const char *statusName(Status status)
{
  switch (status) {
  case Status::Ok: return "ok";
  case Status::BadArgument: return "bad-argument";
  case Status::Forbidden: return "forbidden-by-opd2405-policy";
  case Status::HceTimeout: return "hce-timeout";
  case Status::UcrdyTimeout: return "hcs-ucrdy-timeout";
  case Status::QueueTimeout: return "utrl-queue-timeout";
  case Status::UicTimeout: return "uic-timeout";
  case Status::UicError: return "uic-error";
  case Status::RefclkTimeout: return "refclk-timeout";
  case Status::LinkNotActive: return "link-not-active";
  case Status::LinkStateReadFailed: return "link-state-read-failed";
  case Status::LinkStartupFailed: return "link-startup-failed";
  case Status::GptInvalid: return "gpt-invalid";
  case Status::GptNoSpace: return "gpt-no-space";
  case Status::GptCrcMismatch: return "gpt-crc-mismatch";
  case Status::GptPartitionNotFound: return "gpt-partition-not-found";
  case Status::OutOfBounds: return "out-of-bounds";
  }
  return "unknown";
}

} // namespace MtkUfs
