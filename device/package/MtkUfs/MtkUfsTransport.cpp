// SPDX-License-Identifier: BSD-2-Clause-Patent
// MtkUfs — UTP 描述符/UPIU 打包与解析实现（无 IOKit 依赖）。
#include "MtkUfsTransport.h"

namespace MtkUfs {
namespace {

inline void putBe16(uint8_t *p, uint16_t v)
{
  p[0] = static_cast<uint8_t>(v >> 8);
  p[1] = static_cast<uint8_t>(v);
}

inline void putBe32(uint8_t *p, uint32_t v)
{
  p[0] = static_cast<uint8_t>(v >> 24);
  p[1] = static_cast<uint8_t>(v >> 16);
  p[2] = static_cast<uint8_t>(v >> 8);
  p[3] = static_cast<uint8_t>(v);
}

inline uint32_t getBe32(const uint8_t *p)
{
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

inline uint16_t getBe16(const uint8_t *p)
{
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

void zeroBytes(void *dst, size_t bytes)
{
  uint8_t *p = static_cast<uint8_t *>(dst);
  for (size_t i = 0; i < bytes; ++i) p[i] = 0;
}

} // namespace

void buildUtrd(Utrd &utrd, uint64_t ucdPhys, DataDirection direction, bool interrupt, uint32_t dataBytes,
               uint32_t prdEntries)
{
  zeroBytes(&utrd, sizeof(utrd));
  utrd.dw[0] = kUtrdCommandTypeUfsStorage |
               (static_cast<uint32_t>(direction) << 25) |
               (interrupt ? kUtrdInterruptBit : 0U);
  utrd.dw[1] = 0;
  utrd.dw[2] = kOcsInvalid; // 控制器完成后写回 OCS；初始值 0xF = 未完成
  utrd.dw[3] = 0;
  utrd.dw[4] = static_cast<uint32_t>(ucdPhys);
  utrd.dw[5] = static_cast<uint32_t>(ucdPhys >> 32);
  // dw6: Response UPIU length (512 B) | offset (512 B) << 16
  utrd.dw[6] = (kResponseUpiuBytes >> 2) | ((kUpiuResponseOffset >> 2) << 16);
  // dw7: PRDT entry count | PRDT offset (1024 B) << 16；(void)dataBytes 由 PRDT 总长表达
  (void)dataBytes;
  utrd.dw[7] = (prdEntries & 0xFFFFU) | ((kPrdtOffset >> 2) << 16);
}

Status buildPrdTable(uint8_t *ucd, uint32_t ucdBytes, const uint64_t *dmaAddrs, const uint32_t *bytes,
                     uint32_t count, uint32_t *totalBytes)
{
  if (!ucd || ucdBytes < kPrdtOffset || !dmaAddrs || !bytes || !totalBytes) return Status::BadArgument;
  if (count == 0 || count > kMaxPrds) return Status::BadArgument;
  *totalBytes = 0;
  uint64_t total = 0;
  for (uint32_t i = 0; i < count; ++i) {
    const uint64_t addr = dmaAddrs[i];
    const uint32_t len = bytes[i];
    // 单项非 0、≤ 256 KiB、≤ 4 字节对齐（UFSHCI PRDT 粒度），地址 4 字节对齐。
    if (len == 0 || len > kPrdMaxBytes || (len & 3U) || (addr & 3ULL)) return Status::BadArgument;
    if (kPrdtOffset + (i + 1U) * kPrdEntryBytes > ucdBytes) return Status::BadArgument;
    total += len;
    if (total > kTransferMaxBytes) return Status::BadArgument;
    uint8_t *entry = ucd + kPrdtOffset + i * kPrdEntryBytes;
    // PRDT 表项是 host endian（arm64 little-endian）：addr 8 字节、reserved 4 字节、size-1 4 字节。
    entry[0] = static_cast<uint8_t>(addr);
    entry[1] = static_cast<uint8_t>(addr >> 8);
    entry[2] = static_cast<uint8_t>(addr >> 16);
    entry[3] = static_cast<uint8_t>(addr >> 24);
    entry[4] = static_cast<uint8_t>(addr >> 32);
    entry[5] = static_cast<uint8_t>(addr >> 40);
    entry[6] = static_cast<uint8_t>(addr >> 48);
    entry[7] = static_cast<uint8_t>(addr >> 56);
    entry[8] = entry[9] = entry[10] = entry[11] = 0; // reserved
    const uint32_t sizeMinus1 = len - 1U;
    entry[12] = static_cast<uint8_t>(sizeMinus1);
    entry[13] = static_cast<uint8_t>(sizeMinus1 >> 8);
    entry[14] = static_cast<uint8_t>(sizeMinus1 >> 16);
    entry[15] = static_cast<uint8_t>(sizeMinus1 >> 24);
  }
  *totalBytes = static_cast<uint32_t>(total);
  return Status::Ok;
}

Status buildCommandUpiu(uint8_t *ucd, uint32_t ucdBytes, uint8_t lun, uint8_t tag, const uint8_t *cdb,
                        uint32_t cdbLength, DataDirection direction, uint32_t dataBytes)
{
  if (!ucd || ucdBytes < kUpiuResponseOffset || !cdb || cdbLength == 0 || cdbLength > 16) return Status::BadArgument;
  if (dataBytes > kTransferMaxBytes || (dataBytes & 3U)) return Status::BadArgument;
  if (dataBytes == 0 ? direction != DataDirection::None
                     : direction == DataDirection::None) return Status::BadArgument;
  zeroBytes(ucd, kUpiuResponseOffset);
  ucd[0] = 0x01; // COMMAND UPIU
  ucd[1] = direction == DataDirection::DeviceToHost ? 0x40 : direction == DataDirection::HostToDevice ? 0x20 : 0x00;
  ucd[2] = lun;
  ucd[3] = tag;
  putBe32(ucd + 12, dataBytes);
  for (uint32_t i = 0; i < cdbLength; ++i) ucd[16 + i] = cdb[i];
  return Status::Ok;
}

Status buildNopOutUpiu(uint8_t *ucd, uint32_t ucdBytes, uint8_t tag)
{
  if (!ucd || ucdBytes < kUpiuResponseOffset) return Status::BadArgument;
  zeroBytes(ucd, kUpiuResponseOffset);
  ucd[0] = 0x00; // NOP OUT
  ucd[3] = tag;
  return Status::Ok;
}

Status buildQueryUpiu(uint8_t *ucd, uint32_t ucdBytes, uint8_t tag, uint8_t opcode, uint8_t idn,
                      uint8_t index, uint8_t selector)
{
  if (!ucd || ucdBytes < kUpiuResponseOffset) return Status::BadArgument;
  zeroBytes(ucd, kUpiuResponseOffset);
  ucd[0] = 0x16; // QUERY REQUEST
  ucd[3] = tag;
  ucd[5] = 0x01; // standard read/write request
  ucd[12] = opcode;
  ucd[13] = idn;
  ucd[14] = index;
  ucd[15] = selector;
  return Status::Ok;
}

Status parseCommandResponse(const uint8_t *ucd, uint32_t ucdBytes, uint8_t expectedLun, uint8_t expectedTag,
                            UpiuResponse *out)
{
  if (!ucd || ucdBytes < kUpiuResponseOffset + kResponseUpiuBytes || !out) return Status::BadArgument;
  *out = UpiuResponse{};
  const uint8_t *rsp = ucd + kUpiuResponseOffset;
  UpiuResponse r;
  r.type = rsp[0];
  r.flags = rsp[1];
  r.lun = rsp[2];
  r.tag = rsp[3];
  const uint16_t length = getBe16(rsp + 10);
  const bool headerOk = r.type == 0x21 && r.tag == expectedTag && r.lun == expectedLun && rsp[8] == 0 &&
                        length <= kResponseUpiuBytes - 32;
  if (!headerOk) {
    r.headerOk = false;
    r.protocolError = true;
    *out = r;
    return Status::UicError;
  }
  r.headerOk = true;
  r.scsiStatus = getBe16(rsp + 6);
  r.residual = getBe32(rsp + 12);
  if (length >= 2) {
    const uint16_t senseLength = getBe16(rsp + 32);
    if (senseLength <= length - 2 && senseLength >= 4) {
      const uint8_t *sense = rsp + 34;
      const uint8_t code = sense[0] & 0x7F;
      if (senseLength >= 14 && (code == 0x70 || code == 0x71)) {
        r.sense = (static_cast<uint32_t>(sense[2] & 0x0F) << 16) |
                  (static_cast<uint32_t>(sense[12]) << 8) | sense[13];
      } else if (code == 0x72 || code == 0x73) {
        r.sense = (static_cast<uint32_t>(sense[1] & 0x0F) << 16) |
                  (static_cast<uint32_t>(sense[2]) << 8) | sense[3];
      }
    }
  }
  if (r.scsiStatus == 0 && ((r.flags & 0x60) || r.residual != 0)) r.protocolError = true;
  *out = r;
  return Status::Ok;
}

Status parseNopResponse(const uint8_t *ucd, uint32_t ucdBytes, uint8_t expectedTag)
{
  if (!ucd || ucdBytes < kUpiuResponseOffset + kResponseUpiuBytes) return Status::BadArgument;
  const uint8_t *rsp = ucd + kUpiuResponseOffset;
  if (rsp[0] != 0x20 || rsp[2] != 0 || rsp[3] != expectedTag) return Status::UicError;
  if (rsp[8] != 0 || getBe16(rsp + 10) != 0) return Status::UicError;
  if (rsp[6] != 0 || rsp[7] != 0) return Status::UicError; // NOP result 必须为 0
  return Status::Ok;
}

Status parseQueryResponse(const uint8_t *ucd, uint32_t ucdBytes, uint8_t expectedTag, uint8_t opcode, uint8_t idn,
                          uint32_t *value)
{
  if (!ucd || ucdBytes < kUpiuResponseOffset + kResponseUpiuBytes || !value) return Status::BadArgument;
  const uint8_t *rsp = ucd + kUpiuResponseOffset;
  if (rsp[0] != 0x36 || rsp[2] != 0 || rsp[3] != expectedTag) return Status::UicError;
  if (rsp[8] != 0 || getBe16(rsp + 10) != 0) return Status::UicError;
  if (rsp[12] != opcode || rsp[13] != idn || rsp[14] != 0 || rsp[15] != 0) return Status::UicError;
  if (rsp[6] != 0) return Status::UicError; // query result != success
  *value = getBe32(rsp + 20);
  return Status::Ok;
}

void buildCdbInquiry(uint8_t cdb[6], uint8_t allocBytes)
{
  zeroBytes(cdb, 6);
  cdb[0] = 0x12;
  cdb[4] = allocBytes;
}

void buildCdbTestUnitReady(uint8_t cdb[6]) { zeroBytes(cdb, 6); }

void buildCdbReadCapacity10(uint8_t cdb[10])
{
  zeroBytes(cdb, 10);
  cdb[0] = 0x25;
}

void buildCdbRead10(uint8_t cdb[10], uint32_t lba, uint16_t blocks)
{
  zeroBytes(cdb, 10);
  cdb[0] = 0x28;
  putBe32(cdb + 2, lba);
  putBe16(cdb + 7, blocks);
}

void buildCdbWrite10(uint8_t cdb[10], uint32_t lba, uint16_t blocks)
{
  zeroBytes(cdb, 10);
  cdb[0] = 0x2A;
  putBe32(cdb + 2, lba);
  putBe16(cdb + 7, blocks);
}

void buildCdbReportLuns(uint8_t cdb[12], uint32_t allocBytes)
{
  zeroBytes(cdb, 12);
  cdb[0] = 0xA0;
  putBe32(cdb + 6, allocBytes);
}

void buildCdbRequestSense(uint8_t cdb[6], uint8_t allocBytes)
{
  zeroBytes(cdb, 6);
  cdb[0] = 0x03;
  cdb[4] = allocBytes;
}

void buildCdbSyncCache10(uint8_t cdb[10])
{
  zeroBytes(cdb, 10);
  cdb[0] = 0x35;
}

} // namespace MtkUfs
