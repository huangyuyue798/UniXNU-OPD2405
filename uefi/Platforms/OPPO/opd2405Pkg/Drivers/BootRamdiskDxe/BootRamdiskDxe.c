/** @file
  UniXNU payload of OPD2405 (OPPO Pad 3) as a read-only Block I/O device.

  UniXNU ships its payload (configuration, kernel, ADT, trust cache) as a FAT
  volume. This driver publishes it as a read-only, 512-byte-sector Block I/O
  device, so Partition/Fat drivers mount the payload volume.

  Primary transport: the payload is the vendor_boot vendor_ramdisk. LK loads
  it to ramdisk_addr 0x66F00000, appends the init_boot ramdisk after it, and
  exposes both through linux,initrd-start/-end in /chosen, pointing at the
  merged range. SEC keeps x0 (the DT copied to tags_addr 0x47C80000) in the
  gSiliciumEntryArgHobGuid HOB. The initrd must lie inside the reserved "Boot
  Ramdisk" region of the opd2405 memory map. The trailing init_boot ramdisk
  makes the total size unaligned; the published range is rounded up to a
  sector (it is still far below the 64 MiB region).

  Fallback: an older transport appended a compressed payload to the UEFI FD
  inside the boot image kernel gzip stream. It lands in the reserved "Boot
  Payload" window at 0x40400000 and is only used when /chosen carries no
  initrd, so a stale window cannot mask the ramdisk transport.

  In both cases the payload is a FAT image; the compressed fallback adds a
  16-byte wrapper (magic 'XNUZ', uncompressed size, compressed size,
  reserved) followed by a UEFI-compressed FAT image.

  Derived from UniXNU/uefi-sheng shengPkg ShengBootMemoryDxe (initrd part).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/FdtLib.h>
#include <Library/HobLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Protocol/GraphicsOutput.h>
#include <Library/MemoryMapHelperLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDecompressLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/Decompress.h>

#define RAM_BLOCK_SIZE  512

//
// Bring-up diagnostic: the outcome of this driver as a variable, so the BDS
// report on the panel can show it (there is no reachable serial console).
// Removed once the payload volume is verified on hardware.
//
STATIC CONST EFI_GUID  mDiagGuid = {
  0x5b5c2f01, 0x88a3, 0x4a55, { 0xb6, 0x77, 0x19, 0x2c, 0xd3, 0x41, 0xab, 0x9e }
};

STATIC
VOID
DiagInfo (
  IN CONST CHAR8  *Format,
  ...
  )
{
  VA_LIST  Args;
  CHAR8    Text[120];

  VA_START (Args, Format);
  AsciiVSPrint (Text, sizeof (Text), Format, Args);
  VA_END (Args);
  gRT->SetVariable (
         L"UniXNURamdisk",
         (EFI_GUID *)&mDiagGuid,
         EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
         AsciiStrLen (Text) + 1,
         Text
         );
  DEBUG ((DEBUG_ERROR, "OPD2405RD: %a\n", Text));
}

//
// MediaTek image header in front of the boot image ramdisk: checked by LK
// FUN_41e03880, written by build_uefi.py mtk_image_section (magic, payload
// size, 32-byte name "ROOTFS", 0xFF padding to 512 bytes).
//
#define MTK_HEADER_MAGIC  0x58881688U
#define MTK_HEADER_SIZE   512

//
// Compressed payload: 16-byte wrapper (magic, uncompressed size, compressed
// size, reserved) followed by a UEFI-compressed FAT image. LK may append the
// vendor_boot ramdisk after this stream, so only the wrapper's compressed
// size is consumed.
//
#define COMPRESSED_PAYLOAD_MAGIC         SIGNATURE_32 ('X', 'N', 'U', 'Z')
#define COMPRESSED_PAYLOAD_HEADER_SIZE   16

//
// Packed payload (unixnu ramdisk.py uefi-chunks): 'UNXNFAT1', u64 logical
// size, u32 chunk size (1 MiB), u32 chunk count, then one (u64 offset, u32
// length) entry per chunk and the UEFI-compressed chunks, 8-byte aligned.
// The logical FAT is exposed through a one-chunk read cache.
//
#define PACKED_HEADER_SIZE   24
#define PACKED_CHUNK_SIZE    (1024 * 1024)


//
// Bring-up diagnostic (diag71): what the payload holds at the prelink record
// page and at the entry instruction, before the FAT driver reads it. The
// offsets come from the payload walk in build-entry-hunt-71.sh, which refuses
// to build if the geometry moves. The variable transport failed silently on
// diag70, so the block is copied to a fixed page instead: the last page of
// the 16 MiB boot payload window. DarwinBoot reads it into the entry-hunt
// readback block. Remove once settled.
//
#define PAYLOAD_PROBE_MAGIC       0x3037505244ULL  /* "DRP70" */
#define PAYLOAD_PROBE_VOL_REC     0x01917A00ULL
#define PAYLOAD_PROBE_VOL_ENTRY   0x028B5688ULL
#define PAYLOAD_PROBE_NAME_OFF    0x168
#define PAYLOAD_PROBE_FLAGS_OFF   0x180
#define PAYLOAD_PROBE_PAGE        0x433FF000ULL    /* 0x40400000 + 0x03000000 - 0x1000 */

#pragma pack(1)
typedef struct {
  UINT64  Magic;
  UINT64  Destination;
  UINT64  Size;
  UINT64  RecSig;
  UINT64  RecName;
  UINT64  RecFlags;
  UINT64  Entry;
} PAYLOAD_PROBE_BLOCK;

typedef struct {
  VENDOR_DEVICE_PATH          Vendor;
  EFI_DEVICE_PATH_PROTOCOL    End;
} RAM_BLOCK_DEVICE_PATH;
#pragma pack()

STATIC RAM_BLOCK_DEVICE_PATH  mDevicePath = {
  {
    { HARDWARE_DEVICE_PATH, HW_VENDOR_DP, { (UINT8)sizeof (VENDOR_DEVICE_PATH), (UINT8)(sizeof (VENDOR_DEVICE_PATH) >> 8) } },
    { 0x5D3A0B2C, 0x8167, 0x4A04, { 0xB3, 0x0D, 0x52, 0x41, 0x4D, 0x44, 0x49, 0x53 } }
  },
  { END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, { sizeof (EFI_DEVICE_PATH_PROTOCOL), 0 } }
};

STATIC UINT8                    *mRamBase;
STATIC EFI_BLOCK_IO_MEDIA       mMedia;
STATIC BOOLEAN                  mPacked;
STATIC UINT8                    *mPackedBase;
STATIC UINT32                   mPackedChunks;
STATIC UINT64                   mPackedLogical;
STATIC UINT32                   mCachedChunk = MAX_UINT32;
STATIC UINT8                    *mChunkCache;
STATIC EFI_DECOMPRESS_PROTOCOL  *mDecompress;

STATIC
UINT64
ReadCells (
  IN CONST VOID  *Data,
  IN UINT32      Cells
  )
{
  if (Cells == 2) {
    return Fdt64ToCpu (ReadUnaligned64 (Data));
  }

  return Fdt32ToCpu (ReadUnaligned32 (Data));
}

STATIC
BOOLEAN
InsideRegion (
  IN CHAR8   *RegionName,
  IN UINT64  Base,
  IN UINT64  Size
  )
{
  EFI_MEMORY_REGION_DESCRIPTOR  Region;

  if (EFI_ERROR (LocateMemoryRegionByName (RegionName, &Region))) {
    return FALSE;
  }

  return (Size != 0) && (Base >= Region.Address) && (Base + Size > Base) &&
         (Base + Size <= Region.Address + Region.Length);
}

STATIC
EFI_STATUS
ReadPackedChunk (
  IN UINT32  Index
  )
{
  UINT32  Offset;
  UINT32  Length;
  UINT32  DestinationBytes;
  UINT32  ScratchBytes;
  UINT32  Expected;
  VOID    *Scratch;
  EFI_STATUS  Status;

  if (Index == mCachedChunk) {
    return EFI_SUCCESS;
  }
  if (Index >= mPackedChunks) {
    return EFI_INVALID_PARAMETER;
  }
  Offset = ReadUnaligned32 ((CONST UINT32 *)(mPackedBase + PACKED_HEADER_SIZE + Index * 8));
  Length = ReadUnaligned32 ((CONST UINT32 *)(mPackedBase + PACKED_HEADER_SIZE + Index * 8 + 4));
  DestinationBytes = 0;
  ScratchBytes     = 0;
  Status = mDecompress->GetInfo (mDecompress, mPackedBase + Offset, Length,
                                 &DestinationBytes, &ScratchBytes);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Expected = (UINT32)((mPackedLogical - (UINT64)Index * PACKED_CHUNK_SIZE) > PACKED_CHUNK_SIZE ?
                      PACKED_CHUNK_SIZE : (mPackedLogical - (UINT64)Index * PACKED_CHUNK_SIZE));
  if (DestinationBytes != Expected) {
    return EFI_COMPROMISED_DATA;
  }
  Scratch = NULL;
  if (ScratchBytes != 0) {
    Scratch = AllocatePool (ScratchBytes);
    if (Scratch == NULL) {
      return EFI_OUT_OF_RESOURCES;
    }
  }
  Status = mDecompress->Decompress (mDecompress, mPackedBase + Offset, Length,
                                    mChunkCache, DestinationBytes, Scratch, ScratchBytes);
  if (Scratch != NULL) {
    FreePool (Scratch);
  }
  if (!EFI_ERROR (Status)) {
    mCachedChunk = Index;
  }
  return Status;
}


STATIC
VOID
DiagBand (
  IN UINT32  Color,
  IN UINTN   Row
  )
{
  EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop;
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL  Pixel;

  if (EFI_ERROR (gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&Gop))) {
    return;
  }

  Pixel.Blue     = (UINT8)(Color & 0xFF);
  Pixel.Green    = (UINT8)((Color >> 8) & 0xFF);
  Pixel.Red      = (UINT8)((Color >> 16) & 0xFF);
  Pixel.Reserved = 0xFF;
  Gop->Blt (Gop, &Pixel, EfiBltVideoFill, 0, 0, 0, (UINTN)(Row * 200),
            Gop->Mode->Info->HorizontalResolution, 180, 0);
}

STATIC
VOID
DiagHang (
  IN UINT32  Color,
  IN UINTN   Row
  )
{
  DiagBand (Color, Row);
  CpuDeadLoop ();
}

STATIC
EFI_STATUS
EFIAPI
RamBlockReset (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN BOOLEAN                ExtendedVerification
  )
{
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
RamBlockRead (
  IN  EFI_BLOCK_IO_PROTOCOL  *This,
  IN  UINT32                 MediaId,
  IN  EFI_LBA                Lba,
  IN  UINTN                  BufferSize,
  OUT VOID                   *Buffer
  )
{
  if (Buffer == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (MediaId != mMedia.MediaId) {
    return EFI_MEDIA_CHANGED;
  }

  if ((BufferSize % RAM_BLOCK_SIZE) != 0) {
    return EFI_BAD_BUFFER_SIZE;
  }

  if ((Lba > mMedia.LastBlock) || ((BufferSize / RAM_BLOCK_SIZE) > (mMedia.LastBlock + 1 - Lba))) {
    return EFI_INVALID_PARAMETER;
  }

  if (!mPacked) {
    CopyMem (Buffer, mRamBase + Lba * RAM_BLOCK_SIZE, BufferSize);
    return EFI_SUCCESS;
  }
  {
    UINT64  Offset = Lba * RAM_BLOCK_SIZE;
    UINTN   Left   = BufferSize;
    UINT8   *Out   = Buffer;
    while (Left != 0) {
      UINT32  Chunk = (UINT32)(Offset / PACKED_CHUNK_SIZE);
      UINT32  InChunk = (UINT32)(Offset % PACKED_CHUNK_SIZE);
      UINT32  Take = PACKED_CHUNK_SIZE - InChunk;
      if (Take > Left) {
        Take = (UINT32)Left;
      }
      if (EFI_ERROR (ReadPackedChunk (Chunk))) {
        return EFI_DEVICE_ERROR;
      }
      CopyMem (Out, mChunkCache + InChunk, Take);
      Out += Take;
      Offset += Take;
      Left -= Take;
    }
  }
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
RamBlockWrite (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  IN VOID                   *Buffer
  )
{
  return EFI_WRITE_PROTECTED;
}

STATIC
EFI_STATUS
EFIAPI
RamBlockFlush (
  IN EFI_BLOCK_IO_PROTOCOL  *This
  )
{
  return EFI_SUCCESS;
}

STATIC EFI_BLOCK_IO_PROTOCOL  mBlockIo = {
  EFI_BLOCK_IO_PROTOCOL_REVISION,
  &mMedia,
  RamBlockReset,
  RamBlockRead,
  RamBlockWrite,
  RamBlockFlush
};

STATIC
EFI_STATUS
PublishBuffer (
  IN UINT64  Start,
  IN UINT64  End
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  Handle;

  mRamBase                = (UINT8 *)(UINTN)Start;
  mMedia.MediaId          = 1;
  mMedia.RemovableMedia   = FALSE;
  mMedia.MediaPresent     = TRUE;
  mMedia.LogicalPartition = FALSE;
  mMedia.ReadOnly         = TRUE;
  mMedia.WriteCaching     = FALSE;
  mMedia.BlockSize        = RAM_BLOCK_SIZE;
  mMedia.IoAlign          = 1;
  mMedia.LastBlock        = (End - Start) / RAM_BLOCK_SIZE - 1;

  Handle = NULL;
  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Handle,
                  &gEfiDevicePathProtocolGuid,
                  &mDevicePath,
                  &gEfiBlockIoProtocolGuid,
                  &mBlockIo,
                  NULL
                  );
  DiagInfo (
    "installed %lx-%lx last=%lx %r",
    Start,
    End,
    (UINT64)mMedia.LastBlock,
    Status
    );
  return Status;
}

STATIC
VOID
WritePayloadProbe (
  IN UINT64  Start,
  IN UINT64  End
  )
{
  PAYLOAD_PROBE_BLOCK  ProbeBlock;

  ZeroMem (&ProbeBlock, sizeof (ProbeBlock));
  ProbeBlock.Magic       = PAYLOAD_PROBE_MAGIC;
  ProbeBlock.Destination = Start;
  ProbeBlock.Size        = End - Start;
  if (End - Start >= PAYLOAD_PROBE_VOL_REC + PAYLOAD_PROBE_FLAGS_OFF + 8) {
    ProbeBlock.RecSig   = ReadUnaligned64 ((VOID *)(UINTN)(Start + PAYLOAD_PROBE_VOL_REC));
    ProbeBlock.RecName  = ReadUnaligned64 ((VOID *)(UINTN)(Start + PAYLOAD_PROBE_VOL_REC + PAYLOAD_PROBE_NAME_OFF));
    ProbeBlock.RecFlags = ReadUnaligned64 ((VOID *)(UINTN)(Start + PAYLOAD_PROBE_VOL_REC + PAYLOAD_PROBE_FLAGS_OFF));
  }
  if (End - Start >= PAYLOAD_PROBE_VOL_ENTRY + 8) {
    ProbeBlock.Entry = ReadUnaligned64 ((VOID *)(UINTN)(Start + PAYLOAD_PROBE_VOL_ENTRY));
  }
  CopyMem ((VOID *)(UINTN)PAYLOAD_PROBE_PAGE, &ProbeBlock, sizeof (ProbeBlock));
  DiagInfo (
    "volume probe %lx/%lx/%lx entry %lx",
    ProbeBlock.RecSig,
    ProbeBlock.RecName,
    ProbeBlock.RecFlags,
    ProbeBlock.Entry
    );
}

STATIC
EFI_STATUS
PublishPayload (
  IN UINT64   Start,
  IN UINT64   End,
  IN BOOLEAN  AllowRaw
  )
{
  EFI_STATUS            Status;
  UINT32                CompressedSize;
  UINT32                UncompressedSize;
  UINT32                DestinationSize;
  UINT32                ScratchSize;
  EFI_PHYSICAL_ADDRESS  Destination;
  EFI_PHYSICAL_ADDRESS  Scratch;

  if ((End - Start >= COMPRESSED_PAYLOAD_HEADER_SIZE) &&
      (ReadUnaligned32 ((VOID *)(UINTN)Start) == COMPRESSED_PAYLOAD_MAGIC))
  {
    UncompressedSize = ReadUnaligned32 ((VOID *)(UINTN)(Start + 4));
    CompressedSize   = ReadUnaligned32 ((VOID *)(UINTN)(Start + 8));
    if ((CompressedSize == 0) ||
        ((UINT64)CompressedSize > End - Start - COMPRESSED_PAYLOAD_HEADER_SIZE))
    {
      DiagInfo ("compressed payload size %x bad", CompressedSize);
      return EFI_INVALID_PARAMETER;
    }

    Status = UefiDecompressGetInfo (
               (VOID *)(UINTN)(Start + COMPRESSED_PAYLOAD_HEADER_SIZE),
               CompressedSize,
               &DestinationSize,
               &ScratchSize
               );
    if (EFI_ERROR (Status) || (DestinationSize == 0) ||
        (DestinationSize != UncompressedSize))
    {
      DiagInfo (
        "compressed payload info %r dest=%x want=%x",
        Status,
        DestinationSize,
        UncompressedSize
        );
      return EFI_INVALID_PARAMETER;
    }

    if ((DestinationSize % RAM_BLOCK_SIZE) != 0) {
      DiagInfo ("compressed payload %x not sector aligned", DestinationSize);
      return EFI_INVALID_PARAMETER;
    }

    Destination = 0;
    Status      = gBS->AllocatePages (
                         AllocateAnyPages,
                         EfiBootServicesData,
                         EFI_SIZE_TO_PAGES (DestinationSize),
                         &Destination
                         );
    if (EFI_ERROR (Status)) {
      DiagInfo ("compressed payload alloc %r", Status);
      return Status;
    }

    Scratch = 0;
    if (ScratchSize != 0) {
      Status = gBS->AllocatePages (
                      AllocateAnyPages,
                      EfiBootServicesData,
                      EFI_SIZE_TO_PAGES (ScratchSize),
                      &Scratch
                      );
      if (EFI_ERROR (Status)) {
        gBS->FreePages (Destination, EFI_SIZE_TO_PAGES (DestinationSize));
        DiagInfo ("compressed payload scratch %r", Status);
        return Status;
      }
    }

    Status = UefiDecompress (
               (VOID *)(UINTN)(Start + COMPRESSED_PAYLOAD_HEADER_SIZE),
               (VOID *)(UINTN)Destination,
               (VOID *)(UINTN)Scratch
               );
    if (ScratchSize != 0) {
      gBS->FreePages (Scratch, EFI_SIZE_TO_PAGES (ScratchSize));
    }

    if (EFI_ERROR (Status)) {
      gBS->FreePages (Destination, EFI_SIZE_TO_PAGES (DestinationSize));
      DiagInfo ("compressed payload decompress %r", Status);
      return Status;
    }

    WritePayloadProbe (Destination, Destination + DestinationSize);

    DiagInfo (
      "compressed payload %x -> %x at %lx",
      CompressedSize,
      DestinationSize,
      (UINT64)Destination
      );
    Start = Destination;
    End   = Start + DestinationSize;
  } else if ((End - Start >= PACKED_HEADER_SIZE) &&
             (CompareMem ((CONST VOID *)(UINTN)Start, "UNXNFAT1", 8) == 0))
  {
    UINT64  Logical  = ReadUnaligned64 ((CONST UINT64 *)(UINTN)(Start + 8));
    UINT32  Chunk    = ReadUnaligned32 ((CONST UINT32 *)(UINTN)(Start + 16));
    UINT32  Count    = ReadUnaligned32 ((CONST UINT32 *)(UINTN)(Start + 20));
    if ((Chunk != PACKED_CHUNK_SIZE) || (Logical == 0) || ((Logical % RAM_BLOCK_SIZE) != 0) ||
        (Logical > 1024ULL * 1024 * 1024) ||
        (Count != (Logical + PACKED_CHUNK_SIZE - 1) / PACKED_CHUNK_SIZE) ||
        ((UINT64)PACKED_HEADER_SIZE + (UINT64)Count * 8 > End - Start))
    {
      DiagInfo ("packed payload geometry bad");
      return EFI_INVALID_PARAMETER;
    }
    if (EFI_ERROR (gBS->LocateProtocol (&gEfiDecompressProtocolGuid, NULL, (VOID **)&mDecompress))) {
      DiagInfo ("packed payload: no decompress protocol");
      return EFI_NOT_FOUND;
    }
    mChunkCache = AllocatePool (PACKED_CHUNK_SIZE);
    if (mChunkCache == NULL) {
      return EFI_OUT_OF_RESOURCES;
    }
    mPacked        = TRUE;
    mPackedBase    = (UINT8 *)(UINTN)Start;
    mPackedChunks  = Count;
    mPackedLogical = Logical;
    mCachedChunk   = MAX_UINT32;
    if (EFI_ERROR (ReadPackedChunk (0))) {
      DiagInfo ("packed payload first chunk failed");
      mPacked = FALSE;
      return EFI_INVALID_PARAMETER;
    }
    DiagInfo ("packed payload %lx bytes, %u chunks, logical %lx", End - Start, Count, Logical);
    Start = (UINT64)(UINTN)mPackedBase;
    End   = Start + Logical;
  } else if (!AllowRaw) {
    return EFI_NOT_FOUND;
  } else {
    // LK appends the init_boot ramdisk after the vendor ramdisk, so the
    // /chosen range is not necessarily sector aligned. Round up within the
    // reserved region; the FAT volume ends at its own BPB.
    UINT64  AlignedEnd = ALIGN_VALUE (End, RAM_BLOCK_SIZE);

    if (!InsideRegion ("Boot Ramdisk", Start, AlignedEnd - Start)) {
      DiagInfo ("initrd %lx-%lx overflows Boot Ramdisk", Start, AlignedEnd);
      return EFI_INVALID_PARAMETER;
    }

    if (AlignedEnd != End) {
      DiagInfo ("initrd %lx-%lx rounded to %lx", Start, End, AlignedEnd);
      End = AlignedEnd;
    }

    WritePayloadProbe (Start, End);
  }

  return PublishBuffer (Start, End);
}

STATIC
EFI_STATUS
PublishInitrd (
  IN CONST VOID  *Fdt
  )
{
  INT32       Chosen;
  CONST VOID  *StartProp;
  CONST VOID  *EndProp;
  INT32       StartLength;
  INT32       EndLength;
  UINT64      Start;
  UINT64      End;

  Chosen = FdtPathOffset (Fdt, "/chosen");
  if (Chosen < 0) {
    DiagInfo ("no /chosen in dtb");
    return EFI_NOT_FOUND;
  }

  StartProp = FdtGetProp (Fdt, Chosen, "linux,initrd-start", &StartLength);
  EndProp   = FdtGetProp (Fdt, Chosen, "linux,initrd-end", &EndLength);
  if ((StartProp == NULL) || (EndProp == NULL) ||
      ((StartLength != 4) && (StartLength != 8)) || ((EndLength != 4) && (EndLength != 8)))
  {
    DiagInfo ("no initrd in chosen (sl=%d el=%d)", StartLength, EndLength);
    return EFI_NOT_FOUND;
  }

  Start = ReadCells (StartProp, StartLength / 4);
  End   = ReadCells (EndProp, EndLength / 4);
  if ((End <= Start) || !InsideRegion ("Boot Ramdisk", Start, End - Start)) {
    DiagInfo ("initrd %lx-%lx outside Boot Ramdisk", Start, End);
    return EFI_NOT_FOUND;
  }

  // The stock LK already strips the header; skip one left in place.
  if ((End - Start > MTK_HEADER_SIZE) &&
      (ReadUnaligned32 ((VOID *)(UINTN)Start) == MTK_HEADER_MAGIC))
  {
    UINT32  PayloadSize;

    PayloadSize = ReadUnaligned32 ((VOID *)(UINTN)(Start + 4));
    DiagInfo ("mtk header at %lx, payload %x", Start, PayloadSize);
    Start += MTK_HEADER_SIZE;
    if ((PayloadSize != 0) && (PayloadSize < End - Start)) {
      End = Start + PayloadSize;
    }
  }

  return PublishPayload (Start, End, TRUE);
}

STATIC
EFI_STATUS
PublishEmbeddedPayload (
  VOID
  )
{
  EFI_MEMORY_REGION_DESCRIPTOR  Region;

  if (EFI_ERROR (LocateMemoryRegionByName ("Boot Payload", &Region))) {
    return EFI_NOT_FOUND;
  }

  if ((ReadUnaligned32 ((VOID *)(UINTN)Region.Address) != COMPRESSED_PAYLOAD_MAGIC) &&
      (CompareMem ((CONST VOID *)(UINTN)Region.Address, "UNXNFAT1", 8) != 0))
  {
    DiagBand (0x808080, 0);
    return EFI_NOT_FOUND;
  }

  DiagInfo ("embedded payload at %lx", (UINT64)Region.Address);
  {
    EFI_STATUS  Status;
    UINT32      Color;

    Status = PublishPayload (Region.Address, Region.Address + Region.Length, FALSE);
    if (!EFI_ERROR (Status)) {
      DiagBand (0x00FF00, 0);
      return EFI_SUCCESS;
    }

    Color = 0xFF8000;
    if (Status == EFI_NOT_FOUND) {
      Color = 0xFF00FF;
    } else if (Status == EFI_INVALID_PARAMETER) {
      Color = 0xFFFF00;
    } else if (Status == EFI_COMPROMISED_DATA) {
      Color = 0x00FFFF;
    }

    DiagHang (Color, 1);
    return Status;
  }
}

EFI_STATUS
EFIAPI
BootRamdiskDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_HOB_GUID_TYPE  *Hob;
  UINT64             Dtb;

  // The embedded payload is the transport this port uses; try it first so a
  // stock LK initrd cannot shadow it.
  if (PublishEmbeddedPayload () != EFI_NOT_FOUND) {
    return EFI_SUCCESS;
  }

  Hob = GetFirstGuidHob (&gSiliciumEntryArgHobGuid);
  if (Hob == NULL) {
    DiagInfo ("no entry argument hob");
  } else {
    Dtb = *(UINT64 *)GET_GUID_HOB_DATA (Hob);

    // Only touch x0 when it points into the reserved LK DTB window.
    if ((Dtb & 7) != 0 || !InsideRegion ("LK DTB", Dtb, sizeof (FDT_HEADER))) {
      DiagInfo ("x0 %lx not in LK DTB", Dtb);
    } else if ((FdtCheckHeader ((VOID *)(UINTN)Dtb) != 0) ||
               !InsideRegion ("LK DTB", Dtb, FdtTotalSize ((VOID *)(UINTN)Dtb)))
    {
      DiagInfo ("x0 %lx not an fdt", Dtb);
    } else {
      DiagInfo ("dtb %lx size %x", Dtb, (UINT32)FdtTotalSize ((VOID *)(UINTN)Dtb));
      if (PublishInitrd ((VOID *)(UINTN)Dtb) != EFI_NOT_FOUND) {
        DiagBand (0x0000FF, 2);
        return EFI_SUCCESS;
      }
    }
  }

  // Fallback for kernels whose payload still rides in the FD gzip stream.
  if (PublishEmbeddedPayload () != EFI_NOT_FOUND) {
    return EFI_SUCCESS;
  }

  return EFI_SUCCESS;
}
