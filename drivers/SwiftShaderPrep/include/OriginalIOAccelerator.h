// SPDX-License-Identifier: BSD-2-Clause-Patent
// Minimal external declaration of macOS 27.3 (26C5035r) IOGraphicsFamily IOAccelerator.
// Verified against scripts/data/ioaccelerator-base-abi-26C5035r.json:
//   - instance size 136 (0x88), 272 vtable entries (inherits IOService slots, no new virtuals)
//   - metadata overrides: slots 0, 1 (dtors), 7 (getMetaClass); libkern slot 16 (Dispatch)
// DO NOT put OSDefineMetaClassAndStructors for IOAccelerator in any TU (that would emit a
// second metaclass). Constructors/destructors/gMetaClass are bound to the original
// prelinked IOGraphicsFamily collection addresses by build_ioaccel_swiftshader.py.
#pragma once
#include <IOKit/IOService.h>

#ifndef IOACCEL_BASE_DISPATCH
#define IOACCEL_BASE_DISPATCH 0
#endif

class IOAccelerator : public IOService {
#if IOACCEL_BASE_DISPATCH
    OSDeclareDefaultStructorsWithDispatch(IOAccelerator)
#else
    OSDeclareDefaultStructors(IOAccelerator)
#endif
    unsigned char originalIOAcceleratorBytes_[136 - sizeof(IOService)];
public:
    static_assert(sizeof(IOService) <= 136, "IOService base must fit inside 136-byte IOAccelerator");
};
