// SPDX-License-Identifier: MIT
// OpdMaliCore.cpp — L0 GPUEB power-on + L1 LPAE/CSF firmware boot implementation for OPD2405.

#include "OpdMaliCore.h"
#include "mali_csffw_blob.h"

#include <string.h>

#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

// printf prototype without private kern/misc_protos.h (not in EXPORT_HDRS).
extern "C" int printf(const char *format, ...) __attribute__((format(printf, 1, 2)));

using namespace OpdMali;

// Diagnostic exports (also readable via debugger when fbcon output has scrolled away).
extern "C" {
volatile int32_t  opd_mali_diag_result = 0;
volatile uint32_t opd_mali_diag_stage  = 0;
volatile uint32_t opd_mali_diag_gpr13  = 0;
volatile uint32_t opd_mali_diag_gpuid  = 0;
volatile uint32_t opd_mali_diag_ping_ok = 0;
}

namespace {

constexpr uint32_t kCacheLineBytes = 64U; // Cortex-A715/A510 64B cache line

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
  dsbSt();
}

// 64-bit Mali MMU registers are programmed as lo/hi 32-bit pairs (panthor gpu_write64).
void gpuWr64(uintptr_t base, uint32_t regLo, uint64_t val)
{
  gpuWr32(base, regLo, static_cast<uint32_t>(val & 0xFFFFFFFFULL));
  gpuWr32(base, regLo + 4U, static_cast<uint32_t>((val >> 32) & 0xFFFFFFFFULL));
}

uint32_t rdVol32(const uint8_t *p)
{
  return *reinterpret_cast<volatile const uint32_t *>(p);
}

void wrVol32(uint8_t *p, uint32_t v)
{
  *reinterpret_cast<volatile uint32_t *>(p) = v;
  dsbSy();
}

bool mapGpuRegs(uint64_t phys, uint32_t size, OpdMmioRegion &out)
{
  IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(phys, size, kIODirectionInOut);
  if (!desc) return false;
  IOMemoryMap *map = desc->map(kIOMapAnywhere | kIOMapInhibitCache);
  if (!map) {
    desc->release();
    return false;
  }
  out.desc = desc;
  out.map  = map;
  out.va   = static_cast<uintptr_t>(map->getVirtualAddress());
  out.phys = phys;
  out.size = size;
  return true;
}

// Leaf PTE builder matching Boot 62 verified encoding and panthor LPAE layout.
uint64_t makeLeafPte(uint64_t pa, const CsfFwSection &s)
{
  uint64_t pte = (pa & kLpaPtePaMask) | kLpaPteTypePage | kLpaPteAf | kLpaPteApUnpriv;
  if ((s.flags & kCsfFlagWr) == 0U) pte |= kLpaPteApRdOnly;   // AP_RO if !WR
  if ((s.flags & kCsfFlagEx) == 0U) pte |= kLpaPteXn;         // XN if !EX
  if (s.cacheable) {
    // AttrIndx1 (byte1 = 0x8f = WB) for cacheMode == CACHED(1)
    pte |= (1ULL << kLpaPteAttrIdxShift);
  } else {
    // AttrIndx0 (byte0 = 0x4c = NC) + Outer Shareable for shared/non-cache modes
    pte |= kLpaPteShOs; // AttrIndx0 -> shift is 0, value 0
  }
  return pte;
}

} // namespace

void OpdMaliCore::cleanDcacheToPoC(const void *addr, uint32_t size)
{
  // dc cvac cleans (flushes dirty lines) to the Point of Coherency without invalidating clean lines.
  // Available at EL1 on arm64e (data-cache maintenance instructions are not pointer-authenticated).
  const uintptr_t start = reinterpret_cast<uintptr_t>(addr) & ~static_cast<uintptr_t>(kCacheLineBytes - 1U);
  const uintptr_t end   = reinterpret_cast<uintptr_t>(addr) + static_cast<uintptr_t>(size);
  for (uintptr_t p = start; p < end; p += kCacheLineBytes) {
    __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
  }
  dsbSy();
  __asm__ volatile("isb" ::: "memory");
}

void OpdMaliCore::cleanInvDcacheToPoC(const void *addr, uint32_t size)
{
  // dc civac cleans + invalidates to PoC — used before reading MCU-written ack/status words.
  const uintptr_t start = reinterpret_cast<uintptr_t>(addr) & ~static_cast<uintptr_t>(kCacheLineBytes - 1U);
  const uintptr_t end   = reinterpret_cast<uintptr_t>(addr) + static_cast<uintptr_t>(size);
  for (uintptr_t p = start; p < end; p += kCacheLineBytes) {
    __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
  }
  dsbSy();
  __asm__ volatile("isb" ::: "memory");
}

uint8_t *OpdMaliCore::arenaPagePtr(uint32_t pageIdx)
{
  if (pageIdx >= kCsfArenaTotalPages) return nullptr;
  return fArenaVa + static_cast<size_t>(pageIdx) * kCsfGpuPageSize;
}

uint64_t *OpdMaliCore::pageTableL3ForIndex(uint32_t l2Idx)
{
  // L3 table l2Idx lives at arena page (3 + l2Idx); pages 0..2 are L0, L1, L2.
  if (l2Idx > kCsfL3LastL2Index) return nullptr;
  return reinterpret_cast<uint64_t *>(arenaPagePtr(3U + l2Idx));
}

int OpdMaliCore::softResetAndPowerL2()
{
  const uintptr_t g = fGpuRegs.va;

  // Mask interrupts: L0/L1 runs pure polling; GPU IRQs stay masked so we never take unhandled GIC IRQs.
  gpuWr32(g, kGpuIntMask, 0xFFFFFFFFU);
  gpuWr32(g, kMmuIntMask, 0xFFFFFFFFU);
  gpuWr32(g, kJobIntMask, 0xFFFFFFFFU);

  gpuWr32(g, kGpuIntClear, 0xFFFFFFFFU);
  gpuWr32(g, kGpuCmd, kGpuCmdSoftReset); // GPU_CMD_SOFT_RESET = 0x101

  bool resetDone = false;
  for (uint32_t i = 0; i < 2000U; ++i) { // max 2000 * 100us = 200 ms
    if ((gpuRd32(g, kGpuIntRawStat) & kGpuIntResetDone) != 0U) {
      resetDone = true;
      break;
    }
    IODelay(100);
  }
  gpuWr32(g, kGpuIntClear, 0xFFFFFFFFU);
  printf("OpdMali: soft reset done=%d RAWSTAT=0x%08x STATUS=0x%08x\n",
         resetDone ? 1 : 0, gpuRd32(g, kGpuIntRawStat), gpuRd32(g, kGpuStatus));
  if (!resetDone) {
    printf("OpdMali: soft reset timeout — aborting before CSF, no panic/reboot\n");
    return -21;
  }

  // Non-coherent protocol ("COHERENCY_ENABLE=31" in README refers to GPU_COHERENCY_PROTOCOL = GPU_COHERENCY_NONE).
  gpuWr32(g, kGpuCoherencyProtocol, kCoherencyNone);

  // Power on L2 slice 0 and poll L2_READY_LO bit0.
  gpuWr32(g, kL2PwrOnLo, 1U);
  bool l2Ready = false;
  for (uint32_t i = 0; i < 2000U; ++i) { // max 200 ms
    if ((gpuRd32(g, kL2ReadyLo) & 1U) != 0U) {
      l2Ready = true;
      break;
    }
    IODelay(100);
  }
  printf("OpdMali: L2 power-on ready=%d L2_READY_LO=0x%08x coherency_prot=%u\n",
         l2Ready ? 1 : 0, gpuRd32(g, kL2ReadyLo), gpuRd32(g, kGpuCoherencyProtocol));
  if (!l2Ready) {
    printf("OpdMali: L2 power-on timeout — aborting before CSF, no panic\n");
    return -22;
  }
  return 0;
}

int OpdMaliCore::bootCsfMcu()
{
  const uintptr_t g = fGpuRegs.va;
  int rc = softResetAndPowerL2();
  if (rc != 0) return rc;

  // 1) Allocate 1 MiB arena (256 x 4 KiB pages) below 4 GiB physical address space.
  //    0x00000000FFFFFFFFULL per IOMemoryDescriptor.h contract for <=32-bit hardware.
  //    Never pass kIOMemoryPhysicallyContiguous: we map each page individually via L3 PTEs.
  const IOOptionBits arenaOptions = static_cast<IOOptionBits>(
      static_cast<uint32_t>(kIOMemoryKernelUserShared) | static_cast<uint32_t>(kIODirectionInOut));
  auto arenaOsPtr = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
      kernel_task,
      arenaOptions,
      static_cast<mach_vm_size_t>(kCsfArenaTotalPages) * kCsfGpuPageSize,
      0x00000000FFFFFFFFULL);
  IOBufferMemoryDescriptor *arena = arenaOsPtr;
  if (!arena) {
    printf("OpdMali: CSF arena allocation (1 MiB, <4GiB) failed\n");
    return -23;
  }
  fArenaDesc = arena; // Retained for MCU lifetime; never released after AS0 is enabled.

  if (arena->prepare() != KERN_SUCCESS) {
    printf("OpdMali: CSF arena prepare() failed\n");
    fArenaDesc->release();
    fArenaDesc = nullptr;
    return -24;
  }
  fArenaVa = static_cast<uint8_t *>(arena->getBytesNoCopy());
  if (!fArenaVa) {
    printf("OpdMali: CSF arena getBytesNoCopy() returned NULL\n");
    fArenaDesc->release();
    fArenaDesc = nullptr;
    return -25;
  }
  memset(fArenaVa, 0, static_cast<size_t>(kCsfArenaTotalPages) * kCsfGpuPageSize);

  // Pre-resolve and validate ALL 256 physical pages (<4GiB, page-aligned, segment >= 4096B).
  // Use 3-arg getPhysicalSegment (LP64) which returns exact PA of byte at offset without the
  // non-LP64 2-arg >4GB panic overload (IOMemoryDescriptor.h:433).
  for (uint32_t i = 0; i < kCsfArenaTotalPages; ++i) {
    IOByteCount segLen = 0;
    const addr64_t pa = arena->getPhysicalSegment(static_cast<IOByteCount>(i) * kCsfGpuPageSize,
                                                  &segLen, kIOMemoryMapperNone);
    if (pa == 0ULL || (pa & (kCsfGpuPageSize - 1U)) != 0ULL || segLen < kCsfGpuPageSize) {
      printf("OpdMali: invalid arena segment idx=%u pa=0x%llx segLen=%llu\n",
             i, static_cast<unsigned long long>(pa), static_cast<unsigned long long>(segLen));
      return -26;
    }
    fPagePa[i] = static_cast<uint64_t>(pa);
  }

  // 2) Build 4-level LPAE tables: L0(0)->L1(1)->L2(2)->L3(pages 3..67), data pages start at 68.
  uint64_t *l0 = reinterpret_cast<uint64_t *>(arenaPagePtr(0));
  uint64_t *l1 = reinterpret_cast<uint64_t *>(arenaPagePtr(1));
  uint64_t *l2 = reinterpret_cast<uint64_t *>(arenaPagePtr(2));
  l0[0] = (fPagePa[1] & kLpaPtePaMask) | kLpaPteTypeTable;
  l1[0] = (fPagePa[2] & kLpaPtePaMask) | kLpaPteTypeTable;
  for (uint32_t l2i = 0; l2i < kCsfL3TableCount; ++l2i) {
    l2[l2i] = (fPagePa[3U + l2i] & kLpaPtePaMask) | kLpaPteTypeTable;
  }

  // 3) Parse firmware IFACE table and populate section pages (PROT section skipped by parser).
  CsfFwSection sections[32] = {};
  uint32_t sectionCount = 0;
  rc = opdParseCsfFwSections(mali_csffw_bin, mali_csffw_bin_len, sections, 32U, &sectionCount);
  if (rc != 0 || sectionCount == 0U) {
    printf("OpdMali: firmware section parse failed rc=%d count=%u\n", rc, sectionCount);
    return -27;
  }

  uint32_t nextDataPage = kCsfPageTablePages; // 68
  bool foundShared = false;
  for (uint32_t s = 0; s < sectionCount; ++s) {
    const CsfFwSection &sec = sections[s];
    const uint32_t vaSize = sec.vaEnd - sec.vaStart;
    const uint32_t numPages = vaSize / kCsfGpuPageSize;
    if (nextDataPage + numPages > kCsfArenaTotalPages) {
      printf("OpdMali: arena data pages exhausted at section %u (need %u more, have %u left)\n",
             s, numPages, kCsfArenaTotalPages - nextDataPage);
      return -28;
    }
    const uint32_t firstDataPage = nextDataPage;
    const uint32_t dataSize = sec.dataEnd - sec.dataStart;
    for (uint32_t p = 0; p < numPages; ++p) {
      const uint32_t gpuVa = sec.vaStart + p * kCsfGpuPageSize;
      const uint32_t pageIdx = nextDataPage++;
      uint8_t *dst = arenaPagePtr(pageIdx);

      // Copy the portion of initial data that falls within this 4 KiB page (rest stays 0 from memset).
      if (dataSize > 0U) {
        const uint32_t pageByteStart = p * kCsfGpuPageSize;
        uint32_t copyBytes = 0;
        if (pageByteStart < dataSize) {
          copyBytes = dataSize - pageByteStart;
          if (copyBytes > kCsfGpuPageSize) copyBytes = kCsfGpuPageSize;
          memcpy(dst, mali_csffw_bin + sec.dataStart + pageByteStart, copyBytes);
        }
      }

      const uint32_t l2Idx = (gpuVa >> 21) & 0x1FFU;
      const uint32_t l3Idx = (gpuVa >> 12) & 0x1FFU;
      uint64_t *l3 = pageTableL3ForIndex(l2Idx);
      if (!l3) {
        printf("OpdMali: GPU VA 0x%08x outside preallocated L3 tables\n", gpuVa);
        return -29;
      }
      l3[l3Idx] = makeLeafPte(fPagePa[pageIdx], sec);
    }
    printf("OpdMali: FW section VA [0x%08x,0x%08x) flags=0x%08x data=%u B pages=%u PT=%s\n",
           sec.vaStart, sec.vaEnd, sec.flags, dataSize, numPages, sec.cacheable ? "WB" : "NC");

    if (sec.vaStart <= kCsfSharedVaStart && sec.vaEnd > kCsfSharedVaStart) {
      // GPU VA kCsfSharedVaStart corresponds to arena page offset (vaStart - sec.vaStart)/4096
      // inside this section, and CPU arena pages are contiguous in CPU VA space.
      const uint32_t offsetInSection = (kCsfSharedVaStart - sec.vaStart);
      fSharedArenaByteOff  = firstDataPage * kCsfGpuPageSize + offsetInSection;
      fSharedSectionSize   = vaSize - offsetInSection;
      if (fSharedSectionSize > vaSize) return -30;
      foundShared = true;
    }
  }
  if (!foundShared || fSharedSectionSize < 0x100U) {
    printf("OpdMali: shared interface section at GPU VA 0x%08x not mapped\n", kCsfSharedVaStart);
    return -31;
  }

  // Clean page tables + all loaded code/data + shared template to PoC BEFORE enabling AS0.
  cleanDcacheToPoC(fArenaVa, nextDataPage * kCsfGpuPageSize);

  // 4) Program LPAE AS0 MMU registers and issue AS_COMMAND_UPDATE.
  gpuWr32(g, kMmuIntClear, 0xFFFFFFFFU);
  gpuWr32(g, kMmuIntMask, 0xFFFFFFFFU);

  bool asReady = true;
  for (uint32_t i = 0; i < 1000U; ++i) { // pre-wait: max 10 ms
    if ((gpuRd32(g, kAs0Status) & kAsStatusAsActive) == 0U) break;
    if (i == 999U) asReady = false;
    IODelay(10);
  }
  gpuWr64(g, kAs0TransTabLo, fPagePa[0]);   // TTBR points at L0 physical page
  gpuWr64(g, kAs0MemAttrLo, kAs0MemAttr);   // 0x4c4c4c4c8c4c8f4c
  gpuWr64(g, kAs0TransCfgLo, kAs0TransCfg); // 0x010001c6: AARCH64_4K | INA(7) | PTW_NC
  dsbSy();
  gpuWr32(g, kAs0Command, kAsCommandUpdate); // AS_COMMAND_UPDATE = 1

  bool asCmdDone = true;
  for (uint32_t i = 0; i < 2000U; ++i) { // post-wait: max 20 ms
    if ((gpuRd32(g, kAs0Status) & kAsStatusAsActive) == 0U) {
      asCmdDone = true;
      break;
    }
    asCmdDone = false;
    IODelay(10);
  }
  const uint32_t asStatus = gpuRd32(g, kAs0Status);
  const uint32_t asFault  = gpuRd32(g, kAs0FaultStatus);
  const uint32_t faultLo  = gpuRd32(g, kAs0FaultAddrLo);
  const uint32_t faultHi  = gpuRd32(g, kAs0FaultAddrHi);
  printf("OpdMali: LPAE AS0 programmed preRdy=%d cmdDone=%d status=0x%08x transcfg=0x%llx fault=0x%08x fault_addr=0x%08x%08x\n",
         asReady ? 1 : 0, asCmdDone ? 1 : 0, asStatus,
         static_cast<unsigned long long>(kAs0TransCfg), asFault, faultHi, faultLo);
  if (!asCmdDone) {
    printf("OpdMali: AS0 command stuck active — refusing MCU boot (no reset loop, no panic)\n");
    return -32;
  }

  // 5) Boot MCU (MCU_CONTROL_AUTO = 2), poll bounded 1000 ms for GLOBAL_IF job interrupt.
  gpuWr32(g, kJobIntClear, 0xFFFFFFFFU);
  gpuWr32(g, kJobIntMask, 0xFFFFFFFFU); // Polling mode: interrupts masked, RAWSTAT still reflects bits.
  gpuWr32(g, kMcuControl, kMcuControlAuto);

  uint8_t *sharedCpu = fArenaVa + fSharedArenaByteOff;
  bool mcuReady = false;
  uint32_t jobIrq = 0;
  uint32_t mcuStat = 0;
  for (uint32_t ms = 0; ms < 1000U; ++ms) {
    jobIrq  = gpuRd32(g, kJobIntRawStat);
    mcuStat = gpuRd32(g, kMcuStatus);
    if ((jobIrq & kJobIntGlobalIf) != 0U) {
      mcuReady = true;
      break;
    }
    IODelay(1000); // 1 ms per iteration, hard cap 1000 iterations
  }

  // Invalidate shared output cache lines before reading MCU-written control fields.
  cleanInvDcacheToPoC(sharedCpu, 64U);
  const uint32_t glbVer     = rdVol32(sharedCpu + offsetof(CsfGlobalControlIface, version));
  const uint32_t glbFeat    = rdVol32(sharedCpu + offsetof(CsfGlobalControlIface, features));
  const uint32_t inputVa    = rdVol32(sharedCpu + offsetof(CsfGlobalControlIface, input_va));
  const uint32_t outputVa   = rdVol32(sharedCpu + offsetof(CsfGlobalControlIface, output_va));
  const uint32_t groupNum   = rdVol32(sharedCpu + offsetof(CsfGlobalControlIface, group_num));
  const uint32_t groupStr   = rdVol32(sharedCpu + offsetof(CsfGlobalControlIface, group_stride));
  const uint32_t instrFeat  = rdVol32(sharedCpu + offsetof(CsfGlobalControlIface, instr_features));

  printf("OpdMali: CSF MCU ready=%d (MCU_STATUS=%u JOB_RAW=0x%08x) iface_version=0x%08x (v%u.%u.%u) features=0x%x instr=0x%x\n",
         mcuReady ? 1 : 0, mcuStat, jobIrq, glbVer,
         (glbVer >> 24) & 0xFFU, (glbVer >> 16) & 0xFFU, glbVer & 0xFFFFU, glbFeat, instrFeat);
  printf("OpdMali: CSF global iface input_va=0x%08x output_va=0x%08x group_num=%u group_stride=0x%x (shared window size 0x%x)\n",
         inputVa, outputVa, groupNum, groupStr, fSharedSectionSize);

  if (!mcuReady || glbVer == 0U) {
    printf("OpdMali: CSF MCU boot timeout/invalid version — giving up safely (GPU_FAULT=0x%08x AS0_FAULT=0x%08x, no panic)\n",
           gpuRd32(g, kGpuFaultStatus), gpuRd32(g, kAs0FaultStatus));
    return -33;
  }

  // Bounds check interface pointers against actual mapped shared section before dereferencing.
  if (inputVa < kCsfSharedVaStart || outputVa < kCsfSharedVaStart) {
    printf("OpdMali: CSF input/output VA below shared window (0x%08x, 0x%08x)\n", inputVa, outputVa);
    return -34;
  }
  const uint32_t inOff  = inputVa - kCsfSharedVaStart;
  const uint32_t outOff = outputVa - kCsfSharedVaStart;
  if (inOff > fSharedSectionSize || (fSharedSectionSize - inOff) < sizeof(CsfGlobalInputIface) ||
      outOff > fSharedSectionSize || (fSharedSectionSize - outOff) < sizeof(CsfGlobalOutputIface)) {
    printf("OpdMali: CSF input/output VA out of bounds (inOff=0x%x outOff=0x%x secSize=0x%x)\n",
           inOff, outOff, fSharedSectionSize);
    return -35;
  }

  // Read CSG0 control descriptor header (informational, for verifying stream/group topology).
  if (fSharedSectionSize >= (kCsfGroupControlOffset + sizeof(CsfCsgControlIface))) {
    const uint8_t *csg0 = sharedCpu + kCsfGroupControlOffset;
    cleanInvDcacheToPoC(csg0, 64U);
    const uint32_t csgFeat = rdVol32(csg0 + offsetof(CsfCsgControlIface, features));
    const uint32_t strmNum = rdVol32(csg0 + offsetof(CsfCsgControlIface, stream_num));
    const uint32_t strmStr = rdVol32(csg0 + offsetof(CsfCsgControlIface, stream_stride));
    printf("OpdMali: CSG0 features=0x%x stream_num=%u stream_stride=0x%x\n", csgFeat, strmNum, strmStr);
  }

  // 6) GLB_PING handshake via global input req (bit8 = GLB_PING) and CSF doorbell 0.
  uint8_t *inWords  = sharedCpu + inOff;
  uint8_t *outWords = sharedCpu + outOff;
  cleanInvDcacheToPoC(outWords, 64U);
  const uint32_t ack0 = rdVol32(outWords + offsetof(CsfGlobalOutputIface, ack));
  const uint32_t req  = ack0 ^ kGlbPing; // toggle GLB_PING bit relative to current ack

  wrVol32(inWords + offsetof(CsfGlobalInputIface, req), req);
  wrVol32(inWords + offsetof(CsfGlobalInputIface, ack_irq_mask), kGlbPing);
  wrVol32(inWords + offsetof(CsfGlobalInputIface, doorbell_req), 1U);
  cleanDcacheToPoC(inWords, 64U);
  dsbSy();

  // Clear GLOBAL_IF raw interrupt state and ring CSF global doorbell 0 (write 1).
  gpuWr32(g, kJobIntClear, kJobIntGlobalIf);
  gpuWr32(g, kCsfGlbDoorbell, 1U);
  dsbSy();

  bool pingOk = false;
  uint32_t ackNow = ack0;
  for (uint32_t i = 0; i < 2000U; ++i) { // max 2000 * 100us = 200 ms
    cleanInvDcacheToPoC(outWords, 64U);
    dsbLd();
    ackNow = rdVol32(outWords + offsetof(CsfGlobalOutputIface, ack));
    if (((ackNow ^ req) & kGlbPing) == 0U) {
      pingOk = true;
      break;
    }
    IODelay(100);
  }
  fPingOk = pingOk;
  opd_mali_diag_ping_ok = pingOk ? 1U : 0U;
  printf("OpdMali: GLB_PING doorbell ok=%d req=0x%08x ack=0x%08x->0x%08x job_irq=0x%08x mcu_status=%u\n",
         pingOk ? 1 : 0, req, ack0, ackNow,
         gpuRd32(g, kJobIntRawStat), gpuRd32(g, kMcuStatus));

  return pingOk ? 0 : -36;
}

int OpdMaliCore::run(const OpdMaliOptions &opt)
{
  uint32_t stage = opt.stage;
  if (stage < 1U || stage > 3U) stage = 3U;
  opd_mali_diag_stage = stage;
  opd_mali_diag_result = 1;

  printf("OpdMali: starting L0/L1 bring-up stage=%u oppIdx=%u arena_blob=%uB\n",
         stage, opt.gpuOppIdx, mali_csffw_bin_len);
  static_assert(mali_csffw_bin_len == 290816U, "mali_csffw.bin length must be 290816");

  if (!fGpueb.mapRegions()) {
    printf("OpdMali: failed to map GPUEB MMIO regions — aborting\n");
    opd_mali_diag_result = -1;
    return -1;
  }

  if (!fGpueb.probeAndLatchMagic(opt.allowAnyMagic)) {
    opd_mali_diag_gpr13 = fGpueb.readGpr13Raw();
    opd_mali_diag_result = -2;
    return -2;
  }
  opd_mali_diag_gpr13 = fGpueb.gpr13Magic();

  int rc = fGpueb.initSharedMem(opt.zeroShared);
  if (rc != 0) {
    printf("OpdMali: INIT_SHARED_MEM failed rc=%d — aborting safely\n", rc);
    opd_mali_diag_result = rc;
    return rc;
  }

  int32_t rv = 0;
  rc = fGpueb.powerControl(true, &rv);
  if (rc != 0) {
    printf("OpdMali: power_control(1) failed rc=%d — aborting before touching GPU MMIO\n", rc);
    opd_mali_diag_result = rc;
    return rc;
  }
  // Verify GPUEB reports power domain ON and GPU_ID is safe to read only after power+clock enable.
  printf("OpdMali: stage1 GPUEB power_control(1) succeeded\n");

  if (stage == 1U) {
    printf("OpdMali: stage 1 complete (GPUEB powered, CSF not booted)\n");
    opd_mali_diag_result = 100;
    return 0;
  }

  // OPD2405 CG171-proven order: commit GPU working OPP (target=1, idx=5 = 350 MHz) BEFORE reading GPU_ID.
  // Without this commit on OPD2405 the GPU domain stays in reset and GPU_ID reads back 0.
  int32_t ack = 0;
  rc = fGpueb.commitGpuOpp(opt.gpuOppIdx, &ack);
  if (rc != 0) {
    printf("OpdMali: COMMIT(target=1, idx=%u) failed rc=%d — aborting before GPU MMIO access\n",
           opt.gpuOppIdx, rc);
    opd_mali_diag_result = rc;
    return rc;
  }

  fGpueb.holdBg3dGateOn(); // Soft warning only; authoritative check is GPU_ID read below.

  if (!mapGpuRegs(kGpuMmioPhys, kGpuMmioMapSize, fGpuRegs)) {
    printf("OpdMali: failed to map GPU MMIO 0x13000000 — aborting safely\n");
    opd_mali_diag_result = -3;
    return -3;
  }
  const uintptr_t g = fGpuRegs.va;
  fLastGpuId = gpuRd32(g, kGpuId);
  const uint32_t l2Feat   = gpuRd32(g, kGpuL2Features);
  const uint32_t mmuFeat  = gpuRd32(g, kGpuMmuFeatures);
  const uint32_t asPres   = gpuRd32(g, kGpuAsPresent);
  const uint32_t csfId    = gpuRd32(g, kGpuCsfId);
  const uint32_t shdPres  = gpuRd32(g, kGpuShaderPresentLo);
  opd_mali_diag_gpuid = fLastGpuId;

  printf("OpdMali: GPU_ID=0x%08x SHADER_PRESENT=0x%08x L2_FEATURES=0x%08x MMU_FEATURES=0x%08x AS_PRESENT=0x%08x CSF_ID=0x%08x\n",
         fLastGpuId, shdPres, l2Feat, mmuFeat, asPres, csfId);

  const bool prefixOk = ((fLastGpuId >> 16) == kGpuIdG615Prefix);
  if ((fLastGpuId == 0U || !prefixOk) && !opt.allowAnyGpuId) {
    printf("OpdMali: GPU_ID 0x%08x invalid (expected 0xb8a3xxxx) — aborting without soft reset, no panic\n",
           fLastGpuId);
    opd_mali_diag_result = -4;
    return -4;
  }

  if (stage == 2U) {
    printf("OpdMali: stage 2 complete (GPU_ID verified, CSF not booted)\n");
    opd_mali_diag_result = 200;
    return 0;
  }

  rc = bootCsfMcu();
  opd_mali_diag_result = rc == 0 ? 300 : rc;
  if (rc == 0) {
    printf("OpdMali: L0+L1 SUCCESS — Mali-G615 powered, CSF v2.5.0 MCU running, GLB_PING ack'd\n");
  } else {
    printf("OpdMali: bring-up stopped at stage=%d error=%d (reported cleanly, no panic, no reboot)\n",
           stage, rc);
  }
  return rc;
}

// ---------------------------------------------------------------------------
// Entry point and worker thread wrapper
// ---------------------------------------------------------------------------

// Placement new using IOMallocData: avoids any dependency on global operator new symbol resolution
// and avoids static constructor/mod_init ordering requirements for kernel-embedded archives.
// Standard placement new declaration (header-only semantics, no libstdc++ runtime required).
inline void *operator new(size_t sz, void *ptr) noexcept
{
  (void)sz;
  return ptr;
}

namespace {
OpdMaliCore       *gCoreInstance = nullptr;
OpdMaliOptions     gOptions;
volatile uint32_t  gWorkerRunning = 0;

static OpdMaliCore *getOrCreateCore(void)
{
  if (gCoreInstance == nullptr) {
    void *mem = IOMallocData(sizeof(OpdMaliCore));
    if (mem == nullptr) return nullptr;
    gCoreInstance = new (mem) OpdMaliCore();
  }
  return gCoreInstance;
}

void opdMaliWorkerEntry(void *arg __attribute__((unused)), wait_result_t wres __attribute__((unused)))
{
  OpdMaliCore *core = getOrCreateCore();
  if (core != nullptr) {
    core->run(gOptions);
  } else {
    printf("OpdMali: failed to allocate OpdMaliCore instance — aborting cleanly\n");
  }
  gWorkerRunning = 0;
  thread_terminate(current_thread());
}
} // namespace

extern "C" int opd_mali_bringup_sync(void)
{
  OpdMaliOptions opt;
  opt.stage = 3;
  gOptions = opt;
  OpdMaliCore *core = getOrCreateCore();
  return core ? core->run(opt) : -1;
}

extern "C" void opd_mali_probe_entry(void)
{
  static volatile uint32_t sEntryClaimed = 0;
  // Atomic CAS so two callers cannot both print the idle line or start duplicate probes.
  if (__sync_bool_compare_and_swap(&sEntryClaimed, 0U, 1U) == false) {
    return;
  }

  uint32_t flagVal = 0;
  const bool enabled = (PE_parse_boot_argn("-opd_mali_probe", &flagVal, sizeof(flagVal)) != 0) ||
                       (PE_parse_boot_argn("opd_mali_probe", &flagVal, sizeof(flagVal)) != 0);
  if (!enabled) {
    printf("OpdMali: loaded (idle, use -opd_mali_probe to enable)\n");
    return;
  }

  uint32_t tmp = 0;
  gOptions = OpdMaliOptions{};
  if (PE_parse_boot_argn("opd_mali_stage", &tmp, sizeof(tmp))) {
    if (tmp >= 1U && tmp <= 3U) gOptions.stage = tmp;
  }
  tmp = 0;
  if (PE_parse_boot_argn("opd_mali_opp", &tmp, sizeof(tmp))) {
    if (tmp < kGpuebGpuOppCount) gOptions.gpuOppIdx = tmp;
  }
  tmp = 0;
  gOptions.allowAnyMagic  = PE_parse_boot_argn("opd_mali_any_magic", &tmp, sizeof(tmp)) && (tmp != 0U);
  tmp = 0;
  gOptions.zeroShared     = PE_parse_boot_argn("opd_mali_zero_shmem", &tmp, sizeof(tmp)) && (tmp != 0U);
  tmp = 0;
  gOptions.allowAnyGpuId  = PE_parse_boot_argn("opd_mali_any_gpuid", &tmp, sizeof(tmp)) && (tmp != 0U);

  if (gWorkerRunning != 0U) return;
  gWorkerRunning = 1U;

  thread_t th = nullptr;
  const kern_return_t kr = kernel_thread_start(opdMaliWorkerEntry, nullptr, &th);
  if (kr != KERN_SUCCESS) {
    printf("OpdMali: kernel_thread_start failed kr=0x%x — no probe attempted\n", kr);
    gWorkerRunning = 0U;
    return;
  }
  if (th != nullptr) {
    thread_deallocate(th);
  }
}
