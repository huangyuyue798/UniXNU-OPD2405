// SPDX-License-Identifier: BSD-2-Clause-Patent
// MtkUfs — GPT / LUN2 几何与窗口边界（OPD2405: GPT 在 LUN2，4 KiB 逻辑块，misc 从绝对 LBA 8 开始）。
//
// 与 ShengUfs RootLayout.h 的差异：
//   - ShengUfs 把 LUN 0、LBA 1 固定写死，并在 userdata 首块上找 Sheng 私有 "SHNGROOT" manifest；
//   - OPD2405 的分区表在 LUN2（Android /dev/block/sdc，by-name 全部指向 sdc*），4 KiB 块，
//     GPT header @ LBA 1、分区表 @ LBA 2、first usable LBA = 8、misc 首 LBA = 8；
//   - 这里只做标准 GPT 解析与窗口边界检查，不假设任何 Sheng manifest；userdata 的 [first_lba,
//     last_lba] 仍必须以本机实测 GPT 填 board.toml（当前采集缺 GPT dump，是 P2 未决项）。
#ifndef MTK_UFS_GPT_H
#define MTK_UFS_GPT_H

#include <stdint.h>
#include <stddef.h>

#include "MtkUfsPlatform.h"

namespace MtkUfs {

// OPD2405 存储几何（[VENDOR-FDT]/[MAINLINE]/[LIVE] by-name + Android 挂载点，见 reports/p2-ufs-design.md）
constexpr uint32_t kLogicalBlockBytes = 4096U;   // sdc 的逻辑块（Android 侧 4 KiB）
constexpr uint32_t kGptLun = 2U;                 // GPT/分区表所在 LUN（/dev/block/sdc）；不是 LUN 0
constexpr uint64_t kGptHeaderLba = 1ULL;         // 主 GPT header
constexpr uint64_t kGptEntriesLba = 2ULL;        // 分区表项（count*128 B 占 4 KiB 块）
constexpr uint64_t kGptFirstUsableLba = 8ULL;    // 第一个可用 LBA（misc 起点）
constexpr uint64_t kMiscFirstLba = 8ULL;         // misc 分区起始绝对 LBA
constexpr uint32_t kGptEntrySize = 128U;
constexpr uint32_t kGptMaxEntries = 128U;        // Linux/Android 常见 128 项表；board.toml 的 [userdata] 以此为准
constexpr uint32_t kGptHeaderMinBytes = 92U;

// GPT 头（从 LBA 1 的 4096 字节块解析）
struct GptHeader {
  bool valid = false;
  const char *error = nullptr;
  uint64_t currentLba = 0;
  uint64_t backupLba = 0;
  uint64_t firstUsableLba = 0;
  uint64_t lastUsableLba = 0;
  uint64_t entriesLba = 0;
  uint32_t entryCount = 0;
  uint32_t entrySize = 0;
  uint32_t entriesCrc = 0;
  uint32_t headerCrc = 0;
  uint32_t headerBytes = 0;
};

// 分区（名字从 UTF-16LE 转成 ASCII；非 ASCII 字符替换为 '?'）
struct GptPartition {
  bool used = false;
  char name[37] = {};
  uint64_t firstLba = 0;
  uint64_t lastLba = 0;
  uint8_t typeGuid[16] = {};
  uint8_t uniqueGuid[16] = {};
  uint32_t attributes = 0;
};

// 标准反射 CRC32（IEEE 802.3，poly 0xEDB88320）；header 模式下把 header CRC 字段（偏移 16..19）视作 0。
uint32_t crc32(const uint8_t *data, size_t bytes, bool zeroHeaderCrcField = false);
uint32_t crc32Update(uint32_t crc, const uint8_t *data, size_t bytes);

// 解析并校验 LBA1 GPT 头：签名 "EFI PART"、revision 0x00010000、header size、reserved=0、
// currentLba==expectedLba、header CRC。entries 的 CRC 由调用者用 crc32(entries, count*entrySize) 对比。
GptHeader parseGptHeader(const uint8_t *block, size_t blockBytes, uint64_t expectedLba = kGptHeaderLba);

// 校验分区表数组 CRC 与几何（entrySize 必须 128，count<=128，entries 不越界等）。
bool validateGptEntries(const GptHeader &header, const uint8_t *entries, size_t entriesBytes);

// 从分区表数组里按名字找唯一分区；返回 Status::Ok / GptPartitionNotFound / GptInvalid / OutOfBounds。
// 名字比较大小写敏感、要求 ASCII 精确匹配（"userdata" / "misc"）。
Status findGptPartition(const GptHeader &header, const uint8_t *entries, size_t entriesBytes, const char *name,
                        GptPartition *out);

// 枚举第 index 个已使用分区（用于打印/日志）。返回 false 表示越界或未使用。
bool readGptPartition(const GptHeader &header, const uint8_t *entries, size_t entriesBytes, uint32_t index,
                      GptPartition *out);

// OPD2405 固定不变量：GPT 在 LUN2；misc 分区的 first_lba 必须等于 8（用于实机探针自检）。
bool isOpd2405GptLun(uint32_t lun);
bool isOpd2405MiscPartition(const GptPartition &misc);

// userdata 与窗口边界：绝对 LBA 访问 [lba, lba+blocks) 必须落在 userdata 分区 [firstLba, lastLba] 内。
bool windowWithinUserdata(uint64_t userdataFirstLba, uint64_t userdataLastLba, uint64_t lba, uint64_t blocks);

// 绝对 LBA → 字节偏移（始终用观测到的 4096 逻辑块，避免与 512 字节页混用）。
inline uint64_t lbaToBytes(uint64_t lba) { return lba * kLogicalBlockBytes; }

} // namespace MtkUfs

#endif // MTK_UFS_GPT_H
