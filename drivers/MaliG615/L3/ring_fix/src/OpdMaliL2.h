// SPDX-License-Identifier: MIT
// OpdMaliL2.h — L2 CSF CSG ring buffer + BO/GPU-VA mapping (LPAE) + first CS command stream test.
//
// Runs AFTER L0/L1 GLB_PING succeeded (opd_mali_diag_ping_ok == 1 or opd_mali_diag_result == 300).
// Never panics, never resets the GPU/MCU, every poll loop has a bounded iteration/time cap.
// All BOs, page tables, interface aliases, and MMIO mappings are retained for MCU lifetime.

#ifndef OPD_MALI_L2_H
#define OPD_MALI_L2_H

#include <stdint.h>
#include <stddef.h>
#include "OpdMaliRegs.h"

// ---------------------------------------------------------------------------
// Result codes (opd_mali_l2_result; read negative values as int32_t)
//   0    : not run yet
//   300  : CSG START + CS stream submitted AND GPU executed 5-instruction stream,
//          writing both expected magic words to target BO (verified by CPU).
//   200  : CSG started/acked and ring submitted, but GPU magic completion not confirmed
//          within timeout (ring/BO mapped OK, submit incomplete).
//   100  : context + LPAE AS1 + BO mappings established (AS1 enabled OK); intermediate
//          state before CSG start, or UAPI context initialized without job run.
//   negative: stage-specific error code (see result.json and .cpp switch)
//     -900 L1 GLB_PING not ready (no MMIO touched)
//     -901 GPU MMIO mapping failed
//     -902 AS0 page-table walk / shared-section physical mapping failed
//     -903 requested AS slot not present in GPU_AS_PRESENT (or asSlot invalid)
//     -904 BO allocation / prepare / physical segment (<4 GiB) failed
//     -905 LPAE L3 slot already occupied / non-table descriptor / VA window overflow
//     -906 AS_COMMAND_UPDATE stuck active (detail = AS_STATUS)
//     -907 CSG/CS firmware interface discovery or bounds check failed (detail = offending field)
//     -920 kernel_thread_start failed
//     -921 CS slot interface setup failed
//     -922 CSG START + ENDPOINT_CONFIG not acked in 100 ms (detail = CSG output->ack)
//     -923 CS fault or fatal exception word nonzero during job execution (detail = fault word)
//     -924 ring buffer space exhausted for another test command block
//     -925 UAPI BO handle invalid / size invalid / handle table full
// ---------------------------------------------------------------------------

extern "C" {
// Synchronous test entry (runs in caller thread, bounded worst-case < ~1.5 s).
// Idempotent: only the first caller executes; later calls return immediately.
void opd_mali_l2_run_test(void);

// Asynchronous test entry: spawns a kernel_thread and returns immediately.
// Idempotent (atomic CAS, only one run ever starts). Caller must ensure L1 already finished
// GLB_PING (otherwise test sets -900 and done=1 cleanly).
void opd_mali_l2_start_async(void);

// Convenience async entry for bsd_init.c concurrent bring-up: spawns a worker that bounded-polls
// opd_mali_diag_ping_ok / opd_mali_diag_result for up to 3000 ms (10 ms steps, no MMIO touched while
// waiting) and starts the L2 test as soon as L1 GLB_PING succeeds. If L1 fails or times out, sets
// opd_mali_l2_result = -900, opd_mali_l2_done = 1 and exits without touching GPU MMIO.
void opd_mali_l2_start_after_l1(void);

// Optional context override BEFORE calling run/start_async. Defaults:
//   csgSlot=0, csSlot=0, asSlot=1 (AS0 is MCU-only and refused), gpuVaBase=0x05000000.
// gpuVaBase must be 2 MiB-aligned inside [0x04000000, 0x06000000) so it never collides
// with L1's firmware sections and fits L1's preallocated L2[32..47] L3 tables.
void opd_mali_l2_set_options(uint32_t csgSlot, uint32_t csSlot, uint32_t asSlot, uint32_t gpuVaBase);

// Exports for QR summary / debugger reads (no MMIO access needed).
extern volatile uint32_t opd_mali_l2_result;    // 0 initial; 100/200/300 or negative (int32_t view)
extern volatile uint32_t opd_mali_l2_stage;     // last stage entered (see below)
extern volatile uint32_t opd_mali_l2_detail;    // status/ack/fault word (see result.json)
extern volatile uint32_t opd_mali_l2_done;      // 1 once finished/failed and MMIO is no longer touched

// Extra read-only telemetry (all plain volatile uint32_t, debugger/QR friendly):
extern volatile uint32_t opd_mali_l2_csg_ack;   // CSG output->ack after start
extern volatile uint32_t opd_mali_l2_cs_ack;    // CS output->ack after submit
extern volatile uint32_t opd_mali_l2_cs_fault;  // CS output->fault (offset 128)

// UAPI stub C ABI (OpdMaliUapiStub.cpp) for future IOUserClient / syscall exposure:
//   opd_mali_bo_alloc_map: size in bytes (rounded up to 4 KiB, <= window), flags reserved (0).
//     On success returns 0 and sets *outHandle, *outGpuVa. BO is wired and mapped into
//     the shared LPAE tree used by AS0 (MCU VM) and AS1.
//   opd_mali_bo_unmap: invalidates the handle for future submit_test calls. For safety the
//     underlying GPU PTEs and physical pages are NEVER freed/released while MCU is alive.
//   opd_mali_submit_test: submits the 5-instruction write-magic CS stream into an allocated
//     BO handle (or 0xFFFFFFFF to use the L2 default target BO), bounded timeoutMs (<=2000 ms).
//     Returns 300 on verified GPU write completion (consistent with opd_mali_l2_result),
//     200 if submitted but completion not observed, negative on error.
int32_t opd_mali_bo_alloc_map(uint64_t size, uint32_t flags, uint32_t *outHandle, uint64_t *outGpuVa);
int32_t opd_mali_bo_unmap(uint32_t handle);
int32_t opd_mali_submit_test(uint32_t handle, uint32_t timeoutMs);

// L2Fix additions (pure C ABI, optional for callers):
//   opd_mali_submit_both: same submit engine as opd_mali_submit_test, but writes (c0, c1)
//     instead of fixed (0xc0ffee01, 0x600dcafe). Target words are pre-cleared to (~c0, ~c1)
//     via non-cached aliases so a positive 300 result proves THIS submission landed.
//   opd_mali_ring_counters: reads live hardware/host ring insert (qin+0) and extract
//     (qout+0) byte counters (monotonic 64-bit values, never wrapped).
//   opd_mali_l2_terminate_group: bounded terminate of L2 CSG slot (no-op if not started);
//     subsequent submit calls restart CSG cleanly with preserved monotonic ring counters.
int32_t opd_mali_submit_both(uint32_t handle, uint32_t c0, uint32_t c1, uint32_t timeoutMs);
void opd_mali_ring_counters(uint64_t *outInsert, uint64_t *outExtract);
void opd_mali_l2_terminate_group(void);
}

// Stage numbers (opd_mali_l2_stage)
enum {
  kL2StageIdle       = 0,
  kL2StageMmioMapped = 1,
  kL2StageSharedMap  = 2,
  kL2StageBoMapped   = 3,
  kL2StageAs1Enabled = 4,
  kL2StageGlbConfig  = 5,
  kL2StageCsgStarted = 6,
  kL2StageSubmitted  = 7,
  kL2StageFinished   = 8
};

// ---------------------------------------------------------------------------
// Firmware interface structs — exact layout verified against panthor_fw.h via
// native offsetof/sizeof check (L2_work/verify_layout.c output), v2.5.0 interface.
// Use 32-bit volatile accessors on NC mappings (never 64-bit str/ldr pairs on NC memory).
// ---------------------------------------------------------------------------

struct L2CsgInputIface {
  uint32_t req;               // 0x00
  uint32_t ack_irq_mask;      // 0x04
  uint32_t doorbell_req;      // 0x08 (queue doorbell toggle bitmask)
  uint32_t cs_irq_ack;        // 0x0c
  uint32_t reserved1[4];      // 0x10..0x20
  uint64_t allow_compute;     // 0x20
  uint64_t allow_fragment;    // 0x28
  uint32_t allow_other;       // 0x30 (tiler allow mask)
  uint32_t endpoint_req;      // 0x34 (iface < 4.0)
  uint64_t endpoint_req2;     // 0x38 (iface >= 4.0)
  uint64_t suspend_buf;       // 0x40
  uint64_t protm_suspend_buf; // 0x48
  uint32_t config;            // 0x50 = address space slot number (AS id)
  uint32_t iter_trace_config; // 0x54
};
static_assert(sizeof(L2CsgInputIface) == 88, "L2CsgInputIface size must be 88");
static_assert(offsetof(L2CsgInputIface, allow_compute) == 0x20, "allow_compute off");
static_assert(offsetof(L2CsgInputIface, allow_other) == 0x30, "allow_other off");
static_assert(offsetof(L2CsgInputIface, endpoint_req) == 0x34, "endpoint_req off");
static_assert(offsetof(L2CsgInputIface, suspend_buf) == 0x40, "suspend_buf off");
static_assert(offsetof(L2CsgInputIface, protm_suspend_buf) == 0x48, "protm_suspend_buf off");
static_assert(offsetof(L2CsgInputIface, config) == 0x50, "csg config off");

struct L2CsgOutputIface {
  uint32_t ack;                      // 0x00
  uint32_t reserved1;                // 0x04
  uint32_t doorbell_ack;             // 0x08
  uint32_t cs_irq_req;               // 0x0c
  uint32_t status_endpoint_current;  // 0x10
  uint32_t status_endpoint_req;      // 0x14
  uint32_t status_state;             // 0x18
  uint32_t resource_dep;             // 0x1c
};
static_assert(sizeof(L2CsgOutputIface) == 32, "L2CsgOutputIface size must be 32");
static_assert(offsetof(L2CsgOutputIface, doorbell_ack) == 8, "csg doorbell_ack off");

struct L2CsInputIface {
  uint32_t req;               // 0x00
  uint32_t config;            // 0x04 (priority bits[3:0], doorbell bits[15:8])
  uint32_t reserved1;         // 0x08
  uint32_t ack_irq_mask;      // 0x0c
  uint64_t ringbuf_base;      // 0x10
  uint32_t ringbuf_size;      // 0x18
  uint32_t reserved2;         // 0x1c
  uint64_t heap_start;        // 0x20
  uint64_t heap_end;          // 0x28
  uint64_t ringbuf_input;     // 0x30 (qin GPU VA, MCU shared window)
  uint64_t ringbuf_output;    // 0x38 (qout GPU VA, MCU shared window)
  uint32_t instr_config;      // 0x40
  uint32_t instrbuf_size;     // 0x44
  uint64_t instrbuf_base;     // 0x48
  uint64_t instrbuf_offset_ptr; // 0x50
};
static_assert(sizeof(L2CsInputIface) == 88, "L2CsInputIface size must be 88");
static_assert(offsetof(L2CsInputIface, ringbuf_base) == 0x10, "ringbuf_base off");
static_assert(offsetof(L2CsInputIface, ringbuf_size) == 0x18, "ringbuf_size off");
static_assert(offsetof(L2CsInputIface, ringbuf_input) == 0x30, "ringbuf_input off");
static_assert(offsetof(L2CsInputIface, ringbuf_output) == 0x38, "ringbuf_output off");

struct L2CsOutputIface {
  uint32_t ack;                      // 0x00
  uint32_t reserved1[15];            // 0x04..0x40
  uint64_t status_cmd_ptr;           // 0x40
  uint32_t status_wait;              // 0x48
  uint32_t status_req_resource;      // 0x4c
  uint64_t status_wait_sync_ptr;     // 0x50
  uint32_t status_wait_sync_value;   // 0x58
  uint32_t status_scoreboards;       // 0x5c
  uint32_t status_blocked_reason;    // 0x60
  uint32_t status_wait_sync_value_hi;// 0x64
  uint32_t reserved2[6];             // 0x68..0x80
  uint32_t fault;                    // 0x80
  uint32_t fatal;                    // 0x84
  uint64_t fault_info;               // 0x88
  uint64_t fatal_info;               // 0x90
  uint32_t reserved3[10];            // 0x98..0xc0
  uint32_t heap_vt_start;            // 0xc0
  uint32_t heap_vt_end;              // 0xc4
  uint32_t reserved4;                // 0xc8
  uint32_t heap_frag_end;            // 0xcc
  uint64_t heap_address;             // 0xd0
};
static_assert(sizeof(L2CsOutputIface) == 216, "L2CsOutputIface size must be 216");
static_assert(offsetof(L2CsOutputIface, fault) == 0x80, "cs fault off");
static_assert(offsetof(L2CsOutputIface, fatal) == 0x84, "cs fatal off");

// CSF CS instruction encoding verified on MT6897 Mali-G615 MC6 (redwood_mtkgpu.c:569-600).
// A ring entry is one 64-bit instruction: (op << 56) | (data & 0x00ffffffffffffff).
#define OPD_L2_CS_INSTR(op, data) ((static_cast<uint64_t>(op) << 56) | (static_cast<uint64_t>(data) & 0x00ffffffffffffffULL))
constexpr uint32_t kL2CsOpMove48        = 1U;   // MOVE48 dst pair (regIdx << 48) | imm48
constexpr uint32_t kL2CsOpMove32        = 2U;   // MOVE32 dst reg (regIdx << 48) | imm32
constexpr uint32_t kL2CsOpWait          = 3U;   // WAIT scoreboard mask (0xff << 16)
constexpr uint32_t kL2CsOpStoreMultiple = 21U;  // STORE_MULTIPLE r0..r1 -> [r2:r3]

// Protocol constants from panthor_fw.h / panthor_sched.c (verified line numbers in result.json).
constexpr uint32_t kL2CsgStateMask      = 0x7U;
constexpr uint32_t kL2CsgStateTerminate = 0U;
constexpr uint32_t kL2CsgStateStart     = 1U;
constexpr uint32_t kL2CsgEndpointConfig = (1U << 4);   // CSG_ENDPOINT_CONFIG (in CSG_REQ_MASK)
constexpr uint32_t kL2CsgDoorbellReqBit = (1U << 30);  // event bit only, NOT in CSG_REQ_MASK

constexpr uint32_t kL2CsStateMask       = 0x7U;
constexpr uint32_t kL2CsStateStart      = 1U;
constexpr uint32_t kL2CsIdleSyncWait    = (1U << 8);   // CS_IDLE_SYNC_WAIT
constexpr uint32_t kL2CsIdleEmpty       = (1U << 10);  // CS_IDLE_EMPTY

constexpr uint32_t kL2GlbCfgAllocEn       = (1U << 2);
constexpr uint32_t kL2GlbCfgPoweroffTimer = (1U << 3);
constexpr uint32_t kL2GlbCfgProgressTimer = (1U << 1);
constexpr uint32_t kL2GlbIdleEn           = (1U << 10);
constexpr uint32_t kL2GlbCounterEn        = (1U << 7);

// Verified byte offsets in global input/output ifaces (panthor_fw_global_input_iface):
// idle_timer is at 0x80 (NOT 0x7c as in OpdMaliRegs.h's CsfGlobalInputIface — panthor_fw.h
// includes perfcnt_csf_enable making idle_timer offset 128 and sizeof=136).
constexpr uint32_t kL2GlbInReq           = 0x00U;
constexpr uint32_t kL2GlbInAckIrqMask    = 0x04U;
constexpr uint32_t kL2GlbInDoorbellReq   = 0x08U;
constexpr uint32_t kL2GlbInProgressTimer = 0x10U;
constexpr uint32_t kL2GlbInPoweroffTimer = 0x14U;
constexpr uint32_t kL2GlbInCoreEnMask    = 0x18U;
constexpr uint32_t kL2GlbInIdleTimer     = 0x80U;
constexpr uint32_t kL2GlbOutAck          = 0x00U;
constexpr uint32_t kL2GlbOutDoorbellAck  = 0x08U;
constexpr uint32_t kL2GlbOutHaltStatus   = 0x10U;

constexpr uint32_t kL2RingSizeBytes      = 0x4000U;    // 16 KiB (power of 2, 4K..64K per panthor_sched.c:3530)
// L2Fix: each ring job occupies one whole 64-byte cache line (8 instructions: 5 real + 3 NOP pad),
// 64-byte aligned and modulo ring size — never shares a prefetched 64B line with an unwritten job
// (panthor_sched.c:97 NUM_INSTRS_PER_CACHE_LINE=8, 3282-3303 ALIGN to cache line, 3167 copy wrap).
constexpr uint32_t kL2RingBlockBytes     = 64U;
constexpr uint32_t kL2TargetMagic0       = 0xc0ffee01U;
constexpr uint32_t kL2TargetMagic1       = 0x600dcafeU;
constexpr uint32_t kL2DefaultTargetHandle = 0xFFFFFFFFU;

// C++ internal helpers shared with OpdMaliUapiStub.cpp (same static library).
namespace OpdMaliL2 {
int uapiBoAllocMap(uint64_t size, uint32_t flags, uint32_t *outHandle, uint64_t *outGpuVa);
int uapiBoUnmap(uint32_t handle);
int uapiSubmitTest(uint32_t handle, uint32_t timeoutMs);
int uapiSubmitBoth(uint32_t handle, uint32_t c0, uint32_t c1, uint32_t timeoutMs);
}

#endif // OPD_MALI_L2_H
