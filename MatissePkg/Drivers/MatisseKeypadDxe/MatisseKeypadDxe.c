// SPDX-License-Identifier: BSD-2-Clause-Patent
/** @file
  Redmi K50 Pro (matisse / MT6983) 实体按键控制台输入驱动
  - 音量下: KPD@0x1C00E000 KP_MEM1(0x04) BIT0 (Active-Low: 未按为 1, 按下为 0)
  - 音量上: MT6363 SPMI SID=4 TOPSTATUS(0x1E) BIT3 (按下为 0)
  - 电源键: MT6363 SPMI SID=4 TOPSTATUS(0x1E) BIT1 (按下为 0)
**/

#include <Uefi.h>
#include <Guid/EventGroup.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>

#include <Protocol/DevicePath.h>
#include <Protocol/SimpleTextIn.h>
#include <Protocol/SimpleTextInEx.h>

/* KPD 寄存器与按键定义 */
#define MTK_KPD_KP_MEM1_OFF      0x0004U
#define MTK_KPD_VOL_DN_BIT       BIT0

/* SPMI PMIF SWINF2 寄存器与状态位 */
#define MTK_PMIF_SWINF2_ACC      0x0880U
#define MTK_PMIF_SWINF2_RDATA    0x0894U
#define MTK_PMIF_SWINF2_VLD_CLR  0x08A4U
#define MTK_PMIF_SWINF2_STA      0x08A8U
#define MTK_PMIF_FSM(x)          (((x) >> 1) & 0x7U)
#define MTK_PMIF_SWINFERR(x)     (((x) >> 18) & 0x1U)
#define MTK_PMIF_IDLE            0x0U
#define MTK_PMIF_WFVLDCLR        0x6U
#define MTK_PMIF_CMD_EXT_REG_LONG (3U << 30)
#define MTK_PMIF_TIMEOUT_US      500U
#define MTK_PMIF_DELAY_US        2U
#define MTK_PMIF_MAX_RETRIES     3U

/* MT6363 PMIC (SID=4) 芯片标识与按键状态寄存器 */
#define MT6363_SPMI_SID          4U
#define MT6363_REG_SWCID         0x000BU
#define MT6363_REG_TOPSTATUS     0x001EU
#define MT6363_PWRKEY_MASK       BIT1
#define MT6363_HOMEKEY_MASK      BIT3

#define KEY_QUEUE_CAP            32U
#define KEY_NOTIFY_CAP           16U

typedef struct {
  VENDOR_DEVICE_PATH  VendorNode;
  EFI_DEVICE_PATH     EndNode;
} MATISSE_KEYPAD_DEVICE_PATH;

/* {8A3E51B2-7C4D-4F19-A683-69834B504401} */
STATIC MATISSE_KEYPAD_DEVICE_PATH mKeypadDevicePath = {
  {
    {
      HARDWARE_DEVICE_PATH,
      HW_VENDOR_DP,
      {
        (UINT8)(sizeof (VENDOR_DEVICE_PATH)),
        (UINT8)((sizeof (VENDOR_DEVICE_PATH)) >> 8),
      }
    },
    { 0x8a3e51b2, 0x7c4d, 0x4f19, { 0xa6, 0x83, 0x69, 0x83, 0x4b, 0x50, 0x44, 0x01 } }
  },
  {
    END_DEVICE_PATH_TYPE,
    END_ENTIRE_DEVICE_PATH_SUBTYPE,
    { sizeof (EFI_DEVICE_PATH_PROTOCOL), 0 }
  }
};

typedef struct {
  BOOLEAN                  Active;
  EFI_KEY_DATA             KeyData;
  EFI_KEY_NOTIFY_FUNCTION  Callback;
} KEY_NOTIFY_ENTRY;

STATIC EFI_KEY_DATA      mKeyQueue[KEY_QUEUE_CAP];
STATIC UINTN             mQueueHead = 0;
STATIC UINTN             mQueueTail = 0;
STATIC UINTN             mQueueCount = 0;
STATIC KEY_NOTIFY_ENTRY  mNotifies[KEY_NOTIFY_CAP];

STATIC BOOLEAN           mPrevVolDown       = FALSE;
STATIC BOOLEAN           mPrevVolUp         = FALSE;
STATIC BOOLEAN           mPrevPower         = FALSE;
STATIC UINT32            mSpmiFailCount     = 0;
STATIC UINT32            mLastSpmiSta       = 0;
STATIC UINT32            mVolDownHoldTicks  = 0;
STATIC BOOLEAN           mVolDownLongFired  = FALSE;
STATIC EFI_EVENT         mPollEvent         = NULL;
STATIC EFI_EVENT         mExitBsEvent       = NULL;

STATIC
VOID
EFIAPI
KeypadExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mPollEvent != NULL) {
    gBS->SetTimer (mPollEvent, TimerCancel, 0);
    gBS->CloseEvent (mPollEvent);
    mPollEvent = NULL;
  }
}

/* 通过 PMIF SWINF2 轮询读取 MT6363 1 字节寄存器 (SPMI_CMD_EXT_READL, 含残留清理与 3 次重试) */
STATIC
BOOLEAN
MatisseSpmiReadByte (
  IN  UINT8   Sid,
  IN  UINT16  RegAddr,
  OUT UINT8   *OutVal
  )
{
  UINTN    PmifBase = (UINTN)FixedPcdGet64 (PcdMatissePmifBase);
  UINT32   Sta      = 0;
  UINT32   Cmd;
  UINT32   Step;
  UINT32   Retry;
  BOOLEAN  Ok       = FALSE;

  if (PmifBase == 0 || OutVal == NULL) {
    return FALSE;
  }

  for (Step = MTK_PMIF_TIMEOUT_US / MTK_PMIF_DELAY_US; Step > 0; Step--) {
    Sta = MmioRead32 (PmifBase + MTK_PMIF_SWINF2_STA);
    if (MTK_PMIF_FSM (Sta) == MTK_PMIF_IDLE) {
      break;
    }
    MicroSecondDelay (MTK_PMIF_DELAY_US);
  }
  if (MTK_PMIF_FSM (Sta) == MTK_PMIF_WFVLDCLR) {
    /* 清理上一次未取走的数据有效标志 */
    MmioWrite32 (PmifBase + MTK_PMIF_SWINF2_VLD_CLR, 1U);
    MicroSecondDelay (MTK_PMIF_DELAY_US);
    Sta = MmioRead32 (PmifBase + MTK_PMIF_SWINF2_STA);
  }
  if (MTK_PMIF_FSM (Sta) != MTK_PMIF_IDLE) {
    mLastSpmiSta = Sta;
    mSpmiFailCount++;
    DEBUG ((DEBUG_WARN, "MatisseKeypadDxe: PMIF SWINF2 not idle (STA=0x%08x, fails=%u)\n", Sta, mSpmiFailCount));
    return FALSE;
  }

  /* 16-bit 扩展长读 (PMIF_CMD_EXT_REG_LONG = 3, len-1 = 0) */
  Cmd = MTK_PMIF_CMD_EXT_REG_LONG | ((UINT32)Sid << 24) | (UINT32)RegAddr;

  for (Retry = 0; Retry < MTK_PMIF_MAX_RETRIES; Retry++) {
    MmioWrite32 (PmifBase + MTK_PMIF_SWINF2_ACC, Cmd);

    for (Step = (MTK_PMIF_TIMEOUT_US / 2U) / MTK_PMIF_DELAY_US; Step > 0; Step--) {
      Sta = MmioRead32 (PmifBase + MTK_PMIF_SWINF2_STA);
      if (MTK_PMIF_FSM (Sta) == MTK_PMIF_WFVLDCLR || MTK_PMIF_SWINFERR (Sta) != 0U) {
        break;
      }
      MicroSecondDelay (MTK_PMIF_DELAY_US);
    }

    if (MTK_PMIF_FSM (Sta) == MTK_PMIF_WFVLDCLR && MTK_PMIF_SWINFERR (Sta) == 0U) {
      Ok = TRUE;
      break;
    }
  }

  if (!Ok) {
    mLastSpmiSta = Sta;
    mSpmiFailCount++;
    DEBUG ((DEBUG_WARN, "MatisseKeypadDxe: PMIF SWINF2 read failed (Reg=0x%04x, STA=0x%08x, fails=%u)\n",
            RegAddr, Sta, mSpmiFailCount));
    return FALSE;
  }

  *OutVal = (UINT8)MmioRead32 (PmifBase + MTK_PMIF_SWINF2_RDATA);
  MmioWrite32 (PmifBase + MTK_PMIF_SWINF2_VLD_CLR, 1U);
  mSpmiFailCount = 0;
  mLastSpmiSta   = Sta;
  return TRUE;
}

STATIC
BOOLEAN
IsKeyNotifyMatch (
  IN CONST EFI_KEY_DATA  *Pattern,
  IN CONST EFI_KEY_DATA  *Actual
  )
{
  if (Pattern->Key.ScanCode != 0 && Pattern->Key.ScanCode != Actual->Key.ScanCode) {
    return FALSE;
  }
  if (Pattern->Key.UnicodeChar != 0 && Pattern->Key.UnicodeChar != Actual->Key.UnicodeChar) {
    return FALSE;
  }
  if (Pattern->KeyState.KeyShiftState != 0 &&
      Pattern->KeyState.KeyShiftState != Actual->KeyState.KeyShiftState)
  {
    return FALSE;
  }
  if (Pattern->KeyState.KeyToggleState != 0 &&
      Pattern->KeyState.KeyToggleState != Actual->KeyState.KeyToggleState)
  {
    return FALSE;
  }
  return TRUE;
}

STATIC
VOID
PushKeyEvent (
  IN UINT16  ScanCode,
  IN CHAR16  UnicodeChar
  )
{
  EFI_KEY_DATA  Data;
  EFI_TPL       OldTpl;

  ZeroMem (&Data, sizeof (Data));
  Data.Key.ScanCode               = ScanCode;
  Data.Key.UnicodeChar            = UnicodeChar;
  Data.KeyState.KeyShiftState     = EFI_SHIFT_STATE_VALID;
  Data.KeyState.KeyToggleState    = EFI_TOGGLE_STATE_VALID;

  OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  if (mQueueCount < KEY_QUEUE_CAP) {
    mKeyQueue[mQueueTail] = Data;
    mQueueTail            = (mQueueTail + 1U) % KEY_QUEUE_CAP;
    mQueueCount++;
  }
  gBS->RestoreTPL (OldTpl);

  for (UINTN i = 0; i < KEY_NOTIFY_CAP; i++) {
    if (mNotifies[i].Active &&
        mNotifies[i].Callback != NULL &&
        IsKeyNotifyMatch (&mNotifies[i].KeyData, &Data))
    {
      mNotifies[i].Callback (&Data);
    }
  }
}

STATIC
EFI_STATUS
PopKeyData (
  OUT EFI_KEY_DATA  *KeyData
  )
{
  EFI_TPL     OldTpl;
  EFI_STATUS  Status;

  if (KeyData == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  if (mQueueCount == 0) {
    Status = EFI_NOT_READY;
  } else {
    *KeyData    = mKeyQueue[mQueueHead];
    mQueueHead  = (mQueueHead + 1U) % KEY_QUEUE_CAP;
    mQueueCount--;
    Status      = EFI_SUCCESS;
  }
  gBS->RestoreTPL (OldTpl);
  return Status;
}

STATIC
VOID
SampleRawKeys (
  OUT BOOLEAN  *VolDown,
  OUT BOOLEAN  *VolUp,
  OUT BOOLEAN  *Power,
  OUT UINT16   *OutKpdRaw OPTIONAL,
  OUT UINT8    *OutPmicRaw OPTIONAL
  )
{
  UINTN   KpdBase = (UINTN)FixedPcdGet64 (PcdMatisseKeypadBase);
  UINT16  KpdVal  = 0xFFFFU;
  UINT8   PmicSta = 0xFFU;

  *VolDown = FALSE;
  *VolUp   = FALSE;
  *Power   = FALSE;

  if (KpdBase != 0) {
    KpdVal   = MmioRead16 (KpdBase + MTK_KPD_KP_MEM1_OFF);
    /* MT6779/MT6983 KPD_MEM1 寄存器: 1=未按下, 0=按下 (Active-Low) */
    *VolDown = (KpdVal & MTK_KPD_VOL_DN_BIT) == 0;
  }

  if (MatisseSpmiReadByte (MT6363_SPMI_SID, MT6363_REG_TOPSTATUS, &PmicSta)) {
    *VolUp = (PmicSta & MT6363_HOMEKEY_MASK) == 0;
    *Power = (PmicSta & MT6363_PWRKEY_MASK) == 0;
  }

  if (OutKpdRaw != NULL) {
    *OutKpdRaw = KpdVal;
  }
  if (OutPmicRaw != NULL) {
    *OutPmicRaw = PmicSta;
  }
}

STATIC
VOID
EFIAPI
KeypadPollCallback (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  BOOLEAN  VolDown = FALSE;
  BOOLEAN  VolUp   = FALSE;
  BOOLEAN  Power   = FALSE;

  SampleRawKeys (&VolDown, &VolUp, &Power, NULL, NULL);

  if (VolDown && !mPrevVolDown) {
    PushKeyEvent (SCAN_DOWN, 0);
  }
  if (VolUp && !mPrevVolUp) {
    PushKeyEvent (SCAN_UP, 0);
  }
  if (Power && !mPrevPower) {
    PushKeyEvent (SCAN_NULL, CHAR_CARRIAGE_RETURN);
  }

  /* 极端降级兜底: 仅当 SPMI 持续不可用时，长按音量下约 1.2 秒触发回车确认 */
  if (mSpmiFailCount >= 10U && VolDown) {
    mVolDownHoldTicks++;
    if (mVolDownHoldTicks >= 60U && !mVolDownLongFired) {
      PushKeyEvent (SCAN_NULL, CHAR_CARRIAGE_RETURN);
      mVolDownLongFired = TRUE;
    }
  } else {
    mVolDownHoldTicks = 0;
    mVolDownLongFired = FALSE;
  }

  mPrevVolDown = VolDown;
  mPrevVolUp   = VolUp;
  mPrevPower   = Power;
}

STATIC
VOID
EFIAPI
KeypadWaitForKeyCallback (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_TPL  OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  BOOLEAN  HasKey = (mQueueCount > 0);
  gBS->RestoreTPL (OldTpl);

  if (HasKey) {
    gBS->SignalEvent (Event);
  }
}

STATIC
EFI_STATUS
EFIAPI
KeypadReset (
  IN EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *This,
  IN BOOLEAN                         ExtendedVerification
  )
{
  EFI_TPL  OldTpl = gBS->RaiseTPL (TPL_NOTIFY);

  mQueueHead  = 0;
  mQueueTail  = 0;
  mQueueCount = 0;
  gBS->RestoreTPL (OldTpl);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
KeypadReadKeyStroke (
  IN  EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *This,
  OUT EFI_INPUT_KEY                   *Key
  )
{
  EFI_KEY_DATA  Data;
  EFI_STATUS    Status;

  if (Key == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Status = PopKeyData (&Data);
  if (!EFI_ERROR (Status)) {
    *Key = Data.Key;
  }
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
KeypadResetEx (
  IN EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN BOOLEAN                            ExtendedVerification
  )
{
  return KeypadReset (NULL, ExtendedVerification);
}

STATIC
EFI_STATUS
EFIAPI
KeypadReadKeyStrokeEx (
  IN  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  OUT EFI_KEY_DATA                       *KeyData
  )
{
  return PopKeyData (KeyData);
}

STATIC
EFI_STATUS
EFIAPI
KeypadSetState (
  IN EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN EFI_KEY_TOGGLE_STATE               *KeyToggleState
  )
{
  if (KeyToggleState == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  return EFI_UNSUPPORTED;
}

STATIC
EFI_STATUS
EFIAPI
KeypadRegisterKeyNotify (
  IN  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN  EFI_KEY_DATA                       *KeyData,
  IN  EFI_KEY_NOTIFY_FUNCTION            KeyNotificationFunction,
  OUT VOID                               **NotifyHandle
  )
{
  if (KeyData == NULL || KeyNotificationFunction == NULL || NotifyHandle == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  for (UINTN i = 0; i < KEY_NOTIFY_CAP; i++) {
    if (!mNotifies[i].Active) {
      mNotifies[i].Active   = TRUE;
      mNotifies[i].KeyData  = *KeyData;
      mNotifies[i].Callback = KeyNotificationFunction;
      *NotifyHandle         = &mNotifies[i];
      return EFI_SUCCESS;
    }
  }
  return EFI_OUT_OF_RESOURCES;
}

STATIC
EFI_STATUS
EFIAPI
KeypadUnregisterKeyNotify (
  IN EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN VOID                               *NotificationHandle
  )
{
  for (UINTN i = 0; i < KEY_NOTIFY_CAP; i++) {
    if (mNotifies[i].Active && NotificationHandle == (VOID *)&mNotifies[i]) {
      mNotifies[i].Active   = FALSE;
      mNotifies[i].Callback = NULL;
      return EFI_SUCCESS;
    }
  }
  return EFI_INVALID_PARAMETER;
}

STATIC EFI_SIMPLE_TEXT_INPUT_PROTOCOL mSimpleTextIn = {
  KeypadReset,
  KeypadReadKeyStroke,
  NULL
};

STATIC EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL mSimpleTextInEx = {
  KeypadResetEx,
  KeypadReadKeyStrokeEx,
  NULL,
  KeypadSetState,
  KeypadRegisterKeyNotify,
  KeypadUnregisterKeyNotify
};

EFI_STATUS
EFIAPI
MatisseKeypadDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_HANDLE  ControllerHandle = NULL;
  EFI_STATUS  Status;

  Status = gBS->CreateEvent (
                  EVT_NOTIFY_WAIT,
                  TPL_NOTIFY,
                  KeypadWaitForKeyCallback,
                  NULL,
                  &mSimpleTextIn.WaitForKey
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->CreateEvent (
                  EVT_NOTIFY_WAIT,
                  TPL_NOTIFY,
                  KeypadWaitForKeyCallback,
                  NULL,
                  &mSimpleTextInEx.WaitForKeyEx
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &ControllerHandle,
                  &gEfiDevicePathProtocolGuid,
                  &mKeypadDevicePath,
                  &gEfiSimpleTextInProtocolGuid,
                  &mSimpleTextIn,
                  &gEfiSimpleTextInputExProtocolGuid,
                  &mSimpleTextInEx,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "MatisseKeypadDxe: InstallMultipleProtocolInterfaces failed (%r)\n", Status));
    return Status;
  }

  /* 启动轮询前先采样开机初始键态，防止从 Fastboot/重启遗留按下状态触发误按 */
  {
    UINT16   KpdRaw  = 0xFFFFU;
    UINT8    PmicRaw = 0xFFU;
    UINT8    Swcid   = 0x00U;
    BOOLEAN  SwcidOk = FALSE;

    SwcidOk = MatisseSpmiReadByte (MT6363_SPMI_SID, MT6363_REG_SWCID, &Swcid);
    SampleRawKeys (&mPrevVolDown, &mPrevVolUp, &mPrevPower, &KpdRaw, &PmicRaw);
    DEBUG ((DEBUG_INFO, "MatisseKeypadDxe: Init SWCID=0x%02x(ok=%u) STA=0x%08x KPD=0x%04x TOP=0x%02x (Vdn=%u Vup=%u Pwr=%u)\n",
            Swcid, SwcidOk ? 1U : 0U, mLastSpmiSta, KpdRaw, PmicRaw,
            mPrevVolDown ? 1U : 0U, mPrevVolUp ? 1U : 0U, mPrevPower ? 1U : 0U));
  }

  Status = gBS->CreateEvent (
                  EVT_TIMER | EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  KeypadPollCallback,
                  NULL,
                  &mPollEvent
                  );
  if (!EFI_ERROR (Status)) {
    /* 20ms 轮询一次 KPD 与 SPMI 按键 */
    gBS->SetTimer (mPollEvent, TimerPeriodic, 200000ULL);
  }

  gBS->CreateEventEx (
         EVT_NOTIFY_SIGNAL,
         TPL_NOTIFY,
         KeypadExitBootServices,
         NULL,
         &gEfiEventExitBootServicesGuid,
         &mExitBsEvent
         );

  DEBUG ((DEBUG_INFO, "MatisseKeypadDxe: ConIn ready on %p (KPD+SPMI)\n", ControllerHandle));
  return EFI_SUCCESS;
}
