// SPDX-License-Identifier: BSD-2-Clause-Patent
// MtkUfs — MediaTek MT6897 (OPD2405) UFSHCI platform constants and hardware glue.
//
// 这个头/实现是 P2「UFS 持久化」的 MTK glue 骨架：只包含与 IOKit 无关的常量、寄存器模型、
// HCE/DME/链路状态机的最保守“接管固件状态”路径。它不依赖 XNU 头，可在宿主机/容器用普通
// C++17 编译器做语法与单元验证；IOKit 的 NativeUfs 驱动（MtkUfsDriver.cpp）只是在它外面
// 包一层 mapPhys / 中断 / IOBlockStorageDevice。
//
// 硬件来源：
//   [VENDOR-FDT] OPD2405 boot FDT / UniXNU-mt6897-common/dts/mt6897.dtsi:125-139
//   [MAINLINE]   shuilimeiyu/opd2405-mainline kernel/drivers/ufs/host/ufs-mediatek.c/.h + docs/HARDWARE_STATUS.md
//   [LIVE]       collected/OPD2405_live/storage/ufs-nodes.txt（Android 绑定 ufshcd-mtk 112b0000 / ufs_mtk_phy 112a0000）
// 完整设计见 reports/p2-ufs-design.md。
#ifndef MTK_UFS_PLATFORM_H
#define MTK_UFS_PLATFORM_H

#include <stdint.h>
#include <stddef.h>

namespace MtkUfs {

// ---------------------------------------------------------------------------
// 物理地址 / 中断（来源见文件头）
// ---------------------------------------------------------------------------
constexpr uint64_t kUfshciBase = 0x112b0000ULL;   // [VENDOR-FDT] ufshci@112b0000
constexpr uint32_t kUfshciSize = 0x3000U;         // [VENDOR-FDT] 0x3000（含 MTK 私有扩展页 0x2100..0x2824）
constexpr uint64_t kUfsPhyBase = 0x112a0000ULL;   // [VENDOR-FDT] ufsphy@112a0000
constexpr uint32_t kUfsPhySize = 0x10000U;        // [VENDOR-FDT]
constexpr uint32_t kUfsSpi = 168U;                // [VENDOR-FDT] GIC_SPI 168, level high
constexpr uint32_t kUfsIntId = kUfsSpi + 32U;     // = 200，armcpu_spi_attach() 使用的 INTID（SPI 基址 32）
constexpr uint32_t kUfsIrqLevel = 1U;             // level high

// 控制器 not compatible 值：厂商 FDT 与主线 ufs-mediatek 的 of_match 都是 mediatek,mt8183-ufshci。
// 本驱动按 C++ 常量读资源（与 ShengUfs 相同），DTS 节点仅作硬件树文档，不导出到 ADT。
constexpr const char *kUfshciCompatible = "mediatek,mt8183-ufshci";
constexpr const char *kUfsPhyCompatible = "mediatek,mt8183-ufsphy";

constexpr uint64_t kWatchdogBase = 0x1c00a000ULL; // [VENDOR-FDT] watchdog@1c00a000；由 UEFI/平台早期阶段清（非本驱动）
constexpr uint32_t kWatchdogModeEn = 0x00000001U;
constexpr uint32_t kWatchdogModeKey = 0x22000000U; // 写 WDT_MODE 的 key（uefi-opd2405 PlatformSecLib）

// ---------------------------------------------------------------------------
// 标准 UFSHCI 寄存器偏移（JESD223 / Linux include/ufs/ufshci.h）
// ---------------------------------------------------------------------------
enum Reg : uint32_t {
  kRegCap = 0x00,              // CAP: NUTRS[4:0], NUTMRS[18:16], Auto-Hibern8[23], 64-bit[24]
  kRegMcqCap = 0x04,           // MCQCAP —— 本项目禁用 MCQ，只做能力记录
  kRegVer = 0x08,              // VER
  kRegExtCap = 0x0C,
  kRegHcpid = 0x10,            // HCPID
  kRegMcpMid = 0x14,
  kRegAhit = 0x18,             // Auto-Hibernate Idle Timer —— 本项目禁止自动 Hibern8，不写非 0
  kRegIs = 0x20,               // IS（写 1 清）
  kRegIe = 0x24,               // IE
  kRegHcs = 0x30,              // HCS
  kRegHce = 0x34,              // HCE
  kRegUecpa = 0x38,
  kRegUecdl = 0x3C,
  kRegUecn = 0x40,
  kRegUect = 0x44,
  kRegUecdme = 0x48,
  kRegUtrIntAggCtrl = 0x4C,
  kRegUtrlba = 0x50,           // UTRLBA
  kRegUtrlbau = 0x54,          // UTRLBAU
  kRegUtrldbr = 0x58,          // UTRLDBR（doorbell）
  kRegUtrlclr = 0x5C,          // UTRLCLR
  kRegUtrlrsr = 0x60,          // UTRLRSR (run-stop)
  kRegUtmrba = 0x70,           // 任务管理表，初版不实现
  kRegUtmrbau = 0x74,
  kRegUtmrdbr = 0x78,
  kRegUtmrclr = 0x7C,
  kRegUtmrrsr = 0x80,
  kRegUicCmd = 0x90,           // UICCMD（命令 + 结果在 UCMDARG2[7:0], UCMDARG3）
  kRegUicArg1 = 0x94,
  kRegUicArg2 = 0x98,
  kRegUicArg3 = 0x9C,
};

// ---------------------------------------------------------------------------
// MTK 私有扩展寄存器（ufs-mediatek.h，基址 0x112b0000 + 偏移；窗口 0x3000 足够覆盖）
// ---------------------------------------------------------------------------
namespace MtkReg {
constexpr uint32_t kXoufsCtrl = 0x140;          // REG_UFS_XOUFS_CTRL：HCE 前 RMW |= 0x80 (CLK_CG early)
constexpr uint32_t kRefclkCtrl = 0x144;         // REG_UFS_REFCLK_CTRL：bit0 REQUEST / bit1 ACK
constexpr uint32_t kMmioOtsdCtrl = 0x14C;       // 仅 ip_ver >= MT6899 用；MT6897 不用
constexpr uint32_t kMmioOptCtrl0 = 0x160;       // DDR_EN 分支要求 ip_ver >= MT6989；MT6897 不写
constexpr uint32_t kExtReg = 0x2100;            // MPHY 透传
constexpr uint32_t kMphyCtrl = 0x2200;
constexpr uint32_t kIpVer = 0x2240;             // 读回 0x01440000 → 归一 0x10440000
constexpr uint32_t kRejectMon = 0x22AC;
constexpr uint32_t kDebugSel = 0x22C0;          // MT6897: 0x820820
constexpr uint32_t kProbe = 0x22C8;             // low 5 bits = VS_HCE_*/VS_HIB_* 状态机；>>28 = VS_LINK_*
constexpr uint32_t kDebugSelB0 = 0x22D0;        // 0x00000000
constexpr uint32_t kDebugSelB1 = 0x22D4;        // 0x55555555
constexpr uint32_t kDebugSelB2 = 0x22D8;        // 0xAAAAAAAA
constexpr uint32_t kDebugSelB3 = 0x22DC;        // 0xFFFFFFFF
constexpr uint32_t kMcqSqd = 0x2800;            // MCQ SQ/CQ 寄存器组，stride 0x30 —— 禁用 MCQ，绝不触碰
constexpr uint32_t kMcqStride = 0x30;
} // namespace MtkReg

// ---------------------------------------------------------------------------
// 位定义
// ---------------------------------------------------------------------------
constexpr uint32_t kHceEnable = 0x1U;

// HCS（0x30，Linux ufshci.h）：bit0 DEVICE_PRESENT(0x1，链路起来且探测到器件后才置位)、bit1 UTRLRDY、bit2 UTMRDY、bit3 UIC_COMMAND_READY(0x8)。
constexpr uint32_t kHcsUcrdy = 1U << 0;
constexpr uint32_t kHcsUtrlrdy = 1U << 1;
constexpr uint32_t kHcsUtmrrdy = 1U << 2;
constexpr uint32_t kHcsUccrdy = 1U << 3;
constexpr uint32_t kHcsReadyMask = 0x0FU;
constexpr uint32_t kHcsHostError = 1U << 4;
constexpr uint32_t kHcsDeviceError = 1U << 5;
constexpr uint32_t kHcsUpmsMask = 0x700U;

// IS（0x20）
constexpr uint32_t kIsUtrcs = 1U << 0;          // UTP Transfer Request Completion Status
constexpr uint32_t kIsUecc = 1U << 1;           // UIC DME endpoint reset
constexpr uint32_t kIsUicError = 1U << 2;       // UIC error
constexpr uint32_t kIsUicTestMode = 1U << 3;
constexpr uint32_t kIsUpms = 1U << 4;           // UIC power mode status
constexpr uint32_t kIsUicHiberExit = 1U << 5;   // 不使能
constexpr uint32_t kIsUicHiberEnter = 1U << 6;  // 不使能
constexpr uint32_t kIsUicLinkLost = 1U << 7;
constexpr uint32_t kIsUicLinkStartup = 1U << 8;
constexpr uint32_t kIsUtmrcs = 1U << 9;
constexpr uint32_t kIsUccs = 1U << 10;          // UIC Command Completion Status
constexpr uint32_t kIsDeviceFatal = 1U << 11;
constexpr uint32_t kIsUtpError = 1U << 12;
constexpr uint32_t kIsControllerFatal = 1U << 16;
constexpr uint32_t kIsSystemBusFatal = 1U << 17;
constexpr uint32_t kIsCryptoFatal = 1U << 18;
constexpr uint32_t kIsMcqCqEvent = 1U << 20;    // 禁用 MCQ，不应出现
constexpr uint32_t kIsMcqIagEvent = 1U << 21;
// 与 ShengUfs kUfsFatalStatus (0x71880) 对齐：LINK_LOST | DEVICE_FATAL | UTP_ERROR | CONTROLLER/SYSTEM_BUS/CRYPTO_FATAL
constexpr uint32_t kIsFatalMask = kIsUicLinkLost | kIsDeviceFatal | kIsUtpError |
                                  kIsControllerFatal | kIsSystemBusFatal | kIsCryptoFatal;
// 本项目只开 UTRCS（轮询/完成中断）；UIC 命令按需用轮询 UCCS，不依赖中断。
constexpr uint32_t kIeDefault = kIsUtrcs;

// CAP
constexpr uint32_t kCapNutrsMask = 0x1FU;
constexpr uint32_t kCapNutmrsShift = 16;
constexpr uint32_t kCapNutmrsMask = 0x7U;
constexpr uint32_t kCapAutoHibern8 = 1U << 23;
constexpr uint32_t kCap64BitAddr = 1U << 24;

// MTK 私有位
constexpr uint32_t kXoufsCtrlClkCg = 0x80U;     // CLK_CG early，绕开 ERR_CHK，防止 host hang
constexpr uint32_t kRefclkRequest = 1U << 0;
constexpr uint32_t kRefclkAck = 1U << 1;
constexpr uint32_t kRefclkTimeoutUs = 3000U;    // REFCLK_REQ_TIMEOUT_US
constexpr uint32_t kRefclkDefaultWaitUs = 32U;  // REFCLK_DEFAULT_WAIT_US（关断前/打开后）

// IP_VER（REG_UFS_MTK_IP_VER 0x2240）
constexpr uint32_t kIpVerMt6897Raw = 0x01440000U;
constexpr uint32_t kIpVerMt6897 = 0x10440000U;  // 归一：高字节 0x01 → 0x10
constexpr uint32_t kIpVerMt6989 = 0x10450000U;  // DDR_EN/OPT_CTRL_0 分支门槛（MT6897 不满足）
constexpr uint32_t kIpVerMt6899 = 0x10450100U;  // post-link DEBUGOMC 分支门槛（MT6897 不满足）

// MTK probe 状态机（REG_UFS_PROBE low 5 bits）
enum MtkHceState : uint32_t {
  kVsHceReset = 0, kVsHceBase = 1, kVsHceOocprWait = 2, kVsHceDmeReset = 3,
  kVsHceMiddle = 4, kVsHceDmeEnable = 5, kVsHceDefaults = 6,
  kVsHibIdleEn = 7, kVsHibEnter = 8, kVsHibEnterConf = 9, kVsHibMiddle = 10,
  kVsHibWaitTimer = 11, kVsHibExitConf = 12, kVsHibExit = 13,
};
enum MtkLinkState : uint32_t {
  kVsLinkDisabled = 0, kVsLinkDown = 1, kVsLinkUp = 2, kVsLinkHibern8 = 3, kVsLinkLost = 4, kVsLinkCfg = 5,
};

// ---------------------------------------------------------------------------
// UIC / DME 命令与属性（Linux include/ufs/ufshci.h、unipro.h、ufs-mediatek.h）
// ---------------------------------------------------------------------------
constexpr uint32_t kUicCmdDmeGet = 0x01;
constexpr uint32_t kUicCmdDmeSet = 0x02;
constexpr uint32_t kUicCmdDmePeerGet = 0x03;
constexpr uint32_t kUicCmdDmePeerSet = 0x04;
constexpr uint32_t kUicCmdDmePowerOn = 0x10;
constexpr uint32_t kUicCmdDmePowerOff = 0x11;
constexpr uint32_t kUicCmdDmeEnable = 0x12;
constexpr uint32_t kUicCmdDmeReset = 0x14;
constexpr uint32_t kUicCmdDmeEndPtRst = 0x15;
constexpr uint32_t kUicCmdDmeLinkStartup = 0x16;
constexpr uint32_t kUicCmdDmeHiberEnter = 0x17;
constexpr uint32_t kUicCmdDmeHiberExit = 0x18;
constexpr uint32_t kUicCmdDmeTestMode = 0x1A;

// PA / VS 属性号（DME_GET/DME_SET）
constexpr uint32_t kAttrPaTxGear = 0x1568;
constexpr uint32_t kAttrPaRxGear = 0x1583;
constexpr uint32_t kAttrPaHsSeries = 0x156A;
constexpr uint32_t kAttrPaPwrMode = 0x1571;
constexpr uint32_t kAttrPaMaxRxHsGear = 0x1587;
constexpr uint32_t kAttrPaConnectedTxDataLanes = 0x1561;
constexpr uint32_t kAttrPaConnectedRxDataLanes = 0x1584;
constexpr uint32_t kAttrVsDebugClockEnable = 0xD0A1;
constexpr uint32_t kAttrVsSavePowerControl = 0xD0A6;
constexpr uint32_t kAttrVsUniproPowerDownControl = 0xD0A8;
constexpr uint32_t kAttrVsDebugOmc = 0xD09E;

constexpr uint32_t makeMib(uint32_t attr, uint32_t selector = 0)
{
  return ((attr & 0xFFFFU) << 16) | (selector & 0xFFFFU);
}

// PA_PWRMODE 编码：bit[3:0] TX power mode，bit[7:4] RX power mode；FAST=1、FASTAUTO=4。
constexpr uint32_t kPaPwrModeFast = 1;
constexpr uint32_t kPaPwrModeFastAuto = 4;
constexpr uint32_t kPaPwrModeMask = 0xFU;

// ---------------------------------------------------------------------------
// 项目硬约束（见 README §不变量 / reports/p2-ufs-design.md §3）
// 这些开关不是运行时选项，而是“不实现/不使能”的声明；任何改动都要先更新设计文档与验证门。
// ---------------------------------------------------------------------------
constexpr bool kEnableMcq = false;              // 禁用 MCQ，只用 legacy SDB（UTR* 表）
constexpr bool kEnableHibern8 = false;          // 不实现 DME_HIBER_ENTER/EXIT，不写 AHIT
constexpr bool kEnableLinkPowerSwitch = false;  // 不做 START_STOP / POWERDOWN / PA_PWRMODE 切换
constexpr bool kEnableWriteBooster = false;     // OPD2405 主线 CG179 实测写通道必须关 WB + 关调频
constexpr bool kEnableClockScaling = false;
constexpr bool kEnableControllerReset = false;  // 不脉冲 hci/unipro/mphy reset（没有时钟/复位归属）

// 绝对禁止由本驱动发出的 UIC 命令：链路电源状态切换 / 复位 / 休眠。
constexpr bool isForbiddenUicCommand(uint32_t cmd)
{
  return cmd == kUicCmdDmePowerOff || cmd == kUicCmdDmePowerOn || cmd == kUicCmdDmeReset ||
         cmd == kUicCmdDmeEnable || cmd == kUicCmdDmeEndPtRst ||
         cmd == kUicCmdDmeHiberEnter || cmd == kUicCmdDmeHiberExit || cmd == kUicCmdDmeTestMode;
}
// 运行期禁止 DME_SET 改 PA_PWRMODE（保持固件留下的 FAST/gear/lane 值）；只允许读。
constexpr bool isForbiddenDmeSet(uint32_t attr)
{
  return attr == kAttrPaPwrMode;
}

// ---------------------------------------------------------------------------
// Boot arguments（与 ShengUfs 同名兼容，另加 MTK 专用诊断开关）
// ---------------------------------------------------------------------------
constexpr const char *kBootArgProbe = "native-ufs-probe";          // 0=off（默认不碰 MMIO）；1=只读快照；2=+HCE/DME 链路诊断；3=+显式尝试 LINKSTARTUP
constexpr const char *kBootArgRoot = "native-ufs-root";            // 1=作为根设备启动（骨架阶段仅日志）
constexpr const char *kBootArgWait = "native-ufs-wait";            // 0=paced 1=spin 2=sleep（沿用 Sheng 语义）
constexpr const char *kBootArgRegulatorIgnore = "regulator_ignore_unused"; // 必须出现在 cmdline；XNU 侧只做诊断记录，绝不为 UFS 供电轨做 gate
constexpr const char *kBootArgLinkStartup = "mtk-ufs-linkstartup"; // 1=允许 ensureLinkActive() 在链路非 Active 时发 DME_LINKSTARTUP
constexpr const char *kBootArgRefclk = "mtk-ufs-refclk";           // 1=允许 REFCLK_CTRL 请求/应答握手（仅在链路命令无响应时尝试）
constexpr const char *kBootArgResetCheck = "mtk-ufs-noreset";      // 任何值都只记录：驱动从不 reset 控制器

// ---------------------------------------------------------------------------
// 平台端口：MMIO + 单调时钟 + 延时。内核侧用 mapPhys/absolutetime_to_nanoseconds/IODelay 实现，
// 宿主机单测用假设备实现。ticks 单位：纳秒。
// ---------------------------------------------------------------------------
struct UfsPort {
  void *ctx;
  uint32_t (*read32)(void *ctx, uint32_t offset);
  void (*write32)(void *ctx, uint32_t offset, uint32_t value);
  uint64_t (*ticks)(void *ctx);          // 单调纳秒
  void (*delayUs)(void *ctx, uint32_t us);
};

enum class Status : uint32_t {
  Ok = 0,
  BadArgument,
  Forbidden,          // 触犯硬约束（MCQ/Hibern8/电源切换/复位）
  HceTimeout,         // 写 HCE=1 后 HCE 未回 1
  UcrdyTimeout,       // HCE=1 但 HCS.UCRDY 未置位
  QueueTimeout,       // UTRLRSR 未在超时内到达停止/运行状态
  UicTimeout,         // UIC 命令等 IS.UCCS 超时
  UicError,           // UIC 命令 result != 0
  RefclkTimeout,      // REFCLK_CTRL 握手超时
  LinkNotActive,      // DME 读到的链路不是 FAST/FASTAUTO（未允许 LINKSTARTUP）
  LinkStateReadFailed,// DME_GET 失败
  LinkStartupFailed,
  GptInvalid,
  GptNoSpace,
  GptCrcMismatch,
  GptPartitionNotFound,
  OutOfBounds,
};

struct Capabilities {
  uint32_t cap = 0;
  uint32_t ver = 0;
  uint32_t hcpid = 0;
  uint32_t mcqCap = 0;
  uint32_t nutrs = 0;        // 32 槽上限参考；SDB 下 = (CAP[4:0] + 1)
  uint32_t nutmrs = 0;
  bool addr64 = false;
  bool autoHibern8Cap = false;
  bool mcqCapable = false;   // 只记录；驱动强制 legacy SDB
};

struct HostState {
  uint32_t cap = 0;
  uint32_t ver = 0;
  uint32_t hcpid = 0;
  uint32_t ipVerRaw = 0;
  uint32_t ipVer = 0;        // 归一后的值（期望 kIpVerMt6897 = 0x10440000）
  uint32_t is = 0;
  uint32_t ie = 0;
  uint32_t hcs = 0;
  uint32_t hce = 0;
  bool ipVerMt6897 = false;
  bool hceEnabled = false;
};

struct HceOptions {
  bool setXoufsClkCg = true;      // Linux hce_enable_notify PRE_CHANGE: XOUFS_CTRL |= 0x80
  uint32_t initialDelayUs = 600U; // Linux MTK hba_enable_delay_us = 600
  uint32_t timeoutUs = 50000U;    // HCE 回 1 轮询上限 50ms（对齐 Linux 余量；不等 DEVICE_PRESENT）
  uint32_t pollIntervalUs = 10U;
};

struct HceReport {
  bool wasEnabled = false;
  bool clkCgWritten = false;
  uint32_t hceBefore = 0;
  uint32_t hcsBefore = 0;
  uint32_t xoufsBefore = 0;
  uint32_t xoufsAfter = 0;
  uint32_t hceAfter = 0;
  uint32_t hcsAfter = 0;
  uint64_t elapsedUs = 0;
};

struct UicResult {
  bool completed = false;
  bool timedOut = false;
  bool forbidden = false;
  uint8_t result = 0xFF;   // UCMDARG2[7:0]：0 = success
  uint32_t value = 0;      // UCMDARG3（DME_GET 的返回值）
};

struct LinkState {
  bool valid = false;
  uint32_t txGear = 0;
  uint32_t rxGear = 0;
  uint32_t hsSeries = 0;
  uint32_t pwrMode = 0;
  uint32_t txLanes = 0;
  uint32_t rxLanes = 0;
  uint32_t probeRaw = 0;
  uint32_t stateMachine = 0; // MTK probe[4:0]
  uint32_t linkState = 0;    // MTK probe[31:28]（VS_LINK_*）
};

struct LinkStartOptions {
  bool allowLinkStartup = false;   // 必须显式允许；默认只读诊断
  bool disableDeepStall = true;    // VS_SAVEPOWERCONTROL bit6 ← 0（Linux pre_link）
  bool clearUniproPowerDown = true;// VS_UNIPROPOWERDOWNCONTROL ← 0（Linux unipro_set_lpm(false)）
  bool enableUniproClockGating = false; // 初始 bring-up 保持 false；稳定后再评估 post_link 的门控位
  uint32_t uicTimeoutUs = 100000U;
  uint32_t settleUs = 1000U;       // LINKSTARTUP 后等待链路稳定
};

struct LinkStartReport {
  bool startedLink = false;
  bool deepStallCleared = false;
  bool powerDownCleared = false;
  bool clockGatingEnabled = false;
  UicResult startup;
  LinkState before;
  LinkState after;
};

// ---------------------------------------------------------------------------
// 纯函数 / 端口操作
// ---------------------------------------------------------------------------
uint32_t normalizeIpVer(uint32_t raw);           // 0x01440000 → 0x10440000；其它原值返回
bool isMt6897IpVer(uint32_t normalized);

Capabilities decodeCapabilities(uint32_t cap, uint32_t mcqCap = 0);

// 只读快照：读 CAP/VER/HCPID/MCQCAP/IP_VER/IS/IE/HCS/HCE，不写任何寄存器。
HostState probeOnce(const UfsPort &port);

// 接管/使能控制器：
//   - HCE 已为 1：不写 HCE、不 reset，只等待 HCS.UCRDY；
//   - HCE == 0（LK 交棒状态）：可选 XOUFS_CTRL |= 0x80 → 写 HCE=1 → 等待 HCE 回 1 且 HCS.UCRDY=1；
//   - 绝不写 MCQQ 寄存器、不写 AHIT、不 pulse reset、不碰时钟/PHY/regulator。
Status enableHostController(const UfsPort &port, const HceOptions &options, HceReport *report);

// 清除 IS 中已置位的位（写 1 清）；返回清除前的值。
uint32_t acknowledgeInterrupts(const UfsPort &port, uint32_t mask);

// 读写 MTK 私有 probe 状态（写 DEBUG_SEL 选择器后读 REG_UFS_PROBE；只用于诊断/链路状态判定）。
uint32_t readMtkProbe(const UfsPort &port, bool rewriteSelectors = true);

// 发一条 UIC 命令（轮询 IS.UCCS；不依赖中断）。禁用列表内的命令返回 Status::Forbidden。
Status uicCommand(const UfsPort &port, uint32_t command, uint32_t arg1, uint32_t arg2, uint32_t arg3,
                  uint32_t timeoutUs, uint32_t pollIntervalUs, UicResult *result);

Status dmeGet(const UfsPort &port, uint32_t attr, uint32_t *value, uint32_t timeoutUs = 100000U,
              uint32_t pollIntervalUs = 10U);
Status dmeSet(const UfsPort &port, uint32_t attr, uint32_t value, uint32_t timeoutUs = 100000U,
              uint32_t pollIntervalUs = 10U);

// DME_GET PA_TxGear / PA_RxGear / PA_HSSeries / PA_PWRMODE + MTK probe 状态。
Status readLinkState(const UfsPort &port, LinkState *state, uint32_t timeoutUs = 100000U);

// 链路是否已经是 FAST/FASTAUTO（TX 与 RX 都是 1 或 4）。
bool isFastActive(const LinkState &state);

// 保持链路 Active：若已是 FAST/FASTAUTO 直接返回；否则按 allowLinkStartup 决定是否做
// VS_SAVEPOWERCONTROL bit6 清零 → VS_UNIPROPOWERDOWNCONTROL=0 → DME_LINKSTARTUP → 重读状态。
// 绝不发 HIBER_ENTER/EXIT/POWEROFF/START_STOP，也不 DME_SET PA_PWRMODE。
Status ensureLinkActive(const UfsPort &port, const LinkStartOptions &options, LinkStartReport *report);

// REFCLK_CTRL 握手（仅当调用者显式选择；Linux 在 refclk_notify SMC 之后用同一对寄存器握手）。
Status requestRefclk(const UfsPort &port, uint32_t timeoutUs = kRefclkTimeoutUs, uint32_t pollIntervalUs = 10U);
Status releaseRefclk(const UfsPort &port, uint32_t gatingWaitUs = kRefclkDefaultWaitUs);

// 请求队列的停止/接管（UTR* 表；只操作 legacy SDB。HCE 必须已就绪）。
// stop：UTR*RSR=0 并等其清零；start：写 UTRLBA/BAU、确认回读、UTR*RSR=1 并等 RSR 与 HCS.UTR*RDY。
Status stopTransferQueue(const UfsPort &port, uint32_t timeoutUs = 100000U);
Status startTransferQueue(const UfsPort &port, uint64_t utrlPhys, uint32_t timeoutUs = 100000U);

// 日志用短名（不分配内存）。
const char *statusName(Status status);

} // namespace MtkUfs

#endif // MTK_UFS_PLATFORM_H
