// SPDX-License-Identifier: BSD-2-Clause-Patent
// Support hooks, strong weak-import stubs, metaclass registration and board probe/nub
// for OpdGopDisplay on OPD2405 (MT6897, macOS 27.3 26C5035r).
//
// Two integration paths are supported:
//  1. Existing UniXNU bsd_init.c hooks: set XNU_NATIVE_LEGACY_DISPLAY=1 and link this archive.
//     bsd_init() calls native_legacy_display_probe() (when offline-mobile-graphics-load=1 and
//     offline-legacy-register=1), and bsd_autoconf() calls native_legacy_display_late_probe()
//     after IOKitBSDInit(). Our late probe also auto-initializes the early part if the early
//     entry was not called, so linking + XNU_NATIVE_LEGACY_DISPLAY=1 is sufficient (disable
//     with boot-arg opd-gop-disable=1).
//  2. Explicit C entry: opd_gop_display_start() (idempotent, returns 0 on success).
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>

extern "C" kmod_info_t g_kernel_kmod_info;

// In OpdGopDisplay.o (kept out of __DATA,__mod_init_func; globalized by build script).
extern "C" void opd_gop_display_static_init(void) __asm__("__GLOBAL__sub_I_OpdGopDisplay.cpp");
extern "C" IOService *opd_gop_display_allocate(void);

// Original family surface factory functions, bound to original collection addresses by
// opd-bindings.o / opd-addresses.o (addresses come from abi/legacy-display-26C5035r.json).
extern "C" OSObject *native_legacy_surface_create(OSObject *, void *, OSDictionary *);
extern "C" IOReturn native_legacy_surface_allocate(OSObject *);
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *), native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *), native_legacy_surface_planes(OSObject *);

// Exported diagnostic counters/state for lldb / memory inspection.
extern "C" {
volatile uint32_t opd_gop_stage = 0, opd_gop_dt_attached = 0;
volatile int opd_gop_last_error = 0;
volatile uint32_t opd_gop_swaps_accepted = 0, opd_gop_swaps_rejected = 0, opd_gop_last_reject_reason = 0;
volatile uint32_t opd_gop_transfers_ok = 0, opd_gop_transfers_fail = 0;
volatile uint32_t opd_gop_retired_count = 0, opd_gop_vsync_events = 0;
volatile uint64_t opd_gop_copy_ticks_last = 0, opd_gop_copy_bytes_last = 0, opd_gop_copy_ticks_max = 0;
volatile uint64_t opd_gop_fb_base = 0, opd_gop_fb_bytes = 0;
volatile uint32_t opd_gop_fb_width = 0, opd_gop_fb_height = 0;
volatile uint64_t opd_gop_fb_stride = 0;
}

static IOService *gPendingDisplay = nullptr;
static IOService *gActiveDisplay = nullptr;
IOService *gOpdActiveNub = nullptr;
static volatile int gMetaInitDone = 0;

static unsigned opdSupArgU32(const char *name, unsigned defVal) {
    unsigned v = defVal;
    PE_parse_boot_argn(name, &v, int(sizeof(v)));
    return v;
}
static uint64_t opdSupArg64(const char *name, uint64_t defVal) {
    uint64_t v = defVal;
    PE_parse_boot_argn(name, &v, int(sizeof(v)));
    return v;
}

// Strong definitions for weak_import hooks referenced by OpdGopDisplay.o, so no undefined
// weak imports remain for static arm64e XNU link / XnuPrelink.
extern "C" {
int native_gpu_trace_enabled(void) { return 0; }
void native_gpu_trace_record(uint32_t, uint32_t, const uint64_t *, uint32_t) {}
uint32_t native_gpu_trace_snapshot(void *, uint32_t) { return 0; }
bool native_adreno_fences(uint32_t *, uint32_t *) { return false; }
bool native_adreno_fences_detail(uint32_t *, uint32_t *, uint32_t *) { return false; }
uint32_t native_ufs_dpu_map(unsigned, const uint64_t *, unsigned) { return 0; }
volatile uint32_t native_ufs_dpu_state = 0;
}

// Backend guard (only referenced if NATIVE_LEGACY_LEAVES or explicit guard path emits it).
extern "C" __attribute__((noreturn)) void native_legacy_backend_guard(unsigned slot, void *object, void *caller) {
    panic("OpdGopDisplay: unclassified backend guard slot=%u obj=%p caller=%p stage=%u",
          slot, object, caller, opd_gop_stage);
}

// --- Family surface allocation helper used by installDefaultSurface() in generated ABI header ---
extern "C" OSObject *native_legacy_default_surface_create(OSObject *root, uint32_t width, uint32_t height) {
    if (!root || !width || !height || width > 16384 || height > 16384) return nullptr;
    const uint64_t stride = (uint64_t(width) * 4 + 127) & ~uint64_t(127);
    const uint64_t bytes = (stride * height + 16383) & ~uint64_t(16383);
    OSDictionary *properties = OSDictionary::withCapacity(6);
    if (!properties) return nullptr;
    const char *keys[] = {"IOSurfaceWidth", "IOSurfaceHeight", "IOSurfaceBytesPerRow",
                          "IOSurfaceBytesPerElement", "IOSurfacePixelFormat", "IOSurfaceAllocSize"};
    const uint64_t values[] = {width, height, stride, 4, 0x42475241, bytes};
    bool valid = true;
    for (unsigned i = 0; i < 6 && valid; ++i) {
        OSNumber *number = OSNumber::withNumber(values[i], 64);
        valid = number && properties->setObject(keys[i], number);
        if (number) number->release();
    }
    OSObject *surface = valid ? native_legacy_surface_create(root, nullptr, properties) : nullptr;
    properties->release();
    if (!surface) { IOLog("OpdGopDisplay: default surface create failed\n"); return nullptr; }
    IOReturn status = native_legacy_surface_allocate(surface);
    IOMemoryDescriptor *memory = native_legacy_surface_descriptor(surface);
    valid = status == kIOReturnSuccess && memory && memory->getLength() >= bytes &&
            native_legacy_surface_width(surface) == width && native_legacy_surface_height(surface) == height &&
            native_legacy_surface_stride(surface) == stride && native_legacy_surface_format(surface) == 0x42475241 &&
            native_legacy_surface_planes(surface) == 0;
    IOLog("OpdGopDisplay: default surface %p status=0x%x valid=%u %ux%u stride=%llu bytes=%llu\n",
          surface, (unsigned)status, valid ? 1u : 0u, width, height, (unsigned long long)stride, (unsigned long long)bytes);
    if (!valid) { surface->release(); return nullptr; }
    return surface;
}

// Allocation-size getter is not among original IOSurface bindings: bound by descriptor length.
extern "C" uint64_t native_legacy_surface_allocation(OSObject *surface) {
    IOMemoryDescriptor *memory = native_legacy_surface_descriptor(surface);
    return memory ? memory->getLength() : 0;
}

// --- Observation hooks required by OpdGopDisplay.cpp ---
extern "C" {
bool native_legacy_gop_mapping_observed(IOService *, IOMemoryMap *map, uint32_t width, uint32_t height) {
    if (!map || !map->getVirtualAddress()) return false;
    IOLog("OpdGopDisplay: GOP mapped VA=0x%llx PA=0x%llx len=0x%llx logical=%ux%u\n",
          (unsigned long long)map->getVirtualAddress(), (unsigned long long)map->getPhysicalAddress(),
          (unsigned long long)map->getLength(), width, height);
    return true;
}
void native_legacy_registration_observed(IOService *display) {
    if (opd_gop_stage < 10) opd_gop_stage = 9;
    IOLog("OpdGopDisplay: service registered (%p)\n", display);
}
void native_legacy_swap_stage(unsigned stage) { (void)stage; }
void native_legacy_client_enter(task_t task, uint32_t type) { (void)task; (void)type; }
void native_legacy_client_observed(IOReturn status, IOUserClient *client) {
    if (status != kIOReturnSuccess)
        IOLog("OpdGopDisplay: newUserClient failed status=0x%x\n", (unsigned)status);
    (void)client;
}
void native_legacy_pm_observed(unsigned stage, IOReturn status, unsigned long ordinal) {
    IOLog("OpdGopDisplay: PM obs stage=%u status=0x%x ord=%lu\n", stage, (unsigned)status, ordinal);
}
void native_legacy_frame_observed(unsigned kind, uint64_t count, uint64_t minx, uint64_t miny, uint64_t maxx, uint64_t maxy) {
    static volatile uint32_t logged = 0;
    uint32_t n = __sync_fetch_and_add(&logged, 1);
    if (n < 8) IOLog("OpdGopDisplay: frame kind=%u lit=%llu rect=(%llu,%llu)-(%llu,%llu)\n",
                     kind, (unsigned long long)count, (unsigned long long)minx,
                     (unsigned long long)miny, (unsigned long long)maxx, (unsigned long long)maxy);
}
void native_legacy_frame_colors_observed(const uint32_t *colors, const uint64_t *counts, uint64_t other) {
    (void)colors; (void)counts; (void)other;
}
void native_legacy_swap_validation_observed(bool accepted, unsigned reason, const void *, const void *) {
    if (accepted) opd_gop_swaps_accepted = opd_gop_swaps_accepted + 1;
    else {
        opd_gop_swaps_rejected = opd_gop_swaps_rejected + 1;
        opd_gop_last_reject_reason = reason;
    }
}
void native_legacy_surface_rejected(uint64_t w, uint64_t h, uint32_t fmt, uint32_t planes,
                                    uint64_t stride, uint64_t alloc, uint64_t descBytes) {
    static volatile uint32_t logged = 0;
    uint32_t n = __sync_fetch_and_add(&logged, 1);
    if (n < 16) IOLog("OpdGopDisplay: surface rejected %llux%llu fmt=0x%x planes=%u stride=%llu alloc=%llu mdlen=%llu\n",
                      (unsigned long long)w, (unsigned long long)h, fmt, planes,
                      (unsigned long long)stride, (unsigned long long)alloc, (unsigned long long)descBytes);
}
bool native_legacy_prepare_scanout(void) {
    // Console screen is already disabled on first accepted swap; make sure it stays off.
    static volatile int done = 0;
    if (!__sync_lock_test_and_set(&done, 1)) PE_initialize_console(nullptr, kPEDisableScreen);
    return true;
}
void native_legacy_transfer_observed(IOReturn status, const void *, uint64_t bytes) {
    if (status == kIOReturnSuccess) opd_gop_transfers_ok = opd_gop_transfers_ok + 1;
    else {
        opd_gop_transfers_fail = opd_gop_transfers_fail + 1; uint32_t n = opd_gop_transfers_fail;
        if (n <= 16) IOLog("OpdGopDisplay: transfer status=0x%x bytes=%llu\n", (unsigned)status, (unsigned long long)bytes);
    }
}
void native_legacy_copy_timing_observed(uint64_t ticks, uint64_t bytes) {
    opd_gop_copy_ticks_last = ticks; opd_gop_copy_bytes_last = bytes;
    if (ticks > opd_gop_copy_ticks_max) opd_gop_copy_ticks_max = ticks;
}
void native_legacy_retirement_observed(IOService *) { opd_gop_retired_count = opd_gop_retired_count + 1; }
bool native_legacy_gpu_offer(void *, IOMemoryDescriptor *, uint64_t, uint32_t, uint32_t, uint32_t) {
    // CPU copy backend in this standalone archive. Return false so frames use CPU copy.
    return false;
}
void native_legacy_gpu_fallback_observed(int status) { opd_gop_last_error = status; }
void native_legacy_vsync_observed(unsigned event, unsigned hz) {
    opd_gop_vsync_events = opd_gop_vsync_events + 1;
    if (event == 0 || event == 4) IOLog("OpdGopDisplay: vsync event=%u hz=%u\n", event, hz);
}
} // extern "C"

static bool ensureMetaclassRegistered(void) {
    if (gMetaInitDone == 1) return true;
    if (gMetaInitDone != 0) return false; // already in progress (2) or failed (<0): never double postModLoad
    if (__sync_bool_compare_and_swap(&gMetaInitDone, 0, 2)) {
        // Ensure the original family kext (and its metaclasses) is initialized before our C2 registration.
        OSReturn famRet = OSKextLoadKextWithIdentifier("com.apple.iokit.IOMobileGraphicsFamily");
        IOLog("OpdGopDisplay: IOMobileGraphicsFamily load ret=0x%x\n", (unsigned)famRet);
        void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!handle) { gMetaInitDone = -2; IOLog("OpdGopDisplay: preModLoad failed\n"); return false; }
        opd_gop_display_static_init();
        int status = OSMetaClass::postModLoad(handle);
        if (status != 0) {
            IOLog("OpdGopDisplay: postModLoad status=%d\n", status);
            opd_gop_last_error = status; gMetaInitDone = -3; return false;
        }
        gMetaInitDone = 1;
    }
    return gMetaInitDone == 1;
}

static void resolveNubGeometry(uint64_t &base, uint64_t &rowBytes, uint32_t &physW, uint32_t &physH) {
    base = opdSupArg64("gop-base", 0xf93af000ULL);
    rowBytes = opdSupArgU32("gop-stride", 11264);
    physW = opdSupArgU32("gop-width", 2800);
    physH = opdSupArgU32("gop-height", 2000);
    PE_Video video = {};
    if (!PE_current_console(&video) && video.v_baseAddr && video.v_width && video.v_height &&
        video.v_depth == 32 && !video.v_rotate && video.v_rowBytes >= video.v_width * 4) {
        base = opdSupArg64("gop-base", video.v_baseAddr);
        rowBytes = opdSupArgU32("gop-stride", (uint32_t)video.v_rowBytes);
        physW = opdSupArgU32("gop-width", (uint32_t)video.v_width);
        physH = opdSupArgU32("gop-height", (uint32_t)video.v_height);
    }
}

// Shared board start implementation; idempotent.
static int startGopDisplayInternal(void) {
    if (gActiveDisplay) return 0;
    if (opdSupArgU32("opd-gop-disable", 0) == 1) {
        IOLog("OpdGopDisplay: disabled by opd-gop-disable=1\n");
        return -1;
    }
    if (opd_gop_stage >= 5 && gPendingDisplay) return 0; // in flight / already staged

    opd_gop_stage = 1;
    if (!ensureMetaclassRegistered()) { opd_gop_stage = 1; return -2; }

    IOService *display = gPendingDisplay;
    if (!display) {
        display = opd_gop_display_allocate();
        if (!display) { opd_gop_last_error = -3; opd_gop_stage = 2; return -3; }
        if (!display->init()) {
            IOLog("OpdGopDisplay: init() failed\n");
            display->release(); opd_gop_last_error = -4; opd_gop_stage = 2; return -4;
        }
    }
    opd_gop_stage = 3;

    // Ensure IOSurface family is loaded and its root service is published (IOCoreSurfaceRoot / IOSurfaceRoot).
    OSReturn surfKext = OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface");
    IOLog("OpdGopDisplay: IOSurface kext load ret=0x%x\n", (unsigned)surfKext);
    OSDictionary *matching = OSDictionary::withCapacity(1);
    OSString *name0 = OSString::withCString("IOCoreSurfaceRoot"), *name1 = OSString::withCString("IOSurfaceRoot");
    const OSObject *names[2] = {name0, name1};
    OSArray *nameList = (name0 && name1) ? OSArray::withObjects(names, 2) : nullptr;
    if (matching && nameList) matching->setObject(gIONameMatchKey, nameList);
    OSSafeReleaseNULL(nameList);
    OSSafeReleaseNULL(name0); OSSafeReleaseNULL(name1);
    IOService *surfaceRoot = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
    bool surfaceFound = surfaceRoot != nullptr;
    OSSafeReleaseNULL(matching);
    OSSafeReleaseNULL(surfaceRoot);
    if (!surfaceFound && opdSupArgU32("opd-gop-ignore-surface-root", 0) != 1) {
        IOLog("OpdGopDisplay: IOSurface root not found within 5s; deferring start (set opd-gop-ignore-surface-root=1 to force)\n");
        if (gPendingDisplay) { gPendingDisplay = nullptr; }
        display->release();
        opd_gop_last_error = -5; opd_gop_stage = 4;
        return -5;
    }

    uint64_t base = 0, rowBytes = 0;
    uint32_t physW = 0, physH = 0;
    resolveNubGeometry(base, rowBytes, physW, physH);
    const uint64_t fbBytes = rowBytes * physH;
    opd_gop_fb_base = base; opd_gop_fb_bytes = fbBytes;
    opd_gop_fb_width = physW; opd_gop_fb_height = physH; opd_gop_fb_stride = rowBytes;

    IOService *parent = IOService::getResourceService();
    IOService *nub = new IOService;
    IODeviceMemory *memory = IODeviceMemory::withRange(base, fbBytes);
    OSArray *ranges = OSArray::withCapacity(1);
    IORegistryEntry *dtParent = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
    if (!dtParent) dtParent = IORegistryEntry::fromPath("/", gIODTPlane);
    bool nubAttached = false, nubStarted = false, attached = false, started = false;
    bool dtAttached = false;

    if (nub && memory && ranges && parent && nub->init()) {
        ranges->setObject(memory);
        nub->setDeviceMemory(ranges);
        nub->setName("NativeGOPFramebuffer");
        uint32_t dpi = opdSupArgU32("gop-dpi", 296);
        if (OSData *pitch = OSData::withBytes(&dpi, sizeof(dpi))) { nub->setProperty("dot-pitch", pitch); pitch->release(); }
        const char devType[] = "display-subsystem";
        OSData *typeData = OSData::withBytes(devType, sizeof(devType));
        if (typeData) { nub->setProperty("device_type", typeData); typeData->release(); }

        nubAttached = nub->attach(parent);
        if (nubAttached) nubStarted = nub->start(parent);
        if (nubStarted && dtParent) {
            nub->setName("gop-display", gIODTPlane);
            dtAttached = nub->attachToParent(dtParent, gIODTPlane);
        }
        if (nubStarted) {
            SInt32 score = 0;
            IOService *probed = display->probe(nub, &score);
            bool match = (probed == display);
            if (match) attached = display->attach(nub);
            if (attached) { opd_gop_stage = 5; started = display->start(nub); }
            IOLog("OpdGopDisplay: probe match=%u attach=%u start=%u dt=%u phys=0x%llx stride=%llu\n",
                  match ? 1u : 0u, attached ? 1u : 0u, started ? 1u : 0u, dtAttached ? 1u : 0u,
                  (unsigned long long)base, (unsigned long long)rowBytes);
        }
    }

    OSSafeReleaseNULL(ranges); OSSafeReleaseNULL(memory);

    if (started) {
        OSSafeReleaseNULL(dtParent);
        gPendingDisplay = nullptr;
        gActiveDisplay = display;
        gOpdActiveNub = nub;
        opd_gop_dt_attached = dtAttached;
        opd_gop_stage = 10;
        return 0;
    }

    opd_gop_stage = 6;
    if (attached) display->detach(nub);
    if (dtAttached && nub && dtParent) nub->detachFromParent(dtParent, gIODTPlane);
    if (nubStarted) nub->stop(parent);
    if (nubAttached) nub->detach(parent);
    OSSafeReleaseNULL(nub);
    OSSafeReleaseNULL(dtParent);
    if (gPendingDisplay) { gPendingDisplay->release(); gPendingDisplay = nullptr; }
    else display->release();
    opd_gop_last_error = -6;
    return -6;
}

// Early entry called by UniXNU bsd_init.c native_mobile_graphics_load_probe() when
// XNU_NATIVE_LEGACY_DISPLAY=1, offline-mobile-graphics-load=1 and offline-legacy-register=1.
extern "C" void native_legacy_display_probe(void) {
    if (opdSupArgU32("opd-gop-disable", 0) == 1 || gPendingDisplay || gActiveDisplay) return;
    if (!ensureMetaclassRegistered()) return;
    IOService *display = opd_gop_display_allocate();
    if (!display || !display->init()) {
        if (display) display->release();
        opd_gop_last_error = -4;
        return;
    }
    gPendingDisplay = display;
    opd_gop_stage = 3;
    IOLog("OpdGopDisplay: early probe init ok (class size %zu)\n", (size_t)display->getMetaClass()->getClassSize());
}

// Late entry called by UniXNU bsd_init.c at end of bsd_autoconf() (after IOKitBSDInit()).
extern "C" void native_legacy_display_late_probe(void) {
    int rc = startGopDisplayInternal();
    if (rc != 0) IOLog("OpdGopDisplay: late probe returned %d (stage %u)\n", rc, opd_gop_stage);
}

// Direct C entry for board code / shell trigger. Idempotent.
extern "C" int opd_gop_display_start(void) {
    return startGopDisplayInternal();
}
