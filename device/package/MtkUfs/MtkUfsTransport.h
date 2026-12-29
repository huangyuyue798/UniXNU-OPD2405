// SPDX-License-Identifier: BSD-2-Clause-Patent
// MtkUfs — UFSHCI UTP 传输布局 / UPIU 构造与解析（标准寄存器模型，复用 ShengUfs RootCommands.h 的结论）。
//
// 布局与 Linux include/ufs/ufshci.h 及 ShengUfs RootTransportLayout.h / RootCommands.h 一致：
//   - UTRD：32 字节，两个表项共享一条 64 B cache line；请求表放独立 write-combined 页（或每槽独占一行）
//     才能安全地按槽 clean/invalidate；本项目选择“请求表独占 WC 页 + 每槽 entry = slot”，32 槽全用。
//   - UCD：每槽 2048 字节；偏移 0 = Command UPIU（512 B），512 = Response UPIU（512 B），1024 = PRDT。
//   - PRDT：每项 16 字节，最多 kMaxPrds=64 项，单项 ≤ 256 KiB，单命令总长 ≤ 1 MiB；数据缓冲 4 字节对齐
//     （工程上要求页对齐以走零拷贝）。
// 本文件只做描述符打包/解析，不触碰 MMIO。
#ifndef MTK_UFS_TRANSPORT_H
#define MTK_UFS_TRANSPORT_H

#include <stdint.h>
#include <stddef.h>

#include "MtkUfsPlatform.h"

namespace MtkUfs {

constexpr uint32_t kUpiuResponseOffset = 512U;
constexpr uint32_t kPrdtOffset = 1024U;
constexpr uint32_t kUcdStride = 2048U;
constexpr uint32_t kUtrdBytes = 32U;
constexpr uint32_t kSlotsMax = 32U;
constexpr uint32_t kResponseUpiuBytes = 512U;
constexpr uint32_t kPrdEntryBytes = 16U;
constexpr uint32_t kMaxPrds = (kUcdStride - kPrdtOffset) / kPrdEntryBytes; // 64
constexpr uint32_t kPrdMaxBytes = 256U * 1024U;
constexpr uint32_t kTransferMaxBytes = 1U << 20;
constexpr uint32_t kDataAreaMaxBytes = 131072U; // ShengUfs kDataMax（128 KiB 每槽内嵌数据区）

// UTRD dword0：command_type=1（UFS storage，与 ShengUfs 0x10000000 一致）、data_direction[26:25]、interrupt[24]。
constexpr uint32_t kUtrdCommandTypeUfsStorage = 1U << 28;
constexpr uint32_t kUtrdInterruptBit = 1U << 24;
constexpr uint32_t kOcsInvalid = 0x0FU;

enum class DataDirection : uint32_t {
  None = 0,
  HostToDevice = 1, // UPIU flags W=0x20，UTRD DD=1
  DeviceToHost = 2, // UPIU flags R=0x40，UTRD DD=2
};

// UTRD 的 8 个 dword（32 字节，little-endian）
struct Utrd {
  uint32_t dw[8];
};
static_assert(sizeof(Utrd) == kUtrdBytes, "UTRD must be 32 bytes");

// PRDT 项（16 字节）：64-bit 地址、保留、传输字节数 - 1
struct PrdEntry {
  uint32_t addrLo;
  uint32_t addrHi;
  uint32_t reserved;
  uint32_t sizeMinus1;
};
static_assert(sizeof(PrdEntry) == kPrdEntryBytes, "PRD entry must be 16 bytes");
static_assert(kMaxPrds == 64U, "MT6897 UCD layout gives 64 PRDT entries");

// UTRD 构造：清空 32 B；dw2 = 0xF（OCS 无效初始值）；dw4/5 = UCD 物理地址；dw6 = 响应 UPIU 长度/偏移；
// dw7 = PRDT 项数/偏移。dataBytes 必须与 PRDT 总长一致（由调用者保证；buildPrdTable 返回总长）。
void buildUtrd(Utrd &utrd, uint64_t ucdPhys, DataDirection direction, bool interrupt, uint32_t dataBytes,
               uint32_t prdEntries);

// PRDT 打包：把 (dmaAddr[i], bytes[i]) 写进 ucd+kPrdtOffset，校验项数/单项长度/4 字节对齐/总长 ≤ 1 MiB。
// 相邻且连续的 PRD 可合并到 ≤ 256 KiB（hostBuildPrds 同款逻辑）；调用者负责 cache clean。
Status buildPrdTable(uint8_t *ucd, uint32_t ucdBytes, const uint64_t *dmaAddrs, const uint32_t *bytes,
                     uint32_t count, uint32_t *totalBytes);

// Command UPIU（0x01）：ucd[0]=0x01，[1]=flags(R=0x40/W=0x20/none=0)，[2]=lun，[3]=tag，
// [12..15]=be32(dataBytes)，[16..]=CDB。cdbLength ≤ 16、dataBytes ≤ kTransferMaxBytes、有数据时方向不能为 None。
Status buildCommandUpiu(uint8_t *ucd, uint32_t ucdBytes, uint8_t lun, uint8_t tag, const uint8_t *cdb,
                        uint32_t cdbLength, DataDirection direction, uint32_t dataBytes);

// NOP OUT（0x00，无数据，tag 在 [3]）
Status buildNopOutUpiu(uint8_t *ucd, uint32_t ucdBytes, uint8_t tag);

// Query Request UPIU（0x16）：opcode 0x03 READ ATTRIBUTE / 0x05 READ FLAG / 0x04 WRITE ATTRIBUTE ...
// [5]=0x01（standard read/write request），[12]=opcode，[13]=idn，[14]=index，[15]=selector。
Status buildQueryUpiu(uint8_t *ucd, uint32_t ucdBytes, uint8_t tag, uint8_t opcode, uint8_t idn,
                      uint8_t index = 0, uint8_t selector = 0);

// Response 解析结果
struct UpiuResponse {
  bool headerOk = false;
  uint8_t type = 0;
  uint8_t flags = 0;
  uint8_t lun = 0;
  uint8_t tag = 0;
  uint16_t scsiStatus = 0xFFFF;
  uint32_t residual = 0;
  uint32_t sense = 0; // sense key << 16 | ASC << 8 | ASCQ
  bool protocolError = false; // 短包/超量/非零残余/标志位错误
};

// Command Response UPIU（0x21）解析与校验（对照 ShengUfs hostResponseHeader + hostScsiAwait）。
Status parseCommandResponse(const uint8_t *ucd, uint32_t ucdBytes, uint8_t expectedLun, uint8_t expectedTag,
                            UpiuResponse *out);

// NOP IN Response UPIU（0x20）：type/tag/lun=0/长度 0/结果字节 0。
Status parseNopResponse(const uint8_t *ucd, uint32_t ucdBytes, uint8_t expectedTag);

// Query Response UPIU（0x36）：校验 type/tag/opcode/idn/index/selector 与结果字节，返回 be32(rsp+20)。
Status parseQueryResponse(const uint8_t *ucd, uint32_t ucdBytes, uint8_t expectedTag, uint8_t opcode, uint8_t idn,
                          uint32_t *value);

// ---- 常用 SCSI CDB（10 字节 / 6 字节），只做字节填充 ----
void buildCdbInquiry(uint8_t cdb[6], uint8_t allocBytes = 36);
void buildCdbTestUnitReady(uint8_t cdb[6]);
void buildCdbReadCapacity10(uint8_t cdb[10]);
void buildCdbRead10(uint8_t cdb[10], uint32_t lba, uint16_t blocks);
void buildCdbWrite10(uint8_t cdb[10], uint32_t lba, uint16_t blocks);
void buildCdbReportLuns(uint8_t cdb[12], uint32_t allocBytes = 256);
void buildCdbRequestSense(uint8_t cdb[6], uint8_t allocBytes = 18);
// 注意：不提供 START STOP UNIT / 电源条件切换 CDB —— OPD2405 禁止运行时电源状态切换（README §不变量）。
void buildCdbSyncCache10(uint8_t cdb[10]);

} // namespace MtkUfs

#endif // MTK_UFS_TRANSPORT_H
