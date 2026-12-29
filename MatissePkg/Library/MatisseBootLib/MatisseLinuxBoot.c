// SPDX-License-Identifier: BSD-2-Clause-Patent
/** @file
  Redmi K50 Pro (matisse / MT6983) Linux / Android / EFI 引导实现
**/

#include <PiDxe.h>
#include <Uefi.h>

#include <Guid/Fdt.h>
#include <Guid/FileInfo.h>
#include <Library/ArmLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/FdtLib.h>
#include <Library/IoLib.h>
#include <Library/MatisseBootLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/LoadFile2.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/PartitionInfo.h>
#include <Protocol/SimpleFileSystem.h>

#define MATISSE_LOW_POOL_MAX          0x62EFFFFFULL
#define MATISSE_MAINLINE_PART_OFFSET  0x00800000ULL
#define MATISSE_LINUX_EARLYLOG_PA     0x7FFBF000ULL
#define MATISSE_LK_KERNEL_PA          0x40200000ULL
#define MATISSE_LK_KERNEL_MAX_BYTES   (60U * 1024U * 1024U)
#define MATISSE_LK_INITRD_PA          0x44000000ULL
#define MATISSE_LK_INITRD_MAX_BYTES   (56U * 1024U * 1024U)
#define MATISSE_LK_FDT_PA             0x47A00000ULL
#define MATISSE_LK_FDT_MAX_BYTES      (2U * 1024U * 1024U)
#define MATISSE_MATS_MAGIC_U32        0x5354414DU
#define MATISSE_MATS_STAGE_EDK2_U32   0x45444B32U
#define MATISSE_MATS_RING_OFF         0x2000U
#define MATISSE_MATS_RING_SZ          0xE000U
#define MATISSE_READ_CHUNK_BYTES      (4U * 1024U * 1024U)
#define MATISSE_ALIGN_UP(Val, Align)  (((Val) + ((Align) - 1ULL)) & ~((Align) - 1ULL))

#pragma pack(1)
typedef struct {
  UINT8   Magic[8];        /* "ANDROID!" */
  UINT32  KernelSize;
  UINT32  RamdiskSize;
  UINT32  OsVersion;
  UINT32  HeaderSize;
  UINT32  Reserved[4];
  UINT32  HeaderVersion;
  UINT8   Cmdline[1536];
} ANDROID_BOOT_HDR_V4;

typedef struct {
  UINT8   Magic[8];        /* "VNDRBOOT" */
  UINT32  HeaderVersion;
  UINT32  PageSize;
  UINT32  KernelAddr;
  UINT32  RamdiskAddr;
  UINT32  VendorRamdiskSize;
  UINT8   Cmdline[2048];
  UINT32  TagsAddr;
  UINT8   Name[16];
  UINT32  HeaderSize;
  UINT32  DtbSize;
  UINT64  DtbAddr;
  UINT32  VendorRamdiskTableSize;
  UINT32  VendorRamdiskTableEntryNum;
  UINT32  VendorRamdiskTableEntrySize;
  UINT32  BootconfigSize;
} VENDOR_BOOT_HDR_V4;

typedef struct {
  UINT32  Code0;
  UINT32  Code1;
  UINT64  TextOffset;
  UINT64  ImageSize;
  UINT64  Flags;
  UINT64  Res2;
  UINT64  Res3;
  UINT64  Res4;
  UINT32  Magic;           /* "ARMd" = 0x644D5241 */
  UINT32  Res5;
} ARM64_LINUX_IMAGE_HDR;
#pragma pack()

extern
VOID
EFIAPI
MatisseJumpToLinuxAsm (
  IN UINT64  FdtPa,
  IN UINT64  KernelEntry
  );

STATIC
EFI_STATUS
FindGptPartitionByName (
  IN  CONST CHAR16           *PartName,
  OUT EFI_BLOCK_IO_PROTOCOL  **OutBlkIo
  )
{
  EFI_STATUS  Status;
  UINTN       HandleCount = 0;
  EFI_HANDLE  *Handles    = NULL;

  if (PartName == NULL || OutBlkIo == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  *OutBlkIo = NULL;
  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &HandleCount, &Handles);
  if (EFI_ERROR (Status) || HandleCount == 0) {
    return EFI_NOT_FOUND;
  }

  Status = EFI_NOT_FOUND;
  for (UINTN i = 0; i < HandleCount; i++) {
    EFI_PARTITION_INFO_PROTOCOL  *PartInfo = NULL;
    EFI_BLOCK_IO_PROTOCOL        *BlkIo    = NULL;

    if (EFI_ERROR (gBS->HandleProtocol (Handles[i], &gEfiPartitionInfoProtocolGuid, (VOID **)&PartInfo)) ||
        PartInfo == NULL ||
        PartInfo->Type != PARTITION_TYPE_GPT)
    {
      continue;
    }

    if (StrCmp (PartInfo->Info.Gpt.PartitionName, PartName) == 0) {
      if (!EFI_ERROR (gBS->HandleProtocol (Handles[i], &gEfiBlockIoProtocolGuid, (VOID **)&BlkIo)) &&
          BlkIo != NULL && BlkIo->Media != NULL && BlkIo->Media->MediaPresent)
      {
        *OutBlkIo = BlkIo;
        Status    = EFI_SUCCESS;
        break;
      }
    }
  }

  if (Handles != NULL) {
    FreePool (Handles);
  }
  return Status;
}

STATIC
UINT32
TicksToMs (
  IN UINT64  StartTicks,
  IN UINT64  EndTicks
  )
{
  UINT64  Freq = ArmReadCntFrq ();

  if (Freq == 0 || EndTicks <= StartTicks) {
    return 0U;
  }
  return (UINT32)(((EndTicks - StartTicks) * 1000ULL) / Freq);
}

STATIC
EFI_STATUS
ReadPartitionBytes (
  IN  EFI_BLOCK_IO_PROTOCOL  *BlkIo,
  IN  UINT64                 ByteOffset,
  IN  UINTN                  ByteLen,
  OUT VOID                   *DstBuf
  )
{
  UINT32      BlkSz;
  UINT64      PartBytes;
  UINT8       *TmpBlk = NULL;
  UINT8       *Dst    = (UINT8 *)DstBuf;
  UINT64      CurOff  = ByteOffset;
  UINTN       Rem     = ByteLen;
  EFI_STATUS  Status  = EFI_SUCCESS;

  if (BlkIo == NULL || BlkIo->Media == NULL || DstBuf == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  if (ByteLen == 0) {
    return EFI_SUCCESS;
  }

  BlkSz     = BlkIo->Media->BlockSize;
  PartBytes = MultU64x32 (BlkIo->Media->LastBlock + 1ULL, BlkSz);
  if (BlkSz == 0 || ByteOffset > PartBytes || (UINT64)ByteLen > PartBytes - ByteOffset) {
    return EFI_BAD_BUFFER_SIZE;
  }

  TmpBlk = AllocatePool (BlkSz);
  if (TmpBlk == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  while (Rem > 0) {
    UINT64  Lba        = DivU64x32 (CurOff, BlkSz);
    UINT32  InBlkOff   = (UINT32)(CurOff - MultU64x32 (Lba, BlkSz));

    if (InBlkOff == 0 && Rem >= BlkSz) {
      UINTN   AlignedBytes = (Rem > MATISSE_READ_CHUNK_BYTES) ? MATISSE_READ_CHUNK_BYTES : Rem;
      UINTN   NumBlks      = AlignedBytes / BlkSz;
      UINTN   ChunkBytes   = NumBlks * BlkSz;

      for (UINTN Try = 0; Try < 3U; Try++) {
        Status = BlkIo->ReadBlocks (BlkIo, BlkIo->Media->MediaId, Lba, ChunkBytes, Dst);
        if (!EFI_ERROR (Status)) {
          break;
        }
        if (Try + 1U < 3U) {
          gBS->Stall (10000);
        }
      }
      if (EFI_ERROR (Status)) {
        break;
      }
      Dst    += ChunkBytes;
      CurOff += ChunkBytes;
      Rem    -= ChunkBytes;
    } else {
      UINTN  CopyLen = (UINTN)(BlkSz - InBlkOff);
      if (CopyLen > Rem) {
        CopyLen = Rem;
      }
      for (UINTN Try = 0; Try < 3U; Try++) {
        Status = BlkIo->ReadBlocks (BlkIo, BlkIo->Media->MediaId, Lba, BlkSz, TmpBlk);
        if (!EFI_ERROR (Status)) {
          break;
        }
        if (Try + 1U < 3U) {
          gBS->Stall (10000);
        }
      }
      if (EFI_ERROR (Status)) {
        break;
      }
      CopyMem (Dst, TmpBlk + InBlkOff, CopyLen);
      Dst    += CopyLen;
      CurOff += CopyLen;
      Rem    -= CopyLen;
    }
  }

  FreePool (TmpBlk);
  return Status;
}

STATIC
EFI_STATUS
AllocLowAlignedPages (
  IN  UINTN                 Bytes,
  OUT EFI_PHYSICAL_ADDRESS  *OutAddr
  )
{
  EFI_PHYSICAL_ADDRESS  Addr = MATISSE_LOW_POOL_MAX;
  UINTN                 Pages;
  EFI_STATUS            Status;

  if (Bytes == 0 || OutAddr == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Pages  = EFI_SIZE_TO_PAGES (Bytes);
  Status = gBS->AllocatePages (AllocateMaxAddress, EfiLoaderData, Pages, &Addr);
  if (!EFI_ERROR (Status)) {
    *OutAddr = Addr;
  }
  return Status;
}

STATIC
EFI_STATUS
LoadAndDecompressKernel (
  IN  EFI_BLOCK_IO_PROTOCOL  *BlkIo,
  IN  UINT64                 KernelPartOff,
  IN  UINT32                 KernelSize,
  OUT EFI_PHYSICAL_ADDRESS   *OutKernelBase2M,
  OUT EFI_PHYSICAL_ADDRESS   *OutKernelEntry,
  OUT UINTN                  *OutKernelSpan,
  OUT UINTN                  *OutDecompLen OPTIONAL,
  OUT UINT64                 *OutReadTicks OPTIONAL,
  OUT UINT64                 *OutDecompTicks OPTIONAL
  )
{
  EFI_STATUS              Status;
  EFI_PHYSICAL_ADDRESS    CompAddr    = 0;
  UINTN                   CompPages;
  UINT8                   *CompBuf;
  EFI_PHYSICAL_ADDRESS    RawAlloc    = 0;
  UINTN                   DecompCap   = 68U * 1024U * 1024U;
  UINTN                   AllocBytes;
  UINTN                   DecompLen   = 0;
  EFI_PHYSICAL_ADDRESS    Base2M;
  ARM64_LINUX_IMAGE_HDR   *ImgHdr;
  UINT64                  TextOff;
  UINT64                  ImgSize;
  UINTN                   TotalNeed;

  if (KernelSize < 64U) {
    return EFI_LOAD_ERROR;
  }

  CompPages = EFI_SIZE_TO_PAGES (KernelSize);
  Status    = gBS->AllocatePages (AllocateAnyPages, EfiBootServicesData, CompPages, &CompAddr);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  CompBuf = (UINT8 *)(UINTN)CompAddr;

  {
    UINT64  T0 = ArmReadCntPct ();
    Status = ReadPartitionBytes (BlkIo, KernelPartOff, KernelSize, CompBuf);
    if (OutReadTicks != NULL) {
      *OutReadTicks = ArmReadCntPct () - T0;
    }
  }
  if (EFI_ERROR (Status)) {
    gBS->FreePages (CompAddr, CompPages);
    return Status;
  }

  if (CompBuf[0] == 0x1FU && CompBuf[1] == 0x8BU) {
    UINT32  Isize = (UINT32)CompBuf[KernelSize - 4U] |
                    ((UINT32)CompBuf[KernelSize - 3U] << 8) |
                    ((UINT32)CompBuf[KernelSize - 2U] << 16) |
                    ((UINT32)CompBuf[KernelSize - 1U] << 24);
    if ((UINTN)Isize + (8U * 1024U * 1024U) > DecompCap && Isize < (128U * 1024U * 1024U)) {
      DecompCap = (UINTN)Isize + (8U * 1024U * 1024U);
    }
  } else {
    if ((UINTN)KernelSize + (8U * 1024U * 1024U) > DecompCap) {
      DecompCap = (UINTN)KernelSize + (8U * 1024U * 1024U);
    }
  }

  AllocBytes = DecompCap + (2U * 1024U * 1024U);
  Status     = AllocLowAlignedPages (AllocBytes, &RawAlloc);
  if (EFI_ERROR (Status)) {
    gBS->FreePages (CompAddr, CompPages);
    return Status;
  }

  Base2M = MATISSE_ALIGN_UP (RawAlloc, 0x200000ULL);
  if (CompBuf[0] == 0x1FU && CompBuf[1] == 0x8BU) {
    UINT64  T0;
    Print (L"  Decompressing Gzip kernel (%u KiB)...\n", KernelSize >> 10);
    T0     = ArmReadCntPct ();
    Status = MatisseGzipDecompress (CompBuf, KernelSize, (UINT8 *)(UINTN)Base2M, DecompCap, &DecompLen);
    if (OutDecompTicks != NULL) {
      *OutDecompTicks = ArmReadCntPct () - T0;
    }
    gBS->FreePages (CompAddr, CompPages);
    if (EFI_ERROR (Status)) {
      gBS->FreePages (RawAlloc, EFI_SIZE_TO_PAGES (AllocBytes));
      return Status;
    }
  } else {
    DecompLen = KernelSize;
    CopyMem ((VOID *)(UINTN)Base2M, CompBuf, DecompLen);
    gBS->FreePages (CompAddr, CompPages);
  }

  ImgHdr = (ARM64_LINUX_IMAGE_HDR *)(UINTN)Base2M;
  if (ImgHdr->Magic != 0x644D5241U) {
    Print (L"  Invalid ARM64 Image magic: 0x%08x\n", ImgHdr->Magic);
    gBS->FreePages (RawAlloc, EFI_SIZE_TO_PAGES (AllocBytes));
    return EFI_UNSUPPORTED;
  }

  TextOff = ImgHdr->TextOffset;
  ImgSize = ImgHdr->ImageSize;
  if (ImgSize < DecompLen) {
    ImgSize = DecompLen;
  }

  TotalNeed = (UINTN)TextOff + (UINTN)ImgSize;
  if ((Base2M - RawAlloc) + TotalNeed > AllocBytes) {
    gBS->FreePages (RawAlloc, EFI_SIZE_TO_PAGES (AllocBytes));
    return EFI_OUT_OF_RESOURCES;
  }

  if (TextOff != 0) {
    CopyMem ((VOID *)(UINTN)(Base2M + TextOff), (VOID *)(UINTN)Base2M, DecompLen);
  }
  if (ImgSize > DecompLen) {
    ZeroMem ((VOID *)(UINTN)(Base2M + TextOff + DecompLen), (UINTN)(ImgSize - DecompLen));
  }

  *OutKernelBase2M = Base2M;
  *OutKernelEntry  = Base2M + TextOff;
  *OutKernelSpan   = TotalNeed;
  if (OutDecompLen != NULL) {
    *OutDecompLen = DecompLen;
  }
  return EFI_SUCCESS;
}

STATIC
UINT64
ReadFdtInitrdBound (
  IN CONST VOID   *Fdt,
  IN INT32        ChosenOff,
  IN CONST CHAR8  *PropName
  )
{
  CONST VOID  *Val;
  INT32       Len = 0;

  Val = FdtGetProp (Fdt, ChosenOff, PropName, &Len);
  if (Val == NULL) {
    return 0;
  }
  if (Len == 4) {
    return (UINT64)SwapBytes32 (*(CONST UINT32 *)Val);
  }
  if (Len == 8) {
    return SwapBytes64 (*(CONST UINT64 *)Val);
  }
  return 0;
}

/* 从 LK 传入内存 (0x66F00000..0x6B000000) 提取并校验原厂动态 Bootconfig 尾部 */
STATIC
EFI_STATUS
ExtractLkBootconfig (
  IN  CONST VOID  *LkFdt,
  OUT CONST VOID  **OutBcPtr,
  OUT UINTN       *OutBcLen
  )
{
  INT32   ChosenOff;
  UINT64  InitrdStart;
  UINT64  InitrdEnd;
  UINT32  BcSize;
  UINTN   TotalTail;

  *OutBcPtr = NULL;
  *OutBcLen = 0;

  ChosenOff = FdtPathOffset (LkFdt, "/chosen");
  if (ChosenOff < 0) {
    return EFI_NOT_FOUND;
  }

  InitrdStart = ReadFdtInitrdBound (LkFdt, ChosenOff, "linux,initrd-start");
  InitrdEnd   = ReadFdtInitrdBound (LkFdt, ChosenOff, "linux,initrd-end");
  if (InitrdStart < 0x66F00000ULL ||
      InitrdEnd > 0x6B000000ULL ||
      InitrdEnd <= InitrdStart + 20ULL)
  {
    return EFI_NOT_FOUND;
  }

  if (CompareMem ((CONST VOID *)(UINTN)(InitrdEnd - 12ULL), "#BOOTCONFIG\n", 12U) != 0) {
    return EFI_NOT_FOUND;
  }

  BcSize = *(CONST UINT32 *)(UINTN)(InitrdEnd - 20ULL);
  if (BcSize == 0 || BcSize > 65536U || (InitrdStart + (UINT64)BcSize + 20ULL) > InitrdEnd) {
    return EFI_DEVICE_ERROR;
  }

  TotalTail = (UINTN)BcSize + 20U;
  *OutBcPtr = (CONST VOID *)(UINTN)(InitrdEnd - (UINT64)TotalTail);
  *OutBcLen = TotalTail;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
MatisseJumpToArm64Linux (
  IN EFI_PHYSICAL_ADDRESS  KernelBase2M,
  IN EFI_PHYSICAL_ADDRESS  KernelEntry,
  IN UINTN                 KernelSpan,
  IN EFI_PHYSICAL_ADDRESS  InitrdPa,
  IN UINTN                 InitrdSize,
  IN EFI_PHYSICAL_ADDRESS  FdtPa,
  IN UINTN                 FdtSize,
  IN BOOLEAN               ArmHotWdt
  )
{
  EFI_STATUS             Status = EFI_SUCCESS;
  UINTN                  UfsBase = (UINTN)FixedPcdGet64 (PcdMatisseUfsHcBase);
  UINTN                  MapSize = 0;
  EFI_MEMORY_DESCRIPTOR  *Map    = NULL;
  UINTN                  MapKey  = 0;
  UINTN                  DescSz  = 0;
  UINT32                 DescVer = 0;

  Print (L"  Kernel=0x%lx Initrd=0x%lx (%u KiB) FDT=0x%lx\n",
         KernelEntry, InitrdPa, (UINT32)(InitrdSize >> 10), FdtPa);
  MatisseClearFastbootFlag ();
  Print (L"  Exiting Boot Services and booting ARM64 kernel...\n");

  if (UfsBase != 0) {
    UINT32  IsVal;
    UINTN   Poll;

    MmioWrite32 (UfsBase + 0x0024U, 0U);
    MemoryFence ();
    MmioWrite32 (UfsBase + 0x0060U, 0U);
    MmioWrite32 (UfsBase + 0x0080U, 0U);
    for (Poll = 0; Poll < 1000U; Poll++) {
      if (MmioRead32 (UfsBase + 0x0060U) == 0U && MmioRead32 (UfsBase + 0x0080U) == 0U) {
        break;
      }
    }
    IsVal = MmioRead32 (UfsBase + 0x0020U);
    if (IsVal != 0) {
      MmioWrite32 (UfsBase + 0x0020U, IsVal);
    }
    MemoryFence ();
  }

  for (UINTN Try = 0; Try < 5U; Try++) {
    MapSize = 0;
    Status  = gBS->GetMemoryMap (&MapSize, NULL, &MapKey, &DescSz, &DescVer);
    if (Status != EFI_BUFFER_TOO_SMALL) {
      return Status;
    }
    MapSize += DescSz * 16U;
    Map      = AllocatePool (MapSize);
    if (Map == NULL) {
      return EFI_OUT_OF_RESOURCES;
    }
    Status = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescSz, &DescVer);
    if (!EFI_ERROR (Status)) {
      Status = gBS->ExitBootServices (gImageHandle, MapKey);
      if (!EFI_ERROR (Status)) {
        break;
      }
    }
    FreePool (Map);
    Map = NULL;
  }

  if (EFI_ERROR (Status)) {
    return Status;
  }

  WriteBackInvalidateDataCacheRange ((VOID *)(UINTN)KernelBase2M, KernelSpan);
  if (InitrdSize > 0) {
    WriteBackInvalidateDataCacheRange ((VOID *)(UINTN)InitrdPa, InitrdSize);
  }
  WriteBackInvalidateDataCacheRange ((VOID *)(UINTN)FdtPa, FdtSize);
  WriteBackInvalidateDataCacheRange ((VOID *)((UINTN)&MatisseJumpToLinuxAsm & ~0xFFFULL), 0x2000U);
  MemoryFence ();

  if (ArmHotWdt) {
    UINTN  Toprgu = (UINTN)FixedPcdGet64 (PcdMatisseToprguBase);
    if (Toprgu != 0) {
      /* 20 秒硬件热复位保底：正常进 Android 会在 <1s 被 mtk-wdt 接管；若早期挂死则热复位回 UEFI 并保留 DRAM 日志 */
      MmioWrite32 (Toprgu + 0x0004U, ((20U << 11) | 0x0008U));
      MemoryFence ();
      MmioWrite32 (Toprgu + 0x0008U, 0x1971U);
      MemoryFence ();
      MmioWrite32 (Toprgu + 0x0000U, 0x22000001U);
      MemoryFence ();
    }
  }

  MatisseJumpToLinuxAsm ((UINT64)FdtPa, (UINT64)KernelEntry);
  return EFI_DEVICE_ERROR;
}

/* 标准 newc CPIO (240 字节)：前置 0 字节常规文件 /init (0100755) + TRAILER!!!，满足 busybox switch_root 校验 */
STATIC CONST UINT8 mDummyInitCpio[240] = {
  0x30, 0x37, 0x30, 0x37, 0x30, 0x31, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x31, 0x30, 0x30,
  0x30, 0x30, 0x38, 0x31, 0x65, 0x64, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30,
  0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x31, 0x30, 0x30,
  0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30,
  0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30,
  0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30,
  0x30, 0x30, 0x30, 0x30, 0x30, 0x35, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x69, 0x6E,
  0x69, 0x74, 0x00, 0x00, 0x30, 0x37, 0x30, 0x37, 0x30, 0x31, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30,
  0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30,
  0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30,
  0x30, 0x31, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30,
  0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30,
  0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30,
  0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x62, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30,
  0x30, 0x30, 0x54, 0x52, 0x41, 0x49, 0x4C, 0x45, 0x52, 0x21, 0x21, 0x21, 0x00, 0x00, 0x00, 0x00
};

STATIC_ASSERT (sizeof (mDummyInitCpio) == 240U, "mDummyInitCpio must be 4-byte aligned 240 bytes");

STATIC
EFI_STATUS
StageMainlineInitrdWithDummyInit (
  IN  EFI_BLOCK_IO_PROTOCOL  *BootA,
  IN  UINT64                 RamdiskOff,
  IN  UINT32                 RamdiskSize,
  OUT VOID                   *DestBuf,
  OUT UINTN                  *OutTotalSize
  )
{
  EFI_STATUS  Status;

  CopyMem (DestBuf, mDummyInitCpio, sizeof (mDummyInitCpio));
  Status = ReadPartitionBytes (
             BootA,
             RamdiskOff,
             RamdiskSize,
             (VOID *)((UINTN)DestBuf + sizeof (mDummyInitCpio))
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }
  *OutTotalSize = sizeof (mDummyInitCpio) + (UINTN)RamdiskSize;
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
MatisseBootMainlineLinux (
  VOID
  )
{
  EFI_STATUS             Status;
  EFI_BLOCK_IO_PROTOCOL  *BootA      = NULL;
  ANDROID_BOOT_HDR_V4    Hdr;
  UINT64                 KernelOff;
  UINT64                 RamdiskOff;
  EFI_PHYSICAL_ADDRESS   CompAddr    = 0;
  UINTN                  CompPages   = 0;
  UINT8                  *CompBuf    = NULL;
  UINTN                  DecompLen   = 0;
  ARM64_LINUX_IMAGE_HDR  *ImgHdr;
  UINT64                 TextOff;
  UINT64                 ImgSize;
  UINTN                  KernelSpan;
  VOID                   *LkFdt      = NULL;
  UINTN                  OrigFdtSz;
  VOID                   *NewFdt;
  INT32                  ChosenOff;
  UINT32                 BeStart;
  UINT32                 BeEnd;
  UINTN                  TotalInitrdSz = 0;
  UINT64                 ReadTicks     = 0;
  UINT64                 DecompTicks   = 0;

  Print (L"\n[Mainline Linux 7.3 LK-Layout] Locating boot_a payload (+8 MiB)...\n");
  Status = FindGptPartitionByName (L"boot_a", &BootA);
  if (EFI_ERROR (Status)) {
    Print (L"  FindGptPartitionByName(boot_a) -> %r\n", Status);
    return Status;
  }

  ZeroMem (&Hdr, sizeof (Hdr));
  Status = ReadPartitionBytes (BootA, MATISSE_MAINLINE_PART_OFFSET, sizeof (Hdr), &Hdr);
  if (EFI_ERROR (Status)) {
    Print (L"  Read header -> %r\n", Status);
    return Status;
  }

  if (CompareMem (Hdr.Magic, "ANDROID!", 8U) != 0 || Hdr.HeaderVersion != 4U || Hdr.KernelSize < 64U) {
    Print (L"  No valid ANDROID! v4 payload at boot_a+8MiB (ver=%u)\n", Hdr.HeaderVersion);
    return EFI_NOT_FOUND;
  }

  KernelOff  = MATISSE_MAINLINE_PART_OFFSET + 4096ULL;
  RamdiskOff = KernelOff + MATISSE_ALIGN_UP ((UINT64)Hdr.KernelSize, 4096ULL);

  CompPages = EFI_SIZE_TO_PAGES (Hdr.KernelSize);
  Status    = gBS->AllocatePages (AllocateAnyPages, EfiBootServicesData, CompPages, &CompAddr);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  CompBuf = (UINT8 *)(UINTN)CompAddr;

  {
    UINT64  T0 = ArmReadCntPct ();
    Status = ReadPartitionBytes (BootA, KernelOff, Hdr.KernelSize, CompBuf);
    ReadTicks += (ArmReadCntPct () - T0);
  }
  if (EFI_ERROR (Status)) {
    gBS->FreePages (CompAddr, CompPages);
    return Status;
  }

  /* 解压主线 Linux 7.3 直接落入 LK 低端安全物理槽位 0x40200000 */
  if (CompBuf[0] == 0x1FU && CompBuf[1] == 0x8BU) {
    UINT64  T0 = ArmReadCntPct ();
    Print (L"  Decompressing Gzip kernel (%u KiB) -> 0x%lx...\n", Hdr.KernelSize >> 10, MATISSE_LK_KERNEL_PA);
    Status      = MatisseGzipDecompress (CompBuf, Hdr.KernelSize, (UINT8 *)(UINTN)MATISSE_LK_KERNEL_PA, MATISSE_LK_KERNEL_MAX_BYTES, &DecompLen);
    DecompTicks = ArmReadCntPct () - T0;
    gBS->FreePages (CompAddr, CompPages);
    if (EFI_ERROR (Status)) {
      Print (L"  MatisseGzipDecompress -> %r\n", Status);
      return Status;
    }
  } else {
    if (Hdr.KernelSize > MATISSE_LK_KERNEL_MAX_BYTES) {
      gBS->FreePages (CompAddr, CompPages);
      return EFI_OUT_OF_RESOURCES;
    }
    DecompLen = Hdr.KernelSize;
    CopyMem ((VOID *)(UINTN)MATISSE_LK_KERNEL_PA, CompBuf, DecompLen);
    gBS->FreePages (CompAddr, CompPages);
  }

  ImgHdr = (ARM64_LINUX_IMAGE_HDR *)(UINTN)MATISSE_LK_KERNEL_PA;
  if (ImgHdr->Magic != 0x644D5241U) {
    Print (L"  Invalid ARM64 Image magic: 0x%08x\n", ImgHdr->Magic);
    return EFI_UNSUPPORTED;
  }

  TextOff = ImgHdr->TextOffset;
  ImgSize = ImgHdr->ImageSize;
  if (ImgSize < DecompLen) {
    ImgSize = DecompLen;
  }
  KernelSpan = (UINTN)TextOff + (UINTN)ImgSize;
  if (KernelSpan > MATISSE_LK_KERNEL_MAX_BYTES) {
    Print (L"  Kernel span 0x%lx exceeds low slot!\n", (UINT64)KernelSpan);
    return EFI_OUT_OF_RESOURCES;
  }

  if (TextOff != 0) {
    CopyMem ((VOID *)(UINTN)(MATISSE_LK_KERNEL_PA + TextOff), (VOID *)(UINTN)MATISSE_LK_KERNEL_PA, DecompLen);
  }
  if (ImgSize > DecompLen) {
    ZeroMem ((VOID *)(UINTN)(MATISSE_LK_KERNEL_PA + TextOff + DecompLen), (UINTN)(ImgSize - DecompLen));
  }

  if (Hdr.RamdiskSize > 0) {
    if ((sizeof (mDummyInitCpio) + (UINTN)Hdr.RamdiskSize) > MATISSE_LK_INITRD_MAX_BYTES) {
      return EFI_OUT_OF_RESOURCES;
    }
    Print (L"  Loading mainline initrd (%u KiB + 240 B /init CPIO) -> 0x%lx...\n", Hdr.RamdiskSize >> 10, MATISSE_LK_INITRD_PA);
    {
      UINT64  T0 = ArmReadCntPct ();
      Status = StageMainlineInitrdWithDummyInit (
                 BootA,
                 RamdiskOff,
                 Hdr.RamdiskSize,
                 (VOID *)(UINTN)MATISSE_LK_INITRD_PA,
                 &TotalInitrdSz
                 );
      ReadTicks += (ArmReadCntPct () - T0);
    }
    if (EFI_ERROR (Status)) {
      Print (L"  Read ramdisk -> %r\n", Status);
      return Status;
    }
  }
  Print (L"  Timing: Read=%ums Decomp=%ums\n",
         TicksToMs (0, ReadTicks), TicksToMs (0, DecompTicks));

  /* 克隆 LK FDT 至低端 2 MiB 对齐槽位 0x47A00000，原样保留 /chosen/bootargs 并更新 initrd 边界 */
  Status = EfiGetSystemConfigurationTable (&gFdtTableGuid, &LkFdt);
  if (EFI_ERROR (Status) || LkFdt == NULL || FdtCheckHeader (LkFdt) != 0) {
    return EFI_NOT_FOUND;
  }
  OrigFdtSz = FdtTotalSize (LkFdt);
  if (OrigFdtSz + (16U * 1024U) > MATISSE_LK_FDT_MAX_BYTES) {
    return EFI_BUFFER_TOO_SMALL;
  }

  NewFdt = (VOID *)(UINTN)MATISSE_LK_FDT_PA;
  if (FdtOpenInto (LkFdt, NewFdt, MATISSE_LK_FDT_MAX_BYTES) != 0) {
    return EFI_DEVICE_ERROR;
  }
  ChosenOff = FdtPathOffset (NewFdt, "/chosen");
  if (ChosenOff >= 0) {
    BeStart = SwapBytes32 ((UINT32)MATISSE_LK_INITRD_PA);
    BeEnd   = SwapBytes32 ((UINT32)(MATISSE_LK_INITRD_PA + (UINT64)TotalInitrdSz));
    FdtSetProp (NewFdt, ChosenOff, "linux,initrd-start", &BeStart, sizeof (BeStart));
    FdtSetProp (NewFdt, ChosenOff, "linux,initrd-end",   &BeEnd,   sizeof (BeEnd));
  }
  FdtPack (NewFdt);

  /* 清空 Linux EarlyLog (0x7FFBF000) 头部与 stage 字段 */
  {
    volatile UINT32  *EarlyLogHdr = (volatile UINT32 *)(UINTN)MATISSE_LINUX_EARLYLOG_PA;
    EarlyLogHdr[0]          = 0U;
    EarlyLogHdr[1]          = 0U;
    EarlyLogHdr[2]          = 0U;
    EarlyLogHdr[3]          = 0U;
    EarlyLogHdr[0x1000 / 4] = 0U;
    MemoryFence ();
    WriteBackInvalidateDataCacheRange ((VOID *)(UINTN)MATISSE_LINUX_EARLYLOG_PA, 0x1040U);
  }

  return MatisseJumpToArm64Linux (
           MATISSE_LK_KERNEL_PA,
           MATISSE_LK_KERNEL_PA + TextOff,
           KernelSpan,
           MATISSE_LK_INITRD_PA,
           TotalInitrdSz,
           MATISSE_LK_FDT_PA,
           MATISSE_LK_FDT_MAX_BYTES,
           FALSE
           );
}

#pragma pack(1)
typedef struct {
  VENDOR_DEVICE_PATH        VendorNode;
  EFI_DEVICE_PATH_PROTOCOL  EndNode;
} MATISSE_INITRD_DEVICE_PATH;
#pragma pack()

/* LINUX_EFI_INITRD_MEDIA_GUID = {5568E427-68FC-4F3D-AC74-CA555231CC68} */
STATIC MATISSE_INITRD_DEVICE_PATH mInitrdDp = {
  {
    {
      MEDIA_DEVICE_PATH,
      MEDIA_VENDOR_DP,
      {
        (UINT8)(sizeof (VENDOR_DEVICE_PATH)),
        (UINT8)((sizeof (VENDOR_DEVICE_PATH)) >> 8)
      }
    },
    { 0x5568e427, 0x68fc, 0x4f3d, { 0xac, 0x74, 0xca, 0x55, 0x52, 0x31, 0xcc, 0x68 } }
  },
  {
    END_DEVICE_PATH_TYPE,
    END_ENTIRE_DEVICE_PATH_SUBTYPE,
    { sizeof (EFI_DEVICE_PATH_PROTOCOL), 0 }
  }
};

STATIC CONST UINT8  *mEfiStubInitrdPtr = NULL;
STATIC UINTN        mEfiStubInitrdLen  = 0;

STATIC
EFI_STATUS
EFIAPI
MatisseInitrdLoadFile2 (
  IN     EFI_LOAD_FILE2_PROTOCOL   *This,
  IN     EFI_DEVICE_PATH_PROTOCOL  *FilePath,
  IN     BOOLEAN                   BootPolicy,
  IN OUT UINTN                     *BufferSize,
  IN     VOID                      *Buffer OPTIONAL
  )
{
  if (BootPolicy) {
    return EFI_UNSUPPORTED;
  }
  if (BufferSize == NULL || This == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  if (mEfiStubInitrdPtr == NULL || mEfiStubInitrdLen == 0) {
    return EFI_NOT_FOUND;
  }
  if (Buffer == NULL || *BufferSize < mEfiStubInitrdLen) {
    *BufferSize = mEfiStubInitrdLen;
    return EFI_BUFFER_TOO_SMALL;
  }

  CopyMem (Buffer, mEfiStubInitrdPtr, mEfiStubInitrdLen);
  *BufferSize = mEfiStubInitrdLen;
  return EFI_SUCCESS;
}

STATIC EFI_LOAD_FILE2_PROTOCOL mInitrdLoadFile2 = {
  MatisseInitrdLoadFile2
};

EFI_STATUS
EFIAPI
MatisseBootMainlineLinuxEfiStub (
  VOID
  )
{
  EFI_STATUS             Status;
  EFI_BLOCK_IO_PROTOCOL  *BootA        = NULL;
  ANDROID_BOOT_HDR_V4    Hdr;
  UINT64                 KernelOff;
  UINT64                 RamdiskOff;
  EFI_PHYSICAL_ADDRESS   KernelBase2M  = 0;
  EFI_PHYSICAL_ADDRESS   KernelEntry   = 0;
  UINTN                  KernelSpan    = 0;
  UINTN                  DecompLen     = 0;
  EFI_PHYSICAL_ADDRESS   InitrdAddr    = 0;
  EFI_HANDLE             InitrdHandle  = NULL;
  EFI_HANDLE             ImgHandle     = NULL;
  UINT8                  *KBytes;
  UINT32                 PeOff;

  Print (L"\n[Mainline Linux 7.3 EFI Stub] Loading PE/COFF Image...\n");
  Status = FindGptPartitionByName (L"boot_a", &BootA);
  if (EFI_ERROR (Status)) {
    Print (L"  FindGptPartitionByName(boot_a) -> %r\n", Status);
    return Status;
  }

  ZeroMem (&Hdr, sizeof (Hdr));
  Status = ReadPartitionBytes (BootA, MATISSE_MAINLINE_PART_OFFSET, sizeof (Hdr), &Hdr);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  if (CompareMem (Hdr.Magic, "ANDROID!", 8U) != 0 || Hdr.HeaderVersion != 4U) {
    return EFI_NOT_FOUND;
  }

  KernelOff  = MATISSE_MAINLINE_PART_OFFSET + 4096ULL;
  RamdiskOff = KernelOff + MATISSE_ALIGN_UP ((UINT64)Hdr.KernelSize, 4096ULL);

  Status = LoadAndDecompressKernel (BootA, KernelOff, Hdr.KernelSize, &KernelBase2M, &KernelEntry, &KernelSpan, &DecompLen, NULL, NULL);
  if (EFI_ERROR (Status)) {
    Print (L"  LoadAndDecompressKernel -> %r\n", Status);
    return Status;
  }

  KBytes = (UINT8 *)(UINTN)KernelBase2M;
  if (DecompLen < 0x100U || KBytes[0] != 'M' || KBytes[1] != 'Z') {
    Print (L"  Kernel does not carry PE/COFF MZ signature!\n");
    return EFI_UNSUPPORTED;
  }
  PeOff = *(UINT32 *)(KBytes + 0x3CU);
  if (PeOff + 4U > DecompLen || CompareMem (KBytes + PeOff, "PE\0\0", 4U) != 0) {
    Print (L"  Missing PE\\0\\0 header at +0x%x!\n", PeOff);
    return EFI_UNSUPPORTED;
  }

  mEfiStubInitrdPtr = NULL;
  mEfiStubInitrdLen = 0;

  if (Hdr.RamdiskSize > 0) {
    UINTN  TotalInitrdSz = sizeof (mDummyInitCpio) + (UINTN)Hdr.RamdiskSize;
    UINTN  InitrdPages   = EFI_SIZE_TO_PAGES (TotalInitrdSz);

    Status = gBS->AllocatePages (AllocateAnyPages, EfiLoaderData, InitrdPages, &InitrdAddr);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    Print (L"  Staging initrd (%u KiB + 240 B /init CPIO) for LoadFile2...\n", Hdr.RamdiskSize >> 10);
    Status = StageMainlineInitrdWithDummyInit (
               BootA,
               RamdiskOff,
               Hdr.RamdiskSize,
               (VOID *)(UINTN)InitrdAddr,
               &TotalInitrdSz
               );
    if (EFI_ERROR (Status)) {
      gBS->FreePages (InitrdAddr, InitrdPages);
      return Status;
    }
    mEfiStubInitrdPtr = (CONST UINT8 *)(UINTN)InitrdAddr;
    mEfiStubInitrdLen = TotalInitrdSz;

    Status = gBS->InstallMultipleProtocolInterfaces (
                    &InitrdHandle,
                    &gEfiDevicePathProtocolGuid,
                    &mInitrdDp,
                    &gEfiLoadFile2ProtocolGuid,
                    &mInitrdLoadFile2,
                    NULL
                    );
    if (EFI_ERROR (Status)) {
      Print (L"  Install Initrd LoadFile2 -> %r\n", Status);
      gBS->FreePages (InitrdAddr, InitrdPages);
      return Status;
    }
  }

  /* 清空 EarlyLog 头部后通过标准 LoadImage/StartImage 移交给 Linux EFI Stub */
  {
    volatile UINT32  *EarlyLogHdr = (volatile UINT32 *)(UINTN)MATISSE_LINUX_EARLYLOG_PA;
    EarlyLogHdr[0]          = 0U;
    EarlyLogHdr[1]          = 0U;
    EarlyLogHdr[2]          = 0U;
    EarlyLogHdr[3]          = 0U;
    EarlyLogHdr[0x1000 / 4] = 0U;
    MemoryFence ();
    WriteBackInvalidateDataCacheRange ((VOID *)(UINTN)MATISSE_LINUX_EARLYLOG_PA, 0x1040U);
  }

  Print (L"  gBS->LoadImage(PE=%u KiB)...\n", (UINT32)(DecompLen >> 10));
  Status = gBS->LoadImage (FALSE, gImageHandle, NULL, KBytes, DecompLen, &ImgHandle);
  Print (L"  LoadImage -> %r\n", Status);
  if (!EFI_ERROR (Status) && ImgHandle != NULL) {
    STATIC CHAR16              mEfiStubCmdline[] = L"efi=debug";
    EFI_LOADED_IMAGE_PROTOCOL  *LoadedImg        = NULL;

    if (!EFI_ERROR (gBS->HandleProtocol (ImgHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&LoadedImg)) &&
        LoadedImg != NULL)
    {
      Print (L"  Loaded PE: Base=%p Size=0x%lx\n", LoadedImg->ImageBase, LoadedImg->ImageSize);
      LoadedImg->LoadOptions     = mEfiStubCmdline;
      LoadedImg->LoadOptionsSize = (UINT32)sizeof (mEfiStubCmdline);
    }

    MatisseClearFastbootFlag ();
    Print (L"  Starting Linux EFI Stub...\n");
    Status = gBS->StartImage (ImgHandle, NULL, NULL);
    Print (L"  StartImage -> %r\n", Status);
  }

  if (InitrdHandle != NULL) {
    gBS->UninstallMultipleProtocolInterfaces (
           InitrdHandle,
           &gEfiDevicePathProtocolGuid,
           &mInitrdDp,
           &gEfiLoadFile2ProtocolGuid,
           &mInitrdLoadFile2,
           NULL
           );
  }
  if (InitrdAddr != 0) {
    gBS->FreePages (InitrdAddr, EFI_SIZE_TO_PAGES (Hdr.RamdiskSize));
  }
  mEfiStubInitrdPtr = NULL;
  mEfiStubInitrdLen = 0;
  return Status;
}

STATIC
BOOLEAN
TryExtractTextSliceFromRegion (
  IN  CONST UINT8  *Buf,
  IN  UINTN        BufLen,
  IN  CONST CHAR8  *RegionName,
  OUT CHAR8        **OutBuf,
  OUT UINTN        *OutLen,
  OUT CHAR8        *OutTag,
  IN  UINTN        TagCap
  )
{
  /* 1. 优先按 4 KiB 步进从后往前找 "MATS" (0x5354414D) */
  for (UINTN Off = (BufLen >= 0x10000U) ? ((BufLen - 0x10000U) & ~0xFFFULL) : 0; ; ) {
    if (Off + MATISSE_MATS_RING_OFF + 64U <= BufLen) {
      CONST UINT32  *Hdr   = (CONST UINT32 *)(Buf + Off);
      UINT32        Magic  = Hdr[0];
      UINT32        Cursor = Hdr[1];
      UINT32        Total  = Hdr[2];
      UINT32        Stage  = (Off + 0x1004U <= BufLen) ? *(CONST UINT32 *)(Buf + Off + 0x1000U) : 0U;
      if (Magic == MATISSE_MATS_MAGIC_U32 &&
          Stage != MATISSE_MATS_STAGE_EDK2_U32 &&
          Total > 0 && Total < 0x10000000U && Cursor < MATISSE_MATS_RING_SZ * 64U)
      {
        UINTN        MaxRing  = BufLen - (Off + MATISSE_MATS_RING_OFF);
        UINTN        RingCap  = (MaxRing > MATISSE_MATS_RING_SZ) ? MATISSE_MATS_RING_SZ : MaxRing;
        UINTN        Avail    = (Total < RingCap) ? (UINTN)Total : RingCap;
        UINTN        Take     = (Avail > 16384U) ? 16384U : Avail;
        UINTN        CurMod   = Cursor % RingCap;
        UINTN        Start    = (CurMod + RingCap - Take) % RingCap;
        CONST UINT8  *Ring    = Buf + Off + MATISSE_MATS_RING_OFF;
        CHAR8        *Dst     = AllocatePool (Take + 1U);
        if (Dst != NULL) {
          for (UINTN i = 0; i < Take; i++) {
            Dst[i] = (CHAR8)Ring[(Start + i) % RingCap];
          }
          Dst[Take] = '\0';
          *OutBuf   = Dst;
          *OutLen   = Take;
          AsciiSPrint (OutTag, TagCap, "%a/LinuxMATS(st=%u)", RegionName, Stage);
          return TRUE;
        }
      }
    }
    if (Off < 0x1000U) {
      break;
    }
    Off -= 0x1000U;
  }

  /* 2. 搜索 "Linux version 7" 或 "PL_LOG_STORE:" */
  STATIC CONST CHAR8  *CONST mMarkers[] = { "Linux version 7", "MATISSE-", "PL_LOG_STORE:" };
  for (UINTN m = 0; m < (sizeof (mMarkers) / sizeof (mMarkers[0])); m++) {
    UINTN  MarkLen = AsciiStrLen (mMarkers[m]);
    if (BufLen <= MarkLen) {
      continue;
    }
    for (UINTN i = BufLen - MarkLen; i > 0; i--) {
      if (CompareMem (Buf + i, mMarkers[m], MarkLen) == 0) {
        UINTN  Start = (i > 4096U) ? (i - 4096U) : 0;
        UINTN  End   = i;
        while (Start < i && Buf[Start] == '\0') {
          Start++;
        }
        while (End < BufLen && (End - Start) < 16384U && Buf[End] != '\0') {
          End++;
        }
        if (End > Start) {
          UINTN  Take = End - Start;
          CHAR8  *Dst = AllocatePool (Take + 1U);
          if (Dst != NULL) {
            CopyMem (Dst, Buf + Start, Take);
            Dst[Take] = '\0';
            *OutBuf   = Dst;
            *OutLen   = Take;
            AsciiSPrint (OutTag, TagCap, "%a/%a", RegionName, (m == 2) ? "PL_LOG" : "KMSG");
            return TRUE;
          }
        }
      }
    }
  }
  return FALSE;
}

EFI_STATUS
EFIAPI
MatisseReadExpdbLatestLog (
  OUT CHAR8  **OutBuf,
  OUT UINTN  *OutLen,
  OUT CHAR8  *OutTag,
  IN  UINTN  TagCap
  )
{
  EFI_STATUS             Status;
  EFI_BLOCK_IO_PROTOCOL  *Expdb     = NULL;
  UINT64                 PartBytes;
  UINTN                  TailSz;
  UINTN                  HeadSz;
  UINT8                  *Buf;

  if (OutBuf == NULL || OutLen == NULL || OutTag == NULL || TagCap == 0) {
    return EFI_INVALID_PARAMETER;
  }
  *OutBuf   = NULL;
  *OutLen   = 0;
  OutTag[0] = '\0';

  Status = FindGptPartitionByName (L"expdb", &Expdb);
  if (EFI_ERROR (Status) || Expdb == NULL || Expdb->Media == NULL) {
    return EFI_NOT_FOUND;
  }

  PartBytes = MultU64x32 (Expdb->Media->LastBlock + 1ULL, Expdb->Media->BlockSize);
  TailSz    = (PartBytes > (4U * 1024U * 1024U)) ? (4U * 1024U * 1024U) : (UINTN)PartBytes;
  HeadSz    = (PartBytes > (2U * 1024U * 1024U)) ? (2U * 1024U * 1024U) : (UINTN)PartBytes;

  /* 先扫描尾部 4 MiB */
  Buf = AllocatePool (TailSz);
  if (Buf == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  Status = ReadPartitionBytes (Expdb, PartBytes - TailSz, TailSz, Buf);
  if (!EFI_ERROR (Status) && TryExtractTextSliceFromRegion (Buf, TailSz, "expdb-tail", OutBuf, OutLen, OutTag, TagCap)) {
    FreePool (Buf);
    return EFI_SUCCESS;
  }
  FreePool (Buf);

  /* 再扫描头部 2 MiB */
  Buf = AllocatePool (HeadSz);
  if (Buf == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  Status = ReadPartitionBytes (Expdb, 0, HeadSz, Buf);
  if (!EFI_ERROR (Status) && TryExtractTextSliceFromRegion (Buf, HeadSz, "expdb-head", OutBuf, OutLen, OutTag, TagCap)) {
    FreePool (Buf);
    return EFI_SUCCESS;
  }
  FreePool (Buf);
  return EFI_NOT_FOUND;
}

EFI_STATUS
EFIAPI
MatisseBootStockAndroid (
  VOID
  )
{
  EFI_STATUS             Status;
  EFI_BLOCK_IO_PROTOCOL  *BootB        = NULL;
  EFI_BLOCK_IO_PROTOCOL  *VendorBootA  = NULL;
  ANDROID_BOOT_HDR_V4    BootHdr;
  VENDOR_BOOT_HDR_V4     VndHdr;
  UINT64                 KernelOff;
  UINT64                 GenRdOff;
  UINT64                 VndRdOff;
  EFI_PHYSICAL_ADDRESS   CompAddr      = 0;
  UINTN                  CompPages     = 0;
  UINT8                  *CompBuf      = NULL;
  UINTN                  DecompLen     = 0;
  ARM64_LINUX_IMAGE_HDR  *ImgHdr;
  UINT64                 TextOff;
  UINT64                 ImgSize;
  UINTN                  KernelSpan;
  VOID                   *LkFdt        = NULL;
  UINTN                  OrigFdtSz;
  VOID                   *NewFdt;
  INT32                  ChosenOff;
  UINT32                 BeStart;
  UINT32                 BeEnd;
  CONST VOID             *BcPtr        = NULL;
  UINTN                  BcLen         = 0;
  UINTN                  TotalInitrd;
  UINT64                 ReadTicks     = 0;
  UINT64                 DecompTicks   = 0;

  Print (L"\n[Stock Android LK-Layout] Locating boot_b + vendor_boot_a...\n");
  Status = FindGptPartitionByName (L"boot_b", &BootB);
  if (EFI_ERROR (Status)) {
    Print (L"  Find boot_b -> %r\n", Status);
    return Status;
  }
  Status = FindGptPartitionByName (L"vendor_boot_a", &VendorBootA);
  if (EFI_ERROR (Status)) {
    Print (L"  Find vendor_boot_a -> %r\n", Status);
    return Status;
  }

  Status = ReadPartitionBytes (BootB, 0, sizeof (BootHdr), &BootHdr);
  if (EFI_ERROR (Status) || CompareMem (BootHdr.Magic, "ANDROID!", 8U) != 0 || BootHdr.HeaderVersion != 4U) {
    Print (L"  Invalid boot_b header (%r)\n", Status);
    return EFI_UNSUPPORTED;
  }

  Status = ReadPartitionBytes (VendorBootA, 0, sizeof (VndHdr), &VndHdr);
  if (EFI_ERROR (Status) || CompareMem (VndHdr.Magic, "VNDRBOOT", 8U) != 0 || VndHdr.HeaderVersion != 4U || VndHdr.PageSize == 0) {
    Print (L"  Invalid vendor_boot_a header (%r)\n", Status);
    return EFI_UNSUPPORTED;
  }

  KernelOff = 4096ULL;
  GenRdOff  = KernelOff + MATISSE_ALIGN_UP ((UINT64)BootHdr.KernelSize, 4096ULL);
  VndRdOff  = MATISSE_ALIGN_UP ((UINT64)VndHdr.HeaderSize, (UINT64)VndHdr.PageSize);

  if (BootHdr.KernelSize < 64U) {
    Print (L"  Invalid stock GKI kernel size: %u\n", BootHdr.KernelSize);
    return EFI_LOAD_ERROR;
  }

  CompPages = EFI_SIZE_TO_PAGES (BootHdr.KernelSize);
  Status    = gBS->AllocatePages (AllocateAnyPages, EfiBootServicesData, CompPages, &CompAddr);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  CompBuf = (UINT8 *)(UINTN)CompAddr;

  {
    UINT64  T0 = ArmReadCntPct ();
    Status = ReadPartitionBytes (BootB, KernelOff, BootHdr.KernelSize, CompBuf);
    ReadTicks += (ArmReadCntPct () - T0);
  }
  if (EFI_ERROR (Status)) {
    gBS->FreePages (CompAddr, CompPages);
    Print (L"  Read stock GKI kernel -> %r\n", Status);
    return Status;
  }

  /* 解压原厂 Android GKI 内核直接落入 LK 低端安全物理槽位 0x40200000 */
  if (CompBuf[0] == 0x1FU && CompBuf[1] == 0x8BU) {
    UINT64  T0 = ArmReadCntPct ();
    Print (L"  Decompressing Gzip kernel (%u KiB) -> 0x%lx...\n", BootHdr.KernelSize >> 10, MATISSE_LK_KERNEL_PA);
    Status      = MatisseGzipDecompress (CompBuf, BootHdr.KernelSize, (UINT8 *)(UINTN)MATISSE_LK_KERNEL_PA, MATISSE_LK_KERNEL_MAX_BYTES, &DecompLen);
    DecompTicks = ArmReadCntPct () - T0;
    gBS->FreePages (CompAddr, CompPages);
    if (EFI_ERROR (Status)) {
      Print (L"  MatisseGzipDecompress -> %r\n", Status);
      return Status;
    }
  } else {
    if (BootHdr.KernelSize > MATISSE_LK_KERNEL_MAX_BYTES) {
      gBS->FreePages (CompAddr, CompPages);
      return EFI_OUT_OF_RESOURCES;
    }
    DecompLen = BootHdr.KernelSize;
    CopyMem ((VOID *)(UINTN)MATISSE_LK_KERNEL_PA, CompBuf, DecompLen);
    gBS->FreePages (CompAddr, CompPages);
  }

  ImgHdr = (ARM64_LINUX_IMAGE_HDR *)(UINTN)MATISSE_LK_KERNEL_PA;
  if (ImgHdr->Magic != 0x644D5241U) {
    Print (L"  Invalid ARM64 Image magic: 0x%08x\n", ImgHdr->Magic);
    return EFI_UNSUPPORTED;
  }

  TextOff = ImgHdr->TextOffset;
  ImgSize = ImgHdr->ImageSize;
  if (ImgSize < DecompLen) {
    ImgSize = DecompLen;
  }
  KernelSpan = (UINTN)TextOff + (UINTN)ImgSize;
  if (KernelSpan > MATISSE_LK_KERNEL_MAX_BYTES) {
    Print (L"  Stock kernel span 0x%lx exceeds low slot!\n", (UINT64)KernelSpan);
    return EFI_OUT_OF_RESOURCES;
  }

  if (TextOff != 0) {
    CopyMem ((VOID *)(UINTN)(MATISSE_LK_KERNEL_PA + TextOff), (VOID *)(UINTN)MATISSE_LK_KERNEL_PA, DecompLen);
  }
  if (ImgSize > DecompLen) {
    ZeroMem ((VOID *)(UINTN)(MATISSE_LK_KERNEL_PA + TextOff + DecompLen), (UINTN)(ImgSize - DecompLen));
  }

  Status = EfiGetSystemConfigurationTable (&gFdtTableGuid, &LkFdt);
  if (EFI_ERROR (Status) || LkFdt == NULL || FdtCheckHeader (LkFdt) != 0) {
    return EFI_NOT_FOUND;
  }
  if (!EFI_ERROR (ExtractLkBootconfig (LkFdt, &BcPtr, &BcLen))) {
    Print (L"  Captured LK dynamic bootconfig (%u bytes)\n", (UINT32)BcLen);
  } else {
    Print (L"  WARN: LK dynamic bootconfig not found, continuing without tail\n");
  }

  TotalInitrd = (UINTN)VndHdr.VendorRamdiskSize + (UINTN)BootHdr.RamdiskSize + BcLen;
  if (TotalInitrd > MATISSE_LK_INITRD_MAX_BYTES) {
    Print (L"  Combined initrd (%u KiB) exceeds low slot!\n", (UINT32)(TotalInitrd >> 10));
    return EFI_OUT_OF_RESOURCES;
  }

  Print (L"  Loading vendor_ramdisk (%u KiB) + generic (%u KiB) -> 0x%lx...\n",
         VndHdr.VendorRamdiskSize >> 10, BootHdr.RamdiskSize >> 10, MATISSE_LK_INITRD_PA);
  {
    UINT64  T0 = ArmReadCntPct ();
    if (VndHdr.VendorRamdiskSize > 0) {
      Status = ReadPartitionBytes (VendorBootA, VndRdOff, VndHdr.VendorRamdiskSize, (VOID *)(UINTN)MATISSE_LK_INITRD_PA);
      if (EFI_ERROR (Status)) {
        Print (L"  Read vendor_ramdisk -> %r\n", Status);
        return Status;
      }
    }
    if (BootHdr.RamdiskSize > 0) {
      Status = ReadPartitionBytes (
                 BootB,
                 GenRdOff,
                 BootHdr.RamdiskSize,
                 (VOID *)(UINTN)(MATISSE_LK_INITRD_PA + (UINT64)VndHdr.VendorRamdiskSize)
                 );
      if (EFI_ERROR (Status)) {
        Print (L"  Read generic_ramdisk -> %r\n", Status);
        return Status;
      }
    }
    ReadTicks += (ArmReadCntPct () - T0);
  }
  Print (L"  Timing: Read=%ums Decomp=%ums\n",
         TicksToMs (0, ReadTicks), TicksToMs (0, DecompTicks));
  if (BcLen > 0 && BcPtr != NULL) {
    CopyMem (
      (VOID *)(UINTN)(MATISSE_LK_INITRD_PA + (UINT64)VndHdr.VendorRamdiskSize + (UINT64)BootHdr.RamdiskSize),
      BcPtr,
      BcLen
      );
  }

  /* 克隆 LK FDT 至低端 2 MiB 对齐槽位 0x47A00000，原样保留 /chosen/bootargs (含 bootconfig) */
  OrigFdtSz = FdtTotalSize (LkFdt);
  if (OrigFdtSz + (16U * 1024U) > MATISSE_LK_FDT_MAX_BYTES) {
    return EFI_BUFFER_TOO_SMALL;
  }
  NewFdt = (VOID *)(UINTN)MATISSE_LK_FDT_PA;
  if (FdtOpenInto (LkFdt, NewFdt, MATISSE_LK_FDT_MAX_BYTES) != 0) {
    return EFI_DEVICE_ERROR;
  }
  ChosenOff = FdtPathOffset (NewFdt, "/chosen");
  if (ChosenOff >= 0) {
    BeStart = SwapBytes32 ((UINT32)MATISSE_LK_INITRD_PA);
    BeEnd   = SwapBytes32 ((UINT32)(MATISSE_LK_INITRD_PA + (UINT64)TotalInitrd));
    FdtSetProp (NewFdt, ChosenOff, "linux,initrd-start", &BeStart, sizeof (BeStart));
    FdtSetProp (NewFdt, ChosenOff, "linux,initrd-end",   &BeEnd,   sizeof (BeEnd));
  }
  FdtPack (NewFdt);

  /* 清空主线 Linux 遗留在 mblock-11-pstore (0x48090000, 896 KiB) 中的 ramoops ecc=16 脏数据 */
  ZeroMem ((VOID *)(UINTN)0x48090000ULL, 0x000E0000U);
  MemoryFence ();
  WriteBackInvalidateDataCacheRange ((VOID *)(UINTN)0x48090000ULL, 0x000E0000U);

  return MatisseJumpToArm64Linux (
           MATISSE_LK_KERNEL_PA,
           MATISSE_LK_KERNEL_PA + TextOff,
           KernelSpan,
           MATISSE_LK_INITRD_PA,
           TotalInitrd,
           MATISSE_LK_FDT_PA,
           MATISSE_LK_FDT_MAX_BYTES,
           TRUE
           );
}

EFI_STATUS
EFIAPI
MatisseBootEspEfiApp (
  VOID
  )
{
  STATIC CONST CHAR16  *CONST mEfiPaths[] = {
    L"\\EFI\\BOOT\\BOOTAA64.EFI",
    L"\\EFI\\LINUX\\grubaa64.efi",
    L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi"
  };
  EFI_STATUS  Status;
  UINTN       FsCount = 0;
  EFI_HANDLE  *FsHnds = NULL;

  Print (L"\n[Scan FAT / ESP] Probing EFI applications...\n");
  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &FsCount, &FsHnds);
  if (EFI_ERROR (Status) || FsCount == 0) {
    Print (L"  No FAT / ESP filesystem found.\n");
    return EFI_NOT_FOUND;
  }

  Status = EFI_NOT_FOUND;
  for (UINTN i = 0; i < FsCount; i++) {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs   = NULL;
    EFI_FILE_PROTOCOL                *Root = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (FsHnds[i], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) ||
        Fs == NULL || EFI_ERROR (Fs->OpenVolume (Fs, &Root)) || Root == NULL)
    {
      continue;
    }

    for (UINTN p = 0; p < (sizeof (mEfiPaths) / sizeof (mEfiPaths[0])); p++) {
      EFI_FILE_PROTOCOL  *File = NULL;
      if (!EFI_ERROR (Root->Open (Root, &File, (CHAR16 *)mEfiPaths[p], EFI_FILE_MODE_READ, 0)) && File != NULL) {
        EFI_DEVICE_PATH_PROTOCOL  *Dp     = FileDevicePath (FsHnds[i], (CHAR16 *)mEfiPaths[p]);
        EFI_HANDLE                ImgHnd  = NULL;
        File->Close (File);
        if (Dp != NULL) {
          Print (L"  Launching %s ...\n", mEfiPaths[p]);
          Status = gBS->LoadImage (FALSE, gImageHandle, Dp, NULL, 0, &ImgHnd);
          FreePool (Dp);
          if (!EFI_ERROR (Status) && ImgHnd != NULL) {
            Status = gBS->StartImage (ImgHnd, NULL, NULL);
          }
          Root->Close (Root);
          FreePool (FsHnds);
          return Status;
        }
      }
    }
    Root->Close (Root);
  }

  FreePool (FsHnds);
  Print (L"  No standard EFI binary found on FAT partitions.\n");
  return EFI_NOT_FOUND;
}

#define MATISSE_BOOT_STATE_OFFSET   0x03F00000ULL  /* 63 MiB, 远离镜像及末尾 AVB footer */
#define MATISSE_BOOT_STATE_MAGIC    0x54534C4DU    /* "MLST" */
#define MATISSE_BOOT_STATE_VERSION  1U

typedef struct {
  UINT32  Magic;
  UINT32  Version;
  UINT32  LastBootTarget;
  UINT32  Checksum;        /* ~(Magic ^ Version ^ LastBootTarget) */
} MATISSE_BOOT_STATE;

STATIC
BOOLEAN
ValidateBootState (
  IN CONST MATISSE_BOOT_STATE  *St
  )
{
  if (St == NULL) {
    return FALSE;
  }
  if (St->Magic != MATISSE_BOOT_STATE_MAGIC ||
      St->Version != MATISSE_BOOT_STATE_VERSION ||
      St->LastBootTarget > MATISSE_LAST_BOOT_ANDROID)
  {
    return FALSE;
  }
  return (St->Checksum == ~(St->Magic ^ St->Version ^ St->LastBootTarget));
}

UINT8
EFIAPI
MatisseReadLastBootTarget (
  VOID
  )
{
  EFI_STATUS             Status;
  EFI_BLOCK_IO_PROTOCOL  *BootA = NULL;
  UINT32                 BlkSz;
  UINT64                 PartBytes;
  MATISSE_BOOT_STATE     St;

  Status = FindGptPartitionByName (L"boot_a", &BootA);
  if (EFI_ERROR (Status) || BootA == NULL || BootA->Media == NULL) {
    return MATISSE_LAST_BOOT_LINUX;
  }

  BlkSz     = BootA->Media->BlockSize;
  PartBytes = MultU64x32 (BootA->Media->LastBlock + 1ULL, BlkSz);
  if (BlkSz == 0 ||
      MATISSE_BOOT_STATE_OFFSET >= PartBytes ||
      BlkSz > PartBytes - MATISSE_BOOT_STATE_OFFSET ||
      (MATISSE_BOOT_STATE_OFFSET % BlkSz) != 0)
  {
    return MATISSE_LAST_BOOT_LINUX;
  }

  ZeroMem (&St, sizeof (St));
  Status = ReadPartitionBytes (BootA, MATISSE_BOOT_STATE_OFFSET, sizeof (St), &St);
  if (!EFI_ERROR (Status) && ValidateBootState (&St)) {
    return (UINT8)St.LastBootTarget;
  }
  return MATISSE_LAST_BOOT_LINUX;
}

EFI_STATUS
EFIAPI
MatisseSaveLastBootTarget (
  IN UINT8  Target
  )
{
  EFI_STATUS             Status;
  EFI_BLOCK_IO_PROTOCOL  *BootA  = NULL;
  UINT32                 BlkSz;
  UINT64                 PartBytes;
  UINT64                 Lba;
  UINT8                  *BlkBuf = NULL;
  MATISSE_BOOT_STATE     *St;

  if (Target > MATISSE_LAST_BOOT_ANDROID) {
    return EFI_INVALID_PARAMETER;
  }

  Status = FindGptPartitionByName (L"boot_a", &BootA);
  if (EFI_ERROR (Status) || BootA == NULL || BootA->Media == NULL) {
    return EFI_ERROR (Status) ? Status : EFI_NOT_FOUND;
  }

  BlkSz     = BootA->Media->BlockSize;
  PartBytes = MultU64x32 (BootA->Media->LastBlock + 1ULL, BlkSz);
  if (BlkSz == 0 ||
      BlkSz < sizeof (MATISSE_BOOT_STATE) ||
      BootA->Media->ReadOnly ||
      MATISSE_BOOT_STATE_OFFSET >= PartBytes ||
      BlkSz > PartBytes - MATISSE_BOOT_STATE_OFFSET ||
      (MATISSE_BOOT_STATE_OFFSET % BlkSz) != 0)
  {
    return EFI_UNSUPPORTED;
  }

  BlkBuf = AllocateZeroPool (BlkSz);
  if (BlkBuf == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Lba    = DivU64x32 (MATISSE_BOOT_STATE_OFFSET, BlkSz);
  Status = BootA->ReadBlocks (BootA, BootA->Media->MediaId, Lba, BlkSz, BlkBuf);
  if (!EFI_ERROR (Status)) {
    St = (MATISSE_BOOT_STATE *)BlkBuf;
    if (ValidateBootState (St) && St->LastBootTarget == (UINT32)Target) {
      FreePool (BlkBuf);
      return EFI_SUCCESS;
    }
  }

  ZeroMem (BlkBuf, BlkSz);
  St                 = (MATISSE_BOOT_STATE *)BlkBuf;
  St->Magic          = MATISSE_BOOT_STATE_MAGIC;
  St->Version        = MATISSE_BOOT_STATE_VERSION;
  St->LastBootTarget = (UINT32)Target;
  St->Checksum       = ~(St->Magic ^ St->Version ^ St->LastBootTarget);

  Status = BootA->WriteBlocks (BootA, BootA->Media->MediaId, Lba, BlkSz, BlkBuf);
  if (!EFI_ERROR (Status) && BootA->FlushBlocks != NULL) {
    BootA->FlushBlocks (BootA);
  }

  FreePool (BlkBuf);
  return Status;
}

VOID
EFIAPI
MatisseClearFastbootFlag (
  VOID
  )
{
  UINTN   Toprgu = (UINTN)FixedPcdGet64 (PcdMatisseToprguBase);
  UINT32  Mode;

  if (Toprgu != 0) {
    Mode  = MmioRead32 (Toprgu + 0x0024U);
    Mode &= ~0x0FU;
    MmioWrite32 (Toprgu + 0x0024U, Mode);
    MemoryFence ();
  }
}

UINT8
EFIAPI
MatisseConsumeBootNextFlag (
  VOID
  )
{
  UINTN   Toprgu   = (UINTN)FixedPcdGet64 (PcdMatisseToprguBase);
  UINT32  Reg;
  UINT8   BootNext = 0U;

  if (Toprgu != 0) {
    Reg      = MmioRead32 (Toprgu + 0x0024U);
    BootNext = (UINT8)((Reg >> 4) & 0x0FU);
    if (BootNext != 0U) {
      MmioWrite32 (Toprgu + 0x0024U, Reg & ~0xF0U);
      MemoryFence ();
    }
  }
  return BootNext;
}

VOID
EFIAPI
MatisseRebootToFastboot (
  VOID
  )
{
  UINTN   Toprgu = (UINTN)FixedPcdGet64 (PcdMatisseToprguBase);
  UINT32  Mode;

  if (Toprgu != 0) {
    Mode  = MmioRead32 (Toprgu + 0x0024U);
    Mode  = (Mode & ~0x0FU) | 0x03U;
    MmioWrite32 (Toprgu + 0x0024U, Mode);
    MemoryFence ();
  }

  gRT->ResetSystem (EfiResetWarm, EFI_SUCCESS, 0, NULL);
  gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
  CpuDeadLoop ();
}

VOID
EFIAPI
MatissePowerOff (
  VOID
  )
{
  gRT->ResetSystem (EfiResetShutdown, EFI_SUCCESS, 0, NULL);
  CpuDeadLoop ();
}
