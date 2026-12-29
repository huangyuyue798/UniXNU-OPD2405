// SPDX-License-Identifier: MIT
// OpdMaliUapiStub.cpp — C ABI stubs for future userland BO/GPU-VA and job submit UAPI.
//
// ABI is pure C integer/pointer types (no C++ classes or C++ runtime types across boundary),
// suitable to wire later into an IOUserClient external method table or a syscall hook.
// All allocated BOs and GPU page-table mappings stay pinned for MCU lifetime.

#include "OpdMaliL2.h"

extern "C" int32_t opd_mali_bo_alloc_map(uint64_t size, uint32_t flags,
                                         uint32_t *outHandle, uint64_t *outGpuVa)
{
  return static_cast<int32_t>(OpdMaliL2::uapiBoAllocMap(size, flags, outHandle, outGpuVa));
}

extern "C" int32_t opd_mali_bo_unmap(uint32_t handle)
{
  return static_cast<int32_t>(OpdMaliL2::uapiBoUnmap(handle));
}

extern "C" int32_t opd_mali_submit_test(uint32_t handle, uint32_t timeoutMs)
{
  return static_cast<int32_t>(OpdMaliL2::uapiSubmitTest(handle, timeoutMs));
}

extern "C" int32_t opd_mali_submit_both(uint32_t handle, uint32_t c0, uint32_t c1, uint32_t timeoutMs)
{
  return static_cast<int32_t>(OpdMaliL2::uapiSubmitBoth(handle, c0, c1, timeoutMs));
}
