// SPDX-License-Identifier: MIT
// OpdMaliL2.cpp — L2 CSF CSG ring buffer + BO/LPAE mapping + first CS command stream test.
//
// Design summary (all offsets verified locally):
//   - L1 (OpdMaliCore.cpp) keeps its arena / page-table pointers in member fields of a private
//     anonymous-namespace singleton (gCoreInstance, symbol local 'b' in nm). Only the diag
//     globals and entry points are exported from libOpdMali.a.
//   - Therefore L2 does NOT touch L1 private symbols. Instead it:
//       1) Maps its own non-cached GPU MMIO window (0x13000000, 0x180000 B -> covers AS regs
//          and CSF doorbells 0..15).
//       2) Reads AS0_TRANSTAB from MMIO to find L1's live L0 root and walks L0[0]->L1[0]->L2
//          through 32-bit non-cached physical aliases to locate the shared interface pages
//          (0x04000000..0x0400ffff) and map them non-cached for CPU access (PoC coherent,
//          no cache maintenance needed on interface words).
//       3) Allocates BOs with IOBufferMemoryDescriptor (<4 GiB physical, prepare(),
//          getPhysicalSegment) and maps their 4K physical pages into L1's PREALLOCATED L3
//          pages for l2Idx in [l2BaseIdx, l2BaseIdx+8) (default 0x05000000..0x06000000).
//          Only L3 slots currently equal to 0 are filled (never overwrites any L1 mapping).
//          Because the leaf PTEs live in L1's shared LPAE tree, the BOs are simultaneously
//          mapped in AS0 (MCU VM — needed by MCU for qin/qout/suspend_buf) and AS1 (group AS).
//       4) Programs and enables AS1 (default asSlot=1; AS0 MCU-only AS is never reprogrammed
//          for TRANSTAB, only an AS_COMMAND_UPDATE TLB/PT refresh is issued on AS0).
//       5) Runs global config + CSG0 START/ENDPOINT_CONFIG + CS slot START and submits the
//          MT6897-proven 5-instruction CS command stream (MOVE48/MOVE32/STORE_MULTIPLE/WAIT)
//          that writes 0xc0ffee01, 0x600dcafe to our target BO. Verifies by CPU readback.
//       6) Terminates CSG0 afterwards so slot 0 is freed, and retains all BOs/mappings forever.

#include "OpdMaliL2.h"

#include <string.h>

#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

// L1 diagnostic exports (OpdMaliCore.h:71,75; symbols verified in libOpdMali.a via llvm-nm).
extern "C" {
extern volatile int32_t  opd_mali_diag_result;
extern volatile uint32_t opd_mali_diag_ping_ok;
}

// printf prototype without private kern/misc_protos.h (same approach as OpdMaliCore.cpp:17).
extern "C" int printf(const char *format, ...) __attribute__((format(printf, 1, 2)));

using namespace OpdMali;

namespace {

constexpr uint32_t kCacheLineBytes = 64U;
constexpr uint64_t kPhysBelow4GbMask = 0x00000000FFFFFFFFULL;

// Own GPU MMIO mapping size: covers CSF doorbells 0..15 (CSF_DOORBELL(15) = 0x170000).
constexpr uint32_t kL2GpuMmioMapSize = 0x180000U;
constexpr uint32_t kL2DoorbellMaxIdx = 15U;
constexpr uint32_t kCsfDoorbellReg(uint32_t id) { return 0x80000U + id * 0x10000U; }

// MMU AS register base (panthor_mmu_regs.h:13-18: MMU_AS_BASE=0x2400, shift=6 -> stride 0x40).
constexpr uint32_t kMmuAsRegBase     = 0x2400U;
constexpr uint32_t kMmuAsStride      = 0x40U;
constexpr uint32_t kAsRegTransTab    = 0x00U;
constexpr uint32_t kAsRegMemAttr     = 0x08U;
constexpr uint32_t kAsRegCommand     = 0x18U;
constexpr uint32_t kAsRegFaultStatus = 0x1cU;
constexpr uint32_t kAsRegStatus      = 0x28U;
constexpr uint32_t kAsRegTransCfg    = 0x30U;

// Shared interface window limits: L1 mapped 48 KiB at 0x04000000; map first 64 KiB (16 pages).
constexpr uint32_t kSharedScanPages  = 16U;
constexpr uint32_t kSharedMapSpan    = (kSharedScanPages * kCsfGpuPageSize);

// L3 window: 8 consecutive L2 indices (each covers 2 MiB) = 16 MiB of GPU VA space.
constexpr uint32_t kL3WindowL2Count  = 8U;
constexpr uint32_t kL3WindowBytes   = (kL3WindowL2Count * 0x200000U); // 16 MiB
constexpr uint32_t kMaxBos          = 32U;
constexpr uint32_t kMaxHeldMaps     = 96U;

inline void dsbSy()  { __asm__ volatile("dsb sy" ::: "memory"); }
inline void dsbSt()  { __asm__ volatile("dsb st" ::: "memory"); }
inline void dsbLd()  { __asm__ volatile("dsb ld" ::: "memory"); }

uint32_t gpuRd32(uintptr_t base, uint32_t reg)
{
  dsbLd();
  return *reinterpret_cast<volatile uint32_t *>(base + static_cast<uintptr_t>(reg));
}

void gpuWr32(uintptr_t base, uint32_t reg, uint32_t val)
{
  *reinterpret_cast<volatile uint32_t *>(base + static_cast<uintptr_t>(reg)) = val;
  dsbSy(); // L2Fix: full system barrier (redwood mg_wr uses dsb sy; ensures doorbell visible before return)
}

void gpuWr64(uintptr_t base, uint32_t regLo, uint64_t val)
{
  gpuWr32(base, regLo, static_cast<uint32_t>(val & 0xFFFFFFFFULL));
  gpuWr32(base, regLo + 4U, static_cast<uint32_t>((val >> 32) & 0xFFFFFFFFULL));
}

void cleanDcacheToPoC(const void *addr, uint32_t size)
{
  const uintptr_t start = reinterpret_cast<uintptr_t>(addr) & ~static_cast<uintptr_t>(kCacheLineBytes - 1U);
  const uintptr_t end   = reinterpret_cast<uintptr_t>(addr) + static_cast<uintptr_t>(size);
  for (uintptr_t p = start; p < end; p += kCacheLineBytes) {
    __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
  }
  dsbSy();
  __asm__ volatile("isb" ::: "memory");
}

void cleanInvDcacheToPoC(const void *addr, uint32_t size)
{
  const uintptr_t start = reinterpret_cast<uintptr_t>(addr) & ~static_cast<uintptr_t>(kCacheLineBytes - 1U);
  const uintptr_t end   = reinterpret_cast<uintptr_t>(addr) + static_cast<uintptr_t>(size);
  for (uintptr_t p = start; p < end; p += kCacheLineBytes) {
    __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
  }
  dsbSy();
  __asm__ volatile("isb" ::: "memory");
}

uint32_t popcount32(uint32_t v)
{
  uint32_t n = 0;
  while (v != 0U) {
    n += (v & 1U);
    v >>= 1;
  }
  return n;
}

// Plain POD structs (constant-initialized in __bss — no __mod_init_func emitted).
struct PhysAlias {
  IOMemoryDescriptor *desc;
  IOMemoryMap        *map;
};

struct L2Bo {
  IOBufferMemoryDescriptor *desc;
  uint8_t  *cpuVa;
  uint64_t  size;          // mapped byte size (multiple of 4 KiB)
  uint32_t  gpuVa;         // base GPU VA (4 KiB aligned)
  uint32_t  pageCount;
  uint32_t  slot;          // slot index in sBos
  uint32_t  flags;         // reserved
  uintptr_t ncCpu;         // L2Fix: non-cached CPU alias of first 4K page (lazy mapped for targets)
  bool      inUse;
  bool      mapped;
  bool      handleValid;
};

struct L2Options {
  uint32_t csgSlot;
  uint32_t csSlot;
  uint32_t asSlot;
  uint32_t gpuVaBase;      // 2 MiB aligned in [0x04000000, 0x07000000)
};

L2Options sOpt = { 0U, 0U, 1U, 0x05000000U };
bool      sOptionsLocked = false;

uintptr_t sGpuVaBaseAddr = 0; // CPU VA of GPU MMIO mapping (map & desc intentionally never released)

PhysAlias sHeldAliases[kMaxHeldMaps];
uint32_t  sHeldAliasCount = 0;

uintptr_t sSharedPageCpu[kSharedScanPages]; // NC CPU alias per 4K shared GPU VA page (0 if unmapped)
uint32_t  sSharedPageMapped[kSharedScanPages];

uintptr_t sL2TableCpu  = 0; // NC CPU alias of L1's L2 page table page
uint64_t  sAs0TtbrPa   = 0;
uint32_t  sL2FirstIdx  = 40U;
uintptr_t sL3TableCpu[kL3WindowL2Count]; // NC CPU aliases of L1's L3 table pages

uint32_t sCsgInVa  = 0;
uint32_t sCsgOutVa = 0;
uint32_t sCsInVa   = 0;
uint32_t sCsOutVa  = 0;
uint32_t sGlbInVa  = 0;
uint32_t sGlbOutVa = 0;
uint32_t sSuspendSize = 0;
uint32_t sStreamNum   = 0;
uint32_t sDoorbellId  = 1U;

L2Bo sBos[kMaxBos];
uint32_t sNextBoGpuVa = 0;

bool     sContextReady    = false;
bool     sGlobalCfgDone   = false;
bool     sCsgStarted      = false;
uint64_t sRingInsert      = 0;

// L2Fix: non-cached CPU aliases for ring, qin and qout so host ring/queue accesses never
// touch CPU cache lines (mirrors panthor's DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED kmap).
constexpr uint32_t kL2RingPages = (kL2RingSizeBytes / kCsfGpuPageSize); // 4
uintptr_t sRingNcCpu[kL2RingPages] = { 0U, 0U, 0U, 0U };
uintptr_t sQinNcCpu  = 0;
uintptr_t sQoutNcCpu = 0;

volatile uint32_t sRunClaimed = 0;
volatile uint32_t sCtxLock    = 0;

L2Bo *slotPtr(uint32_t idx)
{
  return (idx < kMaxBos) ? &sBos[idx] : nullptr;
}

bool tryAcquireCtxLock()
{
  return __sync_bool_compare_and_swap(&sCtxLock, 0U, 1U);
}

void releaseCtxLock()
{
  __sync_lock_test_and_set(&sCtxLock, 0U);
  dsbSy();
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

// Offset-based NC accessors (32-bit accesses only on non-cached mappings).
uint32_t ncRd32(uintptr_t base, uint32_t off)
{
  const uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + static_cast<uintptr_t>(off));
  dsbLd();
  return v;
}

void ncWr32(uintptr_t base, uint32_t off, uint32_t v)
{
  *reinterpret_cast<volatile uint32_t *>(base + static_cast<uintptr_t>(off)) = v;
  dsbSy();
}

uint64_t ncRd64(uintptr_t base, uint32_t off)
{
  for (uint32_t t = 0; t < 8U; ++t) {
    const uint32_t lo1 = ncRd32(base, off);
    const uint32_t hi  = ncRd32(base, off + 4U);
    const uint32_t lo2 = ncRd32(base, off);
    if (lo1 == lo2) {
      return (static_cast<uint64_t>(hi) << 32) | static_cast<uint64_t>(lo1);
    }
  }
  const uint32_t hi = ncRd32(base, off + 4U);
  const uint32_t lo = ncRd32(base, off);
  return (static_cast<uint64_t>(hi) << 32) | static_cast<uint64_t>(lo);
}

void ncWr64(uintptr_t base, uint32_t off, uint64_t v)
{
  // High word first, then low word (32-bit stores only; counters start at 0 and stay small).
  *reinterpret_cast<volatile uint32_t *>(base + static_cast<uintptr_t>(off + 4U)) =
      static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFULL);
  dsbSy();
  *reinterpret_cast<volatile uint32_t *>(base + static_cast<uintptr_t>(off)) =
      static_cast<uint32_t>(v & 0xFFFFFFFFULL);
  dsbSy();
}

uint64_t rdTable64(uintptr_t tableCpu, uint32_t idx)
{
  const uintptr_t p = tableCpu + static_cast<uintptr_t>(idx) * 8U;
  const uint32_t lo = rdNc32(p);
  const uint32_t hi = rdNc32(p + 4U);
  return (static_cast<uint64_t>(hi) << 32) | static_cast<uint64_t>(lo);
}

// Write high 32 bits first, low 32 bits (descriptor type bits) last, then full system barrier.
void wrTable64(uintptr_t tableCpu, uint32_t idx, uint64_t v)
{
  const uintptr_t p = tableCpu + static_cast<uintptr_t>(idx) * 8U;
  *reinterpret_cast<volatile uint32_t *>(p + 4U) = static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFULL);
  dsbSt();
  *reinterpret_cast<volatile uint32_t *>(p) = static_cast<uint32_t>(v & 0xFFFFFFFFULL);
  dsbSy();
}

uintptr_t mapPhysPageNc(uint64_t pa)
{
  if (pa == 0ULL || (pa & (kCsfGpuPageSize - 1U)) != 0ULL) return 0;
  if (sHeldAliasCount >= kMaxHeldMaps) return 0;
  IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(pa, kCsfGpuPageSize, kIODirectionInOut);
  if (!desc) return 0;
  IOMemoryMap *map = desc->map(kIOMapAnywhere | kIOMapInhibitCache);
  if (!map) {
    desc->release();
    return 0;
  }
  const uintptr_t cpuVa = static_cast<uintptr_t>(map->getVirtualAddress());
  sHeldAliases[sHeldAliasCount].desc = desc;
  sHeldAliases[sHeldAliasCount].map  = map;
  sHeldAliasCount++;
  return cpuVa;
}

bool sharedRangeValid(uint32_t va, uint32_t bytes)
{
  if (va < kCsfSharedVaStart || bytes == 0U) return false;
  const uint64_t endOff = (static_cast<uint64_t>(va) - static_cast<uint64_t>(kCsfSharedVaStart)) +
                          static_cast<uint64_t>(bytes);
  if (endOff > static_cast<uint64_t>(kSharedMapSpan)) return false;
  const uint32_t firstPage = (va - kCsfSharedVaStart) / kCsfGpuPageSize;
  const uint32_t lastPage  = static_cast<uint32_t>((endOff - 1ULL) / kCsfGpuPageSize);
  for (uint32_t p = firstPage; p <= lastPage; ++p) {
    if (sSharedPageMapped[p] == 0U || sSharedPageCpu[p] == 0U) return false;
  }
  return true;
}

uint32_t sharedRd32(uint32_t va)
{
  const uint32_t off = va - kCsfSharedVaStart;
  const uint32_t idx = off >> 12;
  if (idx >= kSharedScanPages || sSharedPageMapped[idx] == 0U || sSharedPageCpu[idx] == 0U) return 0U;
  return rdNc32(sSharedPageCpu[idx] + static_cast<uintptr_t>(off & 0xfffU));
}

void sharedWr32(uint32_t va, uint32_t val)
{
  const uint32_t off = va - kCsfSharedVaStart;
  const uint32_t idx = off >> 12;
  if (idx >= kSharedScanPages || sSharedPageMapped[idx] == 0U || sSharedPageCpu[idx] == 0U) return;
  wrNc32(sSharedPageCpu[idx] + static_cast<uintptr_t>(off & 0xfffU), val);
}

void sharedWr64(uint32_t va, uint64_t val)
{
  sharedWr32(va, static_cast<uint32_t>(val & 0xFFFFFFFFULL));
  sharedWr32(va + 4U, static_cast<uint32_t>((val >> 32) & 0xFFFFFFFFULL));
}

// Toggle bits in mask so req bits match (out ^ mask), preserving other req bits.
uint32_t toggleMasked(uint32_t curReq, uint32_t outVal, uint32_t mask)
{
  return (curReq & ~mask) | ((outVal ^ mask) & mask);
}

uint32_t updateMasked(uint32_t curReq, uint32_t value, uint32_t mask)
{
  return (curReq & ~mask) | (value & mask);
}

uint32_t fwTimerTicks(uint32_t us)
{
  uint64_t freq = static_cast<uint64_t>(gPEClockFrequencyInfo.timebase_frequency_hz);
  if (freq == 0ULL) freq = 24000000ULL;
  const uint64_t scaled = (static_cast<uint64_t>(us) * freq + (1000000ULL << 10) - 1ULL) /
                          (1000000ULL << 10);
  return static_cast<uint32_t>(scaled & 0x7fffffffULL);
}

// Leaf PTE identical to OpdMaliCore NC non-EX RW leaf (AttrIndx0=NC, SH_OS, AF, AP=01, XN).
uint64_t makeBoLeafPte(uint64_t pa)
{
  return (pa & kLpaPtePaMask) | kLpaPteTypePage | kLpaPteAf |
         kLpaPteApUnpriv | kLpaPteShOs | kLpaPteXn;
}

// Map L1's preallocated L3 table for l2Idx (read-only walk of L1 L2 table via NC alias).
uintptr_t l3TableForL2Idx(uint32_t l2Idx)
{
  if (l2Idx < sL2FirstIdx || l2Idx >= (sL2FirstIdx + kL3WindowL2Count) ||
      l2Idx > kCsfL3LastL2Index || sL2TableCpu == 0U) {
    return 0;
  }
  const uint32_t slot = l2Idx - sL2FirstIdx;
  if (sL3TableCpu[slot] != 0U) return sL3TableCpu[slot];

  const uint64_t l2e = rdTable64(sL2TableCpu, l2Idx);
  const uint64_t l3Pa = l2e & kLpaPtePaMask;
  if ((l2e & kLpaPteTypeTable) != kLpaPteTypeTable || l3Pa == 0ULL) {
    return 0;
  }
  const uintptr_t l3Cpu = mapPhysPageNc(l3Pa);
  if (l3Cpu == 0U) return 0;
  sL3TableCpu[slot] = l3Cpu;
  return l3Cpu;
}

// Map a non-cached CPU alias of the 4 KiB physical page backing gpuVa (must be in our L2 window).
uintptr_t mapGpuVaPageNc(uint32_t gpuVa)
{
  const uint32_t l2Idx = (gpuVa >> 21) & 0x1ffU;
  const uintptr_t l3Cpu = l3TableForL2Idx(l2Idx);
  if (l3Cpu == 0U) return 0U;
  const uint64_t pte = rdTable64(l3Cpu, (gpuVa >> 12) & 0x1ffU);
  if ((pte & kLpaPteTypePage) != kLpaPteTypePage || (pte & kLpaPtePaMask) == 0ULL) return 0U;
  return mapPhysPageNc(pte & kLpaPtePaMask);
}

L2Bo *allocMappedBo(uint64_t byteSize, uint32_t slotIdx, uint32_t *outErr)
{
  *outErr = 0;
  if (slotIdx >= kMaxBos) { *outErr = 904; return nullptr; }
  if (byteSize == 0ULL || (byteSize & (kCsfGpuPageSize - 1U)) != 0ULL) {
    *outErr = 904;
    return nullptr;
  }

  L2Bo *bo = slotPtr(slotIdx);
  if (!bo || bo->inUse) { *outErr = 904; return nullptr; }

  const uint64_t baseVa = static_cast<uint64_t>(sNextBoGpuVa);
  const uint64_t endVa  = baseVa + byteSize;
  if (endVa > static_cast<uint64_t>(sOpt.gpuVaBase) + static_cast<uint64_t>(kL3WindowBytes) ||
      endVa > static_cast<uint64_t>(kCsfSharedVaEnd)) {
    *outErr = 905; // window overflow
    return nullptr;
  }

  const IOOptionBits boOpts = static_cast<IOOptionBits>(
      static_cast<uint32_t>(kIOMemoryKernelUserShared) | static_cast<uint32_t>(kIODirectionInOut));
  auto boOsPtr = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
      kernel_task, boOpts, static_cast<mach_vm_size_t>(byteSize), kPhysBelow4GbMask);
  IOBufferMemoryDescriptor *desc = boOsPtr;
  if (!desc) { *outErr = 904; return nullptr; }
  if (desc->prepare() != KERN_SUCCESS) {
    desc->release();
    *outErr = 904;
    return nullptr;
  }
  uint8_t *cpuVa = static_cast<uint8_t *>(desc->getBytesNoCopy());
  if (!cpuVa) { *outErr = 904; return nullptr; }
  memset(cpuVa, 0, static_cast<size_t>(byteSize));

  const uint32_t pageCount = static_cast<uint32_t>(byteSize / kCsfGpuPageSize);
  for (uint32_t p = 0; p < pageCount; ++p) {
    IOByteCount segLen = 0;
    const addr64_t segPa = desc->getPhysicalSegment(
        static_cast<IOByteCount>(p) * kCsfGpuPageSize, &segLen, kIOMemoryMapperNone);
    const uint64_t pa = static_cast<uint64_t>(segPa);
    if (pa == 0ULL || (pa & (kCsfGpuPageSize - 1U)) != 0ULL ||
        segLen < kCsfGpuPageSize || (pa >> 32) != 0ULL) {
      *outErr = 904;
      return nullptr; // desc intentionally retained/pinned on partial mapping failure
    }

    const uint32_t gpuVa = static_cast<uint32_t>(baseVa + static_cast<uint64_t>(p) * kCsfGpuPageSize);
    const uint32_t l2Idx = (gpuVa >> 21) & 0x1ffU;
    const uint32_t l3Idx = (gpuVa >> 12) & 0x1ffU;
    const uintptr_t l3Cpu = l3TableForL2Idx(l2Idx);
    if (l3Cpu == 0U) { *outErr = 905; return nullptr; }
    if (rdTable64(l3Cpu, l3Idx) != 0ULL) {
      // Never overwrite an existing mapping (e.g. firmware section or prior BO).
      *outErr = 905;
      return nullptr;
    }
    wrTable64(l3Cpu, l3Idx, makeBoLeafPte(pa));
  }

  cleanDcacheToPoC(cpuVa, static_cast<uint32_t>(byteSize));

  bo->desc       = desc;
  bo->cpuVa      = cpuVa;
  bo->size       = byteSize;
  bo->gpuVa      = static_cast<uint32_t>(baseVa);
  bo->pageCount  = pageCount;
  bo->slot       = slotIdx;
  bo->flags      = 0U;
  bo->ncCpu      = 0U;
  bo->inUse      = true;
  bo->mapped     = true;
  bo->handleValid = true;

  sNextBoGpuVa = static_cast<uint32_t>(endVa);
  return bo;
}

// Enable an AS slot or refresh an already enabled AS slot with AS_COMMAND_UPDATE.
bool asUpdateAndWait(uintptr_t mmio, uint32_t asSlot, uint64_t ttbr, bool programRegs,
                     uint32_t *outStatus, uint32_t *outFault)
{
  const uint32_t base = kMmuAsRegBase + asSlot * kMmuAsStride;
  if (programRegs) {
    gpuWr64(mmio, base + kAsRegTransTab, ttbr);
    gpuWr64(mmio, base + kAsRegMemAttr, kAs0MemAttr);
    gpuWr64(mmio, base + kAsRegTransCfg, kAs0TransCfg);
    dsbSy();
  }
  bool preReady = false;
  for (uint32_t i = 0; i < 1000U; ++i) { // max 10 ms pre-wait
    if ((gpuRd32(mmio, base + kAsRegStatus) & kAsStatusAsActive) == 0U) {
      preReady = true;
      break;
    }
    IODelay(10);
  }
  if (!preReady) {
    *outStatus = gpuRd32(mmio, base + kAsRegStatus);
    *outFault  = gpuRd32(mmio, base + kAsRegFaultStatus);
    return false;
  }

  gpuWr32(mmio, base + kAsRegCommand, kAsCommandUpdate);
  bool done = false;
  for (uint32_t i = 0; i < 2000U; ++i) { // max 20 ms post-wait
    if ((gpuRd32(mmio, base + kAsRegStatus) & kAsStatusAsActive) == 0U) {
      done = true;
      break;
    }
    IODelay(10);
  }
  *outStatus = gpuRd32(mmio, base + kAsRegStatus);
  *outFault  = gpuRd32(mmio, base + kAsRegFaultStatus);
  return done;
}

bool waitSharedReqAck(uint32_t reqVa, uint32_t ackVa, uint32_t mask, uint32_t timeoutMs, uint32_t *outAck)
{
  const uint32_t iters = (timeoutMs * 1000U) / 50U; // 50 us per iteration
  for (uint32_t i = 0; i < iters; ++i) {
    const uint32_t ack = sharedRd32(ackVa);
    const uint32_t req = sharedRd32(reqVa);
    if (((ack ^ req) & mask) == 0U) {
      *outAck = ack;
      return true;
    }
    IODelay(50);
  }
  const uint32_t ack = sharedRd32(ackVa);
  *outAck = ack;
  return (((ack ^ sharedRd32(reqVa)) & mask) == 0U);
}

bool ringGlobalCsgDoorbells(uint32_t csgMask)
{
  const uint32_t curDbReq = sharedRd32(sGlbInVa + kL2GlbInDoorbellReq);
  const uint32_t dbAck    = sharedRd32(sGlbOutVa + kL2GlbOutDoorbellAck);
  sharedWr32(sGlbInVa + kL2GlbInDoorbellReq, toggleMasked(curDbReq, dbAck, csgMask));
  gpuWr32(sGpuVaBaseAddr, kCsfDoorbellReg(0), 1U);
  return true;
}

int runGlobalConfigOnce(uintptr_t mmio)
{
  if (sGlobalCfgDone) return 0;

  const uint32_t shaderPresent = gpuRd32(mmio, kGpuShaderPresentLo);
  const uint32_t cfgMask = kL2GlbCfgAllocEn | kL2GlbCfgPoweroffTimer | kL2GlbCfgProgressTimer;

  sharedWr64(sGlbInVa + kL2GlbInCoreEnMask, static_cast<uint64_t>(shaderPresent));
  sharedWr32(sGlbInVa + kL2GlbInPoweroffTimer, fwTimerTicks(10000U));
  sharedWr32(sGlbInVa + kL2GlbInProgressTimer,
             static_cast<uint32_t>((5ULL * 500ULL * 1024ULL * 1024ULL) >> 10));
  sharedWr32(sGlbInVa + kL2GlbInIdleTimer, fwTimerTicks(800U));

  sharedWr32(sGlbInVa + kL2GlbInAckIrqMask,
             cfgMask | kGlbPing | kL2GlbIdleEn | (1U << 26)); // + GLB_IDLE (bit26) like redwood

  const uint32_t curReq = sharedRd32(sGlbInVa + kL2GlbInReq);
  const uint32_t req = (curReq | kL2GlbIdleEn | kL2GlbCounterEn);
  sharedWr32(sGlbInVa + kL2GlbInReq, req);
  // Now toggle cfgMask relative to output ack.
  const uint32_t ack0 = sharedRd32(sGlbOutVa + kL2GlbOutAck);
  sharedWr32(sGlbInVa + kL2GlbInReq, toggleMasked(sharedRd32(sGlbInVa + kL2GlbInReq), ack0, cfgMask));
  gpuWr32(mmio, kCsfDoorbellReg(0), 1U);

  uint32_t ack = ack0;
  const bool ok = waitSharedReqAck(sGlbInVa + kL2GlbInReq, sGlbOutVa + kL2GlbOutAck, cfgMask, 100U, &ack);
  sGlobalCfgDone = true; // attempted once; non-fatal on timeout (redwood order preserved)
  printf("OpdMaliL2: global config core_en=0x%x cfgMask=0x%x ackOk=%d ack=0x%x halt=0x%x\n",
         shaderPresent, cfgMask, ok ? 1 : 0, ack, sharedRd32(sGlbOutVa + kL2GlbOutHaltStatus));
  return ok ? 0 : -1; // caller logs and continues to CSG start
}

int ensureContextReady()
{
  if (sContextReady) return 0;

  if (opd_mali_diag_ping_ok != 1U && opd_mali_diag_result != 300) {
    printf("OpdMaliL2: L1 precondition not met (ping_ok=%u diag_result=%d) — refusing MMIO access\n",
           opd_mali_diag_ping_ok, static_cast<int>(opd_mali_diag_result));
    return -900;
  }

  opd_mali_l2_stage = kL2StageMmioMapped;
  if (sGpuVaBaseAddr == 0U) {
    IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(
        kGpuMmioPhys, kL2GpuMmioMapSize, kIODirectionInOut);
    if (!desc) return -901;
    IOMemoryMap *map = desc->map(kIOMapAnywhere | kIOMapInhibitCache);
    if (!map) {
      desc->release();
      return -901;
    }
    sGpuVaBaseAddr = static_cast<uintptr_t>(map->getVirtualAddress());
  }
  const uintptr_t mmio = sGpuVaBaseAddr;

  // Discover configured CSG/CS slot count limits from live AS0 page tables.
  opd_mali_l2_stage = kL2StageSharedMap;
  const uint64_t as0Lo = static_cast<uint64_t>(gpuRd32(mmio, kAs0TransTabLo));
  const uint64_t as0Hi = static_cast<uint64_t>(gpuRd32(mmio, kAs0TransTabLo + 4U));
  const uint64_t ttbr = ((as0Hi << 32) | as0Lo) & kLpaPtePaMask;
  if (ttbr == 0ULL) { opd_mali_l2_detail = 0U; return -902; }
  sAs0TtbrPa = ttbr;

  const uintptr_t l0Cpu = mapPhysPageNc(ttbr);
  if (l0Cpu == 0U) return -902;
  const uint64_t l0e = rdTable64(l0Cpu, 0U);
  if ((l0e & kLpaPteTypeTable) != kLpaPteTypeTable) { opd_mali_l2_detail = static_cast<uint32_t>(l0e); return -902; }

  const uintptr_t l1Cpu = mapPhysPageNc(l0e & kLpaPtePaMask);
  if (l1Cpu == 0U) return -902;
  const uint64_t l1e = rdTable64(l1Cpu, 0U);
  if ((l1e & kLpaPteTypeTable) != kLpaPteTypeTable) { opd_mali_l2_detail = static_cast<uint32_t>(l1e); return -902; }

  const uintptr_t l2Cpu = mapPhysPageNc(l1e & kLpaPtePaMask);
  if (l2Cpu == 0U) return -902;
  sL2TableCpu = l2Cpu;

  // Map shared interface section pages (GPU VA 0x04000000..) from L1's AS0 page tables.
  const uint32_t sharedL2Idx = (kCsfSharedVaStart >> 21) & 0x1ffU;
  const uint64_t l2eShared = rdTable64(l2Cpu, sharedL2Idx);
  if ((l2eShared & kLpaPteTypeTable) != kLpaPteTypeTable) {
    opd_mali_l2_detail = static_cast<uint32_t>(l2eShared);
    return -902;
  }
  const uintptr_t sharedL3Cpu = mapPhysPageNc(l2eShared & kLpaPtePaMask);
  if (sharedL3Cpu == 0U) return -902;

  uint32_t mappedPages = 0;
  for (uint32_t p = 0; p < kSharedScanPages; ++p) {
    const uint32_t gpuVa = kCsfSharedVaStart + p * kCsfGpuPageSize;
    const uint64_t pte = rdTable64(sharedL3Cpu, (gpuVa >> 12) & 0x1ffU);
    if ((pte & kLpaPteTypePage) != kLpaPteTypePage || (pte & kLpaPtePaMask) == 0ULL) {
      sSharedPageCpu[p] = 0U;
      sSharedPageMapped[p] = 0U;
      continue;
    }
    const uintptr_t cpuAlias = mapPhysPageNc(pte & kLpaPtePaMask);
    if (cpuAlias != 0U) {
      sSharedPageCpu[p] = cpuAlias;
      sSharedPageMapped[p] = 1U;
      mappedPages++;
    }
  }

  if (mappedPages < 2U || !sharedRangeValid(kCsfSharedVaStart, 0x20U)) {
    opd_mali_l2_detail = mappedPages;
    return -902;
  }

  const uint32_t glbVer = sharedRd32(kCsfSharedVaStart + 0U);
  sGlbInVa  = sharedRd32(kCsfSharedVaStart + offsetof(CsfGlobalControlIface, input_va));
  sGlbOutVa = sharedRd32(kCsfSharedVaStart + offsetof(CsfGlobalControlIface, output_va));
  const uint32_t groupNum    = sharedRd32(kCsfSharedVaStart + offsetof(CsfGlobalControlIface, group_num));
  const uint32_t groupStride = sharedRd32(kCsfSharedVaStart + offsetof(CsfGlobalControlIface, group_stride));

  if (glbVer == 0U || groupNum == 0U || groupNum > 31U || groupStride < 0x40U ||
      sOpt.csgSlot >= groupNum || sOpt.csgSlot >= kL2DoorbellMaxIdx) {
    opd_mali_l2_detail = glbVer != 0U ? groupNum : glbVer;
    return -907;
  }
  if (!sharedRangeValid(sGlbInVa, kL2GlbInIdleTimer + 4U) ||
      !sharedRangeValid(sGlbOutVa, sizeof(CsfGlobalOutputIface))) {
    opd_mali_l2_detail = sGlbInVa;
    return -907;
  }

  const uint32_t csgCtlVa = kCsfSharedVaStart + kCsfGroupControlOffset + sOpt.csgSlot * groupStride;
  if (!sharedRangeValid(csgCtlVa, sizeof(CsfCsgControlIface))) {
    opd_mali_l2_detail = csgCtlVa;
    return -907;
  }
  sCsgInVa      = sharedRd32(csgCtlVa + offsetof(CsfCsgControlIface, input_va));
  sCsgOutVa     = sharedRd32(csgCtlVa + offsetof(CsfCsgControlIface, output_va));
  sSuspendSize  = sharedRd32(csgCtlVa + offsetof(CsfCsgControlIface, suspend_size));
  sStreamNum    = sharedRd32(csgCtlVa + offsetof(CsfCsgControlIface, stream_num));
  const uint32_t streamStride = sharedRd32(csgCtlVa + offsetof(CsfCsgControlIface, stream_stride));

  if (sStreamNum == 0U || sStreamNum > 32U || sOpt.csSlot >= sStreamNum ||
      streamStride < sizeof(CsfCsControlIface) ||
      sSuspendSize == 0U || sSuspendSize > 0x100000U) {
    opd_mali_l2_detail = sSuspendSize;
    return -907;
  }

  const uint32_t csCtlVa = csgCtlVa + kCsfStreamControlOffset + sOpt.csSlot * streamStride;
  if (!sharedRangeValid(csCtlVa, sizeof(CsfCsControlIface))) {
    opd_mali_l2_detail = csCtlVa;
    return -907;
  }
  sCsInVa  = sharedRd32(csCtlVa + offsetof(CsfCsControlIface, input_va));
  sCsOutVa = sharedRd32(csCtlVa + offsetof(CsfCsControlIface, output_va));

  if (!sharedRangeValid(sCsgInVa, sizeof(L2CsgInputIface)) ||
      !sharedRangeValid(sCsgOutVa, sizeof(L2CsgOutputIface)) ||
      !sharedRangeValid(sCsInVa, sizeof(L2CsInputIface)) ||
      !sharedRangeValid(sCsOutVa, sizeof(L2CsOutputIface))) {
    opd_mali_l2_detail = sCsgInVa;
    return -907;
  }

  // Check requested AS slot is present and never reprogram AS0 (MCU's address space).
  const uint32_t asPresent = gpuRd32(mmio, kGpuAsPresent);
  if (sOpt.asSlot == 0U || sOpt.asSlot >= 32U ||
      (asPresent & (1U << sOpt.asSlot)) == 0U) {
    opd_mali_l2_detail = asPresent;
    return -903;
  }
  sDoorbellId = sOpt.csgSlot + 1U; // panthor_sched.c:1027 doorbell_id = csg_id + 1

  // Allocate and L3-map BOs inside our 16 MiB window (both AS0 and AS1 see them).
  opd_mali_l2_stage = kL2StageBoMapped;
  sNextBoGpuVa = sOpt.gpuVaBase;
  sL2FirstIdx  = (sOpt.gpuVaBase >> 21) & 0x1ffU;

  uint32_t boErr = 0;
  const uint32_t suspendRounded = (sSuspendSize + (kCsfGpuPageSize - 1U)) & ~(kCsfGpuPageSize - 1U);

  L2Bo *ring    = allocMappedBo(kL2RingSizeBytes, 0U, &boErr);
  if (!ring) { opd_mali_l2_detail = 0x100U | boErr; return -static_cast<int32_t>(boErr); }
  L2Bo *qIface  = allocMappedBo(0x2000U, 1U, &boErr);
  if (!qIface) { opd_mali_l2_detail = 0x200U | boErr; return -static_cast<int32_t>(boErr); }
  L2Bo *target  = allocMappedBo(0x4000U, 2U, &boErr);
  if (!target) { opd_mali_l2_detail = 0x300U | boErr; return -static_cast<int32_t>(boErr); }
  L2Bo *suspend = allocMappedBo(suspendRounded, 3U, &boErr);
  if (!suspend) { opd_mali_l2_detail = 0x400U | boErr; return -static_cast<int32_t>(boErr); }

  // Zero ring and ringbuf input counters (normal CPU VA + clean to PoC).
  memset(ring->cpuVa, 0, kL2RingSizeBytes);
  memset(qIface->cpuVa, 0, 0x2000U);
  cleanDcacheToPoC(ring->cpuVa, kL2RingSizeBytes);
  cleanDcacheToPoC(qIface->cpuVa, 0x2000U);

  // Refresh AS0 TLB/PT caches so our newly added leaf PTEs are visible in AS0 (MCU VM),
  // then program and enable AS1 with the same TTBR/MEMATTR/TRANSCFG (shares page tree).
  uint32_t asStatus = 0, asFault = 0;
  if (!asUpdateAndWait(mmio, 0U, sAs0TtbrPa, false, &asStatus, &asFault)) {
    opd_mali_l2_detail = asStatus;
    printf("OpdMaliL2: AS0 TLB update timeout status=0x%x fault=0x%x\n", asStatus, asFault);
    return -906;
  }
  if (!asUpdateAndWait(mmio, sOpt.asSlot, sAs0TtbrPa, true, &asStatus, &asFault)) {
    opd_mali_l2_detail = asStatus;
    printf("OpdMaliL2: AS%u enable timeout status=0x%x fault=0x%x\n", sOpt.asSlot, asStatus, asFault);
    return -906;
  }
  printf("OpdMaliL2: AS%u enabled OK TTBR=0x%llx fault=0x%x status=0x%x (shared mappedPages=%u)\n",
         sOpt.asSlot, static_cast<unsigned long long>(sAs0TtbrPa), asFault, asStatus, mappedPages);

  // L2Fix: map non-cached CPU aliases for all ring pages, qin (qIface page 0) and qout (qIface page 1).
  for (uint32_t p = 0; p < kL2RingPages; ++p) {
    sRingNcCpu[p] = mapGpuVaPageNc(ring->gpuVa + p * kCsfGpuPageSize);
    if (sRingNcCpu[p] == 0U) { opd_mali_l2_detail = 0x500U | p; return -902; }
  }
  sQinNcCpu  = mapGpuVaPageNc(qIface->gpuVa);
  sQoutNcCpu = mapGpuVaPageNc(qIface->gpuVa + 0x1000U);
  if (sQinNcCpu == 0U || sQoutNcCpu == 0U) { opd_mali_l2_detail = 0x510U; return -902; }
  // Keep qin->extract aligned with hardware output extract from the very beginning.
  const uint64_t initOutExtract = ncRd64(sQoutNcCpu, 0U);
  ncWr64(sQinNcCpu, 8U, initOutExtract);
  const uint64_t initInInsert = ncRd64(sQinNcCpu, 0U);
  sRingInsert = (initInInsert >= initOutExtract) ? initInInsert : initOutExtract;
  ncWr64(sQinNcCpu, 0U, sRingInsert);

  sContextReady = true;
  opd_mali_l2_stage  = kL2StageAs1Enabled;
  opd_mali_l2_result = 100U; // context + LPAE AS1 + BO mapped OK
  return 0;
}

int ensureCsgStarted()
{
  if (sCsgStarted) return 0;
  if (!sContextReady) return -902;

  const uintptr_t mmio = sGpuVaBaseAddr;
  opd_mali_l2_stage = kL2StageGlbConfig;
  const int glbRc = runGlobalConfigOnce(mmio);
  if (glbRc != 0) {
    printf("OpdMaliL2: WARN global timer config ack timeout — continuing to CSG start attempt\n");
  }

  // Check group slot is idle/terminated before binding.
  const uint32_t csgAck0 = sharedRd32(sCsgOutVa + 0U);
  if ((csgAck0 & kL2CsgStateMask) != kL2CsgStateTerminate) {
    printf("OpdMaliL2: CSG%u slot not idle initially (ack=0x%x) — refusing to hijack\n", sOpt.csgSlot, csgAck0);
    opd_mali_l2_detail = csgAck0;
    return -907;
  }

  L2Bo *ring   = slotPtr(0U);
  L2Bo *qIface = slotPtr(1U);
  L2Bo *suspend = slotPtr(3U);
  if (!ring || !qIface || !suspend) return -904;

  const uint32_t ringGpuVa  = ring->gpuVa;
  const uint32_t qinGpuVa   = qIface->gpuVa;
  const uint32_t qoutGpuVa  = qIface->gpuVa + 0x1000U;

  // CS slot programming as panthor_sched.c:1185-1211 (cs_slot_prog_locked) and redwood:606-613.
  const uint32_t doorbellCfg = ((sDoorbellId & 0xffU) << 8) | 0U; // CS_CONFIG_DOORBELL(id), priority 0
  sharedWr64(sCsInVa + offsetof(L2CsInputIface, ringbuf_base), static_cast<uint64_t>(ringGpuVa));
  sharedWr32(sCsInVa + offsetof(L2CsInputIface, ringbuf_size), kL2RingSizeBytes);
  sharedWr64(sCsInVa + offsetof(L2CsInputIface, heap_start), 0ULL);
  sharedWr64(sCsInVa + offsetof(L2CsInputIface, heap_end), 0ULL);
  sharedWr64(sCsInVa + offsetof(L2CsInputIface, ringbuf_input), static_cast<uint64_t>(qinGpuVa));
  sharedWr64(sCsInVa + offsetof(L2CsInputIface, ringbuf_output), static_cast<uint64_t>(qoutGpuVa));
  sharedWr32(sCsInVa + offsetof(L2CsInputIface, config), doorbellCfg);
  sharedWr32(sCsInVa + offsetof(L2CsInputIface, ack_irq_mask), 0xFFFFFFFFU);
  // L2Fix: panthor cs_slot_prog_locked (panthor_sched.c:1193) syncs input->extract = output->extract
  // and NEVER resets insert/extract on CSG/CS slot re-START (monotonic 64-bit byte counters).
  if (sQinNcCpu == 0U || sQoutNcCpu == 0U) return -902;
  const uint64_t startOutExtract = ncRd64(sQoutNcCpu, 0U);
  uint64_t startInInsert = ncRd64(sQinNcCpu, 0U);
  if (startInInsert < startOutExtract) {
    startInInsert = startOutExtract;
    ncWr64(sQinNcCpu, 0U, startInInsert);
  }
  ncWr64(sQinNcCpu, 8U, startOutExtract);
  sRingInsert = startInInsert;
  const uint32_t csReqMask = kL2CsIdleSyncWait | kL2CsIdleEmpty | kL2CsStateMask;
  sharedWr32(sCsInVa + offsetof(L2CsInputIface, req),
             updateMasked(sharedRd32(sCsInVa + offsetof(L2CsInputIface, req)),
                          kL2CsIdleSyncWait | kL2CsIdleEmpty | kL2CsStateStart, csReqMask));

  // CSG programming as panthor_sched.c:1415-1471 (csg_slot_prog_locked) and redwood:616-625.
  const uint32_t shaderPresent = gpuRd32(mmio, kGpuShaderPresentLo);
  const uint32_t cores = popcount32(shaderPresent);
  sharedWr64(sCsgInVa + offsetof(L2CsgInputIface, allow_compute), static_cast<uint64_t>(shaderPresent));
  sharedWr64(sCsgInVa + offsetof(L2CsgInputIface, allow_fragment), static_cast<uint64_t>(shaderPresent));
  sharedWr32(sCsgInVa + offsetof(L2CsgInputIface, allow_other), 1U); // tiler allow bit0 (redwood)
  const uint32_t epReq = cores | (cores << 8) | (1U << 16) | (0xFU << 28);
  if (sharedRd32(kCsfSharedVaStart + offsetof(CsfGlobalControlIface, version)) >= 0x04000000U) {
    sharedWr64(sCsgInVa + offsetof(L2CsgInputIface, endpoint_req2), static_cast<uint64_t>(epReq));
  } else {
    sharedWr32(sCsgInVa + offsetof(L2CsgInputIface, endpoint_req), epReq);
  }
  sharedWr64(sCsgInVa + offsetof(L2CsgInputIface, suspend_buf), static_cast<uint64_t>(suspend->gpuVa));
  sharedWr64(sCsgInVa + offsetof(L2CsgInputIface, protm_suspend_buf), 0ULL);
  sharedWr32(sCsgInVa + offsetof(L2CsgInputIface, config), sOpt.asSlot); // group runs in asSlot AS
  sharedWr32(sCsgInVa + offsetof(L2CsgInputIface, iter_trace_config), 0U);
  sharedWr32(sCsgInVa + offsetof(L2CsgInputIface, ack_irq_mask), 0xFFFFFFFFU);

  // Queue doorbell toggle on CSG input->doorbell_req vs CSG output->doorbell_ack (queue bit csSlot).
  const uint32_t queueMask = (1U << sOpt.csSlot);
  const uint32_t curCsgDbReq = sharedRd32(sCsgInVa + offsetof(L2CsgInputIface, doorbell_req));
  const uint32_t csgDbAck    = sharedRd32(sCsgOutVa + offsetof(L2CsgOutputIface, doorbell_ack));
  sharedWr32(sCsgInVa + offsetof(L2CsgInputIface, doorbell_req),
             toggleMasked(curCsgDbReq, csgDbAck, queueMask));

  // CSG req: state = START(1), toggle CSG_ENDPOINT_CONFIG relative to output->ack.
  uint32_t csgReq = sharedRd32(sCsgInVa + offsetof(L2CsgInputIface, req));
  csgReq = updateMasked(csgReq, kL2CsgStateStart, kL2CsgStateMask);
  const uint32_t csgOutAckForToggle = sharedRd32(sCsgOutVa + offsetof(L2CsgOutputIface, ack));
  csgReq = (csgReq & ~kL2CsgEndpointConfig) |
           ((csgOutAckForToggle ^ kL2CsgEndpointConfig) & kL2CsgEndpointConfig);
  sharedWr32(sCsgInVa + offsetof(L2CsgInputIface, req), csgReq);

  // Ring CSG doorbells: toggle global doorbell_req bit (1 << csgSlot), then MMIO doorbell 0.
  ringGlobalCsgDoorbells(1U << sOpt.csgSlot);

  uint32_t csgAck = csgOutAckForToggle;
  const uint32_t reqMask = kL2CsgStateMask | kL2CsgEndpointConfig;
  const bool ok = waitSharedReqAck(sCsgInVa + offsetof(L2CsgInputIface, req),
                                   sCsgOutVa + offsetof(L2CsgOutputIface, ack),
                                   reqMask, 100U, &csgAck);
  opd_mali_l2_csg_ack = csgAck;
  if (!ok) {
    opd_mali_l2_result = static_cast<uint32_t>(-922);
    opd_mali_l2_detail = csgAck;
    printf("OpdMaliL2: CSG%u START timeout req=0x%x ack=0x%x doorbell_ack=0x%x cs_irq=0x%x AS0flt=0x%x AS1flt=0x%x MMU_RAW=0x%x\n",
           sOpt.csgSlot, sharedRd32(sCsgInVa), csgAck,
           sharedRd32(sCsgOutVa + 8U), sharedRd32(sCsgOutVa + 12U),
           gpuRd32(mmio, kAs0FaultStatus),
           gpuRd32(mmio, kMmuAsRegBase + sOpt.asSlot * kMmuAsStride + kAsRegFaultStatus),
           gpuRd32(mmio, kMmuIntRawStat));
    return -922;
  }

  sCsgStarted = true;
  // L2Fix: never reset sRingInsert to 0 on restart — hardware qout->extract persists across CSG
  // terminate/start, and resetting insert backwards makes insert == extract (ring looks empty).
  sRingInsert = ncRd64(sQinNcCpu, 0U);
  opd_mali_l2_stage  = kL2StageCsgStarted;
  opd_mali_l2_result = 200U; // CSG started/acked, ring mapped, submit pending
  printf("OpdMaliL2: CSG%u START + ENDPOINT_CONFIG acked (req=0x%x ack=0x%x status_state=0x%x)\n",
         sOpt.csgSlot, sharedRd32(sCsgInVa + offsetof(L2CsgInputIface, req)), csgAck,
         sharedRd32(sCsgOutVa + offsetof(L2CsgOutputIface, status_state)));
  return 0;
}

void terminateGroupBounded()
{
  if (!sCsgStarted) return;

  // CSG_STATE_TERMINATE (0) in CSG req state bits (redwood_mtkgpu.c:651 exact sequence).
  const uint32_t curReq = sharedRd32(sCsgInVa + offsetof(L2CsgInputIface, req));
  const uint32_t termReq = updateMasked(curReq, kL2CsgStateTerminate, kL2CsgStateMask);
  sharedWr32(sCsgInVa + offsetof(L2CsgInputIface, req), termReq);
  ringGlobalCsgDoorbells(1U << sOpt.csgSlot);

  uint32_t ack = 0;
  const bool ok = waitSharedReqAck(sCsgInVa + offsetof(L2CsgInputIface, req),
                                   sCsgOutVa + offsetof(L2CsgOutputIface, ack),
                                   kL2CsgStateMask, 100U, &ack);
  opd_mali_l2_csg_ack = ack;
  sCsgStarted = false; // group slot terminated; a later UAPI submit will START it fresh
  printf("OpdMaliL2: CSG%u terminate ok=%d req=0x%x ack=0x%x\n",
         sOpt.csgSlot, ok ? 1 : 0, termReq, ack);
}

// Submit a cache-line-aligned (64-byte, 8-instruction: 5 proven + 3 NOP pad) write-(c0,c1) stream to targetBo.
// Ring and qin/qout are written/read exclusively through non-cached CPU aliases with 32-bit accesses.
// Returns 300 (c0,c1 verified), 200 (submitted but not observed in timeout), or negative fault/error.
int submitStreamToBo(L2Bo *targetBo, uint32_t c0, uint32_t c1, uint32_t timeoutMs)
{
  if (!targetBo || !targetBo->mapped || targetBo->gpuVa == 0U || targetBo->size < 8ULL) return -925;

  L2Bo *ring   = slotPtr(0U);
  L2Bo *qIface = slotPtr(1U);
  if (!ring || !qIface) return -904;
  if (sQinNcCpu == 0U || sQoutNcCpu == 0U || sRingNcCpu[0] == 0U) return -904;
  for (uint32_t p = 0; p < kL2RingPages; ++p) {
    if (sRingNcCpu[p] == 0U) return -904;
  }

  if (timeoutMs == 0U) timeoutMs = 200U;
  if (timeoutMs > 2000U) timeoutMs = 2000U;

  if (targetBo->ncCpu == 0U) {
    targetBo->ncCpu = mapGpuVaPageNc(targetBo->gpuVa);
  }
  if (targetBo->ncCpu == 0U) return -904;

  // Ground-truth insert from qin->insert in NC memory (never a stale private counter).
  uint64_t insertPos = ncRd64(sQinNcCpu, 0U);
  uint64_t outExtract = ncRd64(sQoutNcCpu, 0U);
  if (insertPos < outExtract) {
    insertPos = outExtract;
    ncWr64(sQinNcCpu, 0U, insertPos);
  }

  // Bounded ring-full wait: monotonic 64-bit counters, physical position = insert % ringSize.
  if ((insertPos - outExtract) + kL2RingBlockBytes > static_cast<uint64_t>(kL2RingSizeBytes)) {
    for (uint32_t w = 0; w < 1000U; ++w) { // max 100 ms for ring drain
      IODelay(100);
      outExtract = ncRd64(sQoutNcCpu, 0U);
      if ((insertPos - outExtract) + kL2RingBlockBytes <= static_cast<uint64_t>(kL2RingSizeBytes)) break;
    }
    if ((insertPos - outExtract) + kL2RingBlockBytes > static_cast<uint64_t>(kL2RingSizeBytes)) {
      printf("OpdMaliL2: ring still full insert=%llu extract=%llu — skip without overwrite\n",
             static_cast<unsigned long long>(insertPos), static_cast<unsigned long long>(outExtract));
      sRingInsert = insertPos;
      return 200;
    }
  }

  const uint32_t ringOff = static_cast<uint32_t>(insertPos & (kL2RingSizeBytes - 1ULL));
  if ((ringOff & 63U) != 0U || ringOff + kL2RingBlockBytes > kL2RingSizeBytes) {
    return -924; // defensive only (insert is always a multiple of 64, ringSize is a multiple of 64)
  }
  const uintptr_t ringPageNc = sRingNcCpu[ringOff >> 12];
  const uint32_t offInPage   = ringOff & (kCsfGpuPageSize - 1U);

  const uint64_t instrs[8] = {
    OPD_L2_CS_INSTR(kL2CsOpMove48, (2ULL << 48) | static_cast<uint64_t>(targetBo->gpuVa)),
    OPD_L2_CS_INSTR(kL2CsOpMove32, (0ULL << 48) | static_cast<uint64_t>(c0)),
    OPD_L2_CS_INSTR(kL2CsOpMove32, (1ULL << 48) | static_cast<uint64_t>(c1)),
    OPD_L2_CS_INSTR(kL2CsOpStoreMultiple, (0ULL << 48) | (2ULL << 40) | (3ULL << 16)),
    OPD_L2_CS_INSTR(kL2CsOpWait, (0xffULL << 16)),
    0ULL, 0ULL, 0ULL // NOP padding to a full 64-byte cache line (panthor prepare_job_instrs)
  };
  for (uint32_t i = 0; i < 8U; ++i) {
    const uint32_t b = offInPage + i * 8U;
    ncWr32(ringPageNc, b, static_cast<uint32_t>(instrs[i] & 0xFFFFFFFFULL));
    ncWr32(ringPageNc, b + 4U, static_cast<uint32_t>((instrs[i] >> 32) & 0xFFFFFFFFULL));
  }
  dsbSy();

  // Pre-clear target words to values guaranteed != (c0, c1) via NC alias and drop stale cache lines.
  ncWr32(targetBo->ncCpu, 0U, ~c0);
  ncWr32(targetBo->ncCpu, 4U, ~c1);
  cleanInvDcacheToPoC(targetBo->cpuVa, 64U);
  dsbSy();

  // Publish qin->extract (host-observed output extract) then qin->insert (new tail) via NC aliases.
  const uint64_t outExtractNow = ncRd64(sQoutNcCpu, 0U);
  ncWr64(sQinNcCpu, 8U, outExtractNow);
  ncWr64(sQinNcCpu, 0U, insertPos + kL2RingBlockBytes);
  dsbSy();

  const uint64_t expectedExtract = insertPos + kL2RingBlockBytes;
  sRingInsert = expectedExtract;
  opd_mali_l2_stage = kL2StageSubmitted;

  // Ring user queue doorbell MMIO (CSF_DOORBELL(doorbell_id)) = 1 (panthor_fw.c:1447-1450).
  gpuWr32(sGpuVaBaseAddr, kCsfDoorbellReg(sDoorbellId), 1U);

  const uint32_t iters = timeoutMs * 10U; // 100 us per iteration
  for (uint32_t i = 0; i < iters; ++i) {
    const uint32_t v0 = ncRd32(targetBo->ncCpu, 0U);
    const uint32_t v1 = ncRd32(targetBo->ncCpu, 4U);
    if (v0 == c0 && v1 == c1) {
      cleanInvDcacheToPoC(targetBo->cpuVa, 64U);
      const uint64_t extractNow = ncRd64(sQoutNcCpu, 0U);
      opd_mali_l2_cs_ack   = sharedRd32(sCsOutVa + offsetof(L2CsOutputIface, ack));
      opd_mali_l2_cs_fault = sharedRd32(sCsOutVa + offsetof(L2CsOutputIface, fault));
      opd_mali_l2_detail   = static_cast<uint32_t>(extractNow & 0xFFFFFFFFULL);
      printf("OpdMaliL2: GPU command stream RAN OK target=0x%x 0x%x extract=%llu (expected %llu) CS ack=0x%x\n",
             v0, v1, static_cast<unsigned long long>(extractNow),
             static_cast<unsigned long long>(expectedExtract), opd_mali_l2_cs_ack);
      return 300;
    }

    const uint32_t fault = sharedRd32(sCsOutVa + offsetof(L2CsOutputIface, fault));
    const uint32_t fatal = sharedRd32(sCsOutVa + offsetof(L2CsOutputIface, fatal));
    if (fault != 0U || fatal != 0U) {
      opd_mali_l2_cs_fault = fault;
      opd_mali_l2_cs_ack   = sharedRd32(sCsOutVa + offsetof(L2CsOutputIface, ack));
      opd_mali_l2_detail   = fault != 0U ? fault : fatal;
      const uint64_t extractNow = ncRd64(sQoutNcCpu, 0U);
      cleanInvDcacheToPoC(targetBo->cpuVa, 64U);
      printf("OpdMaliL2: CS fault/fatal detected fault=0x%x fatal=0x%x extract=%llu CS ack=0x%x AS1flt=0x%x MMU_RAW=0x%x\n",
             fault, fatal, static_cast<unsigned long long>(extractNow), opd_mali_l2_cs_ack,
             gpuRd32(sGpuVaBaseAddr, kMmuAsRegBase + sOpt.asSlot * kMmuAsStride + kAsRegFaultStatus),
             gpuRd32(sGpuVaBaseAddr, kMmuIntRawStat));
      return -923;
    }
    IODelay(100);
  }

  cleanInvDcacheToPoC(targetBo->cpuVa, 64U);
  const uint64_t extractNow = ncRd64(sQoutNcCpu, 0U);
  const uint64_t inInsertNow = ncRd64(sQinNcCpu, 0U);
  opd_mali_l2_cs_ack   = sharedRd32(sCsOutVa + offsetof(L2CsOutputIface, ack));
  opd_mali_l2_cs_fault = sharedRd32(sCsOutVa + offsetof(L2CsOutputIface, fault));
  // detail = CS fault word if nonzero, else low 32 bits of ringbuf extract (bytes consumed).
  opd_mali_l2_detail   = (opd_mali_l2_cs_fault != 0U) ? opd_mali_l2_cs_fault :
                         static_cast<uint32_t>(extractNow & 0xFFFFFFFFULL);
  printf("OpdMaliL2: submit timed out (no magic in %u ms): target=0x%x 0x%x extract=%llu CS ack=0x%x fault=0x%x fatal=0x%x GPUflt=0x%x AS1flt=0x%x\n",
         timeoutMs, ncRd32(targetBo->ncCpu, 0U), ncRd32(targetBo->ncCpu, 4U),
         static_cast<unsigned long long>(extractNow),
         opd_mali_l2_cs_ack, opd_mali_l2_cs_fault, sharedRd32(sCsOutVa + offsetof(L2CsOutputIface, fatal)),
         gpuRd32(sGpuVaBaseAddr, kGpuFaultStatus),
         gpuRd32(sGpuVaBaseAddr, kMmuAsRegBase + sOpt.asSlot * kMmuAsStride + kAsRegFaultStatus));
  printf("OpdMaliL2: stall diag qin_ins=%llu expected=%llu qout_active=0x%x blk_reason=0x%x wait=0x%x sb=0x%x cmd_lo=0x%x\n",
         static_cast<unsigned long long>(inInsertNow), static_cast<unsigned long long>(expectedExtract),
         ncRd32(sQoutNcCpu, 8U), sharedRd32(sCsOutVa + offsetof(L2CsOutputIface, status_blocked_reason)),
         sharedRd32(sCsOutVa + offsetof(L2CsOutputIface, status_wait)),
         sharedRd32(sCsOutVa + offsetof(L2CsOutputIface, status_scoreboards)),
         sharedRd32(sCsOutVa + offsetof(L2CsOutputIface, status_cmd_ptr)));
  return 200;
}

int runL2TestBody()
{
  opd_mali_l2_detail = 0U;
  int rc = ensureContextReady();
  if (rc != 0) {
    opd_mali_l2_result = static_cast<uint32_t>(rc);
    return rc;
  }

  rc = ensureCsgStarted();
  if (rc != 0) {
    // CSG start failed: context/BO mapping succeeded, so report 100 if group was never acked
    // (keep specific negative -922 for CSG start timeout so caller sees precise cause).
    if (rc == -922) opd_mali_l2_result = static_cast<uint32_t>(-922);
    else opd_mali_l2_result = 100U;
    return rc;
  }

  // CSG started/acked (result=200 already set by ensureCsgStarted).
  L2Bo *target = slotPtr(2U);
  rc = submitStreamToBo(target, kL2TargetMagic0, kL2TargetMagic1, 200U);
  opd_mali_l2_result = static_cast<uint32_t>(rc);

  // Terminate group 0 to release the CSG slot cleanly (redwood:650-657).
  terminateGroupBounded();
  opd_mali_l2_stage = kL2StageFinished;
  printf("OpdMaliL2: L2 test finished result=%d stage=%u detail=0x%x csg_ack=0x%x cs_ack=0x%x cs_fault=0x%x\n",
         rc, opd_mali_l2_stage, opd_mali_l2_detail, opd_mali_l2_csg_ack,
         opd_mali_l2_cs_ack, opd_mali_l2_cs_fault);
  return rc;
}

void executeClaimedTestOnce()
{
  // Caller already won sRunClaimed CAS.
  opd_mali_l2_done = 0U;
  (void)runL2TestBody();
  dsbSy();
  opd_mali_l2_done = 1U;
}

void l2WorkerEntry(void *arg __attribute__((unused)), wait_result_t wres __attribute__((unused)))
{
  executeClaimedTestOnce();
  thread_terminate(current_thread());
}

void l2AfterL1WorkerEntry(void *arg __attribute__((unused)), wait_result_t wres __attribute__((unused)))
{
  // Bounded wait for L1 GLB_PING (max 3000 ms, 10 ms steps). No MMIO touched in this loop.
  bool l1Ready = false;
  for (uint32_t i = 0; i < 300U; ++i) {
    if (opd_mali_diag_ping_ok == 1U || opd_mali_diag_result == 300) {
      l1Ready = true;
      break;
    }
    // If L1 already failed with a definitive negative diag_result (not 0 or running 1), stop early.
    const int32_t l1Res = opd_mali_diag_result;
    if (l1Res < 0 && l1Res != -1) {
      break;
    }
    IODelay(10000); // 10 ms
  }
  if (!l1Ready && opd_mali_diag_ping_ok != 1U && opd_mali_diag_result != 300) {
    opd_mali_l2_result = static_cast<uint32_t>(-900);
    opd_mali_l2_detail = static_cast<uint32_t>(opd_mali_diag_result);
    opd_mali_l2_done   = 1U;
    thread_terminate(current_thread());
    return;
  }
  executeClaimedTestOnce();
  thread_terminate(current_thread());
}

} // namespace

// ---------------------------------------------------------------------------
// C exports: globals and entry points
// ---------------------------------------------------------------------------

extern "C" {
volatile uint32_t opd_mali_l2_result    = 0U;
volatile uint32_t opd_mali_l2_stage     = 0U;
volatile uint32_t opd_mali_l2_detail    = 0U;
volatile uint32_t opd_mali_l2_done      = 0U;
volatile uint32_t opd_mali_l2_csg_ack   = 0U;
volatile uint32_t opd_mali_l2_cs_ack    = 0U;
volatile uint32_t opd_mali_l2_cs_fault  = 0U;

void opd_mali_l2_set_options(uint32_t csgSlot, uint32_t csSlot, uint32_t asSlot, uint32_t gpuVaBase)
{
  if (sOptionsLocked || sContextReady) {
    printf("OpdMaliL2: set_options ignored (test/context already initialized)\n");
    return;
  }
  // Validate safe bounds; refuse AS0 (MCU address space) and non-window VA bases.
  const bool vaOk = (gpuVaBase >= kCsfSharedVaStart && gpuVaBase < 0x07000000U &&
                     (gpuVaBase & 0x1FFFFFU) == 0U);
  if (!vaOk || asSlot == 0U || asSlot >= 32U || csgSlot >= kL2DoorbellMaxIdx || csSlot >= 32U) {
    printf("OpdMaliL2: set_options rejected (csg=%u cs=%u as=%u va=0x%x)\n",
           csgSlot, csSlot, asSlot, gpuVaBase);
    return;
  }
  sOpt.csgSlot   = csgSlot;
  sOpt.csSlot    = csSlot;
  sOpt.asSlot    = asSlot;
  sOpt.gpuVaBase = gpuVaBase;
}

void opd_mali_l2_run_test(void)
{
  // Idempotent single-run claim across sync/async callers.
  if (__sync_bool_compare_and_swap(&sRunClaimed, 0U, 1U) == false) {
    return;
  }
  sOptionsLocked = true;
  executeClaimedTestOnce();
}

void opd_mali_l2_start_async(void)
{
  if (__sync_bool_compare_and_swap(&sRunClaimed, 0U, 1U) == false) {
    return;
  }
  sOptionsLocked = true;
  opd_mali_l2_done = 0U;

  thread_t th = nullptr;
  const kern_return_t kr = kernel_thread_start(l2WorkerEntry, nullptr, &th);
  if (kr != KERN_SUCCESS) {
    printf("OpdMaliL2: kernel_thread_start failed kr=0x%x\n", static_cast<uint32_t>(kr));
    opd_mali_l2_result = static_cast<uint32_t>(-920);
    opd_mali_l2_done   = 1U;
    return;
  }
  if (th != nullptr) {
    thread_deallocate(th);
  }
}

void opd_mali_l2_start_after_l1(void)
{
  if (__sync_bool_compare_and_swap(&sRunClaimed, 0U, 1U) == false) {
    return;
  }
  sOptionsLocked = true;
  opd_mali_l2_done = 0U;

  thread_t th = nullptr;
  const kern_return_t kr = kernel_thread_start(l2AfterL1WorkerEntry, nullptr, &th);
  if (kr != KERN_SUCCESS) {
    printf("OpdMaliL2: kernel_thread_start(after_l1) failed kr=0x%x\n", static_cast<uint32_t>(kr));
    opd_mali_l2_result = static_cast<uint32_t>(-920);
    opd_mali_l2_done   = 1U;
    return;
  }
  if (th != nullptr) {
    thread_deallocate(th);
  }
}
} // extern "C"

// ---------------------------------------------------------------------------
// Internal C++ helpers shared with OpdMaliUapiStub.cpp
// ---------------------------------------------------------------------------

namespace OpdMaliL2 {

int uapiBoAllocMap(uint64_t size, uint32_t flags, uint32_t *outHandle, uint64_t *outGpuVa)
{
  if (!outHandle || !outGpuVa) return -22; // EINVAL
  if (size == 0ULL || size > 0x400000ULL || flags != 0U) return -22;

  if (!tryAcquireCtxLock()) return -16; // EBUSY
  int rc = ensureContextReady();
  if (rc != 0) {
    releaseCtxLock();
    return rc;
  }
  sOptionsLocked = true;

  const uint64_t rounded = (size + (kCsfGpuPageSize - 1U)) & ~static_cast<uint64_t>(kCsfGpuPageSize - 1U);
  // Find a free slot >= 4 (slots 0..3 reserved for L2 ring/qiface/target/suspend).
  for (uint32_t slot = 4U; slot < kMaxBos; ++slot) {
    L2Bo *bo = slotPtr(slot);
    if (bo && !bo->inUse) {
      uint32_t err = 0;
      L2Bo *created = allocMappedBo(rounded, slot, &err);
      if (!created) {
        releaseCtxLock();
        return (err != 0U) ? -static_cast<int>(err) : -904;
      }
      // Refresh AS0/AS1 TLBs for the newly added leaf entries (bounded).
      const uintptr_t mmio = sGpuVaBaseAddr;
      uint32_t st = 0, flt = 0;
      if (!asUpdateAndWait(mmio, 0U, sAs0TtbrPa, false, &st, &flt) ||
          !asUpdateAndWait(mmio, sOpt.asSlot, sAs0TtbrPa, false, &st, &flt)) {
        // BO remains mapped/wired; report AS update timeout cleanly.
        created->handleValid = false;
        releaseCtxLock();
        return -906;
      }
      *outHandle = slot + 1U; // handle = slot index + 1 (0 reserved as invalid)
      *outGpuVa  = static_cast<uint64_t>(created->gpuVa);
      releaseCtxLock();
      return 0;
    }
  }

  releaseCtxLock();
  return -925; // handle table full
}

int uapiBoUnmap(uint32_t handle)
{
  if (handle == 0U || handle > kMaxBos) return -22;
  const uint32_t slot = handle - 1U;
  if (slot < 4U) return -22; // L2 internal ring/qiface/target/suspend handles are not unmap-able

  if (!tryAcquireCtxLock()) return -16;
  L2Bo *bo = slotPtr(slot);
  if (!bo || !bo->inUse || !bo->handleValid) {
    releaseCtxLock();
    return -22;
  }
  // Safety: NEVER free physical pages or clear live L3 PTEs while GPU/MCU may hold references.
  // Only retire the handle so future UAPI submit calls reject it. Slot remains inUse (pinned)
  // and is never recycled to a different size/layout.
  bo->handleValid = false;
  releaseCtxLock();
  return 0;
}

int uapiSubmitImpl(uint32_t handle, uint32_t c0, uint32_t c1, uint32_t timeoutMs)
{
  if (!tryAcquireCtxLock()) return -16;
  int rc = ensureContextReady();
  if (rc != 0) {
    releaseCtxLock();
    return rc;
  }
  sOptionsLocked = true;

  L2Bo *target = nullptr;
  if (handle == kL2DefaultTargetHandle) {
    target = slotPtr(2U);
  } else {
    if (handle == 0U || handle > kMaxBos) {
      releaseCtxLock();
      return -22;
    }
    target = slotPtr(handle - 1U);
    if (!target || !target->inUse || !target->handleValid) {
      releaseCtxLock();
      return -22;
    }
  }

  rc = ensureCsgStarted();
  if (rc != 0) {
    releaseCtxLock();
    return rc;
  }

  const int subRc = submitStreamToBo(target, c0, c1, timeoutMs);
  if (subRc == 300) {
    opd_mali_l2_result = 300U;
    opd_mali_l2_stage  = kL2StageFinished;
  }
  releaseCtxLock();
  return subRc;
}

} // namespace OpdMaliL2

namespace OpdMaliL2 {

int uapiSubmitTest(uint32_t handle, uint32_t timeoutMs)
{
  return uapiSubmitImpl(handle, kL2TargetMagic0, kL2TargetMagic1, timeoutMs);
}

int uapiSubmitBoth(uint32_t handle, uint32_t c0, uint32_t c1, uint32_t timeoutMs)
{
  return uapiSubmitImpl(handle, c0, c1, timeoutMs);
}

} // namespace OpdMaliL2

extern "C" {

void opd_mali_ring_counters(uint64_t *outInsert, uint64_t *outExtract)
{
  if (outInsert) *outInsert = 0ULL;
  if (outExtract) *outExtract = 0ULL;
  if (!tryAcquireCtxLock()) return;
  if (sQinNcCpu != 0U && sQoutNcCpu != 0U) {
    if (outExtract) *outExtract = ncRd64(sQoutNcCpu, 0U);
    if (outInsert)  *outInsert  = ncRd64(sQinNcCpu, 0U);
  } else if (outInsert) {
    *outInsert = sRingInsert;
  }
  releaseCtxLock();
}

void opd_mali_l2_terminate_group(void)
{
  if (!tryAcquireCtxLock()) return;
  terminateGroupBounded();
  releaseCtxLock();
}

} // extern "C"
