// SPDX-License-Identifier: BSD-2-Clause-Patent
// MtkUfsBlock — read-only IOBlockStorageDevice for SHNGROOT windows on OPD2405 (LUN2 userdata).
//
// Compiled with TARGET_OS_OSX=1 (macos-target.h forced include) so the vtable layout and
// sizeof match the prelinked macOS IOStorageFamily (com.apple.iokit.IOStorageFamily).
// The IOBlockStorageDevice base implementation is compiled from pinned IOStorageFamily
// source into libShengUfs.a with metaclass name "UniXNUBlockStorageDevice" and parent =
// prelinked IOBlockStorageDevice metaclass (registered at runtime by opd_mtk_storage_classes_init).
// This avoids importing symbols from a prelinked kext into com.apple.kernel while keeping
// metaCast("IOBlockStorageDevice") and IOProviderClass matching working for IOBlockStorageDriver.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/libkern.h>

#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <IOKit/storage/IOStorageProtocolCharacteristics.h>

extern "C" IOReturn opd_mtk_scsi_read4k(uint32_t lun, uint32_t lba4k, uint32_t blocks4k, uint8_t *outBuf);

namespace {
constexpr uint64_t kBlkBounceBytes = 65536ULL;  // 16 x 4 KiB physical sectors per SCSI read
constexpr uint32_t kCacheSlots = 512U;          // 512 * 64KiB = 32 MiB shared read cache
constexpr uint64_t kCacheTagInvalid = ~0ULL;
IOLock *s_cacheLock = nullptr;
uint64_t *s_cacheTags = nullptr;
uint8_t *s_cacheData = nullptr;

static inline uint64_t blkPcnt() {
  uint64_t v;
  __asm__ volatile("mrs %0, cntpct_el0" : "=r"(v));
  return v;
}
static inline uint64_t blkUs(uint64_t dt) {
  uint64_t f;
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
  if (f < 1000000ULL || f > 100000000ULL) f = 13000000ULL;
  return dt / (f / 1000000ULL ? (f / 1000000ULL) : 13ULL);
}
}

extern "C" {
volatile uint64_t opd_darw_cnt = 0;
volatile uint64_t opd_darw_lk_us = 0;
volatile uint64_t opd_darw_bd_us = 0;
volatile uint64_t opd_darw_cb_us = 0;
volatile uint64_t opd_blk_wb_us = 0;
volatile uint64_t opd_blk_wb_cnt = 0;
}

extern "C" {
volatile uint64_t opd_blk_cache_hits = 0;
volatile uint64_t opd_blk_cache_misses = 0;
}

extern "C" {
volatile uint64_t native_ufs_block_reads = 0;
volatile uint64_t native_ufs_block_failures = 0;
}

extern "C" void opd_logbuf_raw_write(const char *);
static void opd_blk_diag_log (const char *label, uint32_t lun, uint64_t blk512, uint64_t cnt512,
                              uint32_t lba4k, uint32_t nblk4k, uint64_t tag) {
  static volatile uint32_t s_blk_diag_cnt = 0;
  uint32_t n = __atomic_fetch_add (&s_blk_diag_cnt, 1U, __ATOMIC_RELAXED);
  if (n >= 40U) return;
  char line[240];
  char *p = line;
  const char *s = "OPD_BLK_FAIL ";
  while (*s) *p++ = *s++;
  if (label) { for (int i = 0; label[i] && i < 16; ++i) *p++ = label[i]; }
  *p++ = ' ';
  auto wr_u = [&p](uint64_t v) {
    char t[20]; int k = 0;
    if (!v) t[k++] = '0';
    while (v) { t[k++] = (char)('0' + (v % 10ULL)); v /= 10ULL; }
    while (k) *p++ = t[--k];
  };
  wr_u(lun); *p++ = ' ';
  wr_u(blk512); *p++ = ' ';
  wr_u(cnt512); *p++ = ' ';
  wr_u(lba4k); *p++ = ' ';
  wr_u(nblk4k); *p++ = ' ';
  wr_u(tag); *p++ = '\n'; *p = 0;
  opd_logbuf_raw_write(line);
}


class MtkUfsBlock : public IOBlockStorageDevice {
  OSDeclareDefaultStructors(MtkUfsBlock)

  uint32_t m_lun = 0;
  uint64_t m_absByte = 0;      // absolute byte offset on m_lun of window byte 0 (4096 aligned)
  uint64_t m_bytes = 0;        // window byte size (multiple of 4096)
  char m_label[32] = {};
  uint8_t *m_bounce = nullptr;
  IOLock *m_ioLock = nullptr;
  uint8_t *m_ram = nullptr;
  uint64_t m_blkBytes = 512;
  bool m_online = false;

public:
  bool configure(const char *name, uint32_t lun, uint64_t absByte, uint64_t bytes) {
    if (!name || !bytes || (bytes & 4095ULL) || (absByte & 4095ULL) || (bytes / 512ULL) == 0) return false;
    uint32_t i = 0;
    for (; name[i] && i < sizeof(m_label) - 1U; ++i) m_label[i] = name[i];
    m_label[i] = '\0';
    m_lun = lun;
    m_absByte = absByte;
    m_bytes = bytes;
    m_ioLock = IOLockAlloc();
    m_bounce = static_cast<uint8_t *>(IOMalloc(kBlkBounceBytes));
    if (!m_ioLock || !m_bounce) return false;
    if (!s_cacheLock) s_cacheLock = IOLockAlloc();
    if (!s_cacheTags) {
      uint64_t *t = static_cast<uint64_t *>(IOMalloc(kCacheSlots * sizeof(uint64_t)));
      if (t) {
        for (uint32_t k = 0; k < kCacheSlots; ++k) t[k] = kCacheTagInvalid;
        __asm__ volatile("" ::: "memory");
        s_cacheTags = t;
      }
    }
    if (!s_cacheData) s_cacheData = static_cast<uint8_t *>(IOMalloc(kCacheSlots * kBlkBounceBytes));
    opd_blk_diag_log(m_label, m_lun, m_absByte / 512ULL, m_bytes / 512ULL, (uint32_t)(m_absByte >> 12), (uint32_t)(m_bytes >> 12), 999ULL);
    return true;
  }

  bool configureRam(const char *name, uint8_t *ramBuf, uint64_t bytes) {
    if (!ramBuf || !bytes || (bytes & 4095ULL)) return false;
    uint32_t i = 0;
    for (; name && name[i] && i < sizeof(m_label) - 1U; ++i) m_label[i] = name[i];
    m_label[i] = '\0';
    m_lun = 0xFEU;
    m_absByte = 0;
    m_bytes = bytes;
    m_ram = ramBuf;
    m_blkBytes = 512ULL;
    m_ioLock = IOLockAlloc();
    m_bounce = static_cast<uint8_t *>(IOMalloc(kBlkBounceBytes));
    return m_ioLock && m_bounce;
  }

  bool start(IOService *provider) override {
    if (!m_ioLock || !m_bounce || !IOBlockStorageDevice::start(provider)) return false;
    // Mark as internal flash so Disk Arbitration / IOMedia treat it like internal storage.
    OSDictionary *protocol = OSDictionary::withCapacity(2);
    OSString *location = OSString::withCString(kIOPropertyInternalKey);
    OSString *interconnect = OSString::withCString(kIOPropertyPhysicalInterconnectTypeVirtual);
    bool ok = protocol && location && interconnect &&
              protocol->setObject(kIOPropertyPhysicalInterconnectLocationKey, location) &&
              protocol->setObject(kIOPropertyPhysicalInterconnectTypeKey, interconnect) &&
              setProperty("Protocol Characteristics", protocol);
    if (interconnect) interconnect->release();
    if (location) location->release();
    if (protocol) protocol->release();

    OSDictionary *characteristics = OSDictionary::withCapacity(1);
    OSString *medium = OSString::withCString(kIOPropertyMediumTypeSolidStateKey);
    if (characteristics && medium) {
      if (characteristics->setObject(kIOPropertyMediumTypeKey, medium)) {
        setProperty("Device Characteristics", characteristics);
      }
    }
    if (medium) medium->release();
    if (characteristics) characteristics->release();
    if (!ok) return false;

    m_online = true;
    registerService();
    return true;
  }

  void free() override {
    if (m_bounce) {
      IOFree(m_bounce, kBlkBounceBytes);
      m_bounce = nullptr;
    }
    if (m_ioLock) {
      IOLockFree(m_ioLock);
      m_ioLock = nullptr;
    }
    m_online = false;
    IOBlockStorageDevice::free();
  }

  IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
  IOReturn doFormatMedia(UInt64) override { return kIOReturnNotWritable; }
  UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
  char *getVendorString() override { return const_cast<char *>("MtkUfs"); }
  char *getProductString() override { return m_label; }
  char *getRevisionString() override { return const_cast<char *>("1.0"); }
  char *getAdditionalDeviceInfoString() override { return const_cast<char *>("OPD2405 UFS LUN userdata SHNGROOT window (read-only)"); }
  IOReturn reportBlockSize(UInt64 *value) override { *value = m_blkBytes; return kIOReturnSuccess; }
  IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock(UInt64 *value) override { *value = m_bytes / m_blkBytes - 1ULL; return kIOReturnSuccess; }
  IOReturn reportMediaState(bool *present, bool *changed) override {
    if (present) *present = m_online;
    if (changed) *changed = false;
    return kIOReturnSuccess;
  }
  IOReturn reportRemovability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportWriteProtection(bool *value) override { *value = (m_ram != nullptr) ? false : true; return kIOReturnSuccess; }
  IOReturn doSynchronizeCache() override { return m_online ? kIOReturnSuccess : kIOReturnNotReady; }
  IOReturn doSynchronize(UInt64, UInt64, IOStorageSynchronizeOptions) override { return doSynchronizeCache(); }
  IOReturn getWriteCacheState(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }

  IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                            IOStorageAttributes *, IOStorageCompletion *completion) override {
    if (!buffer || !completion || !completion->action || !count) return kIOReturnBadArgument;
    const uint64_t maxBlocks = m_bytes / m_blkBytes;
    if (block >= maxBlocks || count > maxBlocks - block || buffer->getLength() < count * m_blkBytes) {
      opd_blk_diag_log(m_label, m_lun, block, count, 0, 0, 1001ULL);
      return kIOReturnBadArgument;
    }
    if (m_ram) {
      const uint64_t byteOff = block * m_blkBytes;
      const uint64_t byteLen = count * m_blkBytes;
      if (byteOff >= m_bytes || byteLen > m_bytes - byteOff || buffer->getLength() < byteLen) return kIOReturnBadArgument;
      if (!m_online || !m_ioLock) return kIOReturnNotReady;
      IOLockLock(m_ioLock);
      IOReturn rst = kIOReturnSuccess;
      uint64_t dir = buffer->getDirection();
      if (dir == kIODirectionIn) {
        if (buffer->writeBytes(0, m_ram + byteOff, byteLen) != byteLen) rst = kIOReturnIOError;
      } else if (dir == kIODirectionOut) {
        if (buffer->readBytes(0, m_ram + byteOff, byteLen) != byteLen) rst = kIOReturnIOError;
      } else {
        rst = kIOReturnBadArgument;
      }
      IOLockUnlock(m_ioLock);
      completion->action(completion->target, completion->parameter, rst, rst == kIOReturnSuccess ? byteLen : 0);
      return kIOReturnSuccess;
    }
    if (buffer->getDirection() != kIODirectionIn) return kIOReturnNotWritable;
    if (!m_online || !m_bounce || !m_ioLock) { opd_blk_diag_log(m_label, m_lun, block, count, 0, 0, 1002ULL); return kIOReturnNotReady; }

    __atomic_fetch_add(&opd_darw_cnt, 1ULL, __ATOMIC_RELAXED);
    uint64_t t0 = blkPcnt();
    IOLockLock(m_ioLock);
    uint64_t t1 = blkPcnt();
    __atomic_fetch_add(&opd_darw_lk_us, blkUs(t1 - t0), __ATOMIC_RELAXED);
    const uint64_t reqAbs = m_absByte + block * 512ULL;
    const uint64_t reqEnd = reqAbs + count * 512ULL;
    IOReturn status = kIOReturnSuccess;
    uint64_t delivered = 0;

    const uint64_t cbStart = reqAbs >> 16;
    const uint64_t cbEnd = (reqEnd - 1ULL) >> 16;
    for (uint64_t cb = cbStart; cb <= cbEnd; ++cb) {
      const uint64_t blkAbs = cb << 16;
      const uint64_t iStart = (blkAbs > reqAbs) ? blkAbs : reqAbs;
      const uint64_t iEnd = (blkAbs + kBlkBounceBytes < reqEnd) ? (blkAbs + kBlkBounceBytes) : reqEnd;
      if (iStart >= iEnd) continue;
      const uint64_t winEnd = m_absByte + m_bytes;
      const bool fullInside = (blkAbs >= m_absByte) && (blkAbs + kBlkBounceBytes <= winEnd);
      const uint32_t idx = static_cast<uint32_t>(cb & (kCacheSlots - 1U));
      const uint64_t tag = static_cast<uint64_t>(m_lun) * 0x100000000ULL + cb;

      bool served = false;
      if (fullInside && s_cacheLock && s_cacheTags && s_cacheData) {
        IOLockLock(s_cacheLock);
        if (s_cacheTags[idx] == tag) {
          __atomic_fetch_add(&opd_blk_cache_hits, 1ULL, __ATOMIC_RELAXED);
          uint64_t w0 = blkPcnt();
          uint64_t w = buffer->writeBytes(iStart - reqAbs,
              s_cacheData + static_cast<uint64_t>(idx) * kBlkBounceBytes + (iStart - blkAbs),
              iEnd - iStart);
          uint64_t w1 = blkPcnt();
          __atomic_fetch_add(&opd_blk_wb_us, blkUs(w1 - w0), __ATOMIC_RELAXED);
          __atomic_fetch_add(&opd_blk_wb_cnt, 1ULL, __ATOMIC_RELAXED);
          IOLockUnlock(s_cacheLock);
          if (w != (iEnd - iStart)) { status = kIOReturnIOError; break; }
          delivered = iStart - reqAbs + w;
          served = true;
        } else {
          IOLockUnlock(s_cacheLock);
        }
      }
      if (served) {
        __atomic_fetch_add(&native_ufs_block_reads, 1ULL, __ATOMIC_RELAXED);
        continue;
      }

      __atomic_fetch_add(&opd_blk_cache_misses, 1ULL, __ATOMIC_RELAXED);
      uint32_t lba4k = 0, nblk4k = 0;
      uint64_t srcBaseOff = 0;
      if (fullInside) {
        lba4k = static_cast<uint32_t>(blkAbs >> 12);
        nblk4k = 16U;
        srcBaseOff = iStart - blkAbs;
      } else {
        const uint64_t fs = iStart & ~4095ULL;
        const uint64_t le = (iEnd + 4095ULL) & ~4095ULL;
        lba4k = static_cast<uint32_t>(fs >> 12);
        nblk4k = static_cast<uint32_t>((le - fs) >> 12);
        if (nblk4k == 0) nblk4k = 1;
        if (nblk4k > 16U) nblk4k = 16U;
        srcBaseOff = iStart - fs;
      }
      IOReturn r = kIOReturnIOError;
      for (int btry = 0; btry < 3; ++btry) {
        r = opd_mtk_scsi_read4k(m_lun, lba4k, nblk4k, m_bounce);
        if (r == kIOReturnSuccess) break;
        IODelay(15000);
      }
      if (r != kIOReturnSuccess) {
        opd_blk_diag_log(m_label, m_lun, block, count, lba4k, nblk4k, (uint64_t)(uint32_t)r);
        status = r;
        break;
      }
      if (fullInside && s_cacheLock && s_cacheTags && s_cacheData) {
        IOLockLock(s_cacheLock);
        memcpy(s_cacheData + static_cast<uint64_t>(idx) * kBlkBounceBytes, m_bounce, kBlkBounceBytes);
        s_cacheTags[idx] = tag;
        IOLockUnlock(s_cacheLock);
      }
      const uint64_t n = iEnd - iStart;
      uint64_t w0 = blkPcnt();
      uint64_t w = buffer->writeBytes(iStart - reqAbs, m_bounce + srcBaseOff, n);
      uint64_t w1 = blkPcnt();
      __atomic_fetch_add(&opd_blk_wb_us, blkUs(w1 - w0), __ATOMIC_RELAXED);
      __atomic_fetch_add(&opd_blk_wb_cnt, 1ULL, __ATOMIC_RELAXED);
      delivered = iStart - reqAbs + w;
      if (w != n) {
        status = kIOReturnIOError;
        break;
      }
      __atomic_fetch_add(&native_ufs_block_reads, 1ULL, __ATOMIC_RELAXED);
    }
    IOLockUnlock(m_ioLock);
    uint64_t t2 = blkPcnt();
    __atomic_fetch_add(&opd_darw_bd_us, blkUs(t2 - t1), __ATOMIC_RELAXED);

    if (status != kIOReturnSuccess) {
      __atomic_fetch_add(&native_ufs_block_failures, 1ULL, __ATOMIC_RELAXED);
    }
    completion->action(completion->target, completion->parameter, status,
                       status == kIOReturnSuccess ? count * 512ULL : delivered);
    uint64_t t3 = blkPcnt();
    __atomic_fetch_add(&opd_darw_cb_us, blkUs(t3 - t2), __ATOMIC_RELAXED);
    return kIOReturnSuccess;
  }
};

OSDefineMetaClassAndStructors(MtkUfsBlock, IOBlockStorageDevice)

// Deferred C++ static constructors (their __mod_init_func sections are neutralized to plain data at
// build time so they never run during early kernel startup before IOStorageFamily metaclasses exist).
// The __GLOBAL__sub_I_* functions are local (n_type=0x0e) in each .o, so reference them via asm-label
// wrappers inside the same translation unit. For IOBlockStorageDevice.cpp its wrapper is appended by
// build-mtk-ufs.py into the generated source; declare it here as an external C symbol.
extern "C" void opd_call_ibsd_static_init(void);
extern "C" void opd_mtbblock_static_init_local(void) __asm__("__GLOBAL__sub_I_MtkUfsBlock.cpp");
extern "C" void opd_call_mtbblock_static_init(void) { opd_mtbblock_static_init_local(); }

namespace {
const OSMetaClass *s_ibsdParentMeta = nullptr;
bool s_storageCtorsDone = false;

bool windowHasAncestor(IORegistryEntry *media, IOService *window)
{
  if (!media || !window) return false;
  IOService *cur = OSDynamicCast(IOService, media);
  for (unsigned depth = 0; cur && depth < 16; ++depth) {
    if (cur == window) return true;
    cur = cur->getProvider();
  }
  return false;
}
}  // namespace

extern "C" const OSMetaClass *native_source_storage_parent(void)
{
  return s_ibsdParentMeta;
}

// Linker-resolved symbols (values are link-time VAs; kernel runs with slide S, read via slide below).
extern "C" char opd_mtbb_gmeta_obj __asm__("__ZN11MtkUfsBlock10gMetaClassE");  // gMetaClass is a MetaClass OBJECT, take its address

static bool s_ctorsCalled = false;

// OSMetaClass stores a raw const char* in className (offset 0x18, verified in kernel getClassName disasm)
// until OSKext postModLoad converts it into an OSSymbol*. Because our constructors are invoked lazily
// outside a preModLoad window, className stays a raw char* and getClassName() faults with PAC failure when
// it dereferences the string bytes as a C++ vtable. Convert it to a real OSSymbol* once, safely.
static bool opd_fix_metaclass_classname(OSMetaClass *mc)
{
  if (!mc) return false;
  const uintptr_t field = reinterpret_cast<uintptr_t>(mc) + 0x18U;
  const uintptr_t raw = *reinterpret_cast<uintptr_t *>(field);
  if (!raw) return false;
  const uint64_t first = *reinterpret_cast<const uint64_t *>(raw);
  if ((first >> 48) == 0xffffULL) return true;  // already an OSSymbol* (vtable points into kernel space)
  const OSSymbol *sym = OSSymbol::withCStringNoCopy(reinterpret_cast<const char *>(raw));
  if (!sym) return false;
  *reinterpret_cast<const OSSymbol **>(field) = sym;
  __asm__ volatile("dsb sy" ::: "memory");
  return true;
}

extern "C" bool opd_mtk_storage_classes_init(void)
{
  if (s_storageCtorsDone) return true;
  if (!s_ibsdParentMeta) {
    const OSSymbol *sym = OSSymbol::withCString("IOBlockStorageDevice");
    if (!sym) return false;
    s_ibsdParentMeta = OSMetaClass::getMetaClassWithName(sym);
    sym->release();
    if (!s_ibsdParentMeta) return false;
  }

  if (!s_ctorsCalled) {
    s_ctorsCalled = true;
    opd_call_ibsd_static_init();
    opd_call_mtbblock_static_init();
  }

  OSMetaClass *mcBlock = reinterpret_cast<OSMetaClass *>(&opd_mtbb_gmeta_obj);
  OSMetaClass *mcIbsd = mcBlock ? const_cast<OSMetaClass *>(mcBlock->getSuperClass()) : nullptr;
  if (mcIbsd == s_ibsdParentMeta) mcIbsd = nullptr;  // never touch prelinked system metaclasses

  const bool okB = opd_fix_metaclass_classname(mcBlock);
  const bool okI = mcIbsd ? opd_fix_metaclass_classname(mcIbsd) : false;
  IOLog("MtkUfsBlock: metaclass OSSymbol fix block=%u ibsd=%u\n", okB ? 1 : 0, okI ? 1 : 0);
  if (!okB || !okI) return false;

  // Safe now: getClassName() performs a virtual call on className (OSSymbol::getCStringNoCopy).
  IOLog("MtkUfsBlock: class names verified: '%s' super '%s' below '%s'\n",
        mcBlock->getClassName(), mcIbsd->getClassName(), s_ibsdParentMeta->getClassName());
  s_storageCtorsDone = true;
  return true;
}

extern "C" void *opd_mtk_block_new(const char *name, uint32_t lun, uint64_t absLunByte,
                                   uint64_t sizeBytes, IOService *provider)
{
  if (!provider || !s_storageCtorsDone) return nullptr;
  MtkUfsBlock *dev = new MtkUfsBlock();
  if (!dev) return nullptr;
  if (!dev->init(static_cast<OSDictionary *>(nullptr)) ||
      !dev->configure(name, lun, absLunByte, sizeBytes) ||
      !dev->attach(provider)) {
    dev->release();
    return nullptr;
  }
  // Keep one reference held by the creator table (never freed during boot).
  return dev;
}

extern "C" bool opd_mtk_block_start(void *devPtr, IOService *provider)
{
  MtkUfsBlock *dev = static_cast<MtkUfsBlock *>(devPtr);
  if (!dev || !provider) return false;
  return dev->start(provider);
}

extern "C" uint32_t opd_mtk_media_for_uuid(const char *uuidStr, IOService *window,
                                            char *firstBsd, uint32_t firstBsdSize)
{
  if (firstBsd && firstBsdSize) firstBsd[0] = '\0';
  if (!uuidStr || !uuidStr[0]) return 0;
  OSDictionary *matching = IOService::serviceMatching("IOMedia");
  OSDictionary *props = OSDictionary::withCapacity(1);
  OSString *wanted = OSString::withCString(uuidStr);
  uint32_t count = 0;
  if (matching && props && wanted) {
    if (props->setObject("UUID", wanted) && matching->setObject("IOPropertyMatch", props)) {
      OSIterator *it = IOService::getMatchingServices(matching);
      if (it) {
        for (unsigned guard = 0; guard < 64; ++guard) {
          IOService *m = OSDynamicCast(IOService, it->getNextObject());
          if (!m) break;
          bool mine = !window || windowHasAncestor(m, window);
          if (mine) {
            if (count == 0 && firstBsd && firstBsdSize > 1U) {
              OSString *bsd = OSDynamicCast(OSString, m->getProperty("BSD Name"));
              const char *s = bsd ? bsd->getCStringNoCopy() : "?";
              uint32_t i = 0;
              for (; s && s[i] && i + 1U < firstBsdSize; ++i) firstBsd[i] = s[i];
              firstBsd[i] = '\0';
            }
            count++;
          }
          // Intentionally leak tiny external ref to avoid over-release on dying APFS objects.
        }
        it->release();
      }
    }
  }
  if (wanted) wanted->release();
  if (props) props->release();
  if (matching) matching->release();
  return count;
}

extern "C" uint32_t opd_mtk_total_iomedia_count(void)
{
  OSDictionary *matching = IOService::serviceMatching("IOMedia");
  uint32_t count = 0;
  if (matching) {
    OSIterator *it = IOService::getMatchingServices(matching);
    if (it) {
      while (count < 256U) {
        OSObject *o = it->getNextObject();
        if (!o) break;
          // Intentionally leak tiny external ref to avoid over-release on dying APFS objects.
        count++;
      }
      it->release();
    }
    matching->release();
  }
  return count;
}

extern "C" int opd_systemos_bsd_path(char *outPath, unsigned outSize)
{
  if (!outPath || outSize < 8U) return -1;
  char bsd[32];
  uint32_t n = opd_mtk_media_for_uuid("6678E466-2F88-4C56-9408-DC7361BAA0BA", nullptr, bsd, sizeof(bsd));
  if (!n || !bsd[0]) return -2;
  const char *pfx = "/dev/";
  unsigned k = 0;
  for (unsigned i = 0; pfx[i] && k + 1U < outSize; ++i) outPath[k++] = pfx[i];
  for (unsigned i = 0; bsd[i] && k + 1U < outSize; ++i) outPath[k++] = bsd[i];
  outPath[k] = '\0';
  return 0;
}


extern "C" char g_opd_ram_bsd[32] = "";
static MtkUfsBlock *s_ramBlockDev = nullptr;

static IOService *s_ramProv = nullptr;

/* Fine-grained steps so caller (kern_exec.c) can logdump to boot_b between each one. */
extern "C" int opd_ram_step_create(const char *name, uint8_t *ramBuf, uint64_t bytes)
{
  if (!opd_mtk_storage_classes_init()) { printf("OPD_RAMDISK classes_init failed\n"); return -1; }
  MtkUfsBlock *dev = new MtkUfsBlock();
  if (!dev) return -3;
  if (!dev->init(static_cast<OSDictionary *>(nullptr)) ||
      !dev->configureRam(name ? name : "OPDRamDisk", ramBuf, bytes)) {
    dev->release();
    return -4;
  }
  s_ramBlockDev = dev; /* keep creator ref for lifetime */
  printf("OPD_RAMDISK step_create ok bytes=%llu\n", (unsigned long long)bytes);
  return 0;
}

extern "C" int opd_ram_step_attach(int usePlatform)
{
  if (!s_ramBlockDev) return -10;
  IOService *prov = nullptr;
  if (usePlatform) {
    prov = (IOService *)(void *)IOService::getPlatform();
  } else {
    OSIterator *it = IOService::getMatchingServices(IOService::serviceMatching("IOResources"));
    if (it) {
      prov = OSDynamicCast(IOService, it->getNextObject());
      it->release();
    }
  }
  if (!prov) return -11;
  s_ramProv = prov;
  if (!s_ramBlockDev->attach(prov)) return -12;
  printf("OPD_RAMDISK step_attach ok prov=%s\n", usePlatform ? "platform" : "IOResources");
  return 0;
}

extern "C" int opd_ram_step_start(void)
{
  if (!s_ramBlockDev || !s_ramProv) return -20;
  bool ok = s_ramBlockDev->start(s_ramProv);
  printf("OPD_RAMDISK step_start ok=%d\n", ok ? 1 : 0);
  return ok ? 0 : -21;
}

extern "C" int opd_ram_ioblock_attach(const char *name, uint8_t *ramBuf, uint64_t bytes)
{
  int rc = opd_ram_step_create(name, ramBuf, bytes);
  if (rc) return rc;
  rc = opd_ram_step_attach(1);
  if (rc) return rc;
  return opd_ram_step_start();
}

extern "C" int opd_ram_ioblock_find_bsd(void)
{
  if (!s_ramBlockDev) return -1;
  OSDictionary *matching = IOService::serviceMatching("IOMedia");
  if (!matching) return -2;
  OSIterator *it = IOService::getMatchingServices(matching);
  if (!it) { matching->release(); return -3; }
  int found = -1;
  for (unsigned guard = 0; guard < 64; ++guard) {
    OSObject *obj = it->getNextObject();
    if (!obj) break;
    IOService *m = OSDynamicCast(IOService, obj);
    bool mine = false;
    if (m) {
      IOService *p = m->getProvider();
      for (unsigned d = 0; p && d < 5U; ++d) {
        if (p == s_ramBlockDev) { mine = true; break; }
        p = p->getProvider();
      }
    }
    if (m && mine) {
      OSString *bsd = OSDynamicCast(OSString, m->getProperty("BSD Name"));
      const char *s = bsd ? bsd->getCStringNoCopy() : nullptr;
      if (s && s[0]) {
        unsigned i = 0;
        for (; s[i] && i < 30U; ++i) g_opd_ram_bsd[i] = s[i];
        g_opd_ram_bsd[i] = '\0';
        found = 0;
      }
      break;
    }
    /* small bounded ref leak consistent with rest of driver to avoid over-release */
  }
  it->release();
  matching->release();
  printf("WP72 RAM IOMedia BSD lookup found=%d name=%s\n", found, g_opd_ram_bsd);
  return found;
}
