// SPDX-License-Identifier: MIT
// OpdMaliRegs.h — OPD2405 (MT6897) Mali-G615 MC6 / GPUEB register & protocol constants.
// Pure C++ header (no IOKit dependency) so layout/protocol logic can be unit-tested offline.
//
// Sources:
//   [OPD-MAINLINE] repos/opd2405-mainline-src/.../drivers/gpu/mediatek/gpueb/gpueb_power.c
//   [OPD-MAINLINE] .../drivers/gpu/mediatek/gpueb/include/gpufreq_ipi.h (CG170/CG171)
//   [OPD-MAINLINE] .../drivers/rpmsg/mtk_rpmsg_mbox.c, .../drivers/soc/mediatek/mtk-mbox.c
//   [OPD-DTS]      .../arch/arm64/boot/dts/mediatek/mt6897.dtsi:556-644
//   [OPD-CLK]      .../drivers/clk/mediatek/clk-mt6897-mfgcfg.c
//   [CSF-PANTHOR]  .../drivers/gpu/drm/panthor/panthor_{fw.c,fw.h,fw_regs.h,mmu_regs.h,gpu_regs.h}
//   [TB375FC-B62]  reference/UniXNU-tb375fc-mali/drivers/gpu/Tb375fcMaliProbe.cpp (Boot 62 verified)

#ifndef OPD_MALI_REGS_H
#define OPD_MALI_REGS_H

#include <stdint.h>
#include <stddef.h>

namespace OpdMali {

// ---------------------------------------------------------------------------
// MMIO physical windows (all MMIO mapped with kIOMapInhibitCache)
// ---------------------------------------------------------------------------
constexpr uint64_t kGpuMmioPhys       = 0x13000000ULL;
constexpr uint32_t kGpuMmioFullSize   = 0x480000U;
// Map 0x90000 to cover GPU control (0x0), MCU (0x700), JOB INT (0x1000), MMU (0x2000..0x2438)
// and CSF global doorbell 0 (0x80000) without mapping unused shader core pages.
constexpr uint32_t kGpuMmioMapSize    = 0x90000U;

// Page-aligned window 0x13c2f000..0x13c30000 covers BOTH gpueb_gpr_base (0x13c2fd1c, size 0x64)
// AND mbox0 data SRAM (0x13c2fd80, size 0x280 -> ends exactly at 0x13c30000).
constexpr uint64_t kGpuebGprPagePhys  = 0x13c2f000ULL;
constexpr uint32_t kGpuebGprPageSize  = 0x1000U;
constexpr uint64_t kGpuebGprBasePhys = 0x13c2fd1cULL;
constexpr uint32_t kOffGprBaseInPage = static_cast<uint32_t>(kGpuebGprBasePhys - kGpuebGprPagePhys); // 0xD1C

// GPR offsets relative to gpueb_gpr_base (0x13c2fd1c)
constexpr uint32_t kGprLpStateOff     = 0x28U;
constexpr uint32_t kGpr13Off          = 13U * 4U;          // 0x34 -> PA 0x13c2fd50
constexpr uint32_t kGpuebIpiMagic     = 0x02812969U;       // OPD2405 vendor GPUEB IPI handshake magic

// mbox0 control register block (mbox0_send/set/clr/recv per mt6897.dtsi)
constexpr uint64_t kGpuebMboxCtlPhys  = 0x13c62000ULL;
constexpr uint32_t kGpuebMboxCtlSize  = 0x1000U;
constexpr uint32_t kMboxCtlTxSts      = 0x00U;             // 0x13c62000
constexpr uint32_t kMboxCtlIrqSet     = 0x04U;             // 0x13c62004
constexpr uint32_t kMboxCtlIrqClr     = 0x74U;             // 0x13c62074
constexpr uint32_t kMboxCtlRxSts      = 0x78U;             // 0x13c62078

// mbox0 SRAM data offsets relative to mbox0_base (0x13c2fd80):
// Derived from mt6897.dtsi send_table/recv_table via gpueb_mbox_setup_pin_table(0)
// (gpueb_ipi.c:282-305) and cross-checked against Tb375fcMaliProbe.cpp:
//   send pin 0 size 4 -> offset 0; send pin 1 (IPI_ID_GPUFREQ) size 8 words -> slot 4 -> byte 0x10.
//   sum of all 11 send msg_size = 54 words; recv[0] size 4 -> slot 54; recv[1] size 8 -> slot 58 -> byte 0xE8.
//   pin_index == chan_id == 1 -> mbox interrupt bit (1u << 1).
constexpr uint64_t kGpuebMbox0DataPhys = 0x13c2fd80ULL;
constexpr uint32_t kMbox0BaseInGprPage = static_cast<uint32_t>(kGpuebMbox0DataPhys - kGpuebGprPagePhys); // 0xD80
constexpr uint32_t kMboxGfTxOff       = 0x0010U;
constexpr uint32_t kMboxGfRxOff       = 0x00E8U;
constexpr uint32_t kMboxGpufreqChanId = 1U;
constexpr uint32_t kMboxGpufreqBit    = (1U << kMboxGpufreqChanId); // 0x2

// GPUEB reserved shared DRAM (mblock-32 me_GPUEB_SHARED: 0x7fe70000, size 0x180000).
// MEM_ID_GPUFREQ block 0 is at +0x0 with size 0x4000 (DTS gpueb_mem_table[0]).
constexpr uint64_t kGpuebSharedDramPhys = 0x7fe70000ULL;
constexpr uint32_t kGpuebGpuFreqSize    = 0x4000U;
constexpr uint32_t kGfRegMagic          = 0x0000U;   // GPUEB writes GPUEB_MEM_MAGIC here after INIT_SHARED_MEM
constexpr uint32_t kGpuebMemMagic       = 0xBABADADAU;
constexpr uint32_t kGfRegGpuOppNum      = 0x000CU;
constexpr uint32_t kGfRegPowerCount     = 0x001CU;
constexpr uint32_t kGfRegFreqCurGpu     = 0x0044U;   // kHz
constexpr uint32_t kGfRegVoltCurGpu     = 0x005CU;   // 10 uV units

// MFG configuration block (BG3D gate). NEVER write 0x13f91030 or 0x13c60600 (halts GPUEB!).
constexpr uint64_t kMfgcfgPhys        = 0x13fbf000ULL;
constexpr uint32_t kMfgcfgMapSize     = 0x1000U;
constexpr uint32_t kMfgcfgSta         = 0x000U;      // BG3D clock gate status, bit0 = 1 (on)
constexpr uint32_t kMfgcfgSet         = 0x004U;      // write bit0=1 to set/hold gate on
constexpr uint32_t kBg3dGateMask      = 0x1U;

// GPUEB IPI commands and targets
enum GpuebCmd : uint32_t {
  kCmdInitSharedMem = 0,
  kCmdPowerControl  = 6,
  kCmdCommit        = 8,        // 7 is ACTIVE_SLEEP_CONTROL (CG170 trap), never use 7
};

enum GpuebTarget : uint32_t {
  kTargetDefault     = 0,
  kTargetGpu         = 1,       // single-buck (dual-buck=0): ONLY allowed COMMIT target
  kTargetStack       = 2,       // FORBIDDEN on single-buck -> EB returns -1, GPU_ID stays 0
};

constexpr uint32_t kPowerOff = 0;
constexpr uint32_t kPowerOn  = 1;

// Working GPU OPP table on OPD2405 (panthor_devfreq.c:110-112, captured live from /proc/gpufreqv2):
//   index:  0         1         2         3         4         5
//   freq:   950MHz    880MHz    800MHz    610MHz    430MHz    350MHz
// CG171 boot commit used TARGET_GPU + idx=5 (350 MHz), which is also the CG194 PMIC-safe clamp.
// Indexes are into THIS 6-entry GPU table, NOT the DT OPP table and NOT the stack table.
constexpr uint32_t kGpuebGpuOppCount    = 6U;
constexpr uint32_t kDefaultBootGpuOpp   = 5U;

// 32-byte GPUEB GPUFREQ IPI message (8 x 32-bit words, "8-word new mbox format").
// Natural alignment puts u at byte offset 16 (because union alignof is 8 due to shared_mem.base),
// matching vendor gpufreq_ipi_data and tb375fc GfIpiMsg byte-for-byte.
struct OpdGpuebSharedMem {
  uint64_t base;       // +16 within msg
  uint32_t size;       // +24
  uint32_t reserved;   // +28
};
static_assert(sizeof(OpdGpuebSharedMem) == 16, "shared_mem union member must be 16 bytes");

union OpdGpuebIpiUnion {
  int32_t  oppidx;
  int32_t  return_value;
  uint32_t power_state;
  uint32_t value;
  OpdGpuebSharedMem shared_mem;
  uint32_t raw[4];
};
static_assert(sizeof(OpdGpuebIpiUnion) == 16, "IPI union must be 16 bytes");
static_assert(alignof(OpdGpuebIpiUnion) == 8, "IPI union must be 8-byte aligned");

struct OpdGpuebIpiMsg {
  uint32_t magic;      // +0: GPR13 magic (0x02812969)
  uint32_t cmd_id;     // +4: GpuebCmd
  uint32_t target;     // +8: TARGET_GPU(1) for COMMIT, TARGET_DEFAULT(0) for POWER_CONTROL
  uint32_t reserved;   // +12: explicit pad to align u to offset 16
  OpdGpuebIpiUnion u;  // +16: union payload (16 bytes) -> total 32 B
};
static_assert(sizeof(OpdGpuebIpiMsg) == 32, "GPUEB IPI message must be 32 bytes (8 words)");
static_assert(offsetof(OpdGpuebIpiMsg, magic) == 0, "magic offset");
static_assert(offsetof(OpdGpuebIpiMsg, cmd_id) == 4, "cmd offset");
static_assert(offsetof(OpdGpuebIpiMsg, target) == 8, "target offset");
static_assert(offsetof(OpdGpuebIpiMsg, u) == 16, "union must start at byte 16");

// ---------------------------------------------------------------------------
// Mali-G615 (Valhall 4th-gen, Arch 11.8 CSF) registers
// ---------------------------------------------------------------------------
constexpr uint32_t kGpuId               = 0x0000U;
constexpr uint16_t kGpuIdG615Prefix     = 0xb8a3U;     // (gpuId >> 16) == 0xb8a3 -> "0xb8a3xx"
constexpr uint32_t kGpuL2Features       = 0x0004U;
constexpr uint32_t kGpuCoreFeatures     = 0x0008U;
constexpr uint32_t kGpuMemFeatures      = 0x0010U;
constexpr uint32_t kGpuMmuFeatures      = 0x0014U;     // VA_BITS [7:0], PA_BITS [15:8]
constexpr uint32_t kGpuAsPresent        = 0x0018U;
constexpr uint32_t kGpuCsfId            = 0x001CU;
constexpr uint32_t kGpuIntRawStat       = 0x0020U;
constexpr uint32_t kGpuIntClear         = 0x0024U;
constexpr uint32_t kGpuIntMask          = 0x0028U;
constexpr uint32_t kGpuCmd              = 0x0030U;
constexpr uint32_t kGpuCmdSoftReset     = 0x0101U;     // GPU_CMD_DEF(1, 1)
constexpr uint32_t kGpuStatus           = 0x0034U;
constexpr uint32_t kGpuFaultStatus      = 0x003CU;
constexpr uint32_t kGpuFaultAddrLo      = 0x0040U;
constexpr uint32_t kGpuIntResetDone     = (1U << 8);
constexpr uint32_t kGpuShaderPresentLo  = 0x0100U;
constexpr uint32_t kL2ReadyLo           = 0x0160U;
constexpr uint32_t kL2PwrOnLo           = 0x01A0U;
constexpr uint32_t kL2PwrTransLo        = 0x0220U;
constexpr uint32_t kGpuCoherencyFeatures= 0x0300U;
constexpr uint32_t kGpuCoherencyProtocol= 0x0304U;
constexpr uint32_t kCoherencyNone       = 31U;         // GPU_COHERENCY_NONE ("COHERENCY_ENABLE=31")

constexpr uint32_t kMcuControl          = 0x0700U;
constexpr uint32_t kMcuControlDisable   = 0U;
constexpr uint32_t kMcuControlAuto      = 2U;
constexpr uint32_t kMcuStatus           = 0x0704U;
constexpr uint32_t kMcuStatusDisabled   = 0U;
constexpr uint32_t kMcuStatusEnabled    = 1U;
constexpr uint32_t kMcuStatusHalt       = 2U;
constexpr uint32_t kMcuStatusFatal      = 3U;

constexpr uint32_t kJobIntRawStat       = 0x1000U;
constexpr uint32_t kJobIntClear         = 0x1004U;
constexpr uint32_t kJobIntMask          = 0x1008U;
constexpr uint32_t kJobIntGlobalIf      = (1U << 31);

constexpr uint32_t kMmuIntRawStat       = 0x2000U;
constexpr uint32_t kMmuIntClear         = 0x2004U;
constexpr uint32_t kMmuIntMask          = 0x2008U;

// MMU address space 0 registers (MMU_AS(0) = 0x2400)
constexpr uint32_t kAs0TransTabLo       = 0x2400U;
constexpr uint32_t kAs0TransTabHi       = 0x2404U;
constexpr uint32_t kAs0MemAttrLo        = 0x2408U;
constexpr uint32_t kAs0MemAttrHi        = 0x240Cu;
constexpr uint32_t kAs0Command          = 0x2418U;
constexpr uint32_t kAs0FaultStatus      = 0x241CU;
constexpr uint32_t kAs0FaultAddrLo      = 0x2420U;
constexpr uint32_t kAs0FaultAddrHi      = 0x2424U;
constexpr uint32_t kAs0Status           = 0x2428U;
constexpr uint32_t kAs0TransCfgLo       = 0x2430U;
constexpr uint32_t kAs0TransCfgHi       = 0x2434U;

constexpr uint32_t kAsCommandNop        = 0U;
constexpr uint32_t kAsCommandUpdate     = 1U;
constexpr uint32_t kAsStatusAsActive    = (1U << 0);

constexpr uint32_t kAsTransCfgAdrModeAarch64_4K = 6U;       // bits[3:0] = 6
constexpr uint32_t kAsTransCfgInaBits7          = (7U << 6); // INA_BITS(55 - 48) for 48-bit VA
constexpr uint32_t kAsTransCfgPtwMemAttrNc      = (1U << 24);
constexpr uint64_t kAs0TransCfg                 = kAsTransCfgAdrModeAarch64_4K |
                                                  kAsTransCfgInaBits7 |
                                                  kAsTransCfgPtwMemAttrNc; // 0x010001c6

// Attr0 (byte0) = 0x4c = INNER_OUTER_NC, Attr1 (byte1) = 0x8f = INNER_OUTER_WB | EXPL(1,1).
// Both OPD spec (0x4c4c4c4c8c4c8f4c) and tb375fc (0x4c4c4c4c4c4c8f4c) share byte0/byte1.
constexpr uint64_t kAs0MemAttr          = 0x4c4c4c4c8c4c8f4cULL;

constexpr uint32_t kCsfGlbDoorbell      = 0x80000U;    // CSF_DOORBELL(0) = 0x80000 + 0*0x10000

// LPAE 4K page-table descriptor bits (ARM_64_LPAE_S1)
constexpr uint64_t kLpaPteTypeTable     = 0x3ULL;
constexpr uint64_t kLpaPteTypePage      = 0x3ULL;
constexpr uint64_t kLpaPteAf            = (1ULL << 10);
constexpr uint64_t kLpaPteApUnpriv      = (1ULL << 6);
constexpr uint64_t kLpaPteApRdOnly      = (1ULL << 7);
constexpr uint64_t kLpaPteXn            = (1ULL << 54);
constexpr uint64_t kLpaPteAttrIdxShift  = 2;
constexpr uint64_t kLpaPteShOs          = (2ULL << 8);     // Outer Shareable (for NC Attr0)
constexpr uint64_t kLpaPtePaMask        = 0x0000FFFFFFFFF000ULL;

// ---------------------------------------------------------------------------
// CSF firmware binary format and queue/interface descriptors (mali_csffw.bin v2.5.0)
// ---------------------------------------------------------------------------
constexpr uint32_t kCsfFwMagic          = 0xc3f13a6eU;
constexpr uint32_t kCsfFwHeaderBytes    = 20U;          // 4 magic + 1 minor + 1 major + 2 pad + 4 vhash + 4 pad + 4 size
constexpr uint32_t kCsfEntryTypeIface   = 0U;
constexpr uint32_t kCsfEntryTypeConfig  = 1U;
constexpr uint32_t kCsfEntryOptional    = (1U << 31);

constexpr uint32_t kCsfFlagRd           = (1U << 0);
constexpr uint32_t kCsfFlagWr           = (1U << 1);
constexpr uint32_t kCsfFlagEx           = (1U << 2);
constexpr uint32_t kCsfFlagCacheShift   = 3U;
constexpr uint32_t kCsfFlagCacheMask    = (3U << 3);    // 1 = CACHED; 0/2/3 mapped NC like tb375fc/panthor
constexpr uint32_t kCsfFlagProt         = (1U << 5);    // protected-mode section: MUST skip
constexpr uint32_t kCsfFlagShared       = (1U << 30);
constexpr uint32_t kCsfFlagZero         = (1U << 31);

// 0x04000000-0x08000000 is the CSF MCU *virtual* shared window in AS0, NOT a CPU physical address.
// Proof: panthor_fw.c:205 CSF_MCU_SHARED_REGION_START=0x04000000 / SIZE=0x04000000 and
// panthor_fw.c:129 va.start (MCU VA) of section 8 in mali_csffw.bin == 0x04000000.
constexpr uint32_t kCsfSharedVaStart    = 0x04000000U;
constexpr uint32_t kCsfSharedVaEnd      = 0x08000000U;
// L3 tables preallocated for L2 indices 0..64 -> covers VA [0x0, 0x08200000) (each L2 entry = 2 MiB).
constexpr uint32_t kCsfL3LastL2Index    = (kCsfSharedVaEnd >> 21); // 64 -> covers up to 0x08200000
constexpr uint32_t kCsfL3TableCount     = kCsfL3LastL2Index + 1U;  // 65 L3 tables
constexpr uint32_t kCsfPageTablePages   = 3U + kCsfL3TableCount;   // L0(1)+L1(1)+L2(1)+65 = 68 pages
constexpr uint32_t kCsfArenaTotalPages  = 256U;                    // 1 MiB arena (68 PT + up to 176 FW data pages)
constexpr uint32_t kCsfGpuPageSize      = 4096U;

constexpr uint32_t kGlbPing             = (1U << 8);   // GLB_PING in global input->req / output->ack

// Global control interface (shared_section + 0x0, read-only to host)
struct CsfGlobalControlIface {
  uint32_t version;
  uint32_t features;
  uint32_t input_va;
  uint32_t output_va;
  uint32_t group_num;
  uint32_t group_stride;
  uint32_t perfcnt_size;
  uint32_t instr_features;
};
static_assert(sizeof(CsfGlobalControlIface) == 32, "CsfGlobalControlIface size");

// Global input interface (host -> MCU)
struct CsfGlobalInputIface {
  uint32_t req;
  uint32_t ack_irq_mask;
  uint32_t doorbell_req;
  uint32_t reserved1;
  uint32_t progress_timer;
  uint32_t poweroff_timer;
  uint64_t core_en_mask;
  uint32_t reserved2;
  uint32_t perfcnt_as;
  uint64_t perfcnt_base;
  uint32_t perfcnt_extract;
  uint32_t reserved3[3];
  uint32_t perfcnt_config;
  uint32_t perfcnt_csg_select;
  uint32_t perfcnt_fw_enable;
  uint32_t perfcnt_csg_enable;
  uint32_t perfcnt_shader_enable;
  uint32_t perfcnt_tiler_enable;
  uint32_t perfcnt_mmu_l2_enable;
  uint32_t reserved4[8];
  uint32_t idle_timer;
};
static_assert(sizeof(CsfGlobalInputIface) == 128, "CsfGlobalInputIface size");
static_assert(offsetof(CsfGlobalInputIface, req) == 0, "req offset");
static_assert(offsetof(CsfGlobalInputIface, doorbell_req) == 8, "doorbell_req offset");
static_assert(offsetof(CsfGlobalInputIface, core_en_mask) == 24, "core_en_mask offset");

// Global output interface (MCU -> host, read-only to host)
struct CsfGlobalOutputIface {
  uint32_t ack;
  uint32_t reserved1;
  uint32_t doorbell_ack;
  uint32_t reserved2;
  uint32_t halt_status;
  uint32_t perfcnt_status;
  uint32_t perfcnt_insert;
};
static_assert(sizeof(CsfGlobalOutputIface) == 28, "CsfGlobalOutputIface size");
static_assert(offsetof(CsfGlobalOutputIface, ack) == 0, "ack offset");
static_assert(offsetof(CsfGlobalOutputIface, doorbell_ack) == 8, "doorbell_ack offset");

// Group / stream control descriptors (offsets inside the shared interface section)
constexpr uint32_t kCsfGroupControlOffset  = 0x1000U;
constexpr uint32_t kCsfStreamControlOffset = 0x40U;

struct CsfCsgControlIface {
  uint32_t features;
  uint32_t input_va;
  uint32_t output_va;
  uint32_t suspend_size;
  uint32_t protm_suspend_size;
  uint32_t stream_num;
  uint32_t stream_stride;
};
static_assert(sizeof(CsfCsgControlIface) == 28, "CsfCsgControlIface size");

struct CsfCsControlIface {
  uint32_t features;
  uint32_t input_va;
  uint32_t output_va;
};
static_assert(sizeof(CsfCsControlIface) == 12, "CsfCsControlIface size");

struct CsfRingbufInputIface {
  uint64_t insert;
  uint64_t extract;
};
static_assert(sizeof(CsfRingbufInputIface) == 16, "CsfRingbufInputIface size");

// Firmware section descriptor extracted from the binary table.
struct CsfFwSection {
  uint32_t flags;
  uint32_t vaStart;
  uint32_t vaEnd;
  uint32_t dataStart;
  uint32_t dataEnd;
  uint32_t cacheMode;    // (flags >> 3) & 3
  bool     cacheable;    // true only when cacheMode == 1 (CACHED)
};

inline uint32_t load32Le(const uint8_t *p)
{
  return static_cast<uint32_t>(p[0]) |
         (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

// Pure parser: validates the firmware container and extracts non-PROT, page-aligned IFACE sections.
// Returns 0 on success, negative error code on malformed/truncated container.
// Never writes outside out[maxOut]; sets *outCount to number of entries stored in out.
inline int opdParseCsfFwSections(const uint8_t *blob, uint32_t blobLen,
                                 CsfFwSection *out, uint32_t maxOut, uint32_t *outCount)
{
  if (!blob || !outCount) return -1;
  *outCount = 0;
  if (blobLen < kCsfFwHeaderBytes) return -2;
  if (load32Le(blob + 0) != kCsfFwMagic) return -3;
  if (blob[5] != 0) return -4; // binary header major version must be 0

  const uint32_t tableSize = load32Le(blob + 16);
  if (tableSize < kCsfFwHeaderBytes || tableSize > blobLen) return -5;

  uint32_t off = kCsfFwHeaderBytes;
  uint32_t count = 0;
  const uint32_t maxEntries = tableSize / 4U; // hard iteration cap; esize >= 4 strictly advances off
  for (uint32_t iter = 0; iter < maxEntries && off < tableSize; ++iter) {
    if (off + 4U > tableSize) return -6;
    const uint32_t ehdr = load32Le(blob + off);
    const uint32_t etype = ehdr & 0xFFU;
    const uint32_t esize = (ehdr >> 8) & 0xFFU;
    if (esize < 4U || (esize % 4U) != 0U || (off + esize) > tableSize) return -7;

    if (etype == kCsfEntryTypeIface && esize >= 24U) {
      const uint32_t flags    = load32Le(blob + off + 4U);
      const uint32_t vaStart  = load32Le(blob + off + 8U);
      const uint32_t vaEnd    = load32Le(blob + off + 12U);
      const uint32_t dataStart= load32Le(blob + off + 16U);
      const uint32_t dataEnd  = load32Le(blob + off + 20U);

      // Skip protected-mode sections and empty sections (same policy as panthor/tb375fc).
      if ((flags & kCsfFlagProt) == 0U && vaEnd > vaStart) {
        if (dataEnd < dataStart || dataEnd > blobLen) return -8;
        const uint32_t vaSize = vaEnd - vaStart;
        const uint32_t dSize  = dataEnd - dataStart;
        if (dSize > vaSize) return -9;
        if ((vaStart & (kCsfGpuPageSize - 1U)) != 0U || (vaSize % kCsfGpuPageSize) != 0U) return -10;
        // Must fit our preallocated L0[0] -> L1[0] -> L2[0..64] -> L3 tree and 4 GiB MCU space.
        if (vaEnd == 0 || vaEnd > (static_cast<uint32_t>((kCsfL3LastL2Index + 1U) << 21))) return -11;

        if (count >= maxOut) return -12;
        CsfFwSection &s = out[count++];
        s.flags     = flags;
        s.vaStart   = vaStart;
        s.vaEnd     = vaEnd;
        s.dataStart = dataStart;
        s.dataEnd   = dataEnd;
        s.cacheMode = (flags & kCsfFlagCacheMask) >> kCsfFlagCacheShift;
        s.cacheable = (s.cacheMode == 1U); // only CACHE_MODE_CACHED(1) uses WB AttrIndx1; others NC AttrIndx0
      }
    }
    off += esize;
  }
  *outCount = count;
  return 0;
}

} // namespace OpdMali

#endif // OPD_MALI_REGS_H
