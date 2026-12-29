// SPDX-License-Identifier: BSD-2-Clause-Patent
// P0 link stubs for OPD2405.
//
// The macOS 27.3 XNU patch series and the selected ArmCpu component reference hooks that belong
// to components this board does not select yet (sheng-platform-power, BootUiTraceProbe, the
// owner-root storage stack, the prelinked corecrypto provider). A static kernel link still has to
// resolve every weak_import, so each missing name gets a zero-valued definition here. All of them
// are weak, so a component that later provides the real symbol wins, and all of them leave the
// paths that use them inert:
//   - owner-root: native_owner_root_accepted stays 0 and the device stays NODEV, so
//     openat_dprotected_np keeps returning EAUTH as before;
//   - GPU addon: native_gpu_addon_stage stays 0, so the addon mount never runs;
//   - corecrypto: source_corecrypto14_original() returns NULL, so OSKext::start never matches it
//     and the original startfunc runs; start_once() is never called;
//   - ArmCpu: the platform hooks start as NULL/0 (platform sleep and GPU-render checks decline).
//
// These are P0 (kernel boot / SMP / log) placeholders, not drivers.

typedef unsigned int uint32_t;
typedef int int32_t;

/* ---- bsd/kern/kern_exit.c: BootUiTraceProbe's exit() tracer ----
 * Strong on purpose: the reference is weak_import, and ld64 with chained fixups turns a weak_import
 * function reference into a BIND_SPECIAL_DYLIB_WEAK_LOOKUP chained import even when a weak definition
 * exists; XnuPrelink's kc_image does not accept chained imports. A strong definition binds directly. */
void native_exit_trace(int pid, const char *name, int status);
void native_exit_trace(int pid, const char *name, int status)
{
	(void)pid;
	(void)name;
	(void)status;
}

/* ---- bsd/vfs/mac_vfs.c: GPU addon union-view switch (defined under XNU_OWNER_DATA_MOUNT) ---- */
__attribute__((weak)) volatile int native_gpu_addon_stage = 0;

/* ---- bsd/vfs/vfs_syscalls.c: owner-verified root globals (defined under XNU_OWNER_ROOT_TRUST) ---- */
__attribute__((weak)) volatile int native_owner_root_accepted = 0;
__attribute__((weak)) volatile int32_t native_owner_root_mount_device = -1; /* NODEV */

/* ---- libkern/c++/OSKext.cpp: source_corecrypto14_original / _start_once are defined by
 * prng_random.c, which compiles with XNU_SOURCE_CORECRYPTO14 under CRYPTO_BOOTSTRAP="source". ---- */

/* ---- drivers/ArmCpu/ArmCpu.cpp: platform sleep / idle and render-state hooks ---- */
__attribute__((weak)) void (*arm64_platform_sleep_hook)(int boot_cpu) = (void (*)(int))0;

__attribute__((weak)) int (*arm64_platform_idle_enter_hook)(unsigned int cpu_id, int no_local_timer,
                                                            int (*migrate_local_timers)(void)) =
    (int (*)(unsigned int, int, int (*)(void)))0;

__attribute__((weak)) void (*arm64_platform_idle_resume_hook)(unsigned int cpu_id) =
    (void (*)(unsigned int))0;

__attribute__((weak)) volatile uint32_t native_legacy_panel_off = 0;
__attribute__((weak)) volatile uint32_t sheng_system_sleeping = 0;

/* Strong for the same weak_import / chained-import reason as native_exit_trace. */
_Bool sheng_sched_has_active_gpu_render(void);
_Bool sheng_sched_has_active_gpu_render(void)
{
	return 0;
}
