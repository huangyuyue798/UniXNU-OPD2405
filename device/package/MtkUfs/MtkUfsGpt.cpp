// SPDX-License-Identifier: BSD-2-Clause-Patent
// MtkUfs — GPT / LUN2 几何与窗口边界实现（无 IOKit 依赖）。
#include "MtkUfsGpt.h"

namespace MtkUfs {
namespace {

inline uint32_t le32(const uint8_t *p)
{
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t le64(const uint8_t *p)
{
  return static_cast<uint64_t>(le32(p)) | (static_cast<uint64_t>(le32(p + 4)) << 32);
}

bool entryUsed(const uint8_t *entry)
{
  uint8_t any = 0;
  for (unsigned i = 0; i < 16; ++i) any |= entry[i];
  return any != 0;
}

void decodeName(const uint8_t *utf16le, char out[37])
{
  for (unsigned i = 0; i < 36; ++i) {
    const uint16_t ch = static_cast<uint16_t>(utf16le[2 * i]) |
                        (static_cast<uint16_t>(utf16le[2 * i + 1]) << 8);
    if (ch == 0) {
      for (unsigned j = i; j < 37; ++j) out[j] = 0;
      return;
    }
    out[i] = (ch >= 0x20 && ch <= 0x7E) ? static_cast<char>(ch) : '?';
  }
  out[36] = 0;
}

bool decodePartition(const GptHeader &header, const uint8_t *entries, size_t entriesBytes, uint32_t index,
                     GptPartition *out)
{
  if (!out || !entries || header.entrySize != kGptEntrySize || index >= header.entryCount ||
      index >= kGptMaxEntries) return false;
  const size_t offset = static_cast<size_t>(index) * header.entrySize;
  if (offset + header.entrySize > entriesBytes) return false;
  const uint8_t *e = entries + offset;
  GptPartition p;
  p.used = entryUsed(e);
  if (!p.used) {
    *out = p;
    return true;
  }
  for (unsigned i = 0; i < 16; ++i) {
    p.typeGuid[i] = e[i];
    p.uniqueGuid[i] = e[16 + i];
  }
  p.firstLba = le64(e + 32);
  p.lastLba = le64(e + 40);
  p.attributes = le32(e + 48);
  decodeName(e + 56, p.name);
  *out = p;
  return true;
}

} // namespace

uint32_t crc32Update(uint32_t crc, const uint8_t *data, size_t bytes)
{
  for (size_t i = 0; i < bytes; ++i) {
    crc ^= data[i];
    for (unsigned bit = 0; bit < 8; ++bit)
      crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1U)));
  }
  return crc;
}

uint32_t crc32(const uint8_t *data, size_t bytes, bool zeroHeaderCrcField)
{
  if (!data) return 0;
  uint32_t crc = 0xFFFFFFFFU;
  if (!zeroHeaderCrcField) return ~crc32Update(crc, data, bytes);
  // GPT header 的 CRC：偏移 16..19 的 HeaderCRC32 字段按 0 参与计算。
  const size_t field = 16;
  if (bytes <= field) return ~crc32Update(crc, data, bytes);
  crc = crc32Update(crc, data, field);
  const uint8_t zero[4] = {0, 0, 0, 0};
  crc = crc32Update(crc, zero, sizeof(zero));
  if (bytes > field + 4) crc = crc32Update(crc, data + field + 4, bytes - field - 4);
  return ~crc;
}

GptHeader parseGptHeader(const uint8_t *block, size_t blockBytes, uint64_t expectedLba)
{
  GptHeader h;
  if (!block || blockBytes < kGptHeaderMinBytes) {
    h.error = "short block";
    return h;
  }
  static const uint8_t kSignature[8] = {0x45, 0x46, 0x49, 0x20, 0x50, 0x41, 0x52, 0x54}; // "EFI PART"
  for (unsigned i = 0; i < 8; ++i) {
    if (block[i] != kSignature[i]) {
      h.error = "signature";
      return h;
    }
  }
  h.headerBytes = le32(block + 12);
  h.headerCrc = le32(block + 16);
  h.currentLba = le64(block + 24);
  h.backupLba = le64(block + 32);
  h.firstUsableLba = le64(block + 40);
  h.lastUsableLba = le64(block + 48);
  h.entriesLba = le64(block + 72);
  h.entryCount = le32(block + 80);
  h.entrySize = le32(block + 84);
  h.entriesCrc = le32(block + 88);
  if (le32(block + 8) != 0x00010000U) {
    h.error = "revision";
    return h;
  }
  if (h.headerBytes < kGptHeaderMinBytes || h.headerBytes > blockBytes) {
    h.error = "header-size";
    return h;
  }
  if (le32(block + 20) != 0) {
    h.error = "reserved";
    return h;
  }
  if (h.currentLba != expectedLba) {
    h.error = "current-lba";
    return h;
  }
  if (crc32(block, h.headerBytes, true) != h.headerCrc) {
    h.error = "header-crc";
    return h;
  }
  if (h.entrySize != kGptEntrySize || h.entryCount == 0 || h.entryCount > kGptMaxEntries) {
    h.error = "entry-geometry";
    return h;
  }
  const uint64_t entriesBytes = static_cast<uint64_t>(h.entryCount) * h.entrySize;
  const uint64_t entriesBlocks = (entriesBytes + kLogicalBlockBytes - 1) / kLogicalBlockBytes;
  if (h.entriesLba < kGptEntriesLba || h.entriesLba + entriesBlocks > h.firstUsableLba) {
    h.error = "entries-lba";
    return h;
  }
  // OPD2405：主分区表放在 LBA 2、first usable = 8、misc 起点 = 8。这些是硬约束；如果实测 GPT 不同，
  // 必须改这里并在设计文档记录，而不是悄悄放宽。
  if (h.firstUsableLba != kGptFirstUsableLba || h.entriesLba != kGptEntriesLba) {
    h.error = "opd2405-geometry";
    return h;
  }
  if (h.lastUsableLba < h.firstUsableLba || h.backupLba <= h.lastUsableLba) {
    h.error = "usable-range";
    return h;
  }
  h.valid = true;
  h.error = nullptr;
  return h;
}

bool validateGptEntries(const GptHeader &header, const uint8_t *entries, size_t entriesBytes)
{
  if (!header.valid || !entries || header.entrySize != kGptEntrySize || header.entryCount == 0 ||
      header.entryCount > kGptMaxEntries) return false;
  const size_t needed = static_cast<size_t>(header.entryCount) * header.entrySize;
  if (entriesBytes < needed) return false;
  return crc32(entries, needed, false) == header.entriesCrc;
}

Status findGptPartition(const GptHeader &header, const uint8_t *entries, size_t entriesBytes, const char *name,
                        GptPartition *out)
{
  if (!header.valid || !entries || !name || !out) return Status::GptInvalid;
  if (!validateGptEntries(header, entries, entriesBytes)) return Status::GptCrcMismatch;
  bool found = false;
  GptPartition result;
  for (uint32_t i = 0; i < header.entryCount; ++i) {
    GptPartition p;
    if (!decodePartition(header, entries, entriesBytes, i, &p)) return Status::OutOfBounds;
    if (!p.used) continue;
    // 分区必须落在 usable 范围内且不与之前的分区重叠（GPT 合法性检查，与 Sheng RootLayout 对齐）。
    if (p.firstLba < header.firstUsableLba || p.lastLba < p.firstLba || p.lastLba > header.lastUsableLba)
      return Status::OutOfBounds;
    for (uint32_t prior = 0; prior < i; ++prior) {
      GptPartition other;
      if (!decodePartition(header, entries, entriesBytes, prior, &other)) return Status::OutOfBounds;
      if (other.used && p.firstLba <= other.lastLba && other.firstLba <= p.lastLba) return Status::OutOfBounds;
    }
    bool match = true;
    for (unsigned c = 0; c < 37; ++c) {
      if (p.name[c] != name[c]) {
        match = false;
        break;
      }
      if (name[c] == 0) break;
    }
    if (match) {
      if (found) return Status::GptInvalid; // 重名：拒绝猜测
      result = p;
      found = true;
    }
  }
  if (!found) return Status::GptPartitionNotFound;
  *out = result;
  return Status::Ok;
}

bool readGptPartition(const GptHeader &header, const uint8_t *entries, size_t entriesBytes, uint32_t index,
                      GptPartition *out)
{
  return decodePartition(header, entries, entriesBytes, index, out);
}

bool isOpd2405GptLun(uint32_t lun) { return lun == kGptLun; }

bool isOpd2405MiscPartition(const GptPartition &misc)
{
  if (!misc.used) return false;
  const char wanted[] = "misc";
  for (unsigned i = 0; i < sizeof(wanted); ++i) {
    if (misc.name[i] != wanted[i]) return false;
  }
  return misc.firstLba == kMiscFirstLba;
}

bool windowWithinUserdata(uint64_t userdataFirstLba, uint64_t userdataLastLba, uint64_t lba, uint64_t blocks)
{
  if (blocks == 0 || userdataLastLba < userdataFirstLba) return false;
  if (lba < userdataFirstLba || lba > userdataLastLba) return false;
  return blocks - 1 <= userdataLastLba - lba; // 无溢出
}

} // namespace MtkUfs
