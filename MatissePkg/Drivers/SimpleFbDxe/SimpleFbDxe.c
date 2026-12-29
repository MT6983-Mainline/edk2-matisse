// SPDX-License-Identifier: BSD-2-Clause-Patent
/** @file
  Redmi K50 Pro (matisse / MT6983) SimpleFbDxe GOP 驱动
  Mode 0: 居中安全区 2x 放大模式 (640x1400 -> 物理 1280x2800 @ +80,+200)，完全避开圆角与挖孔
  Mode 1: 原生全屏模式 (1440x3200 @ 0,0)
**/

#include <PiDxe.h>
#include <Uefi.h>
#include <Guid/EventGroup.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MatisseDisplayHw.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Protocol/GraphicsOutput.h>

#define MATISSE_GOP_MODE_COUNT  2U
#define MATISSE_SAFE_LOG_W      640U
#define MATISSE_SAFE_LOG_H      1400U

typedef struct {
  VENDOR_DEVICE_PATH  DisplayDevicePath;
  EFI_DEVICE_PATH     EndDevicePath;
} MATISSE_DISPLAY_DEVICE_PATH;

STATIC MATISSE_DISPLAY_DEVICE_PATH mDisplayDevicePath = {
  {
    {
      HARDWARE_DEVICE_PATH,
      HW_VENDOR_DP,
      {
        (UINT8)(sizeof (VENDOR_DEVICE_PATH)),
        (UINT8)((sizeof (VENDOR_DEVICE_PATH)) >> 8),
      }
    },
    EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID
  },
  {
    END_DEVICE_PATH_TYPE,
    END_ENTIRE_DEVICE_PATH_SUBTYPE,
    { sizeof (EFI_DEVICE_PATH_PROTOCOL), 0 }
  }
};

STATIC EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  mGopModes[MATISSE_GOP_MODE_COUNT];
STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE     mGopMode;
STATIC UINT32                                mPhysWidth    = 1440U;
STATIC UINT32                                mPhysHeight   = 3200U;
STATIC volatile BOOLEAN                      mFrameDirty   = FALSE;
STATIC EFI_EVENT                             mRefreshEvent = NULL;
STATIC EFI_EVENT                             mExitBsEvent  = NULL;

STATIC
VOID
EFIAPI
SimpleFbExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mRefreshEvent != NULL) {
    gBS->SetTimer (mRefreshEvent, TimerCancel, 0);
    gBS->CloseEvent (mRefreshEvent);
    mRefreshEvent = NULL;
  }
  if (mFrameDirty) {
    mFrameDirty = FALSE;
    MemoryFence ();
    MatisseTriggerDsiFlush (0, 0);
  }
}

STATIC
VOID
GetActiveViewport (
  OUT UINT32  *Scale,
  OUT UINT32  *OffX,
  OUT UINT32  *OffY
  )
{
  if (mGopMode.Mode == 0) {
    UINT32  DrawW = MATISSE_SAFE_LOG_W * 2U;
    UINT32  DrawH = MATISSE_SAFE_LOG_H * 2U;
    *Scale = 2U;
    *OffX  = (mPhysWidth > DrawW) ? ((mPhysWidth - DrawW) / 2U) : 0U;
    *OffY  = (mPhysHeight > DrawH) ? ((mPhysHeight - DrawH) / 2U) : 0U;
  } else {
    *Scale = 1U;
    *OffX  = 0U;
    *OffY  = 0U;
  }
}

STATIC
VOID
ClearPhysicalFrameBuffer (
  IN UINT64  FbBase
  )
{
  volatile UINT64  *Ptr   = (volatile UINT64 *)(UINTN)FbBase;
  UINTN            Count  = ((UINTN)mPhysWidth * (UINTN)mPhysHeight * 4U) / sizeof (UINT64);
  UINT64           Black  = 0xFF000000FF000000ULL;

  for (UINTN i = 0; i < Count; i++) {
    Ptr[i] = Black;
  }
  MemoryFence ();
}

STATIC
EFI_STATUS
EFIAPI
DisplayQueryMode (
  IN  EFI_GRAPHICS_OUTPUT_PROTOCOL          *This,
  IN  UINT32                                ModeNumber,
  OUT UINTN                                 *SizeOfInfo,
  OUT EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  **Info
  )
{
  EFI_STATUS  Status;

  if (This == NULL || ModeNumber >= MATISSE_GOP_MODE_COUNT || SizeOfInfo == NULL || Info == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Status = gBS->AllocatePool (
                  EfiBootServicesData,
                  sizeof (EFI_GRAPHICS_OUTPUT_MODE_INFORMATION),
                  (VOID **)Info
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  *SizeOfInfo = sizeof (EFI_GRAPHICS_OUTPUT_MODE_INFORMATION);
  CopyMem (*Info, &mGopModes[ModeNumber], sizeof (EFI_GRAPHICS_OUTPUT_MODE_INFORMATION));

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
DisplaySetMode (
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL  *This,
  IN UINT32                        ModeNumber
  )
{
  if (This == NULL || ModeNumber >= MATISSE_GOP_MODE_COUNT) {
    return EFI_UNSUPPORTED;
  }

  mGopMode.Mode = ModeNumber;
  mGopMode.Info = &mGopModes[ModeNumber];

  ClearPhysicalFrameBuffer ((UINT64)This->Mode->FrameBufferBase);
  mFrameDirty = FALSE;
  MatisseTriggerDsiFlush (0, 0);
  return EFI_SUCCESS;
}

/* 30Hz 定时器周期回调：合并多个 Blt 小矩形更新，避免打断 DSI DSC 传输 */
STATIC
VOID
EFIAPI
SimpleFbRefreshCallback (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mFrameDirty) {
    mFrameDirty = FALSE;
    MemoryFence ();
    MatisseTriggerDsiFlush (0, 0);
  }
}

STATIC
inline
UINT32
PackGopPixel (
  IN CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *Px
  )
{
  return ((UINT32)Px->Blue) |
         ((UINT32)Px->Green << 8) |
         ((UINT32)Px->Red << 16) |
         0xFF000000U;
}

STATIC
EFI_STATUS
EFIAPI
DisplayBlt (
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL           *This,
  IN EFI_GRAPHICS_OUTPUT_BLT_PIXEL          *BltBuffer OPTIONAL,
  IN EFI_GRAPHICS_OUTPUT_BLT_OPERATION      BltOperation,
  IN UINTN                                  SourceX,
  IN UINTN                                  SourceY,
  IN UINTN                                  DestinationX,
  IN UINTN                                  DestinationY,
  IN UINTN                                  Width,
  IN UINTN                                  Height,
  IN UINTN                                  Delta OPTIONAL
  )
{
  UINT32           LogW;
  UINT32           LogH;
  UINT32           Scale;
  UINT32           OffX;
  UINT32           OffY;
  UINTN            FbBase;
  UINTN            StrideBytes;
  volatile UINT32  *Fb32;

  if (This == NULL || This->Mode == NULL || This->Mode->Info == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if ((UINT32)BltOperation >= EfiGraphicsOutputBltOperationMax) {
    return EFI_INVALID_PARAMETER;
  }

  if (Width == 0 || Height == 0) {
    return EFI_SUCCESS;
  }

  LogW   = This->Mode->Info->HorizontalResolution;
  LogH   = This->Mode->Info->VerticalResolution;
  GetActiveViewport (&Scale, &OffX, &OffY);
  FbBase = (UINTN)This->Mode->FrameBufferBase;
  Fb32   = (volatile UINT32 *)FbBase;

  if (BltOperation == EfiBltVideoToBltBuffer) {
    if (BltBuffer == NULL ||
        SourceX >= LogW || Width > LogW - SourceX ||
        SourceY >= LogH || Height > LogH - SourceY)
    {
      return EFI_INVALID_PARAMETER;
    }

    StrideBytes = (Delta == 0) ? (Width * sizeof (EFI_GRAPHICS_OUTPUT_BLT_PIXEL)) : Delta;
    for (UINTN Y = 0; Y < Height; Y++) {
      UINTN                          PhysRow = ((UINTN)OffY + (SourceY + Y) * Scale) * (UINTN)mPhysWidth;
      EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *DstRow = (EFI_GRAPHICS_OUTPUT_BLT_PIXEL *)((UINT8 *)BltBuffer + (DestinationY + Y) * StrideBytes);
      for (UINTN X = 0; X < Width; X++) {
        UINT32  Px = Fb32[PhysRow + (UINTN)OffX + (SourceX + X) * Scale];
        DstRow[DestinationX + X].Blue     = (UINT8)(Px & 0xFFU);
        DstRow[DestinationX + X].Green    = (UINT8)((Px >> 8) & 0xFFU);
        DstRow[DestinationX + X].Red      = (UINT8)((Px >> 16) & 0xFFU);
        DstRow[DestinationX + X].Reserved = 0xFFU;
      }
    }
    return EFI_SUCCESS;
  }

  if (DestinationX >= LogW || Width > LogW - DestinationX ||
      DestinationY >= LogH || Height > LogH - DestinationY)
  {
    return EFI_INVALID_PARAMETER;
  }

  if (BltOperation == EfiBltVideoFill) {
    UINT32  Px;
    UINT64  Pair;

    if (BltBuffer == NULL) {
      return EFI_INVALID_PARAMETER;
    }
    Px   = PackGopPixel (&BltBuffer[0]);
    Pair = ((UINT64)Px << 32) | (UINT64)Px;

    if (Scale == 2U) {
      UINTN  PhysDstX = (UINTN)OffX + DestinationX * 2U;
      for (UINTN Y = 0; Y < Height; Y++) {
        UINTN            Py0  = (UINTN)OffY + (DestinationY + Y) * 2U;
        volatile UINT64  *Row0 = (volatile UINT64 *)&Fb32[Py0 * mPhysWidth + PhysDstX];
        volatile UINT64  *Row1 = (volatile UINT64 *)&Fb32[(Py0 + 1U) * mPhysWidth + PhysDstX];
        for (UINTN X = 0; X < Width; X++) {
          Row0[X] = Pair;
          Row1[X] = Pair;
        }
      }
    } else {
      for (UINTN Y = 0; Y < Height; Y++) {
        volatile UINT32  *Row = &Fb32[(DestinationY + Y) * mPhysWidth + DestinationX];
        for (UINTN X = 0; X < Width; X++) {
          Row[X] = Px;
        }
      }
    }
  } else if (BltOperation == EfiBltBufferToVideo) {
    if (BltBuffer == NULL) {
      return EFI_INVALID_PARAMETER;
    }
    StrideBytes = (Delta == 0) ? (Width * sizeof (EFI_GRAPHICS_OUTPUT_BLT_PIXEL)) : Delta;

    if (Scale == 2U) {
      UINTN  PhysDstX = (UINTN)OffX + DestinationX * 2U;
      for (UINTN Y = 0; Y < Height; Y++) {
        CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *SrcRow = (CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL *)((CONST UINT8 *)BltBuffer + (SourceY + Y) * StrideBytes);
        UINTN                                Py0     = (UINTN)OffY + (DestinationY + Y) * 2U;
        volatile UINT64                      *Row0   = (volatile UINT64 *)&Fb32[Py0 * mPhysWidth + PhysDstX];
        volatile UINT64                      *Row1   = (volatile UINT64 *)&Fb32[(Py0 + 1U) * mPhysWidth + PhysDstX];
        for (UINTN X = 0; X < Width; X++) {
          UINT32  Px   = PackGopPixel (&SrcRow[SourceX + X]);
          UINT64  Pair = ((UINT64)Px << 32) | (UINT64)Px;
          Row0[X]      = Pair;
          Row1[X]      = Pair;
        }
      }
    } else {
      for (UINTN Y = 0; Y < Height; Y++) {
        CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *SrcRow = (CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL *)((CONST UINT8 *)BltBuffer + (SourceY + Y) * StrideBytes);
        volatile UINT32                      *DstRow = &Fb32[(DestinationY + Y) * mPhysWidth + DestinationX];
        for (UINTN X = 0; X < Width; X++) {
          DstRow[X] = PackGopPixel (&SrcRow[SourceX + X]);
        }
      }
    }
  } else if (BltOperation == EfiBltVideoToVideo) {
    UINTN    PhysSrcX;
    UINTN    PhysSrcY;
    UINTN    PhysDstX;
    UINTN    PhysDstY;
    UINTN    PhysW;
    UINTN    PhysH;
    BOOLEAN  ReverseY;
    BOOLEAN  ReverseX;

    if (SourceX >= LogW || Width > LogW - SourceX ||
        SourceY >= LogH || Height > LogH - SourceY)
    {
      return EFI_INVALID_PARAMETER;
    }

    PhysSrcX = (UINTN)OffX + SourceX * Scale;
    PhysSrcY = (UINTN)OffY + SourceY * Scale;
    PhysDstX = (UINTN)OffX + DestinationX * Scale;
    PhysDstY = (UINTN)OffY + DestinationY * Scale;
    PhysW    = Width * Scale;
    PhysH    = Height * Scale;
    ReverseY = (PhysDstY > PhysSrcY);
    ReverseX = (PhysDstY == PhysSrcY && PhysDstX > PhysSrcX);

    for (UINTN Yi = 0; Yi < PhysH; Yi++) {
      UINTN            Y    = ReverseY ? (PhysH - 1U - Yi) : Yi;
      volatile UINT32  *Src = &Fb32[(PhysSrcY + Y) * mPhysWidth + PhysSrcX];
      volatile UINT32  *Dst = &Fb32[(PhysDstY + Y) * mPhysWidth + PhysDstX];
      if (ReverseX) {
        for (UINTN Xi = PhysW; Xi > 0; Xi--) {
          Dst[Xi - 1U] = Src[Xi - 1U] | 0xFF000000U;
        }
      } else {
        for (UINTN X = 0; X < PhysW; X++) {
          Dst[X] = Src[X] | 0xFF000000U;
        }
      }
    }
  }

  /* 全屏写入立即刷帧；局部文本/矩形交由 30Hz 周期定时器合并刷新 */
  if (Width >= LogW && Height >= LogH) {
    mFrameDirty = FALSE;
    MemoryFence ();
    MatisseTriggerDsiFlush (0, 0);
  } else {
    mFrameDirty = TRUE;
    MemoryFence ();
  }

  return EFI_SUCCESS;
}

STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL mDisplay = {
  DisplayQueryMode,
  DisplaySetMode,
  DisplayBlt,
  &mGopMode
};

EFI_STATUS
EFIAPI
SimpleFbDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_HANDLE  Handle = NULL;
  EFI_STATUS  Status;
  UINT64      FbBase;
  UINTN       FbSize;

  FbBase      = FixedPcdGet64 (PcdMatisseFbBase);
  mPhysWidth  = FixedPcdGet32 (PcdMatisseFbWidth);
  mPhysHeight = FixedPcdGet32 (PcdMatisseFbHeight);
  FbSize      = (UINTN)mPhysWidth * (UINTN)mPhysHeight * 4U;

  MatisseAdoptAllOverlays (FbBase);

  /* Mode 0: 居中安全区 2x 放大模式 (640x1400 -> 物理 1280x2800)，避开四边圆角与挖孔 */
  mGopModes[0].Version              = 0;
  mGopModes[0].HorizontalResolution = MATISSE_SAFE_LOG_W;
  mGopModes[0].VerticalResolution   = MATISSE_SAFE_LOG_H;
  mGopModes[0].PixelFormat          = PixelBlueGreenRedReserved8BitPerColor;
  mGopModes[0].PixelsPerScanLine    = MATISSE_SAFE_LOG_W;

  /* Mode 1: 原生高分模式 (1440x3200) */
  mGopModes[1].Version              = 0;
  mGopModes[1].HorizontalResolution = mPhysWidth;
  mGopModes[1].VerticalResolution   = mPhysHeight;
  mGopModes[1].PixelFormat          = PixelBlueGreenRedReserved8BitPerColor;
  mGopModes[1].PixelsPerScanLine    = mPhysWidth;

  mGopMode.MaxMode         = MATISSE_GOP_MODE_COUNT;
  mGopMode.Mode            = 0;
  mGopMode.Info            = &mGopModes[0];
  mGopMode.SizeOfInfo      = sizeof (EFI_GRAPHICS_OUTPUT_MODE_INFORMATION);
  mGopMode.FrameBufferBase = (EFI_PHYSICAL_ADDRESS)FbBase;
  mGopMode.FrameBufferSize = FbSize;

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Handle,
                  &gEfiDevicePathProtocolGuid,
                  &mDisplayDevicePath,
                  &gEfiGraphicsOutputProtocolGuid,
                  &mDisplay,
                  NULL
                  );
  ASSERT_EFI_ERROR (Status);

  DEBUG ((
    DEBUG_INFO,
    "SimpleFbDxe: GOP ready Mode0=%ux%u(2x safe) Mode1=%ux%u @ 0x%lx\n",
    mGopModes[0].HorizontalResolution,
    mGopModes[0].VerticalResolution,
    mGopModes[1].HorizontalResolution,
    mGopModes[1].VerticalResolution,
    FbBase
    ));
  MatisseMarkGopOwned ();
  ClearPhysicalFrameBuffer (FbBase);
  MatisseTriggerDsiFlush (0, 0);

  Status = gBS->CreateEvent (
                  EVT_TIMER | EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  SimpleFbRefreshCallback,
                  NULL,
                  &mRefreshEvent
                  );
  if (!EFI_ERROR (Status)) {
    gBS->SetTimer (mRefreshEvent, TimerPeriodic, 330000ULL);
  } else {
    DEBUG ((DEBUG_WARN, "SimpleFbDxe: CreateEvent timer failed (%r)\n", Status));
  }

  gBS->CreateEventEx (
         EVT_NOTIFY_SIGNAL,
         TPL_NOTIFY,
         SimpleFbExitBootServices,
         NULL,
         &gEfiEventExitBootServicesGuid,
         &mExitBsEvent
         );

  return EFI_SUCCESS;
}
