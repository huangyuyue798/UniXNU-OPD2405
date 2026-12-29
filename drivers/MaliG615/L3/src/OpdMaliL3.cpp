// SPDX-License-Identifier: MIT
// OpdMaliL3.cpp — L3 multi-BO VA/TLB isolation + 256-job sustained CSF submit stress.
//
// Runs strictly AFTER L2 finished (opd_mali_l2_done == 1 && opd_mali_l2_result == 300).
// Never panics, never soft-resets GPU/MCU, never touches MMIO while waiting for L2.
// All BO mappings and physical-page CPU aliases are retained for MCU lifetime.
//
// Ring discipline with L2 (critical):
//   L2's uapiSubmitTest uses a private monotonically increasing sRingInsert (never wraps,
//   40 bytes per test block, max 409 blocks in L2's 16 KiB ring). After L2's own 1-block test
//   there are ~408 blocks left, so L3 runs the 256x opd_mali_submit_test stress loop FIRST,
//   using L2's verified UAPI path untouched. L3's custom per-BO cookie streams run AFTER all
//   submit_test calls, appending 5-instruction (40-byte) blocks at the current idle ring tail
//   (qin->insert, verified equal to qout->extract), so L2's private sRingInsert is never
//   consulted after L3 has advanced the shared ring tail.

#include "OpdMaliL2.h"

#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <kern/thread.h>

extern "C" {
extern volatile uint32_t opd_mali_l2_result;
extern volatile uint32_t opd_mali_l2_done;
extern volatile uint32_t opd_mali_l2_cs_fault;

extern volatile uint32_t opd_mali_l3_result;
extern volatile uint32_t opd_mali_l3_done;
extern volatile uint32_t opd_mali_l3_bo_cnt;
extern volatile uint32_t opd_mali_l3_iso_ok;
extern volatile uint32_t opd_mali_l3_ok;
extern volatile uint32_t opd_mali_l3_fail;
extern volatile uint32_t opd_mali_l3_min_us;
extern volatile uint32_t opd_mali_l3_avg_us;
extern volatile uint32_t opd_mali_l3_max_us;
extern volatile uint32_t opd_mali_l3_fault;
extern volatile uint32_t opd_mali_l3_stage;
extern volatile uint32_t opd_mali_l3_detail;
}

extern "C" int printf(const char *format, ...) __attribute__((format(printf, 1, 2)));

using namespace OpdMali;

namespace {

constexpr uint32_t kL3MmioMapSize   = 0x180000U;   // covers AS regs + CSF doorbells 0..15
constexpr uint32_t kL3DoorbellReg(uint32_t id) { return 0x80000U + id * 0x10000U; }

constexpr uint32_t kL3MmuAsBase     = 0x2400U;
constexpr uint32_t kL3MmuAsStride   = 0x40U;
constexpr uint32_t kL3AsFaultOff    = 0x1cU;
constexpr uint32_t kL3AsConfigOff   = 0x50U;       // L2CsgInputIface::config

constexpr uint32_t kSharedPages     = 16U;
constexpr uint32_t kSharedSpan      = (kSharedPages * kCsfGpuPageSize);
constexpr uint32_t kMaxHeldMaps     = 600U;
constexpr uint32_t kMaxL3TableCache = 32U;

constexpr uint32_t kL3MaxBos        = 16U;         // requested batch (slots 4..19 in L2's 32-slot table)
constexpr uint32_t kL3BoSize        = 0x10000U;    // 64 KiB per BO (16 x 4 KiB pages)
constexpr uint32_t kL3BoPages       = (kL3BoSize / kCsfGpuPageSize);
constexpr uint32_t kL3StressCount   = 256U;
constexpr uint32_t kL3BlockBytes    = (5U * 8U);   // 5 instructions * 8 B = 40 B (same size as L2 block)
constexpr uint32_t kL3RingMaxPages  = 16U;         // up to 64 KiB ring (L2 uses 16 KiB = 4 pages)
constexpr uint32_t kL3AsSlotDefault = 1U;

// Stage numbers (opd_mali_l3_stage)
enum {
  kL3StageIdle       = 0,
  kL3StageWaitL2     = 1,
  kL3StageBoAlloc    = 2,   // Stage A
  kL3StageStress     = 3,   // Stage C (executed before custom Stage B for ring-pointer safety)
  kL3StageIso        = 4,   // Stage B (custom CSF per-BO cookie streams + full cross-BO CPU verify)
  kL3StageFaultCheck = 5,
  kL3StageDone       = 6
};

struct HeldMap {
  IOMemoryDescriptor *desc;
  IOMemoryMap        *map;
};

struct L3TableAlias {
  uint32_t  l2Idx;
  uintptr_t cpuVa;
};

HeldMap      sHeldMaps[kMaxHeldMaps];
uint32_t     sHeldMapCount = 0;
L3TableAlias sL3Cache[kMaxL3TableCache];
uint32_t     sL3CacheCount = 0;

uintptr_t  sMmio = 0;
uintptr_t  sL2TableCpu = 0;
uintptr_t  sSharedCpu[kSharedPages];

uint32_t   sCsgInVa = 0;
uint32_t   sCsgOutVa = 0;
uint32_t   sCsInVa  = 0;
uint32_t   sCsOutVa = 0;
uint32_t   sGlbInVa = 0;
uint32_t   sGlbOutVa = 0;
uint32_t   sCsgGroupMask = 1U;
uint32_t   sDoorbellId = 1U;
uint32_t   sAsId = kL3AsSlotDefault;
uint32_t   sRingSize = 0;
uint32_t   sRingBaseGpuVa = 0;
uintptr_t  sRingCpu[kL3RingMaxPages];
uint32_t   sRingPagesMapped = 0;
uintptr_t  sQinCpu = 0;
uint32_t   sQinOff = 0;
uintptr_t  sQoutCpu = 0;
uint32_t   sQoutOff = 0;

uint32_t   sBoHandles[kL3MaxBos];
uint64_t   sBoGpuVa[kL3MaxBos];
uintptr_t  sBoCpu[kL3MaxBos][kL3BoPages];

volatile uint32_t sL3Claimed = 0;

inline void dsbSy() { __asm__ volatile("dsb sy" ::: "memory"); }
inline void dsbSt() { __asm__ volatile("dsb st" ::: "memory"); }
inline void dsbLd() { __asm__ volatile("dsb ld" ::: "memory"); }

uint32_t gpuRd32(uint32_t reg)
{
  dsbLd();
  return *reinterpret_cast<volatile uint32_t *>(sMmio + static_cast<uintptr_t>(reg));
}

void gpuWr32(uint32_t reg, uint32_t val)
{
  *reinterpret_cast<volatile uint32_t *>(sMmio + static_cast<uintptr_t>(reg)) = val;
  dsbSt();
}

uint32_t rdNc32(uintptr_t p)
{
  const uint32_t v = *reinterpret_cast<volatile uint32_t *>(p);
  dsbLd();
  return v;
}

void wrNc32(uintptr_t p, uint32_t v)
{
  *reinterpret_cast<volatile uint32_t *>(p) = v;
  dsbSy();
}

uint64_t rdTable64(uintptr_t tableCpu, uint32_t idx)
{
  const uintptr_t p = tableCpu + static_cast<uintptr_t>(idx) * 8U;
  const uint32_t lo = rdNc32(p);
  const uint32_t hi = rdNc32(p + 4U);
  return (static_cast<uint64_t>(hi) << 32) | static_cast<uint64_t>(lo);
}

uintptr_t mapPhysPageNc(uint64_t pa)
{
  if (pa == 0ULL || (pa & (kCsfGpuPageSize - 1U)) != 0ULL) return 0;
  if (sHeldMapCount >= kMaxHeldMaps) return 0;
  IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(pa, kCsfGpuPageSize, kIODirectionInOut);
  if (!desc) return 0;
  IOMemoryMap *map = desc->map(kIOMapAnywhere | kIOMapInhibitCache);
  if (!map) {
    desc->release();
    return 0;
  }
  const uintptr_t cpuVa = static_cast<uintptr_t>(map->getVirtualAddress());
  sHeldMaps[sHeldMapCount].desc = desc;
  sHeldMaps[sHeldMapCount].map  = map;
  sHeldMapCount++;
  return cpuVa;
}

uintptr_t l3TableForL2Idx(uint32_t l2Idx)
{
  if (l2Idx >= kCsfL3LastL2Index || sL2TableCpu == 0U) return 0;
  for (uint32_t i = 0; i < sL3CacheCount; ++i) {
    if (sL3Cache[i].l2Idx == l2Idx) return sL3Cache[i].cpuVa;
  }
  if (sL3CacheCount >= kMaxL3TableCache) return 0;
  const uint64_t l2e = rdTable64(sL2TableCpu, l2Idx);
  const uint64_t l3Pa = l2e & kLpaPtePaMask;
  if ((l2e & kLpaPteTypeTable) != kLpaPteTypeTable || l3Pa == 0ULL) return 0;
  const uintptr_t l3Cpu = mapPhysPageNc(l3Pa);
  if (l3Cpu == 0U) return 0;
  sL3Cache[sL3CacheCount].l2Idx = l2Idx;
  sL3Cache[sL3CacheCount].cpuVa = l3Cpu;
  sL3CacheCount++;
  return l3Cpu;
}

uint64_t ptePaForGpuVa(uint32_t gpuVa)
{
  const uint32_t l2Idx = (gpuVa >> 21) & 0x1ffU;
  const uint32_t l3Idx = (gpuVa >> 12) & 0x1ffU;
  const uintptr_t l3Cpu = l3TableForL2Idx(l2Idx);
  if (l3Cpu == 0U) return 0ULL;
  const uint64_t pte = rdTable64(l3Cpu, l3Idx);
  if ((pte & kLpaPteTypePage) != kLpaPteTypePage) return 0ULL;
  return pte & kLpaPtePaMask;
}

uintptr_t mapGpuPageNc(uint32_t gpuVa)
{
  const uint64_t pa = ptePaForGpuVa(gpuVa & ~(kCsfGpuPageSize - 1U));
  if (pa == 0ULL) return 0;
  return mapPhysPageNc(pa);
}

bool sharedRangeValid(uint32_t va, uint32_t bytes)
{
  if (va < kCsfSharedVaStart || bytes == 0U) return false;
  const uint64_t endOff = (static_cast<uint64_t>(va) - static_cast<uint64_t>(kCsfSharedVaStart)) +
                          static_cast<uint64_t>(bytes);
  if (endOff > static_cast<uint64_t>(kSharedSpan)) return false;
  const uint32_t firstPage = (va - kCsfSharedVaStart) / kCsfGpuPageSize;
  const uint32_t lastPage  = static_cast<uint32_t>((endOff - 1ULL) / kCsfGpuPageSize);
  for (uint32_t p = firstPage; p <= lastPage; ++p) {
    if (sSharedCpu[p] == 0U) return false;
  }
  return true;
}

uint32_t sharedRd32(uint32_t va)
{
  const uint32_t off = va - kCsfSharedVaStart;
  const uint32_t idx = off >> 12;
  if (idx >= kSharedPages || sSharedCpu[idx] == 0U) return 0U;
  return rdNc32(sSharedCpu[idx] + static_cast<uintptr_t>(off & 0xfffU));
}

void sharedWr32(uint32_t va, uint32_t val)
{
  const uint32_t off = va - kCsfSharedVaStart;
  const uint32_t idx = off >> 12;
  if (idx >= kSharedPages || sSharedCpu[idx] == 0U) return;
  wrNc32(sSharedCpu[idx] + static_cast<uintptr_t>(off & 0xfffU), val);
}

uint64_t sharedRd64(uint32_t va)
{
  const uint32_t lo = sharedRd32(va);
  const uint32_t hi = sharedRd32(va + 4U);
  return (static_cast<uint64_t>(hi) << 32) | static_cast<uint64_t>(lo);
}

uint32_t toggleMasked(uint32_t curReq, uint32_t outVal, uint32_t mask)
{
  return (curReq & ~mask) | ((outVal ^ mask) & mask);
}

uint32_t updateMasked(uint32_t curReq, uint32_t value, uint32_t mask)
{
  return (curReq & ~mask) | (value & mask);
}

bool waitCsgAck(uint32_t mask, uint32_t timeoutMs)
{
  const uint32_t iters = (timeoutMs * 1000U) / 50U;
  for (uint32_t i = 0; i < iters; ++i) {
    if (((sharedRd32(sCsgOutVa + offsetof(L2CsgOutputIface, ack)) ^
          sharedRd32(sCsgInVa + offsetof(L2CsgInputIface, req))) & mask) == 0U) {
      return true;
    }
    IODelay(50);
  }
  return (((sharedRd32(sCsgOutVa + offsetof(L2CsgOutputIface, ack)) ^
            sharedRd32(sCsgInVa + offsetof(L2CsgInputIface, req))) & mask) == 0U);
}

// Bounded CSG terminate (redwood/L2 sequence) — only used on fault teardown.
void terminateGroupBounded()
{
  if (sCsgInVa == 0U || sCsgOutVa == 0U || sGlbInVa == 0U || sGlbOutVa == 0U) return;
  const uint32_t curReq = sharedRd32(sCsgInVa + offsetof(L2CsgInputIface, req));
  sharedWr32(sCsgInVa + offsetof(L2CsgInputIface, req),
             updateMasked(curReq, kL2CsgStateTerminate, kL2CsgStateMask));
  const uint32_t curDbReq = sharedRd32(sGlbInVa + kL2GlbInDoorbellReq);
  const uint32_t dbAck    = sharedRd32(sGlbOutVa + kL2GlbOutDoorbellAck);
  sharedWr32(sGlbInVa + kL2GlbInDoorbellReq, toggleMasked(curDbReq, dbAck, sCsgGroupMask));
  gpuWr32(kL3DoorbellReg(0U), 1U);
  (void)waitCsgAck(kL2CsgStateMask, 100U);
}

// Bounded discovery of L2's already-established AS0 page tables, shared ifaces and active CS ring.
// Returns 0 on success, negative error code on failure. Never reprograms AS or CSG registers.
int discoverL2State()
{
  IOMemoryDescriptor *mmioDesc = IOMemoryDescriptor::withPhysicalAddress(
      kGpuMmioPhys, kL3MmioMapSize, kIODirectionInOut);
  if (!mmioDesc) return -1303;
  IOMemoryMap *mmioMap = mmioDesc->map(kIOMapAnywhere | kIOMapInhibitCache);
  if (!mmioMap) {
    mmioDesc->release();
    return -1303;
  }
  sMmio = static_cast<uintptr_t>(mmioMap->getVirtualAddress());
  sHeldMaps[sHeldMapCount].desc = mmioDesc;
  sHeldMaps[sHeldMapCount].map  = mmioMap;
  sHeldMapCount++;

  const uint64_t as0Ttbr = (static_cast<uint64_t>(gpuRd32(kAs0TransTabLo + 4U)) << 32) |
                           static_cast<uint64_t>(gpuRd32(kAs0TransTabLo));
  if ((as0Ttbr & kLpaPtePaMask) == 0ULL) return -1303;

  const uintptr_t l0Cpu = mapPhysPageNc(as0Ttbr & kLpaPtePaMask);
  if (l0Cpu == 0U) return -1303;
  const uint64_t l0e = rdTable64(l0Cpu, 0U);
  if ((l0e & kLpaPteTypeTable) != kLpaPteTypeTable) return -1303;
  const uintptr_t l1Cpu = mapPhysPageNc(l0e & kLpaPtePaMask);
  if (l1Cpu == 0U) return -1303;
  const uint64_t l1e = rdTable64(l1Cpu, 0U);
  if ((l1e & kLpaPteTypeTable) != kLpaPteTypeTable) return -1303;
  sL2TableCpu = mapPhysPageNc(l1e & kLpaPtePaMask);
  if (sL2TableCpu == 0U) return -1303;

  const uint32_t sharedL2Idx = (kCsfSharedVaStart >> 21) & 0x1ffU;
  const uint64_t l2eShared = rdTable64(sL2TableCpu, sharedL2Idx);
  if ((l2eShared & kLpaPteTypeTable) != kLpaPteTypeTable) return -1303;
  const uintptr_t sharedL3Cpu = mapPhysPageNc(l2eShared & kLpaPtePaMask);
  if (sharedL3Cpu == 0U) return -1303;

  uint32_t mappedPages = 0;
  for (uint32_t p = 0; p < kSharedPages; ++p) {
    const uint32_t gpuVa = kCsfSharedVaStart + p * kCsfGpuPageSize;
    const uint64_t pte = rdTable64(sharedL3Cpu, (gpuVa >> 12) & 0x1ffU);
    if ((pte & kLpaPteTypePage) != kLpaPteTypePage || (pte & kLpaPtePaMask) == 0ULL) continue;
    const uintptr_t cpuAlias = mapPhysPageNc(pte & kLpaPtePaMask);
    if (cpuAlias != 0U) {
      sSharedCpu[p] = cpuAlias;
      mappedPages++;
    }
  }
  if (mappedPages < 2U || !sharedRangeValid(kCsfSharedVaStart, 0x20U)) return -1303;

  sGlbInVa  = sharedRd32(kCsfSharedVaStart + offsetof(CsfGlobalControlIface, input_va));
  sGlbOutVa = sharedRd32(kCsfSharedVaStart + offsetof(CsfGlobalControlIface, output_va));
  const uint32_t groupNum    = sharedRd32(kCsfSharedVaStart + offsetof(CsfGlobalControlIface, group_num));
  const uint32_t groupStride = sharedRd32(kCsfSharedVaStart + offsetof(CsfGlobalControlIface, group_stride));
  if (groupNum == 0U || groupNum > 31U || groupStride < sizeof(CsfCsgControlIface) ||
      !sharedRangeValid(sGlbInVa, kL2GlbInDoorbellReq + 4U) ||
      !sharedRangeValid(sGlbOutVa, kL2GlbOutDoorbellAck + 4U)) {
    return -1303;
  }

  // Find the CS slot L2 programmed (nonzero ringbuf_base/size/input/output).
  const uint32_t gMax = (groupNum < 16U) ? groupNum : 16U;
  for (uint32_t g = 0; g < gMax; ++g) {
    const uint32_t csgCtlVa = kCsfSharedVaStart + kCsfGroupControlOffset + g * groupStride;
    if (!sharedRangeValid(csgCtlVa, sizeof(CsfCsgControlIface))) continue;
    const uint32_t csgInVa = sharedRd32(csgCtlVa + offsetof(CsfCsgControlIface, input_va));
    const uint32_t csgOutVa = sharedRd32(csgCtlVa + offsetof(CsfCsgControlIface, output_va));
    const uint32_t streamNum = sharedRd32(csgCtlVa + offsetof(CsfCsgControlIface, stream_num));
    const uint32_t streamStride = sharedRd32(csgCtlVa + offsetof(CsfCsgControlIface, stream_stride));
    if (streamStride < sizeof(CsfCsControlIface) || streamNum == 0U) continue;
    const uint32_t sMax = (streamNum < 32U) ? streamNum : 32U;
    for (uint32_t s = 0; s < sMax; ++s) {
      const uint32_t csCtlVa = csgCtlVa + kCsfStreamControlOffset + s * streamStride;
      if (!sharedRangeValid(csCtlVa, sizeof(CsfCsControlIface))) continue;
      const uint32_t csInVa  = sharedRd32(csCtlVa + offsetof(CsfCsControlIface, input_va));
      const uint32_t csOutVa = sharedRd32(csCtlVa + offsetof(CsfCsControlIface, output_va));
      if (!sharedRangeValid(csInVa, sizeof(L2CsInputIface)) ||
          !sharedRangeValid(csOutVa, sizeof(L2CsOutputIface)) ||
          !sharedRangeValid(csgInVa, sizeof(L2CsgInputIface)) ||
          !sharedRangeValid(csgOutVa, sizeof(L2CsgOutputIface))) {
        continue;
      }
      const uint64_t rbBase = sharedRd64(csInVa + offsetof(L2CsInputIface, ringbuf_base));
      const uint32_t rbSize = sharedRd32(csInVa + offsetof(L2CsInputIface, ringbuf_size));
      const uint64_t rbIn   = sharedRd64(csInVa + offsetof(L2CsInputIface, ringbuf_input));
      const uint64_t rbOut  = sharedRd64(csInVa + offsetof(L2CsInputIface, ringbuf_output));
      if (rbBase == 0ULL || (rbBase & 0xfffULL) != 0ULL || rbBase > 0xffffffffULL ||
          rbSize < 0x1000U || rbSize > (kL3RingMaxPages * kCsfGpuPageSize) || (rbSize & 0xfffU) != 0U ||
          rbIn == 0ULL || rbIn > 0xffffffffULL || rbOut == 0ULL || rbOut > 0xffffffffULL) {
        continue;
      }

      sCsgInVa  = csgInVa;
      sCsgOutVa = csgOutVa;
      sCsInVa   = csInVa;
      sCsOutVa  = csOutVa;
      sCsgGroupMask  = (1U << g);
      sRingBaseGpuVa = static_cast<uint32_t>(rbBase);
      sRingSize      = rbSize;
      const uint32_t dbCfg = sharedRd32(csInVa + offsetof(L2CsInputIface, config));
      sDoorbellId = (dbCfg >> 8) & 0xffU;
      if (sDoorbellId == 0U || sDoorbellId >= 16U) sDoorbellId = g + 1U;
      sAsId = sharedRd32(csgInVa + kL3AsConfigOff);
      if (sAsId == 0U || sAsId >= 32U) sAsId = kL3AsSlotDefault;

      // Map ring pages (NC CPU aliases) and qin/qout pages via L3 PTEs.
      sRingPagesMapped = rbSize / kCsfGpuPageSize;
      for (uint32_t p = 0; p < sRingPagesMapped; ++p) {
        sRingCpu[p] = mapGpuPageNc(sRingBaseGpuVa + p * kCsfGpuPageSize);
        if (sRingCpu[p] == 0U) return -1306;
      }
      sQinCpu  = mapGpuPageNc(static_cast<uint32_t>(rbIn));
      sQoutCpu = mapGpuPageNc(static_cast<uint32_t>(rbOut));
      sQinOff  = static_cast<uint32_t>(rbIn) & 0xfffU;
      sQoutOff = static_cast<uint32_t>(rbOut) & 0xfffU;
      if (sQinCpu == 0U || sQoutCpu == 0U || (sQoutOff & 7U) != 0U || (sQinOff & 7U) != 0U) {
        return -1306;
      }
      return 0;
    }
  }
  return -1306;
}

uint32_t cookieFor(uint32_t i, uint64_t gpuVa)
{
  uint32_t c = 0x5a000000U ^ ((i + 1U) * 0x01010101U) ^ (static_cast<uint32_t>(gpuVa) & 0xffffU);
  if (c == 0U || c == kL2TargetMagic0) c ^= 0x00200000U;
  return c;
}

void ringWordWr32(uint32_t byteOff, uint32_t v)
{
  const uint32_t page = byteOff >> 12;
  if (page >= sRingPagesMapped) return;
  wrNc32(sRingCpu[page] + static_cast<uintptr_t>(byteOff & 0xfffU), v);
}

uint32_t qinWordRd32(uint32_t relOff)
{
  return rdNc32(sQinCpu + static_cast<uintptr_t>(sQinOff + relOff));
}

void qinWordWr32(uint32_t relOff, uint32_t v)
{
  wrNc32(sQinCpu + static_cast<uintptr_t>(sQinOff + relOff), v);
}

uint32_t qoutExtractLo()
{
  return rdNc32(sQoutCpu + static_cast<uintptr_t>(sQoutOff));
}

uint32_t boRd32(uint32_t boIdx, uint32_t byteOff)
{
  const uint32_t page = byteOff >> 12;
  if (boIdx >= kL3MaxBos || page >= kL3BoPages) return 0U;
  return rdNc32(sBoCpu[boIdx][page] + static_cast<uintptr_t>(byteOff & 0xfffU));
}

// Append and run L3's 5-instruction stream writing (cookie, ~cookie) to boGpuVa.
// Must ONLY be called after all opd_mali_submit_test calls have finished.
// Returns 300 on GPU-verified write + extract completion, 200 on timeout, negative on fault/error.
int submitCustomCookieStream(uint32_t boGpuVa, uint32_t cookie, uint32_t boIdx)
{
  const uint32_t csReq = sharedRd32(sCsInVa + offsetof(L2CsInputIface, req));
  if ((csReq & kL2CsStateMask) != kL2CsStateStart) {
    return -1321; // CS not in START state; do not touch ring
  }

  // Wait (bounded 50 ms) until ring is idle/drained and insert == extract.
  uint32_t insertPos = 0U;
  bool idle = false;
  for (uint32_t i = 0; i < 500U; ++i) {
    const uint32_t inLo  = qinWordRd32(0U);
    const uint32_t inHi  = qinWordRd32(4U);
    const uint32_t outLo = qoutExtractLo();
    if (inHi == 0U && inLo == outLo) {
      insertPos = inLo;
      idle = true;
      break;
    }
    IODelay(100);
  }
  if (!idle) return 200;
  if ((insertPos & 7U) != 0U || insertPos + kL3BlockBytes > sRingSize ||
      insertPos + kL3BlockBytes > (sRingPagesMapped * kCsfGpuPageSize)) {
    return -924;
  }

  const uint64_t instrs[5] = {
    OPD_L2_CS_INSTR(kL2CsOpMove48, (2ULL << 48) | static_cast<uint64_t>(boGpuVa)),
    OPD_L2_CS_INSTR(kL2CsOpMove32, (0ULL << 48) | static_cast<uint64_t>(cookie)),
    OPD_L2_CS_INSTR(kL2CsOpMove32, (1ULL << 48) | static_cast<uint64_t>(~cookie)),
    OPD_L2_CS_INSTR(kL2CsOpStoreMultiple, (0ULL << 48) | (2ULL << 40) | (3ULL << 16)),
    OPD_L2_CS_INSTR(kL2CsOpWait, (0xffULL << 16)),
  };
  for (uint32_t k = 0; k < 5U; ++k) {
    ringWordWr32(insertPos + k * 8U, static_cast<uint32_t>(instrs[k] & 0xffffffffULL));
    ringWordWr32(insertPos + k * 8U + 4U, static_cast<uint32_t>((instrs[k] >> 32) & 0xffffffffULL));
  }
  dsbSy();

  // Host-observed extract at qin->extract (relOff 8), then qin->insert (relOff 0).
  qinWordWr32(12U, 0U);
  qinWordWr32(8U, qoutExtractLo());
  qinWordWr32(4U, 0U);
  qinWordWr32(0U, insertPos + kL3BlockBytes);
  dsbSy();

  gpuWr32(kL3DoorbellReg(sDoorbellId), 1U);

  const uint32_t expectedEnd = insertPos + kL3BlockBytes;
  for (uint32_t it = 0; it < 5000U; ++it) { // max 500 ms (100 us per iter)
    const uint32_t v0 = boRd32(boIdx, 0U);
    const uint32_t v1 = boRd32(boIdx, 4U);
    if (v0 == cookie && v1 == ~cookie && qoutExtractLo() == expectedEnd) {
      return 300;
    }
    const uint32_t fault = sharedRd32(sCsOutVa + offsetof(L2CsOutputIface, fault));
    const uint32_t fatal = sharedRd32(sCsOutVa + offsetof(L2CsOutputIface, fatal));
    if (fault != 0U || fatal != 0U) {
      opd_mali_l3_detail = (fault != 0U) ? fault : fatal;
      return -923;
    }
    IODelay(100);
  }
  opd_mali_l3_detail = qoutExtractLo();
  return 200;
}

uint64_t readCntpct()
{
  uint64_t v = 0;
  __asm__ volatile("mrs %0, cntpct_el0" : "=r"(v));
  return v;
}

uint64_t readCntfrq()
{
  uint64_t v = 0;
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
  return (v != 0ULL) ? v : 24000000ULL;
}

uint64_t ticksToUs(uint64_t ticks, uint64_t freq)
{
  return (ticks / freq) * 1000000ULL + ((ticks % freq) * 1000000ULL) / freq;
}

// Bounded wait (max 10 s, 10 ms steps) for L2 to have finished with result==300.
// No MMIO is touched inside this loop. Returns true when L2 ready.
bool waitForL2Done()
{
  opd_mali_l3_stage = kL3StageWaitL2;
  for (uint32_t i = 0; i < 1000U; ++i) {
    if (opd_mali_l2_done == 1U && opd_mali_l2_result == 300U) return true;
    if (opd_mali_l2_done == 1U && static_cast<int32_t>(opd_mali_l2_result) < 0) {
      opd_mali_l3_detail = opd_mali_l2_result;
      return false;
    }
    IODelay(10000); // 10 ms
  }
  opd_mali_l3_detail = opd_mali_l2_result;
  return false;
}

int runL3Stages()
{
  opd_mali_l3_result = 0U;
  opd_mali_l3_bo_cnt = 0U;
  opd_mali_l3_iso_ok = 0U;
  opd_mali_l3_ok     = 0U;
  opd_mali_l3_fail   = 0U;
  opd_mali_l3_min_us = 0U;
  opd_mali_l3_avg_us = 0U;
  opd_mali_l3_max_us = 0U;
  opd_mali_l3_fault  = 0U;
  opd_mali_l3_detail = 0U;

  if (!waitForL2Done()) {
    opd_mali_l3_result = static_cast<uint32_t>(-1300);
    opd_mali_l3_done   = 1U;
    return -1300;
  }

  int rc = discoverL2State();
  if (rc != 0) {
    opd_mali_l3_result = static_cast<uint32_t>(rc);
    opd_mali_l3_done   = 1U;
    return rc;
  }

  // Stage A: allocate batch of 64 KiB BOs via L2 UAPI (fits in remaining 28 slots and 16 MiB window).
  opd_mali_l3_stage = kL3StageBoAlloc;
  bool allocBad = false;
  for (uint32_t i = 0; i < kL3MaxBos; ++i) {
    uint32_t handle = 0U;
    uint64_t gpuVa = 0ULL;
    const int32_t arc = opd_mali_bo_alloc_map(kL3BoSize, 0U, &handle, &gpuVa);
    if (arc != 0) {
      opd_mali_l3_detail = static_cast<uint32_t>(arc);
      break; // keep BOs already allocated (window/handle capacity bound)
    }
    bool dup = (handle == 0U);
    for (uint32_t j = 0; j < i; ++j) {
      if (sBoHandles[j] == handle ||
          (gpuVa < (sBoGpuVa[j] + kL3BoSize) && sBoGpuVa[j] < (gpuVa + kL3BoSize))) {
        dup = true;
      }
    }
    if (dup || gpuVa > 0xffffffffULL) {
      allocBad = true;
      opd_mali_l3_detail = handle;
      break;
    }
    sBoHandles[i] = handle;
    sBoGpuVa[i]   = gpuVa;
    opd_mali_l3_bo_cnt = i + 1U;
  }
  if (allocBad || opd_mali_l3_bo_cnt < 4U) {
    opd_mali_l3_result = static_cast<uint32_t>(allocBad ? -1305 : -1304);
    opd_mali_l3_done   = 1U;
    return allocBad ? -1305 : -1304;
  }

  // Map CPU NC aliases of all BO pages up front for full-BO verification.
  for (uint32_t i = 0; i < opd_mali_l3_bo_cnt; ++i) {
    for (uint32_t p = 0; p < kL3BoPages; ++p) {
      sBoCpu[i][p] = mapGpuPageNc(static_cast<uint32_t>(sBoGpuVa[i]) + p * kCsfGpuPageSize);
      if (sBoCpu[i][p] == 0U) {
        opd_mali_l3_result = static_cast<uint32_t>(-1306);
        opd_mali_l3_done   = 1U;
        return -1306;
      }
    }
  }

  // Stage C (run before custom ring appends): 256 sequential sustained submissions via L2 UAPI.
  opd_mali_l3_stage = kL3StageStress;
  const uint64_t freq = readCntfrq();
  uint64_t sumUs = 0ULL;
  uint32_t minUs = 0xffffffffU;
  uint32_t maxUs = 0U;
  uint32_t samples = 0U;
  uint32_t stressOk = 0U;
  uint32_t stressFail = 0U;
  bool csFaultAbort = false;

  for (uint32_t n = 0; n < kL3StressCount; ++n) {
    const uint64_t t0 = readCntpct();
    const int32_t sret = opd_mali_submit_test(kL2DefaultTargetHandle, 500U);
    const uint64_t t1 = readCntpct();
    const uint64_t us64 = ticksToUs((t1 >= t0) ? (t1 - t0) : 0ULL, freq);
    const uint32_t us = (us64 > 0xffffffffULL) ? 0xffffffffU : static_cast<uint32_t>(us64);
    if (us < minUs) minUs = us;
    if (us > maxUs) maxUs = us;
    sumUs += us64;
    samples++;
    if (sret == 300) {
      stressOk++;
    } else {
      stressFail++;
      if (sret == -923) { // CS fault/fatal: stop submitting immediately and clean up group
        opd_mali_l3_detail = opd_mali_l2_cs_fault;
        csFaultAbort = true;
        break;
      }
    }
  }
  opd_mali_l3_ok   = stressOk;
  opd_mali_l3_fail = stressFail;
  opd_mali_l3_min_us = (samples > 0U) ? minUs : 0U;
  opd_mali_l3_max_us = maxUs;
  opd_mali_l3_avg_us = (samples > 0U) ? static_cast<uint32_t>(sumUs / static_cast<uint64_t>(samples)) : 0U;

  if (csFaultAbort) {
    terminateGroupBounded();
    opd_mali_l3_fault  = (opd_mali_l2_cs_fault != 0U) ? opd_mali_l2_cs_fault : 1U;
    opd_mali_l3_result = static_cast<uint32_t>(-923);
    opd_mali_l3_stage  = kL3StageDone;
    opd_mali_l3_done   = 1U;
    return -923;
  }

  // Stage B (run after last submit_test so L2's private sRingInsert is never used again by L3):
  // write distinct per-BO cookie via custom CSF stream to each BO's own GPU VA.
  opd_mali_l3_stage = kL3StageIso;
  uint32_t customBad = 0U;
  for (uint32_t i = 0; i < opd_mali_l3_bo_cnt; ++i) {
    const uint32_t c = cookieFor(i, sBoGpuVa[i]);
    const int src = submitCustomCookieStream(static_cast<uint32_t>(sBoGpuVa[i]), c, i);
    if (src != 300) {
      customBad = (src < 0) ? static_cast<uint32_t>(-src) : 200U;
      opd_mali_l3_detail = src;
      if (src == -923) terminateGroupBounded(); // clean up faulting group
      break;
    }
  }

  // Cross-BO full verification: EVERY 32-bit word of EVERY 64 KiB BO checked on CPU.
  uint32_t isoOk = 0U;
  uint32_t firstBadBo = 0xffffffffU;
  for (uint32_t i = 0; i < opd_mali_l3_bo_cnt; ++i) {
    const uint32_t c = cookieFor(i, sBoGpuVa[i]);
    bool ok = (boRd32(i, 0U) == c) && (boRd32(i, 4U) == ~c);
    for (uint32_t off = 8U; ok && off < kL3BoSize; off += 4U) {
      if (boRd32(i, off) != 0U) ok = false;
    }
    if (ok) {
      isoOk++;
    } else if (firstBadBo == 0xffffffffU) {
      firstBadBo = i;
    }
  }
  opd_mali_l3_iso_ok = isoOk;

  // Read-only MMU / CS fault status check.
  opd_mali_l3_stage = kL3StageFaultCheck;
  const uint32_t asGrpFault = gpuRd32(kL3MmuAsBase + sAsId * kL3MmuAsStride + kL3AsFaultOff);
  const uint32_t as0Fault   = gpuRd32(kAs0FaultStatus);
  const uint32_t mmuRaw     = gpuRd32(kMmuIntRawStat);
  const uint32_t csFaultOut = sharedRd32(sCsOutVa + offsetof(L2CsOutputIface, fault));
  uint32_t faultWord = asGrpFault | mmuRaw | as0Fault;
  if (faultWord == 0U) faultWord = csFaultOut | opd_mali_l2_cs_fault;
  opd_mali_l3_fault = faultWord;

  int32_t finalRc = 300;
  if (customBad != 0U) {
    finalRc = -1320;
    opd_mali_l3_detail = customBad;
  } else if (isoOk != opd_mali_l3_bo_cnt) {
    finalRc = -1325;
    opd_mali_l3_detail = firstBadBo;
  } else if (faultWord != 0U) {
    finalRc = -1330;
    opd_mali_l3_detail = faultWord;
  } else if (stressOk != kL3StressCount || stressFail != 0U) {
    finalRc = 200; // BO isolation 100% OK; minor submit timeouts/failures
  }

  opd_mali_l3_result = static_cast<uint32_t>(finalRc);
  opd_mali_l3_stage  = kL3StageDone;
  printf("OpdMaliL3: done res=%d bo=%u iso=%u ok=%u fail=%u us(min/avg/max)=%u/%u/%u flt=0x%x\n",
         finalRc, opd_mali_l3_bo_cnt, opd_mali_l3_iso_ok, opd_mali_l3_ok, opd_mali_l3_fail,
         opd_mali_l3_min_us, opd_mali_l3_avg_us, opd_mali_l3_max_us, opd_mali_l3_fault);
  dsbSy();
  opd_mali_l3_done = 1U;
  return finalRc;
}

void l3AfterL2WorkerEntry(void *arg __attribute__((unused)), wait_result_t wres __attribute__((unused)))
{
  (void)runL3Stages();
  thread_terminate(current_thread());
}

} // namespace

extern "C" {

volatile uint32_t opd_mali_l3_result = 0U;
volatile uint32_t opd_mali_l3_done   = 0U;
volatile uint32_t opd_mali_l3_bo_cnt = 0U;
volatile uint32_t opd_mali_l3_iso_ok = 0U;
volatile uint32_t opd_mali_l3_ok     = 0U;
volatile uint32_t opd_mali_l3_fail   = 0U;
volatile uint32_t opd_mali_l3_min_us = 0U;
volatile uint32_t opd_mali_l3_avg_us = 0U;
volatile uint32_t opd_mali_l3_max_us = 0U;
volatile uint32_t opd_mali_l3_fault  = 0U;
volatile uint32_t opd_mali_l3_stage  = 0U;
volatile uint32_t opd_mali_l3_detail = 0U;

void opd_mali_l3_run_sync(void)
{
  if (__sync_bool_compare_and_swap(&sL3Claimed, 0U, 1U) == false) return;
  opd_mali_l3_done = 0U;
  (void)runL3Stages();
}

void opd_mali_l3_start_after_l2(void)
{
  if (__sync_bool_compare_and_swap(&sL3Claimed, 0U, 1U) == false) return;
  opd_mali_l3_done = 0U;
  thread_t th = nullptr;
  const kern_return_t kr = kernel_thread_start(l3AfterL2WorkerEntry, nullptr, &th);
  if (kr != KERN_SUCCESS) {
    opd_mali_l3_result = static_cast<uint32_t>(-1302);
    opd_mali_l3_done   = 1U;
    return;
  }
  if (th != nullptr) thread_deallocate(th);
}

} // extern "C"
