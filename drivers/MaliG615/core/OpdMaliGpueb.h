// SPDX-License-Identifier: MIT
// OpdMaliGpueb.h — L0 GPUEB (GPU Energy Block / power-off-domain controller) IPI driver.
// Plain C++ class (no IOService metaclass) so it links cleanly into XNU with -force_load.

#ifndef OPD_MALI_GPUEB_H
#define OPD_MALI_GPUEB_H

#include <stdint.h>
#include "OpdMaliRegs.h"

class IOMemoryDescriptor;
class IOMemoryMap;

struct OpdMmioRegion {
  IOMemoryDescriptor *desc;
  IOMemoryMap        *map;
  uintptr_t          va;
  uint64_t           phys;
  uint32_t           size;

  OpdMmioRegion() : desc(nullptr), map(nullptr), va(0), phys(0), size(0) {}
};

class OpdMaliGpueb {
public:
  OpdMaliGpueb() = default;
  ~OpdMaliGpueb();

  // Maps GPR/mbox SRAM page (0x13c2f000), mbox ctrl (0x13c62000), GPUEB shared DRAM
  // status block (0x7fe70000, 0x4000) and MFG config (0x13fbf000). All non-cached.
  bool mapRegions();
  void unmapRegions();

  // Pure read-only probe: prints GPR13 magic, LP state, mbox status and mfgcfg raw values.
  // Writes NO registers. Latches magic into fMagic only when acceptable; otherwise returns false.
  bool probeAndLatchMagic(bool allowAnyMagic);

  uint32_t gpr13Magic() const { return fMagic; }
  uint32_t readGpr13Raw() const;
  uint32_t readMboxTxSts() const;
  uint32_t readMboxRxSts() const;

  // CMD_INIT_SHARED_MEM (cmd=0, target=0) pointing GPUEB at 0x7fe70000 (size 0x4000).
  // Does not write GPR13. zeroShared defaults to false (non-destructive to LK memory).
  int initSharedMem(bool zeroShared);

  // CMD_POWER_CONTROL (cmd=6, target=0, u.power_state = on ? 1 : 0).
  // Returns 0 on transport success and return_value >= 0; negative on timeout/error.
  int powerControl(bool on, int32_t *rvOut);

  // CMD_COMMIT (cmd=8) for GPU single-buck OPP. Target is hardwired to TARGET_GPU(1);
  // there is deliberately NO target parameter so TARGET_STACK(2) can never be sent.
  // gpuOppIdx must be in [0, kGpuebGpuOppCount) (working table 950..350 MHz; 5 = 350 MHz).
  int commitGpuOpp(uint32_t gpuOppIdx, int32_t *ackOut);

  // Holds BG3D clock gate on via mfgcfg +0x4 bit0 SET register (clock-enable direction only).
  // Reads back mfgcfg +0x0 STA. Returns 0 if STA bit0 reads 1, 1 if soft-warning (still nonzero check
  // left to GPU_ID read). Never touches 0x13f91030 or 0x13c60600.
  int holdBg3dGateOn();

  // Bounded 8-word (32 B) GPUEB mbox transaction on IPI_ID_GPUFREQ (chan_id = 1).
  // Returns 0 on RX completion, negative on timeout/busy/error. Never loops forever.
  int sendIpi(const OpdMali::OpdGpuebIpiMsg &tx, OpdMali::OpdGpuebIpiMsg *rx, uint32_t timeoutMs);

private:
  OpdMmioRegion fGprPage;   // 0x13c2f000, 0x1000 (covers GPR base 0x13c2fd1c and mbox SRAM 0x13c2fd80)
  OpdMmioRegion fMboxCtl;   // 0x13c62000, 0x1000
  OpdMmioRegion fShared;    // 0x7fe70000, 0x4000 (non-cached view of GPUEB shared DRAM)
  OpdMmioRegion fMfgcfg;    // 0x13fbf000, 0x1000
  uint32_t      fMagic = 0;
};

#endif // OPD_MALI_GPUEB_H
