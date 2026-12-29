// SPDX-License-Identifier: MIT
// OpdMaliL3.cpp (L3Fix) — L3 multi-BO VA/TLB isolation + 256-job sustained CSF submit stress.
//
// Works with libOpdMaliL2Fix.a (exports opd_mali_submit_both, opd_mali_l2_terminate_group and
// opd_mali_ring_counters). Runs strictly AFTER L2 finished (opd_mali_l2_done == 1 && result == 300).
// Never panics, never soft-resets GPU/MCU, never touches MMIO while waiting for L2.
//
// Ring ownership rule (L3Fix):
//   L3 NEVER writes to the CS ring, qin, qout or CSG/CS interfaces directly. All job submissions
//   go through L2Fix's serialized UAPI (opd_mali_submit_test / opd_mali_submit_both), which owns
//   ring insert/extract counters and 64-byte cache-line-aligned block emission. This eliminates
//   the stale L2 private sRingInsert mismatch and non-cacheline-aligned job prefetch corruption.
//   L3 only maps MMIO + page tables + BO pages for read-only verification/fault checks (plus
//   calling L2Fix's bounded terminate helper on fault cleanup or restart-cycle tests).

#include "OpdMaliL2.h"
#include "OpdMaliL3.h"

#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <kern/thread.h>

extern "C" {
extern volatile uint32_t opd_mali_l2_result;
extern volatile uint32_t opd_mali_l2_done;
extern volatile uint32_t opd_mali_l2_cs_fault;
}

extern "C" int printf(const char *format, ...) __attribute__((format(printf, 1, 2)));

using namespace OpdMali;

namespace {

constexpr uint32_t kL3MmioMapSize   = 0x180000U;
constexpr uint32_t kL3MmuAsBase     = 0x2400U;
constexpr uint32_t kL3MmuAsStride   = 0x40U;
constexpr uint32_t kL3AsFaultOff    = 0x1cU;

constexpr uint32_t kSharedPages     = 16U;
constexpr uint32_t kSharedSpan      = (kSharedPages * kCsfGpuPageSize);
constexpr uint32_t kMaxHeldMaps     = 400U;
constexpr uint32_t kMaxL3TableCache = 32U;

constexpr uint32_t kL3MaxBos        = 16U;
constexpr uint32_t kL3BoSize        = 0x10000U;    // 64 KiB per BO (16 x 4 KiB pages)
constexpr uint32_t kL3BoPages       = (kL3BoSize / kCsfGpuPageSize);
constexpr uint32_t kL3StressCount   = 256U;
constexpr uint32_t kL3AsSlotDefault = 1U;

// Stage numbers (opd_mali_l3_stage) — preserve original numbering.
enum {
  kL3StageIdle       = 0,
  kL3StageWaitL2     = 1,
  kL3StageBoAlloc    = 2,
  kL3StageStress     = 3,
  kL3StageIso        = 4,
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

uint32_t   sAsId = kL3AsSlotDefault;

uint32_t   sBoHandles[kL3MaxBos];
uint64_t   sBoGpuVa[kL3MaxBos];
uintptr_t  sBoCpu[kL3MaxBos][kL3BoPages];

volatile uint32_t sL3Claimed = 0;

inline void dsbSy() { __asm__ volatile("dsb sy" ::: "memory"); }
inline void dsbLd() { __asm__ volatile("dsb ld" ::: "memory"); }

uint32_t gpuRd32(uint32_t reg)
{
  dsbLd();
  return *reinterpret_cast<volatile uint32_t *>(sMmio + static_cast<uintptr_t>(reg));
}

uint32_t rdNc32(uintptr_t p)
{
  const uint32_t v = *reinterpret_cast<volatile uint32_t *>(p);
  dsbLd();
  return v;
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
  if (pa == 0ULL || (pa & (kCsfGpuPageSize - 1U)) != 0ULL) return 0U;
  if (sHeldMapCount >= kMaxHeldMaps) return 0U;
  IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(pa, kCsfGpuPageSize, kIODirectionInOut);
  if (!desc) return 0U;
  IOMemoryMap *map = desc->map(kIOMapAnywhere | kIOMapInhibitCache);
  if (!map) {
    desc->release();
    return 0U;
  }
  const uintptr_t cpuVa = static_cast<uintptr_t>(map->getVirtualAddress());
  sHeldMaps[sHeldMapCount].desc = desc;
  sHeldMaps[sHeldMapCount].map  = map;
  sHeldMapCount++;
  return cpuVa;
}

uintptr_t l3TableForL2Idx(uint32_t l2Idx)
{
  if (l2Idx >= kCsfL3LastL2Index || sL2TableCpu == 0U) return 0U;
  for (uint32_t i = 0; i < sL3CacheCount; ++i) {
    if (sL3Cache[i].l2Idx == l2Idx) return sL3Cache[i].cpuVa;
  }
  if (sL3CacheCount >= kMaxL3TableCache) return 0U;
  const uint64_t l2e = rdTable64(sL2TableCpu, l2Idx);
  const uint64_t l3Pa = l2e & kLpaPtePaMask;
  if ((l2e & kLpaPteTypeTable) != kLpaPteTypeTable || l3Pa == 0ULL) return 0U;
  const uintptr_t l3Cpu = mapPhysPageNc(l3Pa);
  if (l3Cpu == 0U) return 0U;
  sL3Cache[sL3CacheCount].l2Idx = l2Idx;
  sL3Cache[sL3CacheCount].cpuVa = l3Cpu;
  sL3CacheCount++;
  return l3Cpu;
}

uintptr_t mapGpuPageNc(uint32_t gpuVa)
{
  const uint32_t alignedVa = gpuVa & ~(kCsfGpuPageSize - 1U);
  const uint32_t l2Idx = (alignedVa >> 21) & 0x1ffU;
  const uint32_t l3Idx = (alignedVa >> 12) & 0x1ffU;
  const uintptr_t l3Cpu = l3TableForL2Idx(l2Idx);
  if (l3Cpu == 0U) return 0U;
  const uint64_t pte = rdTable64(l3Cpu, l3Idx);
  if ((pte & kLpaPteTypePage) != kLpaPteTypePage || (pte & kLpaPtePaMask) == 0ULL) return 0U;
  return mapPhysPageNc(pte & kLpaPtePaMask);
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

uint32_t boRd32(uint32_t boIdx, uint32_t byteOff)
{
  const uint32_t page = byteOff >> 12;
  if (boIdx >= kL3MaxBos || page >= kL3BoPages) return 0U;
  return rdNc32(sBoCpu[boIdx][page] + static_cast<uintptr_t>(byteOff & 0xfffU));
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

// Bounded discovery of L1's AS0 page tables, shared interfaces and MMIO (read-only usage).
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

  const uint32_t glbInVa = sharedRd32(kCsfSharedVaStart + offsetof(CsfGlobalControlIface, input_va));
  if (!sharedRangeValid(glbInVa, 0x10U)) return -1303;

  // Derive AS id used by L2's group 0 from its CSG input->config (default 1 if unreadable).
  const uint32_t groupStride = sharedRd32(kCsfSharedVaStart + offsetof(CsfGlobalControlIface, group_stride));
  if (groupStride >= 0x40U && groupStride <= 0x1000U) {
    const uint32_t csgCtlVa = kCsfSharedVaStart + kCsfGroupControlOffset;
    if (sharedRangeValid(csgCtlVa, sizeof(CsfCsgControlIface))) {
      const uint32_t csgInVa = sharedRd32(csgCtlVa + offsetof(CsfCsgControlIface, input_va));
      if (sharedRangeValid(csgInVa, offsetof(L2CsgInputIface, config) + 4U)) {
        const uint32_t asCfg = sharedRd32(csgInVa + offsetof(L2CsgInputIface, config));
        if (asCfg != 0U && asCfg < 32U) sAsId = asCfg;
      }
    }
  }
  return 0;
}

uint32_t cookieFor(uint32_t i, uint64_t gpuVa)
{
  uint32_t c = 0x5a000000U ^ ((i + 1U) * 0x01010101U) ^ (static_cast<uint32_t>(gpuVa) & 0xffffU);
  if (c == 0U || c == kL2TargetMagic0) c ^= 0x00200000U;
  return c;
}

// Bounded wait (max 10 s, 10 ms steps) for L2 to have finished with result==300.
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

  // Stage A: allocate batch of 64 KiB BOs via L2Fix UAPI.
  opd_mali_l3_stage = kL3StageBoAlloc;
  bool allocBad = false;
  for (uint32_t i = 0; i < kL3MaxBos; ++i) {
    uint32_t handle = 0U;
    uint64_t gpuVa = 0ULL;
    const int32_t arc = opd_mali_bo_alloc_map(kL3BoSize, 0U, &handle, &gpuVa);
    if (arc != 0) {
      opd_mali_l3_detail = static_cast<uint32_t>(arc);
      break;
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

  uint64_t ringIns0 = 0ULL, ringExt0 = 0ULL;
  opd_mali_ring_counters(&ringIns0, &ringExt0);

  // Stage C: 256 sequential sustained submissions via L2Fix's opd_mali_submit_test (WP58 exact API).
  // L2Fix pre-clears target via NC to (~magic0, ~magic1) before every submit, so 300 proves fresh GPU write.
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
      if (sret == -923) {
        opd_mali_l3_detail = opd_mali_l2_cs_fault;
        csFaultAbort = true;
        break;
      }
    }
  }
  opd_mali_l3_ok     = stressOk;
  opd_mali_l3_fail   = stressFail;
  opd_mali_l3_min_us = (samples > 0U) ? minUs : 0U;
  opd_mali_l3_max_us = maxUs;
  opd_mali_l3_avg_us = (samples > 0U) ? static_cast<uint32_t>(sumUs / static_cast<uint64_t>(samples)) : 0U;

  if (csFaultAbort) {
    opd_mali_l2_terminate_group();
    opd_mali_l3_fault  = (opd_mali_l2_cs_fault != 0U) ? opd_mali_l2_cs_fault : 1U;
    opd_mali_l3_result = static_cast<uint32_t>(-923);
    opd_mali_l3_stage  = kL3StageDone;
    opd_mali_l3_done   = 1U;
    return -923;
  }

  // CSG terminate -> restart cycle check (directly exercises WP58's restart-after-run_test scenario).
  opd_mali_l2_terminate_group();
  uint32_t restartOk = 0U;
  for (uint32_t r = 0; r < 2U; ++r) {
    const uint32_t rc0 = 0x77000000U | (r + 1U);
    const uint32_t rc1 = 0x88000000U | (r + 1U);
    if (opd_mali_submit_both(kL2DefaultTargetHandle, rc0, rc1, 500U) == 300) restartOk++;
  }

  // Stage B: per-BO cookie streams via L2Fix opd_mali_submit_both (no direct ring writes in L3).
  opd_mali_l3_stage = kL3StageIso;
  uint32_t customBad = 0U;
  for (uint32_t i = 0; i < opd_mali_l3_bo_cnt; ++i) {
    const uint32_t c = cookieFor(i, sBoGpuVa[i]);
    const int32_t src = opd_mali_submit_both(sBoHandles[i], c, ~c, 500U);
    if (src != 300) {
      customBad = (src < 0) ? static_cast<uint32_t>(-src) : 200U;
      opd_mali_l3_detail = static_cast<uint32_t>(src);
      if (src == -923) opd_mali_l2_terminate_group();
      break;
    }
  }

  // Cross-BO full verification: EVERY 32-bit word of EVERY 64 KiB BO checked via NC CPU aliases.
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
  uint32_t faultWord = asGrpFault | mmuRaw | as0Fault;
  if (faultWord == 0U) faultWord = opd_mali_l2_cs_fault;
  opd_mali_l3_fault = faultWord;

  uint64_t ringIns1 = 0ULL, ringExt1 = 0ULL;
  opd_mali_ring_counters(&ringIns1, &ringExt1);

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
  } else if (restartOk != 2U) {
    finalRc = -1331;
    opd_mali_l3_detail = restartOk;
  } else if (stressOk != kL3StressCount || stressFail != 0U) {
    finalRc = 200; // BO isolation OK, but sustained 256/256 was NOT reached
  }

  opd_mali_l3_result = static_cast<uint32_t>(finalRc);
  opd_mali_l3_stage  = kL3StageDone;
  printf("OpdMaliL3: done res=%d bo=%u iso=%u ok=%u fail=%u rst=%u us(min/avg/max)=%u/%u/%u ring=%llu->%llu ext=%llu flt=0x%x\n",
         finalRc, opd_mali_l3_bo_cnt, opd_mali_l3_iso_ok, opd_mali_l3_ok, opd_mali_l3_fail, restartOk,
         opd_mali_l3_min_us, opd_mali_l3_avg_us, opd_mali_l3_max_us,
         static_cast<unsigned long long>(ringIns0), static_cast<unsigned long long>(ringIns1),
         static_cast<unsigned long long>(ringExt1), opd_mali_l3_fault);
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
