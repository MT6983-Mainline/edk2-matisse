// SPDX-License-Identifier: BSD-2-Clause-Patent
/** @file
  Redmi K50 Pro (matisse / MT6983) 平台启动管理与大字交互式多系统引导菜单
**/

#include <PiDxe.h>
#include <Uefi.h>

#include <Guid/Fdt.h>
#include <Library/ArmLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/IoLib.h>
#include <Library/MatisseBootLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootManagerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/FirmwareVolume2.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/ScsiIo.h>
#include <Protocol/ScsiPassThruExt.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/SimpleTextIn.h>
#include <Protocol/UfsHostController.h>

#define MATISSE_MATS_MAGIC       0x5354414DU
#define MATISSE_MATS_STAGE_EDK2  0x45444B32U
#define MATISSE_MATS_RING_OFF    0x2000U
#define MATISSE_MATS_RING_SZ     0xE000U
/* 菜单诊断用的 KPD 与 PMIF SWINF2 寄存器常量 (与 MatisseKeypadDxe 对齐) */
#define DIAG_KPD_MEM1_OFF        0x0004U
#define DIAG_PMIF_SWINF2_ACC     0x0880U
#define DIAG_PMIF_SWINF2_RDATA   0x0894U
#define DIAG_PMIF_SWINF2_VLD_CLR 0x08A4U
#define DIAG_PMIF_SWINF2_STA     0x08A8U
#define DIAG_PMIF_FSM(x)         (((x) >> 1) & 0x7U)
#define DIAG_PMIF_SWINFERR(x)    (((x) >> 18) & 0x1U)
#define DIAG_PMIF_IDLE           0x0U
#define DIAG_PMIF_WFVLDCLR       0x6U
#define DIAG_PMIF_CMD_EXT_READL  (3U << 30)
#define DIAG_MT6363_SID          4U
#define DIAG_MT6363_SWCID        0x000BU
#define DIAG_MT6363_TOPSTATUS    0x001EU

#define MENU_BASE_ITEM_COUNT     4U
#define MENU_MAX_ITEM_COUNT      5U

STATIC CONST CHAR16  *CONST mMenuLabels[MENU_MAX_ITEM_COUNT] = {
  L"[1] Arch Linux (Mainline 7.3)",
  L"[2] Stock Android (boot_b)",
  L"[3] Reboot to Fastboot",
  L"[4] Power Off",
  L"[5] Boot EFI App (FAT / ESP)"
};

STATIC
UINTN
CountProtocolHandles (
  IN EFI_GUID  *ProtocolGuid
  )
{
  EFI_STATUS  Status;
  UINTN       Count = 0;
  EFI_HANDLE  *Hnds = NULL;

  Status = gBS->LocateHandleBuffer (ByProtocol, ProtocolGuid, NULL, &Count, &Hnds);
  if (Hnds != NULL) {
    FreePool (Hnds);
  }
  return EFI_ERROR (Status) ? 0 : Count;
}

STATIC
BOOLEAN
AsciiContainsCaseInsensitive (
  IN CONST CHAR8  *Haystack,
  IN CONST CHAR8  *Needle
  )
{
  if (Haystack == NULL || Needle == NULL || *Needle == '\0') {
    return FALSE;
  }

  for (UINTN HIdx = 0; Haystack[HIdx] != '\0'; HIdx++) {
    UINTN  NIdx = 0;
    for (; Needle[NIdx] != '\0'; NIdx++) {
      CHAR8  A = Haystack[HIdx + NIdx];
      CHAR8  B = Needle[NIdx];
      if (A == '\0') break;
      if (A >= 'A' && A <= 'Z') A = (CHAR8)(A + ('a' - 'A'));
      if (B >= 'A' && B <= 'Z') B = (CHAR8)(B + ('a' - 'A'));
      if (A != B) break;
    }
    if (Needle[NIdx] == '\0') {
      return TRUE;
    }
  }
  return FALSE;
}

STATIC
BOOLEAN
IsDiagInterestingLine (
  IN CONST CHAR8  *Line
  )
{
  STATIC CONST CHAR8  *CONST mKeys[] = {
    "Ufs", "MtkUfs", "Scsi", "Error", "Fail", "ASSERT", "Bds", "Shell", "Keypad",
    "OCS", "Query", "Time Out", "Device failed", "LinkTry", "DevRst"
  };

  for (UINTN i = 0; i < (sizeof (mKeys) / sizeof (mKeys[0])); i++) {
    if (AsciiContainsCaseInsensitive (Line, mKeys[i])) {
      return TRUE;
    }
  }
  return FALSE;
}

STATIC
VOID
PrintMatsTailErrors (
  VOID
  )
{
  UINTN            MatsBase = (UINTN)FixedPcdGet64 (PcdMatisseMatsBase);
  volatile UINT32  *Hdr;
  volatile UINT8   *Ring;
  UINT32           Cursor;
  UINT32           Total;
  UINTN            Avail;
  UINTN            Take;
  UINTN            StartOff;
  CHAR8            *Scratch;
  CHAR8            *Lines[256];
  UINTN            LineCount = 0;
  UINTN            Matched[10];
  UINTN            MatchCount = 0;

  if (MatsBase == 0) {
    return;
  }

  Hdr  = (volatile UINT32 *)MatsBase;
  Ring = (volatile UINT8 *)(MatsBase + MATISSE_MATS_RING_OFF);
  if (Hdr[0] != MATISSE_MATS_MAGIC || Hdr[0x1000 / 4] != MATISSE_MATS_STAGE_EDK2) {
    return;
  }

  Cursor = Hdr[1] % MATISSE_MATS_RING_SZ;
  Total  = Hdr[2];
  if (Total == 0) {
    return;
  }

  Avail    = (Total < MATISSE_MATS_RING_SZ) ? (UINTN)Total : (UINTN)MATISSE_MATS_RING_SZ;
  Take     = (Avail > 6143U) ? 6143U : Avail;
  StartOff = (Cursor + MATISSE_MATS_RING_SZ - Take) % MATISSE_MATS_RING_SZ;

  Scratch = AllocatePool (Take + 1U);
  if (Scratch == NULL) {
    return;
  }

  for (UINTN i = 0; i < Take; i++) {
    CHAR8  Ch = (CHAR8)Ring[(StartOff + i) % MATISSE_MATS_RING_SZ];
    Scratch[i] = (Ch == '\r') ? '\n' : Ch;
  }
  Scratch[Take] = '\0';

  for (UINTN Pos = 0; Pos < Take && LineCount < 256U; ) {
    UINTN  End = Pos;
    while (End < Take && Scratch[End] != '\n') End++;
    Scratch[End] = '\0';
    if (End > Pos) {
      Lines[LineCount++] = &Scratch[Pos];
    }
    Pos = End + 1U;
  }

  for (UINTN i = 0; i < LineCount; i++) {
    if (IsDiagInterestingLine (Lines[i])) {
      if (MatchCount < 10U) {
        Matched[MatchCount++] = i;
      } else {
        for (UINTN k = 1; k < 10U; k++) Matched[k - 1U] = Matched[k];
        Matched[9] = i;
      }
    }
  }

  for (UINTN i = 0; i < MatchCount; i++) {
    CHAR8        OutLine[76];
    UINTN        Idx = 0;
    CONST CHAR8  *Src = Lines[Matched[i]];
    while (Src[Idx] != '\0' && Idx < sizeof (OutLine) - 1U) {
      CHAR8  C = Src[Idx];
      OutLine[Idx++] = (C >= 0x20 && C <= 0x7E) ? C : ' ';
    }
    OutLine[Idx] = '\0';
    Print (L"  [LOG] %a\n", OutLine);
  }

  FreePool (Scratch);
}

STATIC
VOID
RegisterFvBootOption (
  IN CONST EFI_GUID  *FileGuid,
  IN CHAR16          *Description,
  IN UINT32          Attributes
  )
{
  EFI_STATUS                         Status;
  EFI_BOOT_MANAGER_LOAD_OPTION       NewOption;
  EFI_BOOT_MANAGER_LOAD_OPTION       *BootOptions;
  UINTN                              BootOptionCount;
  MEDIA_FW_VOL_FILEPATH_DEVICE_PATH  FileNode;
  EFI_LOADED_IMAGE_PROTOCOL          *LoadedImage;
  EFI_DEVICE_PATH_PROTOCOL           *DevicePath;

  EfiInitializeFwVolDevicepathNode (&FileNode, FileGuid);

  Status = gBS->HandleProtocol (gImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&LoadedImage);
  ASSERT_EFI_ERROR (Status);

  DevicePath = AppendDevicePathNode (
                 DevicePathFromHandle (LoadedImage->DeviceHandle),
                 (EFI_DEVICE_PATH_PROTOCOL *)&FileNode
                 );
  ASSERT (DevicePath != NULL);

  Status = EfiBootManagerInitializeLoadOption (
             &NewOption,
             LoadOptionNumberUnassigned,
             LoadOptionTypeBoot,
             Attributes,
             Description,
             DevicePath,
             NULL,
             0
             );
  FreePool (DevicePath);
  if (EFI_ERROR (Status)) {
    return;
  }

  BootOptions = EfiBootManagerGetLoadOptions (&BootOptionCount, LoadOptionTypeBoot);
  if (EfiBootManagerFindLoadOption (&NewOption, BootOptions, BootOptionCount) == -1) {
    Status = EfiBootManagerAddLoadOptionVariable (&NewOption, 0);
    DEBUG ((DEBUG_INFO, "MatissePlatformBm: Registered '%s' -> %r\n", Description, Status));
  }
  EfiBootManagerFreeLoadOptions (BootOptions, BootOptionCount);
  EfiBootManagerFreeLoadOption (&NewOption);
}

STATIC
VOID
CollectStorageStats (
  OUT UINTN  *OutBlkCount,
  OUT UINTN  *OutPhysCount,
  OUT UINTN  *OutPartCount,
  OUT UINTN  *OutFsCount
  )
{
  EFI_STATUS  Status;
  UINTN       BlkCount  = 0;
  EFI_HANDLE  *BlkHnds  = NULL;
  UINTN       PhysCount = 0;
  UINTN       PartCount = 0;

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &BlkCount, &BlkHnds);
  if (EFI_ERROR (Status)) {
    BlkCount = 0;
  }

  for (UINTN i = 0; i < BlkCount; i++) {
    EFI_BLOCK_IO_PROTOCOL  *BlkIo = NULL;
    if (!EFI_ERROR (gBS->HandleProtocol (BlkHnds[i], &gEfiBlockIoProtocolGuid, (VOID **)&BlkIo)) &&
        BlkIo != NULL && BlkIo->Media != NULL)
    {
      if (BlkIo->Media->LogicalPartition) {
        PartCount++;
      } else {
        PhysCount++;
      }
    }
  }

  if (BlkHnds != NULL) {
    FreePool (BlkHnds);
  }

  *OutBlkCount  = BlkCount;
  *OutPhysCount = PhysCount;
  *OutPartCount = PartCount;
  *OutFsCount   = CountProtocolHandles (&gEfiSimpleFileSystemProtocolGuid);
}

STATIC
VOID
RegisterConsoleHandles (
  IN CONSOLE_TYPE  ConsoleType,
  IN EFI_GUID      *ProtocolGuid
  )
{
  EFI_STATUS  Status;
  UINTN       HandleCount = 0;
  EFI_HANDLE  *Handles    = NULL;

  Status = gBS->LocateHandleBuffer (ByProtocol, ProtocolGuid, NULL, &HandleCount, &Handles);
  if (!EFI_ERROR (Status) && HandleCount > 0) {
    for (UINTN i = 0; i < HandleCount; i++) {
      EFI_DEVICE_PATH_PROTOCOL  *Dp = DevicePathFromHandle (Handles[i]);
      if (Dp != NULL) {
        EfiBootManagerUpdateConsoleVariable (ConsoleType, Dp, NULL);
      }
    }
  }
  if (Handles != NULL) {
    FreePool (Handles);
  }
}

STATIC
BOOLEAN
ReadSpmiByteDiag (
  IN  UINTN   PmifBase,
  IN  UINT8   Sid,
  IN  UINT16  RegAddr,
  OUT UINT8   *OutVal,
  OUT UINT32  *OutSta
  )
{
  UINT32  Sta = 0;
  UINT32  Cmd;
  UINT32  Step;

  if (PmifBase == 0) {
    *OutSta = 0xFFFFFFFFU;
    return FALSE;
  }

  for (Step = 250U; Step > 0; Step--) {
    Sta = MmioRead32 (PmifBase + DIAG_PMIF_SWINF2_STA);
    if (DIAG_PMIF_FSM (Sta) == DIAG_PMIF_IDLE) {
      break;
    }
    MicroSecondDelay (2U);
  }
  if (DIAG_PMIF_FSM (Sta) == DIAG_PMIF_WFVLDCLR) {
    MmioWrite32 (PmifBase + DIAG_PMIF_SWINF2_VLD_CLR, 1U);
    MicroSecondDelay (2U);
    Sta = MmioRead32 (PmifBase + DIAG_PMIF_SWINF2_STA);
  }
  if (DIAG_PMIF_FSM (Sta) != DIAG_PMIF_IDLE) {
    *OutSta = Sta;
    return FALSE;
  }

  Cmd = DIAG_PMIF_CMD_EXT_READL | ((UINT32)Sid << 24) | (UINT32)RegAddr;
  for (UINT32 Retry = 0; Retry < 3U; Retry++) {
    MmioWrite32 (PmifBase + DIAG_PMIF_SWINF2_ACC, Cmd);
    for (Step = 125U; Step > 0; Step--) {
      Sta = MmioRead32 (PmifBase + DIAG_PMIF_SWINF2_STA);
      if (DIAG_PMIF_FSM (Sta) == DIAG_PMIF_WFVLDCLR || DIAG_PMIF_SWINFERR (Sta) != 0U) {
        break;
      }
      MicroSecondDelay (2U);
    }
    if (DIAG_PMIF_FSM (Sta) == DIAG_PMIF_WFVLDCLR && DIAG_PMIF_SWINFERR (Sta) == 0U) {
      *OutVal = (UINT8)MmioRead32 (PmifBase + DIAG_PMIF_SWINF2_RDATA);
      MmioWrite32 (PmifBase + DIAG_PMIF_SWINF2_VLD_CLR, 1U);
      *OutSta = Sta;
      return TRUE;
    }
  }

  *OutSta = Sta;
  return FALSE;
}

STATIC
VOID
ReadKeyHwDiag (
  OUT UINT16   *KpdMem1,
  OUT UINT8    *PmicId,
  OUT UINT8    *PmicTop,
  OUT UINT32   *SpmiSta,
  OUT BOOLEAN  *SpmiOk
  )
{
  UINTN    KpdBase  = (UINTN)FixedPcdGet64 (PcdMatisseKeypadBase);
  UINTN    PmifBase = (UINTN)FixedPcdGet64 (PcdMatissePmifBase);
  EFI_TPL  OldTpl;
  BOOLEAN  OkId;
  BOOLEAN  OkTop;

  *KpdMem1 = 0xFFFFU;
  *PmicId  = 0xFFU;
  *PmicTop = 0xFFU;
  *SpmiSta = 0xFFFFFFFFU;
  *SpmiOk  = FALSE;

  /* 提升 TPL 至 TPL_NOTIFY，避免与 MatisseKeypadDxe 20ms 定时器并发抢占 SWINF2 */
  OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  if (KpdBase != 0) {
    *KpdMem1 = MmioRead16 (KpdBase + DIAG_KPD_MEM1_OFF);
  }
  OkId  = ReadSpmiByteDiag (PmifBase, DIAG_MT6363_SID, DIAG_MT6363_SWCID, PmicId, SpmiSta);
  OkTop = ReadSpmiByteDiag (PmifBase, DIAG_MT6363_SID, DIAG_MT6363_TOPSTATUS, PmicTop, SpmiSta);
  gBS->RestoreTPL (OldTpl);

  *SpmiOk = (OkId && OkTop);
}

STATIC
VOID
DrawBootMenuScreen (
  IN UINTN       Selected,
  IN UINTN       MenuCount,
  IN UINT8       DefaultTarget,
  IN UINTN       PhysCount,
  IN UINTN       PartCount,
  IN UINTN       FsCount,
  IN EFI_STATUS  FdtStatus,
  IN VOID        *FdtTable,
  IN UINT32      Tgran16
  )
{
  CONST CHAR16  *DefaultName = (DefaultTarget == MATISSE_LAST_BOOT_ANDROID)
                               ? L"[2] Stock Android"
                               : L"[1] Arch Linux";

  gST->ConOut->SetAttribute (gST->ConOut, EFI_TEXT_ATTR (EFI_LIGHTGRAY, EFI_BLACK));
  gST->ConOut->ClearScreen (gST->ConOut);

  gST->ConOut->SetAttribute (gST->ConOut, EFI_TEXT_ATTR (EFI_LIGHTCYAN, EFI_BLACK));
  Print (L"====================================================================\n");
  Print (L"  Redmi K50 Pro (matisse / MT6983) Official EDK2 Boot Manager\n");
  Print (L"  Base: tianocore/edk2 (edk2-stable202611)\n");
  Print (L"====================================================================\n");

  gST->ConOut->SetAttribute (gST->ConOut, EFI_TEXT_ATTR (EFI_LIGHTGRAY, EFI_BLACK));
  Print (L"  EL=%u | TGran16=%u | CNTFRQ=%lu MHz | FDT=%r (@%p)\n",
         (UINT32)(ArmReadCurrentEL () >> 2),
         Tgran16,
         ArmReadCntFrq () / 1000000ULL,
         FdtStatus,
         FdtTable);
  Print (L"  UFS Storage: Phys=%u | GPT_Parts=%u | FAT_FS=%u | Default Boot: %s\n\n",
         (UINT32)PhysCount, (UINT32)PartCount, (UINT32)FsCount, DefaultName);

  if (PhysCount == 0) {
    PrintMatsTailErrors ();
    Print (L"\n");
  }

  for (UINTN i = 0; i < MenuCount; i++) {
    if (i == Selected) {
      gST->ConOut->SetAttribute (gST->ConOut, EFI_TEXT_ATTR (EFI_BLACK, EFI_LIGHTGRAY));
      Print (L"  > %-58s  \n", mMenuLabels[i]);
    } else {
      gST->ConOut->SetAttribute (gST->ConOut, EFI_TEXT_ATTR (EFI_WHITE, EFI_BLACK));
      Print (L"    %-58s  \n", mMenuLabels[i]);
    }
  }

  gST->ConOut->SetAttribute (gST->ConOut, EFI_TEXT_ATTR (EFI_YELLOW, EFI_BLACK));
  Print (L"\n  Controls: VolUp / VolDown = Move  |  Power = Select / Boot\n");

  {
    UINT16   KpdMem1 = 0xFFFFU;
    UINT8    PmicId  = 0xFFU;
    UINT8    PmicTop = 0xFFU;
    UINT32   SpmiSta = 0U;
    BOOLEAN  SpmiOk  = FALSE;

    ReadKeyHwDiag (&KpdMem1, &PmicId, &PmicTop, &SpmiSta, &SpmiOk);
    gST->ConOut->SetAttribute (gST->ConOut, EFI_TEXT_ATTR (EFI_DARKGRAY, EFI_BLACK));
    Print (L"  KeyHW: KPD=0x%04x PMIC_ID=0x%02x TOP=0x%02x SPMI=%a (STA=0x%08x)\n",
           KpdMem1, PmicId, PmicTop, SpmiOk ? "OK" : "ERR", SpmiSta);
  }
  gST->ConOut->SetAttribute (gST->ConOut, EFI_TEXT_ATTR (EFI_LIGHTGRAY, EFI_BLACK));
}

STATIC
VOID
PrintAutoBootCountdownLine (
  IN UINTN    Row,
  IN BOOLEAN  Active,
  IN UINTN    Selected,
  IN UINTN    Seconds
  )
{
  if (gST->ConOut != NULL && gST->ConOut->SetCursorPosition != NULL) {
    gST->ConOut->SetCursorPosition (gST->ConOut, 0, Row);
  }
  if (Active) {
    gST->ConOut->SetAttribute (gST->ConOut, EFI_TEXT_ATTR (EFI_YELLOW, EFI_BLACK));
    Print (L"  Auto-booting %s in %us (Vol=Cancel, PWR=Now)        ",
           mMenuLabels[Selected], (UINT32)Seconds);
  } else {
    gST->ConOut->SetAttribute (gST->ConOut, EFI_TEXT_ATTR (EFI_LIGHTGRAY, EFI_BLACK));
    Print (L"  Auto-boot cancelled. Waiting for manual selection.                   ");
  }
  gST->ConOut->SetAttribute (gST->ConOut, EFI_TEXT_ATTR (EFI_LIGHTGRAY, EFI_BLACK));
}

STATIC
VOID
WaitAnyKeyToReturn (
  VOID
  )
{
  EFI_INPUT_KEY  Key;

  if (gST->ConIn == NULL) {
    gBS->Stall (3000000);
    return;
  }

  gST->ConOut->SetAttribute (gST->ConOut, EFI_TEXT_ATTR (EFI_WHITE, EFI_BLACK));
  Print (L"\nPress any side key (VolUp / VolDown / Power) to return to menu...\n");
  while (gST->ConIn->ReadKeyStroke (gST->ConIn, &Key) == EFI_NOT_READY) {
    gBS->Stall (30000);
  }
}

STATIC
BOOLEAN
ExecuteBootMenuAction (
  IN UINTN  Selected
  )
{
  EFI_STATUS  ActionStatus = EFI_SUCCESS;
  EFI_STATUS  SaveStatus;

  if (Selected == 0) {
    SaveStatus = MatisseSaveLastBootTarget (MATISSE_LAST_BOOT_LINUX);
    if (EFI_ERROR (SaveStatus)) {
      Print (L"  [Warn] Failed to persist LastBoot=Linux (%r)\n", SaveStatus);
    }
    ActionStatus = MatisseBootMainlineLinux ();
    Print (L"\n[Arch Linux] Returned: %r\n", ActionStatus);
    WaitAnyKeyToReturn ();
  } else if (Selected == 1) {
    SaveStatus = MatisseSaveLastBootTarget (MATISSE_LAST_BOOT_ANDROID);
    if (EFI_ERROR (SaveStatus)) {
      Print (L"  [Warn] Failed to persist LastBoot=Android (%r)\n", SaveStatus);
    }
    ActionStatus = MatisseBootStockAndroid ();
    Print (L"\n[Stock Android] Returned: %r\n", ActionStatus);
    WaitAnyKeyToReturn ();
  } else if (Selected == 2) {
    MatisseRebootToFastboot ();
  } else if (Selected == 3) {
    MatissePowerOff ();
  } else if (Selected == 4) {
    ActionStatus = MatisseBootEspEfiApp ();
    Print (L"\n[Boot EFI App] Returned: %r\n", ActionStatus);
    WaitAnyKeyToReturn ();
  }
  return FALSE;
}

VOID
EFIAPI
PlatformBootManagerBeforeConsole (
  VOID
  )
{
  /* 注册 SimpleFbDxe GOP 到 ConOut，使 GraphicsConsoleDxe 绑定并输出到 OLED 屏幕 */
  RegisterConsoleHandles (ConOut, &gEfiGraphicsOutputProtocolGuid);
  RegisterConsoleHandles (ConIn,  &gEfiSimpleTextInProtocolGuid);
}

VOID
EFIAPI
PlatformBootManagerAfterConsole (
  VOID
  )
{
  UINT64         Mmfr0;
  UINT32         Tgran16;
  VOID           *FdtTable = NULL;
  EFI_STATUS     FdtStatus;
  UINTN          BlkCount  = 0;
  UINTN          PhysCount = 0;
  UINTN          PartCount = 0;
  UINTN          FsCount   = 0;
  UINTN          MenuCount;
  UINT8          LastBoot;
  UINTN          Selected;
  EFI_INPUT_KEY  Key;
  UINT8          BootNext;
  BOOLEAN        AutoBootActive;
  UINTN          CountdownSec = 5U;

  EfiBootManagerConnectAll ();
  EfiBootManagerRefreshAllBootOption ();
  RegisterFvBootOption (&gUefiShellFileGuid, L"UEFI Internal Shell", LOAD_OPTION_ACTIVE);

  if (gST->ConOut == NULL) {
    return;
  }

  if (gST->ConOut->Mode != NULL && gST->ConOut->Mode->MaxMode > 0) {
    gST->ConOut->SetMode (gST->ConOut, (UINTN)(gST->ConOut->Mode->MaxMode - 1));
  }

  __asm__ volatile ("mrs %0, id_aa64mmfr0_el1" : "=r" (Mmfr0));
  Tgran16   = (UINT32)((Mmfr0 >> 20) & 0xFU);
  FdtStatus = EfiGetSystemConfigurationTable (&gFdtTableGuid, &FdtTable);
  CollectStorageStats (&BlkCount, &PhysCount, &PartCount, &FsCount);

  MenuCount = (FsCount > 0) ? MENU_MAX_ITEM_COUNT : MENU_BASE_ITEM_COUNT;
  LastBoot  = MatisseReadLastBootTarget ();
  Selected  = (LastBoot == MATISSE_LAST_BOOT_ANDROID) ? 1U : 0U;

  /* 成功完成硬件枚举并进入菜单前，清除 BootShim 预置的 Fastboot 标志，并消费一次性 BootNext */
  MatisseClearFastbootFlag ();
  BootNext = MatisseConsumeBootNextFlag ();

  if (gST->ConIn != NULL) {
    gST->ConIn->Reset (gST->ConIn, FALSE);
  }

  if (BootNext == 0x01U) {
    DrawBootMenuScreen (0, MenuCount, LastBoot, PhysCount, PartCount, FsCount, FdtStatus, FdtTable, Tgran16);
    if (ExecuteBootMenuAction (0)) {
      return;
    }
    Selected       = 0;
    LastBoot       = MATISSE_LAST_BOOT_LINUX;
    AutoBootActive = FALSE;
  } else if (BootNext == 0x02U) {
    DrawBootMenuScreen (1, MenuCount, LastBoot, PhysCount, PartCount, FsCount, FdtStatus, FdtTable, Tgran16);
    if (ExecuteBootMenuAction (1)) {
      return;
    }
    Selected       = 1;
    LastBoot       = MATISSE_LAST_BOOT_ANDROID;
    AutoBootActive = FALSE;
  } else if (BootNext == 0x0FU) {
    AutoBootActive = FALSE;
  } else {
    AutoBootActive = TRUE;
  }

  for (;;) {
    DrawBootMenuScreen (Selected, MenuCount, LastBoot, PhysCount, PartCount, FsCount, FdtStatus, FdtTable, Tgran16);

    if (gST->ConIn == NULL) {
      gBS->Stall (2000000);
      return;
    }

    if (AutoBootActive) {
      UINTN    CountdownRow = (gST->ConOut->Mode != NULL) ? (UINTN)gST->ConOut->Mode->CursorRow : 16U;
      BOOLEAN  BootNow      = FALSE;
      UINT64   Freq         = ArmReadCntFrq ();
      UINT64   TStart;
      UINTN    LastShownSec = CountdownSec;

      PrintAutoBootCountdownLine (CountdownRow, TRUE, Selected, CountdownSec);
      /* 等待 Command Mode OLED 刷新完整菜单并做开机电源键去抖，然后清空残留按键队列 */
      gBS->Stall (350000);
      gST->ConIn->Reset (gST->ConIn, FALSE);

      TStart = ArmReadCntPct ();
      while (AutoBootActive && CountdownSec > 0) {
        UINT64  ElapsedMs = (Freq != 0) ? (((ArmReadCntPct () - TStart) * 1000ULL) / Freq) : 5000ULL;
        UINTN   RemainSec;

        if (ElapsedMs >= 5000ULL) {
          CountdownSec = 0U;
          break;
        }
        RemainSec = (UINTN)(5ULL - (ElapsedMs / 1000ULL));
        if (RemainSec != LastShownSec) {
          LastShownSec = RemainSec;
          CountdownSec = RemainSec;
          PrintAutoBootCountdownLine (CountdownRow, TRUE, Selected, CountdownSec);
        }

        if (!EFI_ERROR (gST->ConIn->ReadKeyStroke (gST->ConIn, &Key))) {
          if (Key.ScanCode == SCAN_UP || Key.ScanCode == SCAN_DOWN) {
            AutoBootActive = FALSE;
            Selected       = (Key.ScanCode == SCAN_UP)
                             ? ((Selected == 0) ? (MenuCount - 1U) : (Selected - 1U))
                             : ((Selected + 1U) % MenuCount);
            break;
          } else if (ElapsedMs >= 800ULL &&
                     (Key.UnicodeChar == CHAR_CARRIAGE_RETURN || Key.UnicodeChar == L'\n'))
          {
            BootNow = TRUE;
            break;
          }
        }
        gBS->Stall (30000);
      }

      if (BootNow || (AutoBootActive && CountdownSec == 0)) {
        AutoBootActive = FALSE;
        Print (L"\n");
        if (ExecuteBootMenuAction (Selected)) {
          return;
        }
      }
      continue;
    }

    while (gST->ConIn->ReadKeyStroke (gST->ConIn, &Key) == EFI_NOT_READY) {
      gBS->Stall (30000);
    }

    if (Key.ScanCode == SCAN_UP) {
      Selected = (Selected == 0) ? (MenuCount - 1U) : (Selected - 1U);
    } else if (Key.ScanCode == SCAN_DOWN) {
      Selected = (Selected + 1U) % MenuCount;
    } else if (Key.UnicodeChar == CHAR_CARRIAGE_RETURN || Key.UnicodeChar == L'\n') {
      if (ExecuteBootMenuAction (Selected)) {
        return;
      }
    }
  }
}

VOID
EFIAPI
PlatformBootManagerWaitCallback (
  IN UINT16  TimeoutRemain
  )
{
}

VOID
EFIAPI
PlatformBootManagerUnableToBoot (
  VOID
  )
{
  EFI_BOOT_MANAGER_LOAD_OPTION       *BootOptions;
  UINTN                              BootOptionCount;
  EFI_HANDLE                         *FvHandles = NULL;
  UINTN                              FvCount    = 0;
  EFI_STATUS                         Status;
  MEDIA_FW_VOL_FILEPATH_DEVICE_PATH  FileNode;

  BootOptions = EfiBootManagerGetLoadOptions (&BootOptionCount, LoadOptionTypeBoot);
  if (BootOptionCount > 0) {
    EfiBootManagerBoot (&BootOptions[0]);
  }
  EfiBootManagerFreeLoadOptions (BootOptions, BootOptionCount);

  EfiInitializeFwVolDevicepathNode (&FileNode, &gUefiShellFileGuid);
  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiFirmwareVolume2ProtocolGuid, NULL, &FvCount, &FvHandles);
  if (!EFI_ERROR (Status) && FvCount > 0) {
    for (UINTN i = 0; i < FvCount; i++) {
      EFI_DEVICE_PATH_PROTOCOL  *FvDp   = DevicePathFromHandle (FvHandles[i]);
      EFI_DEVICE_PATH_PROTOCOL  *FullDp = NULL;
      EFI_HANDLE                ImgHnd  = NULL;

      if (FvDp == NULL) continue;
      FullDp = AppendDevicePathNode (FvDp, (EFI_DEVICE_PATH_PROTOCOL *)&FileNode);
      if (FullDp == NULL) continue;
      Status = gBS->LoadImage (FALSE, gImageHandle, FullDp, NULL, 0, &ImgHnd);
      FreePool (FullDp);
      if (!EFI_ERROR (Status) && ImgHnd != NULL) {
        gBS->StartImage (ImgHnd, NULL, NULL);
        break;
      }
    }
  }
  if (FvHandles != NULL) {
    FreePool (FvHandles);
  }
}
