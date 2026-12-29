// SPDX-License-Identifier: MIT
// OpdMaliGpueb.cpp — L0 GPUEB power-on and bounded mbox IPI implementation.

#include "OpdMaliGpueb.h"

#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>

// printf prototype without private kern/misc_protos.h (not in EXPORT_HDRS).
extern "C" int printf(const char *format, ...) __attribute__((format(printf, 1, 2)));

using namespace OpdMali;

namespace {

// MMIO accessors: ordered volatile accesses with ARM64 explicit barriers (EL1, non-cached).
inline void mmioBarrierSy()
{
  __asm__ volatile("dsb sy" ::: "memory");
}

uint32_t mmioRead32(uintptr_t base, uint32_t off)
{
  __asm__ volatile("dsb ld" ::: "memory");
  volatile uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + static_cast<uintptr_t>(off));
  return v;
}

void mmioWrite32(uintptr_t base, uint32_t off, uint32_t val)
{
  *reinterpret_cast<volatile uint32_t *>(base + static_cast<uintptr_t>(off)) = val;
  __asm__ volatile("dsb st" ::: "memory");
}

bool mapMmio(uint64_t phys, uint32_t size, OpdMmioRegion &out)
{
  if (out.map) return true;
  IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(phys, size, kIODirectionInOut);
  if (!desc) {
    printf("OpdMali: GPUEB withPhysicalAddress(0x%llx,0x%x) failed\n",
           static_cast<unsigned long long>(phys), size);
    return false;
  }
  IOMemoryMap *map = desc->map(kIOMapAnywhere | kIOMapInhibitCache);
  if (!map) {
    printf("OpdMali: GPUEB map(0x%llx) failed\n", static_cast<unsigned long long>(phys));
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

void unmapMmio(OpdMmioRegion &r)
{
  if (r.map) {
    r.map->unmap();
    r.map->release();
    r.map = nullptr;
  }
  if (r.desc) {
    r.desc->release();
    r.desc = nullptr;
  }
  r.va   = 0;
  r.phys = 0;
  r.size = 0;
}

} // namespace

OpdMaliGpueb::~OpdMaliGpueb()
{
  unmapRegions();
}

bool OpdMaliGpueb::mapRegions()
{
  if (!mapMmio(kGpuebGprPagePhys, kGpuebGprPageSize, fGprPage)) return false;
  if (!mapMmio(kGpuebMboxCtlPhys, kGpuebMboxCtlSize, fMboxCtl)) return false;
  if (!mapMmio(kGpuebSharedDramPhys, kGpuebGpuFreqSize, fShared)) return false;
  if (!mapMmio(kMfgcfgPhys, kMfgcfgMapSize, fMfgcfg)) return false;
  return true;
}

void OpdMaliGpueb::unmapRegions()
{
  unmapMmio(fMfgcfg);
  unmapMmio(fShared);
  unmapMmio(fMboxCtl);
  unmapMmio(fGprPage);
  fMagic = 0;
}

uint32_t OpdMaliGpueb::readGpr13Raw() const
{
  // 0x13c2fd1c (gpueb_gpr_base) + 13*4 (0x34) = 0x13c2fd50, which is page offset 0xD50.
  return mmioRead32(fGprPage.va, kOffGprBaseInPage + kGpr13Off);
}

uint32_t OpdMaliGpueb::readMboxTxSts() const
{
  return mmioRead32(fMboxCtl.va, kMboxCtlTxSts);
}

uint32_t OpdMaliGpueb::readMboxRxSts() const
{
  return mmioRead32(fMboxCtl.va, kMboxCtlRxSts);
}

bool OpdMaliGpueb::probeAndLatchMagic(bool allowAnyMagic)
{
  if (!fGprPage.va || !fMboxCtl.va || !fMfgcfg.va) {
    printf("OpdMali: GPUEB probe before mapRegions\n");
    return false;
  }
  // Pure read-only snapshot: no writes to GPR, mbox or GHPM.
  const uint32_t gpr13   = readGpr13Raw();
  const uint32_t lpState = mmioRead32(fGprPage.va, kOffGprBaseInPage + kGprLpStateOff);
  const uint32_t txSts   = readMboxTxSts();
  const uint32_t rxSts   = readMboxRxSts();
  const uint32_t mfgSta  = mmioRead32(fMfgcfg.va, kMfgcfgSta);
  const uint32_t mfgSet  = mmioRead32(fMfgcfg.va, kMfgcfgSet);

  printf("OpdMali: GPUEB RO precheck GPR13(0x13c2fd50)=0x%08x LP=0x%08x TX_STS=0x%08x RX_STS=0x%08x mfgcfg[0]=0x%08x mfgcfg[1]=0x%08x\n",
         gpr13, lpState, txSts, rxSts, mfgSta, mfgSet);

  if (gpr13 == 0U) {
    printf("OpdMali: WARN GPUEB GPR13 magic is 0 (GPUEB not booted or handshake cleared); "
           "refusing to power GPU. Safe exit (no GHPM write, no reset).\n");
    return false;
  }
  if (!allowAnyMagic && gpr13 != kGpuebIpiMagic) {
    printf("OpdMali: WARN GPR13=0x%08x != expected IPI magic 0x%08x; refusing (pass opd_mali_any_magic=1 to override).\n",
           gpr13, kGpuebIpiMagic);
    return false;
  }
  fMagic = gpr13;
  printf("OpdMali: GPUEB IPI magic latched: 0x%08x\n", fMagic);
  return true;
}

int OpdMaliGpueb::sendIpi(const OpdGpuebIpiMsg &tx, OpdGpuebIpiMsg *rx, uint32_t timeoutMs)
{
  if (!rx || !fGprPage.va || !fMboxCtl.va) return -1;
  if (fMagic == 0U || tx.magic != fMagic) {
    printf("OpdMali: GPUEB IPI rejected: magic mismatch tx=0x%08x latched=0x%08x\n", tx.magic, fMagic);
    return -2;
  }
  // Hard safety: never allow COMMIT to target TARGET_STACK(2) on single-buck.
  if (tx.cmd_id == kCmdCommit && tx.target != kTargetGpu) {
    printf("OpdMali: GPUEB IPI refused unsafe COMMIT target=%u (single-buck only allows target=1)\n", tx.target);
    return -3;
  }

  // Bound timeout to [10ms, 2000ms] so a caller can never request an unbounded wait.
  if (timeoutMs < 10U) timeoutMs = 10U;
  if (timeoutMs > 2000U) timeoutMs = 2000U;

  const uint32_t chBit = kMboxGpufreqBit; // 1u << chan_id (GPUFREQ chan_id = 1) = 0x2
  const uint32_t txOff = kMbox0BaseInGprPage + kMboxGfTxOff;
  const uint32_t rxOff = kMbox0BaseInGprPage + kMboxGfRxOff;

  // Clear stale RX interrupt if present from an earlier sender (clear IRQ pending bit, no mailbox write).
  if ((mmioRead32(fMboxCtl.va, kMboxCtlRxSts) & chBit) != 0U) {
    mmioWrite32(fMboxCtl.va, kMboxCtlIrqClr, chBit);
  }

  // Bounded TX-busy check on TX_STS bit (mbox hw sets TX_STS bit while DMA mailbox has unsent frame).
  bool txReady = false;
  for (uint32_t i = 0; i < 5000U; ++i) { // max 5000 * 10us = 50ms
    if ((mmioRead32(fMboxCtl.va, kMboxCtlTxSts) & chBit) == 0U) {
      txReady = true;
      break;
    }
    IODelay(10);
  }
  if (!txReady) {
    printf("OpdMali: GPUEB mbox TX busy timeout (TX_STS=0x%08x)\n", mmioRead32(fMboxCtl.va, kMboxCtlTxSts));
    return -16; // -EBUSY
  }

  // Write 8 x 32-bit words into the GPUFREQ TX slot (byte offset 0x10 from mbox0 SRAM base).
  for (uint32_t i = 0; i < 8U; ++i) {
    mmioWrite32(fGprPage.va, txOff + i * 4U, reinterpret_cast<const uint32_t *>(&tx)[i]);
  }
  mmioBarrierSy(); // Ensure all TX words visible before ringing IRQ_SET
  mmioWrite32(fMboxCtl.va, kMboxCtlIrqSet, chBit);
  mmioBarrierSy();

  // Bounded poll of RX_STS bit1: up to timeoutMs milliseconds, sleeping 1ms per iteration.
  bool gotRx = false;
  for (uint32_t ms = 0; ms < timeoutMs; ++ms) {
    if ((mmioRead32(fMboxCtl.va, kMboxCtlRxSts) & chBit) != 0U) {
      gotRx = true;
      break;
    }
    IOSleep(1);
  }
  if (!gotRx) {
    printf("OpdMali: GPUEB IPI timeout cmd=%u target=%u after %u ms (RX_STS=0x%08x TX_STS=0x%08x) — returning error, no panic\n",
           tx.cmd_id, tx.target, timeoutMs, mmioRead32(fMboxCtl.va, kMboxCtlRxSts), mmioRead32(fMboxCtl.va, kMboxCtlTxSts));
    return -110; // -ETIMEDOUT
  }

  for (uint32_t i = 0; i < 8U; ++i) {
    reinterpret_cast<uint32_t *>(rx)[i] = mmioRead32(fGprPage.va, rxOff + i * 4U);
  }
  mmioWrite32(fMboxCtl.va, kMboxCtlIrqClr, chBit);
  return 0;
}

int OpdMaliGpueb::initSharedMem(bool zeroShared)
{
  if (fMagic == 0U || !fShared.va) return -2;

  if (zeroShared) {
    // Optional (boot-arg opd_mali_zero_shmem=1): clear ONLY the 16 KiB MEM_ID_GPUFREQ status page,
    // never the other 1.5 MiB reserved for other GPUEB IP blocks.
    for (uint32_t off = 0; off < kGpuebGpuFreqSize; off += 4U) {
      mmioWrite32(fShared.va, off, 0U);
    }
    mmioBarrierSy();
  }

  OpdGpuebIpiMsg tx = {};
  OpdGpuebIpiMsg rx = {};
  tx.magic = fMagic;
  tx.cmd_id = kCmdInitSharedMem;      // 0
  tx.target = kTargetDefault;         // 0
  tx.u.shared_mem.base = kGpuebSharedDramPhys; // 0x7fe70000ULL
  tx.u.shared_mem.size = kGpuebGpuFreqSize;    // 0x4000

  const int rc = sendIpi(tx, &rx, 1000U);
  const uint32_t shMagic = mmioRead32(fShared.va, kGfRegMagic);
  const uint32_t oppNum  = mmioRead32(fShared.va, kGfRegGpuOppNum);
  printf("OpdMali: INIT_SHARED_MEM base=0x%llx size=0x%x transport=%d rv=%d sh_magic=0x%08x opp_num=%u\n",
         static_cast<unsigned long long>(kGpuebSharedDramPhys), kGpuebGpuFreqSize,
         rc, static_cast<int>(rx.u.return_value), shMagic, oppNum);

  if (rc != 0) return rc;
  if (rx.u.return_value < 0) return static_cast<int>(rx.u.return_value);
  if (shMagic != kGpuebMemMagic) {
    printf("OpdMali: WARN shared magic 0x%08x != 0x%08x after INIT_SHARED_MEM (continuing to power_control check)\n",
           shMagic, kGpuebMemMagic);
  }
  return 0;
}

int OpdMaliGpueb::powerControl(bool on, int32_t *rvOut)
{
  OpdGpuebIpiMsg tx = {};
  OpdGpuebIpiMsg rx = {};
  tx.magic = fMagic;
  tx.cmd_id = kCmdPowerControl;       // 6
  tx.target = kTargetDefault;         // 0 (matches mainline gpueb_power.c and tb375fc)
  tx.u.power_state = on ? kPowerOn : kPowerOff;

  const int rc = sendIpi(tx, &rx, 1500U);
  const int32_t rv = rx.u.return_value;
  if (rvOut) *rvOut = rv;

  const uint32_t pwrCnt  = mmioRead32(fShared.va, kGfRegPowerCount);
  const uint32_t curFreq = mmioRead32(fShared.va, kGfRegFreqCurGpu);
  const uint32_t curVolt = mmioRead32(fShared.va, kGfRegVoltCurGpu);
  printf("OpdMali: power_control(%d) ret=%d rv=%d pwrCnt=%u freqCur=%u kHz voltCur=%u (raw)\n",
         on ? 1 : 0, rc != 0 ? rc : rv, static_cast<int>(rv), pwrCnt, curFreq, curVolt);

  if (rc != 0) return rc;
  if (rv < 0) return static_cast<int>(rv);
  return 0;
}

int OpdMaliGpueb::commitGpuOpp(uint32_t gpuOppIdx, int32_t *ackOut)
{
  if (gpuOppIdx >= kGpuebGpuOppCount) {
    printf("OpdMali: refusing GPU OPP idx=%u (valid range 0..%u for 6-entry working table)\n",
           gpuOppIdx, kGpuebGpuOppCount - 1U);
    return -22; // -EINVAL
  }

  OpdGpuebIpiMsg tx = {};
  OpdGpuebIpiMsg rx = {};
  tx.magic = fMagic;
  tx.cmd_id = kCmdCommit;             // 8 (never 7 = ACTIVE_SLEEP_CONTROL)
  tx.target = kTargetGpu;             // hardcoded 1 = single-buck GPU (never 2 = TARGET_STACK)
  tx.u.oppidx = static_cast<int32_t>(gpuOppIdx);

  const int rc = sendIpi(tx, &rx, 1500U);
  const int32_t ack = (rc == 0) ? rx.u.return_value : static_cast<int32_t>(rc);
  if (ackOut) *ackOut = ack;

  const uint32_t curFreq = mmioRead32(fShared.va, kGfRegFreqCurGpu);
  printf("OpdMali: COMMIT target=%u idx=%u transport=%d ack=%d freqCur=%u kHz\n",
         static_cast<unsigned>(kTargetGpu), gpuOppIdx, rc, static_cast<int>(ack), curFreq);

  if (rc != 0) return rc;
  if (rx.u.return_value < 0) return static_cast<int>(rx.u.return_value);
  return 0;
}

extern "C" {
volatile uint32_t opd_mali_mfgcfg_sta = 0;
volatile uint32_t opd_mali_bg3d_rc = 0;
}

int OpdMaliGpueb::holdBg3dGateOn()
{
  if (!fMfgcfg.va) { opd_mali_bg3d_rc = -1U; return -1; }
  // FIX (WP57): GATE_MFGCFG uses mtk_clk_gate_ops_setclr (non-inverted):
  // enable clock = write CLR (0x08) so STA bit0 becomes 0; write SET (0x04) GATES OFF clock!
  // Writing SET then reading GPU_ID while clock gated caused AXI external abort (SError esr 0xbe000011).
  const uint32_t staBefore = mmioRead32(fMfgcfg.va, kMfgcfgSta);
  const uint32_t setBefore = mmioRead32(fMfgcfg.va, kMfgcfgSet);
  mmioWrite32(fMfgcfg.va, 0x008U /* mfgcfg CLR offset */, kBg3dGateMask); // clear bit0 = ungate / clock ON
  IODelay(20);
  const uint32_t staAfter = mmioRead32(fMfgcfg.va, kMfgcfgSta);
  const uint32_t staRegAfter = mmioRead32(fMfgcfg.va, 0x008U);
  opd_mali_mfgcfg_sta = staAfter;
  printf("OpdMali: BG3D ungate via CLR(+8) sta=0x%08x->0x%08x (clr_reg=0x%08x, set=0x%08x)\n",
         (unsigned int)staBefore, (unsigned int)staAfter, (unsigned int)staRegAfter, (unsigned int)setBefore);
  if ((staAfter & kBg3dGateMask) != 0U) {
    printf("OpdMali: WARN BG3D STA bit0 still 1 (clock still GATED) — abort before GPU MMIO read\n");
    opd_mali_bg3d_rc = 1U;
    return 1;
  }
  opd_mali_bg3d_rc = 0U;
  return 0;
}
