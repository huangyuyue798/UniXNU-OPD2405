// SPDX-License-Identifier: BSD-2-Clause-Patent
// Minimal software IOAccelerator provider skeleton named IOAccelSwiftShader.
// Names intentionally match the four symbols asserted by tb375fc build_desktop_tier3.py:
//   __ZTV18IOAccelSwiftShader, __ZTV28IOAccelSwiftShaderUserClient,
//   _native_swiftshader_accelerator_probe, __GLOBAL__sub_I_IOAccelSwiftShader.cpp
//
// SCOPE: offline-compiled ABI / discovery prototype. Original tb375fc IOAccelSwiftShader.cpp
// source is absent from this machine. This class inherits IOGraphicsFamily IOAccelerator
// (136-byte instance, 272 vtable slots) and can publish an IOAccelerator subclass service
// carrying MetalPluginName and IOUserClientClass properties (boot-arg ss-accel=1) to test
// Metal bundle discovery, trust-cache and IOServiceOpen plumbing. It does NOT implement
// Metal command queues, AIR shader compilation or rendering.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

#include "OriginalIOAccelerator.h"

extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void ioaccel_swiftshader_static_init(void) __asm__("__GLOBAL__sub_I_IOAccelSwiftShader.cpp");

class IOAccelSwiftShaderUserClient : public IOUserClient {
    OSDeclareDefaultStructors(IOAccelSwiftShaderUserClient)
public:
    virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
        IOExternalMethodDispatch *dispatch = NULL, OSObject *target = NULL, void *reference = NULL) override;
    virtual IOReturn clientClose(void) override;
};

class IOAccelSwiftShader : public IOAccelerator {
    OSDeclareDefaultStructors(IOAccelSwiftShader)
public:
    virtual bool init(OSDictionary *properties = nullptr) override;
    virtual bool start(IOService *provider) override;
    virtual void stop(IOService *provider) override;
    virtual void free(void) override;
};

OSDefineMetaClassAndStructors(IOAccelSwiftShaderUserClient, IOUserClient)
OSDefineMetaClassAndStructors(IOAccelSwiftShader, IOAccelerator)

extern "C" {
volatile uint32_t opd_ss_accel_stage = 0;
volatile int opd_ss_accel_last_error = 0;
}

IOReturn IOAccelSwiftShaderUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) {
    (void)dispatch; (void)target; (void)reference;
    if (selector == 0 && arguments && arguments->scalarOutputCount >= 1) {
        arguments->scalarOutput[0] = 0x00010000ULL; // prototype version handshake only
        return kIOReturnSuccess;
    }
    return kIOReturnUnsupported;
}

IOReturn IOAccelSwiftShaderUserClient::clientClose(void) {
    return kIOReturnSuccess;
}

static unsigned ssArgU32(const char *name, unsigned defVal) {
    unsigned v = defVal;
    PE_parse_boot_argn(name, &v, int(sizeof(v)));
    return v;
}

static_assert(sizeof(IOAccelSwiftShader) == 136, "IOAccelSwiftShader instance size must be 136");

bool IOAccelSwiftShader::init(OSDictionary *properties) {
    if (!IOService::init(properties)) return false;
    char pluginBuf[128] = {0};
    const char *pluginName = "SwiftShaderMetal";
    if (PE_parse_boot_arg_str("ss-plugin-name", pluginBuf, (int)sizeof(pluginBuf)) && pluginBuf[0] != '\0') {
        pluginName = pluginBuf;
    }
    OSString *mpn = OSString::withCString(pluginName);
    OSString *ucc = OSString::withCString("IOAccelSwiftShaderUserClient");
    OSNumber *ver = OSNumber::withNumber(uint64_t(1), 64);
    if (mpn) { setProperty("MetalPluginName", mpn); mpn->release(); }
    if (ucc) { setProperty("IOUserClientClass", ucc); ucc->release(); }
    if (ver) { setProperty("OpdSwiftShaderProto", ver); ver->release(); }
    return true;
}

bool IOAccelSwiftShader::start(IOService *provider) {
    opd_ss_accel_stage = 8;
    bool ok = IOService::start(provider);
    IOLog("IOAccelSwiftShader: start provider=%p ok=%u (prototype, no command queue backend)\n",
          provider, ok ? 1u : 0u);
    return ok;
}

void IOAccelSwiftShader::stop(IOService *provider) {
    IOLog("IOAccelSwiftShader: stop provider=%p\n", provider);
    IOService::stop(provider);
}

void IOAccelSwiftShader::free(void) {
    IOService::free();
}

extern "C" IOService *ioaccel_swiftshader_allocate(void) {
    return new IOAccelSwiftShader;
}

static IOService *gActiveSSAccel = nullptr;
static volatile int gSSMetaInitDone = 0;

static bool ensureMetaclassRegistered(void) {
    if (gSSMetaInitDone == 1) return true;
    if (gSSMetaInitDone != 0) return false;
    if (__sync_bool_compare_and_swap(&gSSMetaInitDone, 0, 2)) {
        OSReturn ret = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily");
        IOLog("IOAccelSwiftShader: IOGraphicsFamily kext load ret=0x%x\n", (unsigned)ret);
        void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!handle) { gSSMetaInitDone = -2; return false; }
        ioaccel_swiftshader_static_init();
        int status = OSMetaClass::postModLoad(handle);
        if (status != 0) {
            opd_ss_accel_last_error = status;
            gSSMetaInitDone = -3;
            return false;
        }
        gSSMetaInitDone = 1;
    }
    return gSSMetaInitDone == 1;
}

// Direct C entry for board late-init. Safe no-op unless boot-arg ss-accel=1 is explicitly set.
extern "C" int opd_swiftshader_accel_start(void) {
    if (ssArgU32("ss-accel", 0) != 1) return -2;
    if (gActiveSSAccel) return 0;
    if (!ensureMetaclassRegistered()) { opd_ss_accel_last_error = -10; return -10; }
    IOService *parent = IOService::getResourceService();
    if (!parent) { opd_ss_accel_last_error = -11; return -11; }
    IOService *obj = ioaccel_swiftshader_allocate();
    if (!obj) { opd_ss_accel_last_error = -12; return -12; }
    opd_ss_accel_stage = 3;
    if (!obj->init(nullptr)) {
        obj->release();
        opd_ss_accel_last_error = -13;
        return -13;
    }
    opd_ss_accel_stage = 4;
    if (!obj->attach(parent)) {
        obj->release();
        opd_ss_accel_last_error = -14;
        return -14;
    }
    if (!obj->start(parent)) {
        obj->detach(parent);
        obj->release();
        opd_ss_accel_last_error = -15;
        return -15;
    }
    obj->registerService();
    gActiveSSAccel = obj;
    opd_ss_accel_stage = 10;
    IOLog("IOAccelSwiftShader: prototype service registered as %s (MetalPluginName=SwiftShaderMetal)\n",
          obj->getMetaClass()->getClassName());
    return 0;
}

// Exact entry name expected by tier3 / LegacyDisplayProbe.cpp; default-off without ss-accel=1.
extern "C" void native_swiftshader_accelerator_probe(void) {
    (void)opd_swiftshader_accel_start();
}
