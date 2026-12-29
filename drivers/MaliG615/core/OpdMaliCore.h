// SPDX-License-Identifier: MIT
// OpdMaliCore.h — L0+L1 Mali-G615 CSF bring-up driver (GPUEB power -> GPU_ID -> soft reset ->
// L2 power on -> LPAE AS0 page tables -> CSF MCU AUTO boot -> GLB_PING doorbell).
//
// Default behavior (no boot-arg): opd_mali_probe_entry() prints exactly one idle line and returns.
// Boot-args:
//   -opd_mali_probe          Enable L0+L1 bring-up (stage 3 by default), run in a worker thread.
//   opd_mali_stage=N         Optional stage override: 1=GPUEB power only, 2=+COMMIT/GPU_ID, 3=+CSF GLB_PING.
//   opd_mali_opp=N           Optional GPU OPP working-table index 0..5 (default 5 = 350 MHz safe OPP).
//   opd_mali_any_magic=1     Allow non-zero GPR13 magic other than 0x02812969 (default: refuse).
//   opd_mali_zero_shmem=1    Zero only the 16 KiB MEM_ID_GPUFREQ shared page before INIT_SHARED_MEM.
//   opd_mali_any_gpuid=1     Bypass GPU_ID 0xb8a3 prefix check (not recommended).

#ifndef OPD_MALI_CORE_H
#define OPD_MALI_CORE_H

#include <stdint.h>
#include "OpdMaliGpueb.h"

struct OpdMaliOptions {
  uint32_t stage          = 3; // 1=GPUEB power, 2=+GPU_ID, 3=+CSF MCU + GLB_PING
  uint32_t gpuOppIdx      = OpdMali::kDefaultBootGpuOpp; // 5 (350 MHz)
  bool     allowAnyMagic  = false;
  bool     zeroShared     = false;
  bool     allowAnyGpuId  = false;
};

class OpdMaliCore {
public:
  OpdMaliCore() = default;
  ~OpdMaliCore() = delete; // Intentionally never deleted once MCU/AS0 is live (arena must stay wired).

  int run(const OpdMaliOptions &opt);

  uint32_t lastGpuId() const { return fLastGpuId; }
  bool     pingOk() const { return fPingOk; }

private:
  int  softResetAndPowerL2();
  int  bootCsfMcu();

  uint64_t *pageTableL3ForIndex(uint32_t l2Idx);
  uint8_t  *arenaPagePtr(uint32_t pageIdx);

  static void cleanDcacheToPoC(const void *addr, uint32_t size);
  static void cleanInvDcacheToPoC(const void *addr, uint32_t size);

  OpdMaliGpueb fGpueb;
  OpdMmioRegion fGpuRegs; // 0x13000000, 0x90000 (non-cached)

  // Arena descriptor and physical-page cache are member state on a never-deleted object so that
  // the 4 KiB GPU page tables and CSF code/data pages remain wired for the entire MCU lifetime.
  IOMemoryDescriptor *fArenaDesc = nullptr;
  uint8_t            *fArenaVa   = nullptr;
  uint64_t            fPagePa[OpdMali::kCsfArenaTotalPages] = {};

  uint32_t fSharedArenaByteOff = 0;  // offset of shared section inside fArenaVa
  uint32_t fSharedSectionSize  = 0;  // byte length of shared section
  uint32_t fLastGpuId          = 0;
  bool     fPingOk             = false;
};

extern "C" {
// Non-blocking entry hook for mainline XNU (e.g. bsd_init.c).
// Idle without -opd_mali_probe / opd_mali_probe; with it, spawns a worker thread and returns.
void opd_mali_probe_entry(void);
// Synchronous full probe (caller supplies execution context, must be a sleepable thread).
int opd_mali_bringup_sync(void);

// Diagnostic counters readable via debugger without touching MMIO.
extern volatile int32_t  opd_mali_diag_result;
extern volatile uint32_t opd_mali_diag_stage;
extern volatile uint32_t opd_mali_diag_gpr13;
extern volatile uint32_t opd_mali_diag_gpuid;
extern volatile uint32_t opd_mali_diag_ping_ok;
}

#endif // OPD_MALI_CORE_H
