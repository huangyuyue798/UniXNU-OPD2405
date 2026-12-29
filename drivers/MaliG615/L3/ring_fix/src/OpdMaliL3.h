// SPDX-License-Identifier: MIT
// OpdMaliL3.h — L3 multi-BO isolation + sustained CSF submit stress C interface.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Async entry: CAS-idempotent (shared guard with run_sync), spawns kernel_thread worker
// that polls up to 10s for L2 (opd_mali_l2_done==1 && opd_mali_l2_result==300) without
// touching GPU MMIO, then runs L3 stages and sets opd_mali_l3_done=1.
void opd_mali_l3_start_after_l2(void);

// Sync entry: same CAS guard, runs L3 (including bounded L2 wait) on caller thread.
void opd_mali_l3_run_sync(void);

extern volatile uint32_t opd_mali_l3_result;  // 0 running; 300 all pass (incl. 256/256 + restart cycle); 200 iso OK but 256/256 not reached; neg error
extern volatile uint32_t opd_mali_l3_done;    // 1 when finished and MMIO no longer touched
extern volatile uint32_t opd_mali_l3_bo_cnt;  // BOs allocated (target 16 x 64 KiB)
extern volatile uint32_t opd_mali_l3_iso_ok;  // BOs verified isolated (own cookie + all neighbor words zero)
extern volatile uint32_t opd_mali_l3_ok;      // sustained submits returning 300
extern volatile uint32_t opd_mali_l3_fail;    // sustained submits not returning 300
extern volatile uint32_t opd_mali_l3_min_us;
extern volatile uint32_t opd_mali_l3_avg_us;
extern volatile uint32_t opd_mali_l3_max_us;
extern volatile uint32_t opd_mali_l3_fault;   // MMU/AS/CS fault status word (0 on clean pass)
extern volatile uint32_t opd_mali_l3_stage;   // debug stage (0 idle..6 done)
extern volatile uint32_t opd_mali_l3_detail;  // sub-error detail word

#ifdef __cplusplus
}
#endif
