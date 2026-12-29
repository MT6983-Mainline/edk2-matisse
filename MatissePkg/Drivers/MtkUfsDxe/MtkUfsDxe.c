// SPDX-License-Identifier: BSD-2-Clause-Patent
/** @file
  Redmi K50 Pro (matisse / MT6983) UFS 主控驱动 (112B0000.ufshci)
  暴露独立 DevicePath + EDKII_UFS_HOST_CONTROLLER_PROTOCOL + EDKII_UFS_HC_PLATFORM_PROTOCOL (v3)
  并提供 Non-Cacheable CommonBuffer 以适配非 dma-coherent 硬件平台
**/

#include <Uefi.h>
#include <Guid/EventGroup.h>

#include <IndustryStandard/Ufs.h>
#include <IndustryStandard/UfsHci.h>

#include <Library/ArmSmcLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>

#include <Protocol/Cpu.h>
#include <Protocol/DevicePath.h>
#include <Protocol/UfsHostController.h>
#include <Protocol/UfsHostControllerPlatform.h>

#define MTK_UFS_HC_PRIVATE_SIGNATURE  SIGNATURE_32 ('M', 'T', 'K', 'U')

/* UFSHCI 标准及 MediaTek 私有寄存器偏移 */
#define MTK_UFS_HC_AHIT_OFF           0x0018U
#define MTK_UFS_HC_IS_OFF             0x0020U
#define MTK_UFS_HC_IE_OFF             0x0024U
#define MTK_UFS_HC_HCS_OFF            0x0030U
#define MTK_UFS_HC_ENABLE_OFF         0x0034U
#define MTK_UFS_HC_UECPA_OFF          0x0038U

/* MTK SiP UFS SMC 命令 (对齐 linux ufs-mediatek-sip.h) */
#define MTK_SIP_UFS_CONTROL           0xC2000276ULL
#define UFS_MTK_SIP_DEVICE_RESET      BIT1
#define MTK_UFS_HC_UTRLRSR_OFF        0x0060U
#define MTK_UFS_HC_UTMRLRSR_OFF       0x0080U
#define MTK_REG_UFS_XOUFS_CTRL        0x0140U
#define MTK_XOUFS_CTRL_CLK_CG         BIT7
#define MTK_REG_UFS_REFCLK_CTRL       0x0144U
#define MTK_REFCLK_REQ                BIT0
#define MTK_REFCLK_ACK                BIT1

/* MediaTek ufs_ao_cfg / ufs_pdn_cfg 复位控制寄存器偏移 */
#define MTK_UFS_RST_SET_OFF           0x0044U
#define MTK_UFS_RST_CLR_OFF           0x0048U

/* UniPro MIB 属性 ID (高位 16bit 为 AttrId) */
#define MTK_UIC_PA_AVAILTXDATALANES   0x15200000U
#define MTK_UIC_PA_AVAILRXDATALANES   0x15400000U
#define MTK_UIC_PA_LOCAL_TX_LCC_EN    0x155E0000U
#define MTK_UIC_PA_ACTIVETXDATALANES  0x15600000U
#define MTK_UIC_PA_TXGEAR             0x15680000U
#define MTK_UIC_PA_TXTERMINATION      0x15690000U
#define MTK_UIC_PA_HSSERIES           0x156A0000U
#define MTK_UIC_PA_PWRMODE            0x15710000U
#define MTK_UIC_PA_ACTIVERXDATALANES  0x15800000U
#define MTK_UIC_PA_RXGEAR             0x15830000U
#define MTK_UIC_PA_RXTERMINATION      0x15840000U
#define MTK_UIC_PA_MAXRXHSGEAR        0x15870000U
#define MTK_UIC_PA_PWRMODEUSERDATA0   0x15B00000U
#define MTK_UIC_PA_PWRMODEUSERDATA1   0x15B10000U
#define MTK_UIC_PA_PWRMODEUSERDATA2   0x15B20000U
#define MTK_UIC_PA_PWRMODEUSERDATA3   0x15B30000U
#define MTK_UIC_PA_PWRMODEUSERDATA4   0x15B40000U
#define MTK_UIC_PA_PWRMODEUSERDATA5   0x15B50000U
#define MTK_UIC_PA_TXHSADAPTTYPE      0x15D40000U
#define MTK_UIC_DME_LOCAL_FC0         0xD0410000U
#define MTK_UIC_DME_LOCAL_TC0         0xD0420000U
#define MTK_UIC_DME_LOCAL_AFC0        0xD0430000U
#define MTK_UIC_VS_SAVEPOWERCONTROL   0xD0A60000U
#define MTK_UIC_VS_UNIPRO_PDN         0xD0A80000U

#define MTK_UFS_IS_UPMS               BIT4
#define MTK_UFS_HCS_UPMCRS_SHIFT      8U
#define MTK_UFS_HCS_UPMCRS_MASK       0x7U
#define MTK_UFS_PWR_LOCAL             1U

typedef struct {
  VENDOR_DEVICE_PATH  VendorNode;
  EFI_DEVICE_PATH     EndNode;
} MTK_UFS_DEVICE_PATH;

/* {6F8D2E10-4A9B-48C3-9E11-698355465301} */
STATIC MTK_UFS_DEVICE_PATH mMtkUfsDevicePath = {
  {
    {
      HARDWARE_DEVICE_PATH,
      HW_VENDOR_DP,
      {
        (UINT8)(sizeof (VENDOR_DEVICE_PATH)),
        (UINT8)((sizeof (VENDOR_DEVICE_PATH)) >> 8),
      }
    },
    { 0x6f8d2e10, 0x4a9b, 0x48c3, { 0x9e, 0x11, 0x69, 0x83, 0x55, 0x46, 0x53, 0x01 } }
  },
  {
    END_DEVICE_PATH_TYPE,
    END_ENTIRE_DEVICE_PATH_SUBTYPE,
    { sizeof (EFI_DEVICE_PATH_PROTOCOL), 0 }
  }
};

typedef struct {
  UINT32                              Signature;
  EDKII_UFS_HOST_CONTROLLER_PROTOCOL  UfsHcProtocol;
  UINTN                               UfsHcBase;
} MTK_UFS_HC_PRIVATE_DATA;

#define MTK_UFS_HC_PRIVATE_DATA_FROM_THIS(a) \
  CR (a, MTK_UFS_HC_PRIVATE_DATA, UfsHcProtocol, MTK_UFS_HC_PRIVATE_SIGNATURE)

typedef struct {
  VOID                                *HostAddress;
  UINTN                               NumberOfBytes;
  EDKII_UFS_HOST_CONTROLLER_OPERATION Operation;
} MTK_UFS_MAPPING;

STATIC EFI_CPU_ARCH_PROTOCOL            *mCpu = NULL;
STATIC EDKII_UFS_HC_PLATFORM_PROTOCOL   mMtkUfsHcPlatform;
STATIC VOID                             *mLastCommonBuf  = NULL;
STATIC UINTN                            mLastCommonBytes = 0;

#define MTK_HPB_DESC_MIN_BYTES  (sizeof (UTP_QUERY_REQ_UPIU) + sizeof (UTP_QUERY_RESP_UPIU) + sizeof (UFS_UNIT_DESC))

/* 零上游修改兼容 UFS 3.1 HPB LU (bLUEnable=0x02 -> 0x01) */
STATIC
VOID
MtkUfsNormalizeHpbUnitDesc (
  IN VOID   *CmdDesc,
  IN UINTN  Bytes
  )
{
  UTP_QUERY_REQ_UPIU   *Req;
  UTP_QUERY_RESP_UPIU  *Resp;
  UFS_UNIT_DESC        *UnitDesc;

  if (CmdDesc == NULL || Bytes < MTK_HPB_DESC_MIN_BYTES) {
    return;
  }

  Req      = (UTP_QUERY_REQ_UPIU *)CmdDesc;
  Resp     = (UTP_QUERY_RESP_UPIU *)((UINT8 *)CmdDesc + sizeof (UTP_QUERY_REQ_UPIU));
  UnitDesc = (UFS_UNIT_DESC *)(Resp + 1);

  if (Req->TransCode == 0x16U &&
      Req->Tsf.Opcode == UtpQueryFuncOpcodeRdDesc &&
      Req->Tsf.DescId == UfsUnitDesc &&
      Resp->TransCode == 0x36U &&
      Resp->QueryResp == UfsUtpQueryResponseSuccess &&
      UnitDesc->DescType == UfsUnitDesc &&
      UnitDesc->LunEn == 0x02U)
  {
    UnitDesc->LunEn = 0x01U;
    MemoryFence ();
    DEBUG ((DEBUG_INFO, "MtkUfsDxe: Normalized HPB LUN %u bLUEnable 0x02->0x01\n", UnitDesc->UnitIdx));
  }
}

STATIC
VOID
MtkUfsEnsureClkCgEarly (
  IN UINTN  UfsHcBase
  )
{
  UINT32  Val;

  Val = MmioRead32 (UfsHcBase + MTK_REG_UFS_XOUFS_CTRL);
  if ((Val & MTK_XOUFS_CTRL_CLK_CG) == 0) {
    MmioWrite32 (UfsHcBase + MTK_REG_UFS_XOUFS_CTRL, Val | MTK_XOUFS_CTRL_CLK_CG);
    MemoryFence ();
  }
}

STATIC
VOID
MtkUfsEnsureRefClk (
  IN UINTN  UfsHcBase
  )
{
  UINT32  Val = 0;

  MmioWrite32 (UfsHcBase + MTK_REG_UFS_REFCLK_CTRL, MTK_REFCLK_REQ);
  MemoryFence ();

  for (UINTN Step = 0; Step < 60U; Step++) {
    Val = MmioRead32 (UfsHcBase + MTK_REG_UFS_REFCLK_CTRL);
    if ((Val & MTK_REFCLK_ACK) != 0) {
      return;
    }
    MicroSecondDelay (50);
  }

  DEBUG ((DEBUG_WARN, "MtkUfsDxe: REFCLK ACK timeout (0x%08x)\n", Val));
}

/* 按 runtime_fdt.dts 定义执行 UFS unipro / crypto / hci 硬件复位序列 */
STATIC
UINTN
MtkUfsDeviceResetSmc (
  IN UINTN  High
  )
{
  ARM_SMC_ARGS  Args;

  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = MTK_SIP_UFS_CONTROL;
  Args.Arg1 = UFS_MTK_SIP_DEVICE_RESET;
  Args.Arg2 = High;
  ArmCallSmc (&Args);
  return Args.Arg0;
}

STATIC
VOID
MtkUfsTriggerHardwareReset (
  VOID
  )
{
  UINTN  AoCfgBase  = (UINTN)FixedPcdGet64 (PcdMatisseUfsAoCfgBase);
  UINTN  PdnCfgBase = (UINTN)FixedPcdGet64 (PcdMatisseUfsPdnCfgBase);

  if (AoCfgBase != 0) {
    MmioWrite32 (AoCfgBase + MTK_UFS_RST_SET_OFF, BIT1);
  }
  if (PdnCfgBase != 0) {
    MmioWrite32 (PdnCfgBase + MTK_UFS_RST_SET_OFF, BIT0 | BIT1);
  }
  MemoryFence ();
  MicroSecondDelay (100);

  if (AoCfgBase != 0) {
    MmioWrite32 (AoCfgBase + MTK_UFS_RST_CLR_OFF, BIT1);
  }
  if (PdnCfgBase != 0) {
    MmioWrite32 (PdnCfgBase + MTK_UFS_RST_CLR_OFF, BIT0 | BIT1);
  }
  MemoryFence ();
  MicroSecondDelay (100);
}

EFI_STATUS
EFIAPI
MtkUfsGetMmioBar (
  IN  EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This,
  OUT UINTN                               *MmioBar
  )
{
  MTK_UFS_HC_PRIVATE_DATA  *Private;

  if (This == NULL || MmioBar == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Private  = MTK_UFS_HC_PRIVATE_DATA_FROM_THIS (This);
  *MmioBar = Private->UfsHcBase;
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
MtkUfsAllocateBuffer (
  IN  EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This,
  IN  EFI_ALLOCATE_TYPE                   Type,
  IN  EFI_MEMORY_TYPE                     MemoryType,
  IN  UINTN                               Pages,
  OUT VOID                                **HostAddress,
  IN  UINT64                              Attributes
  )
{
  EFI_STATUS            Status;
  EFI_PHYSICAL_ADDRESS  PhysAddr;
  UINTN                 Size;

  if (This == NULL || HostAddress == NULL || Pages == 0) {
    return EFI_INVALID_PARAMETER;
  }

  /* 优先分配在 4 GiB 物理空间以内，随后转为 Non-Cacheable 以保障 UTP 环硬一致性 */
  if (Type == AllocateAnyPages) {
    PhysAddr = 0xFFFFFFFFULL;
    Status   = gBS->AllocatePages (AllocateMaxAddress, MemoryType, Pages, &PhysAddr);
    if (EFI_ERROR (Status)) {
      Status = gBS->AllocatePages (AllocateAnyPages, MemoryType, Pages, &PhysAddr);
    }
  } else {
    PhysAddr = (EFI_PHYSICAL_ADDRESS)(UINTN)(*HostAddress);
    Status   = gBS->AllocatePages (Type, MemoryType, Pages, &PhysAddr);
  }

  if (EFI_ERROR (Status)) {
    return Status;
  }

  Size         = EFI_PAGES_TO_SIZE (Pages);
  *HostAddress = (VOID *)(UINTN)PhysAddr;

  WriteBackInvalidateDataCacheRange (*HostAddress, Size);
  if (mCpu != NULL) {
    Status = mCpu->SetMemoryAttributes (mCpu, PhysAddr, Size, EFI_MEMORY_WC);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_WARN, "MtkUfsDxe: SetMemoryAttributes(WC) 0x%lx failed (%r)\n", PhysAddr, Status));
    }
  }
  MemoryFence ();

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
MtkUfsFreeBuffer (
  IN EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This,
  IN UINTN                               Pages,
  IN VOID                                *HostAddress
  )
{
  UINTN  Size;

  if (This == NULL || HostAddress == NULL || Pages == 0) {
    return EFI_INVALID_PARAMETER;
  }

  Size = EFI_PAGES_TO_SIZE (Pages);
  if (mCpu != NULL) {
    mCpu->SetMemoryAttributes (mCpu, (EFI_PHYSICAL_ADDRESS)(UINTN)HostAddress, Size, EFI_MEMORY_WB);
  }

  return gBS->FreePages ((EFI_PHYSICAL_ADDRESS)(UINTN)HostAddress, Pages);
}

EFI_STATUS
EFIAPI
MtkUfsMap (
  IN     EDKII_UFS_HOST_CONTROLLER_PROTOCOL   *This,
  IN     EDKII_UFS_HOST_CONTROLLER_OPERATION  Operation,
  IN     VOID                                 *HostAddress,
  IN OUT UINTN                                *NumberOfBytes,
  OUT    EFI_PHYSICAL_ADDRESS                 *DeviceAddress,
  OUT    VOID                                 **Mapping
  )
{
  MTK_UFS_MAPPING  *MapInfo;

  if (This == NULL || HostAddress == NULL || NumberOfBytes == NULL ||
      DeviceAddress == NULL || Mapping == NULL)
  {
    return EFI_INVALID_PARAMETER;
  }

  switch (Operation) {
    case EdkiiUfsHcOperationBusMasterRead:
      WriteBackDataCacheRange (HostAddress, *NumberOfBytes);
      break;
    case EdkiiUfsHcOperationBusMasterWrite:
    case EdkiiUfsHcOperationBusMasterCommonBuffer:
      /* 使用 WriteBackInvalidate 避免非 Cache Line 对齐的缓冲区被裸 Invalidate 破坏 */
      WriteBackInvalidateDataCacheRange (HostAddress, *NumberOfBytes);
      if (*NumberOfBytes >= MTK_HPB_DESC_MIN_BYTES) {
        mLastCommonBuf   = HostAddress;
        mLastCommonBytes = *NumberOfBytes;
      }
      break;
    default:
      return EFI_INVALID_PARAMETER;
  }
  MemoryFence ();

  MapInfo = AllocatePool (sizeof (MTK_UFS_MAPPING));
  if (MapInfo == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  MapInfo->HostAddress   = HostAddress;
  MapInfo->NumberOfBytes = *NumberOfBytes;
  MapInfo->Operation     = Operation;

  *DeviceAddress = (EFI_PHYSICAL_ADDRESS)(UINTN)HostAddress;
  *Mapping       = MapInfo;
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
MtkUfsUnmap (
  IN EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This,
  IN VOID                                *Mapping
  )
{
  MTK_UFS_MAPPING  *MapInfo;

  if (This == NULL || Mapping == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  MapInfo = (MTK_UFS_MAPPING *)Mapping;
  if (MapInfo->HostAddress == mLastCommonBuf) {
    mLastCommonBuf   = NULL;
    mLastCommonBytes = 0;
  }
  if (MapInfo->Operation == EdkiiUfsHcOperationBusMasterWrite) {
    WriteBackInvalidateDataCacheRange (MapInfo->HostAddress, MapInfo->NumberOfBytes);
    MemoryFence ();
  }

  FreePool (MapInfo);
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
MtkUfsFlush (
  IN EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This
  )
{
  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  MemoryFence ();
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
MtkUfsMmioRead (
  IN     EDKII_UFS_HOST_CONTROLLER_PROTOCOL        *This,
  IN     EDKII_UFS_HOST_CONTROLLER_PROTOCOL_WIDTH  Width,
  IN     UINT64                                    Offset,
  IN     UINTN                                     Count,
  IN OUT VOID                                      *Buffer
  )
{
  MTK_UFS_HC_PRIVATE_DATA  *Private;
  UINTN                    Address;
  UINTN                    Index;

  if (This == NULL || Buffer == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Private = MTK_UFS_HC_PRIVATE_DATA_FROM_THIS (This);
  Address = Private->UfsHcBase + (UINTN)Offset;

  switch (Width) {
    case EfiUfsHcWidthUint8:
      for (Index = 0; Index < Count; Index++) {
        ((UINT8 *)Buffer)[Index] = MmioRead8 (Address + Index);
      }
      break;
    case EfiUfsHcWidthUint16:
      for (Index = 0; Index < Count; Index++) {
        ((UINT16 *)Buffer)[Index] = MmioRead16 (Address + Index * sizeof (UINT16));
      }
      break;
    case EfiUfsHcWidthUint32:
      for (Index = 0; Index < Count; Index++) {
        ((UINT32 *)Buffer)[Index] = MmioRead32 (Address + Index * sizeof (UINT32));
      }
      if (Offset == UFS_HC_UTRLDBR_OFFSET && Count > 0 && (*(UINT32 *)Buffer) == 0 && mLastCommonBuf != NULL) {
        MtkUfsNormalizeHpbUnitDesc (mLastCommonBuf, mLastCommonBytes);
      }
      break;
    case EfiUfsHcWidthUint64:
      for (Index = 0; Index < Count; Index++) {
        ((UINT64 *)Buffer)[Index] = MmioRead64 (Address + Index * sizeof (UINT64));
      }
      break;
    default:
      return EFI_INVALID_PARAMETER;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
MtkUfsMmioWrite (
  IN     EDKII_UFS_HOST_CONTROLLER_PROTOCOL        *This,
  IN     EDKII_UFS_HOST_CONTROLLER_PROTOCOL_WIDTH  Width,
  IN     UINT64                                    Offset,
  IN     UINTN                                     Count,
  IN OUT VOID                                      *Buffer
  )
{
  MTK_UFS_HC_PRIVATE_DATA  *Private;
  UINTN                    Address;
  UINTN                    Index;

  if (This == NULL || Buffer == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Private = MTK_UFS_HC_PRIVATE_DATA_FROM_THIS (This);

  if (Offset == MTK_UFS_HC_ENABLE_OFF &&
      Width == EfiUfsHcWidthUint32 &&
      Count > 0 &&
      ((*(UINT32 *)Buffer) & BIT0) != 0)
  {
    MtkUfsEnsureClkCgEarly (Private->UfsHcBase);
  }

  Address = Private->UfsHcBase + (UINTN)Offset;

  switch (Width) {
    case EfiUfsHcWidthUint8:
      for (Index = 0; Index < Count; Index++) {
        MmioWrite8 (Address + Index, ((UINT8 *)Buffer)[Index]);
      }
      break;
    case EfiUfsHcWidthUint16:
      for (Index = 0; Index < Count; Index++) {
        MmioWrite16 (Address + Index * sizeof (UINT16), ((UINT16 *)Buffer)[Index]);
      }
      break;
    case EfiUfsHcWidthUint32:
      for (Index = 0; Index < Count; Index++) {
        MmioWrite32 (Address + Index * sizeof (UINT32), ((UINT32 *)Buffer)[Index]);
      }
      break;
    case EfiUfsHcWidthUint64:
      for (Index = 0; Index < Count; Index++) {
        MmioWrite64 (Address + Index * sizeof (UINT64), ((UINT64 *)Buffer)[Index]);
      }
      break;
    default:
      return EFI_INVALID_PARAMETER;
  }

  return EFI_SUCCESS;
}

STATIC MTK_UFS_HC_PRIVATE_DATA mMtkUfsHcPrivate = {
  MTK_UFS_HC_PRIVATE_SIGNATURE,
  {
    MtkUfsGetMmioBar,
    MtkUfsAllocateBuffer,
    MtkUfsFreeBuffer,
    MtkUfsMap,
    MtkUfsUnmap,
    MtkUfsFlush,
    MtkUfsMmioRead,
    MtkUfsMmioWrite
  },
  0
};

STATIC
EFI_STATUS
MtkUfsDmeSet (
  IN EDKII_UFS_HC_DRIVER_INTERFACE  *DriverIf,
  IN UINT32                         AttrId,
  IN UINT32                         Val
  )
{
  EDKII_UIC_COMMAND  Cmd;

  ZeroMem (&Cmd, sizeof (Cmd));
  Cmd.Opcode = UfsUicDmeSet;
  Cmd.Arg1   = AttrId;
  Cmd.Arg3   = Val;
  return DriverIf->UfsExecUicCommand (DriverIf, &Cmd);
}

STATIC
EFI_STATUS
MtkUfsDmeGet (
  IN  EDKII_UFS_HC_DRIVER_INTERFACE  *DriverIf,
  IN  UINT32                         AttrId,
  OUT UINT32                         *Val
  )
{
  EDKII_UIC_COMMAND  Cmd;
  EFI_STATUS         Status;

  ZeroMem (&Cmd, sizeof (Cmd));
  Cmd.Opcode = UfsUicDmeGet;
  Cmd.Arg1   = AttrId;
  Status     = DriverIf->UfsExecUicCommand (DriverIf, &Cmd);
  if (!EFI_ERROR (Status)) {
    *Val = Cmd.Arg3;
  }
  return Status;
}

STATIC
EFI_STATUS
MtkUfsTrySwitchHsGear (
  IN UINTN                          Base,
  IN EDKII_UFS_HC_DRIVER_INTERFACE  *DriverIf,
  IN UINT32                         TargetGear,
  IN UINT32                         Lanes
  )
{
  STATIC CONST struct {
    UINT32  AttrId;
    UINT32  Val;
  } mTimeoutCfg[] = {
    { MTK_UIC_PA_PWRMODEUSERDATA0, 8191U },
    { MTK_UIC_PA_PWRMODEUSERDATA1, 65535U },
    { MTK_UIC_PA_PWRMODEUSERDATA2, 32767U },
    { MTK_UIC_PA_PWRMODEUSERDATA3, 8191U },
    { MTK_UIC_PA_PWRMODEUSERDATA4, 65535U },
    { MTK_UIC_PA_PWRMODEUSERDATA5, 32767U },
    { MTK_UIC_DME_LOCAL_FC0,       8191U },
    { MTK_UIC_DME_LOCAL_TC0,       65535U },
    { MTK_UIC_DME_LOCAL_AFC0,      32767U }
  };
  EFI_STATUS  Status;

  Status = MtkUfsDmeSet (DriverIf, MTK_UIC_PA_TXTERMINATION, 1U);
  if (EFI_ERROR (Status)) return Status;
  Status = MtkUfsDmeSet (DriverIf, MTK_UIC_PA_RXTERMINATION, 1U);
  if (EFI_ERROR (Status)) return Status;
  Status = MtkUfsDmeSet (DriverIf, MTK_UIC_PA_TXGEAR, TargetGear);
  if (EFI_ERROR (Status)) return Status;
  Status = MtkUfsDmeSet (DriverIf, MTK_UIC_PA_RXGEAR, TargetGear);
  if (EFI_ERROR (Status)) return Status;
  Status = MtkUfsDmeSet (DriverIf, MTK_UIC_PA_ACTIVETXDATALANES, Lanes);
  if (EFI_ERROR (Status)) return Status;
  Status = MtkUfsDmeSet (DriverIf, MTK_UIC_PA_ACTIVERXDATALANES, Lanes);
  if (EFI_ERROR (Status)) return Status;
  Status = MtkUfsDmeSet (DriverIf, MTK_UIC_PA_HSSERIES, 2U);
  if (EFI_ERROR (Status)) return Status;
  Status = MtkUfsDmeSet (DriverIf, MTK_UIC_PA_TXHSADAPTTYPE, 3U);
  if (EFI_ERROR (Status)) return Status;

  for (UINTN i = 0; i < (sizeof (mTimeoutCfg) / sizeof (mTimeoutCfg[0])); i++) {
    Status = MtkUfsDmeSet (DriverIf, mTimeoutCfg[i].AttrId, mTimeoutCfg[i].Val);
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  MmioWrite32 (Base + MTK_UFS_HC_IS_OFF, MTK_UFS_IS_UPMS);
  MemoryFence ();

  /* PA_PWRMODE = FAST_MODE (1) << 4 | FAST_MODE (1) = 0x11 */
  Status = MtkUfsDmeSet (DriverIf, MTK_UIC_PA_PWRMODE, 0x11U);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  for (UINTN Poll = 0; Poll < 1000U; Poll++) {
    UINT32  IsVal = MmioRead32 (Base + MTK_UFS_HC_IS_OFF);
    if ((IsVal & MTK_UFS_IS_UPMS) != 0) {
      UINT32  Hcs    = MmioRead32 (Base + MTK_UFS_HC_HCS_OFF);
      UINT32  Upmcrs = (Hcs >> MTK_UFS_HCS_UPMCRS_SHIFT) & MTK_UFS_HCS_UPMCRS_MASK;

      MmioWrite32 (Base + MTK_UFS_HC_IS_OFF, MTK_UFS_IS_UPMS);
      MemoryFence ();
      return (Upmcrs == MTK_UFS_PWR_LOCAL) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
    }
    MicroSecondDelay (50);
  }

  return EFI_TIMEOUT;
}

STATIC
EFI_STATUS
EFIAPI
MtkUfsHcPlatformCallback (
  IN     EFI_HANDLE                            ControllerHandle,
  IN     EDKII_UFS_HC_PLATFORM_CALLBACK_PHASE  CallbackPhase,
  IN OUT VOID                                  *CallbackData
  )
{
  UINTN  Base = mMtkUfsHcPrivate.UfsHcBase;

  if (Base == 0) {
    return EFI_DEVICE_ERROR;
  }

  if (CallbackPhase == EdkiiUfsHcPreHce) {
    UINT32  IsVal;
    UINTN   Ret0 = 0;
    UINTN   Ret1 = 0;

    if (!mMtkUfsHcPlatform.SkipHceReenable) {
      /* 严格对齐 linux ufs_mtk_device_reset(): 拉低 RST_N -> 停 HBA + 复位主控 -> 释放 RST_N + 15ms */
      Ret0 = MtkUfsDeviceResetSmc (0);
      MmioWrite32 (Base + MTK_UFS_HC_UTRLRSR_OFF, 0);
      MmioWrite32 (Base + MTK_UFS_HC_UTMRLRSR_OFF, 0);
      MmioWrite32 (Base + MTK_UFS_HC_ENABLE_OFF, 0);
      MemoryFence ();

      MtkUfsTriggerHardwareReset ();

      Ret1 = MtkUfsDeviceResetSmc (1);
      MicroSecondDelay (15000);
    } else {
      MmioWrite32 (Base + MTK_UFS_HC_UTRLRSR_OFF, 0);
      MmioWrite32 (Base + MTK_UFS_HC_UTMRLRSR_OFF, 0);
    }

    MtkUfsEnsureRefClk (Base);
    MmioWrite32 (Base + MTK_UFS_HC_AHIT_OFF, 0);
    MtkUfsEnsureClkCgEarly (Base);

    IsVal = MmioRead32 (Base + MTK_UFS_HC_IS_OFF);
    if (IsVal != 0) {
      MmioWrite32 (Base + MTK_UFS_HC_IS_OFF, IsVal);
    }
    MemoryFence ();
    DEBUG ((DEBUG_INFO, "MtkUfsDxe: PreHce DevRst SMC(0)=0x%lx SMC(1)=0x%lx REF=0x%x\n",
            Ret0, Ret1, MmioRead32 (Base + MTK_REG_UFS_REFCLK_CTRL)));
  } else if (CallbackPhase == EdkiiUfsHcPostHce) {
    /* 对齐 Linux ufs_mtk_hce_enable_notify hba_enable_delay_us = 600 */
    MicroSecondDelay (600);
    MtkUfsEnsureClkCgEarly (Base);
    MemoryFence ();
  } else if (CallbackPhase == EdkiiUfsHcPreLinkStartup) {
    if (!mMtkUfsHcPlatform.SkipLinkStartup && CallbackData != NULL) {
      EDKII_UFS_HC_DRIVER_INTERFACE  *DriverIf = (EDKII_UFS_HC_DRIVER_INTERFACE *)CallbackData;
      EDKII_UIC_COMMAND              Cmd;
      EFI_STATUS                     UicStatus;

      if (DriverIf->UfsExecUicCommand != NULL) {
        /* 严格对齐 linux ufs_mtk_pre_link(): 先退出 UniPro LPM 再关 TX LCC 与 deep stall */
        ZeroMem (&Cmd, sizeof (Cmd));
        Cmd.Opcode = UfsUicDmeSet;
        Cmd.Arg1   = MTK_UIC_VS_UNIPRO_PDN;
        Cmd.Arg3   = 0;
        (VOID)DriverIf->UfsExecUicCommand (DriverIf, &Cmd);

        ZeroMem (&Cmd, sizeof (Cmd));
        Cmd.Opcode = UfsUicDmeSet;
        Cmd.Arg1   = MTK_UIC_PA_LOCAL_TX_LCC_EN;
        Cmd.Arg3   = 0;
        (VOID)DriverIf->UfsExecUicCommand (DriverIf, &Cmd);

        ZeroMem (&Cmd, sizeof (Cmd));
        Cmd.Opcode = UfsUicDmeGet;
        Cmd.Arg1   = MTK_UIC_VS_SAVEPOWERCONTROL;
        UicStatus  = DriverIf->UfsExecUicCommand (DriverIf, &Cmd);
        if (!EFI_ERROR (UicStatus)) {
          UINT32  SavePwr = Cmd.Arg3 & ~BIT6;
          ZeroMem (&Cmd, sizeof (Cmd));
          Cmd.Opcode = UfsUicDmeSet;
          Cmd.Arg1   = MTK_UIC_VS_SAVEPOWERCONTROL;
          Cmd.Arg3   = SavePwr;
          (VOID)DriverIf->UfsExecUicCommand (DriverIf, &Cmd);
        }

        /* 执行最多 3 次带间隔 DME_LINKSTARTUP，成功即置 SkipLinkStartup 复用链路 */
        for (UINTN Try = 0; Try < 3U; Try++) {
          UINT32  IsVal = MmioRead32 (Base + MTK_UFS_HC_IS_OFF);
          UINT32  Hcs;
          UINT32  Uecpa;

          if (IsVal != 0) {
            MmioWrite32 (Base + MTK_UFS_HC_IS_OFF, IsVal);
          }

          ZeroMem (&Cmd, sizeof (Cmd));
          Cmd.Opcode = UfsUicDmeLinkStartup;
          UicStatus  = DriverIf->UfsExecUicCommand (DriverIf, &Cmd);
          Hcs        = MmioRead32 (Base + MTK_UFS_HC_HCS_OFF);
          Uecpa      = MmioRead32 (Base + MTK_UFS_HC_UECPA_OFF);

          DEBUG ((DEBUG_INFO, "MtkUfsDxe: LinkTry[%u] %r Arg2=0x%x HCS=0x%x UECPA=0x%x\n",
                  (UINT32)Try, UicStatus, Cmd.Arg2, Hcs, Uecpa));

          if (!EFI_ERROR (UicStatus) && (Hcs & UFS_HC_HCS_DP) != 0) {
            mMtkUfsHcPlatform.SkipLinkStartup = TRUE;
            break;
          }
          MicroSecondDelay (5000);
        }
      }
    }
  } else if (CallbackPhase == EdkiiUfsHcPostLinkStartup && CallbackData != NULL) {
    EDKII_UFS_HC_DRIVER_INTERFACE  *DriverIf = (EDKII_UFS_HC_DRIVER_INTERFACE *)CallbackData;
    if (DriverIf->UfsExecUicCommand != NULL) {
      UINT32      TxLanes    = 1U;
      UINT32      RxLanes    = 1U;
      UINT32      MaxRxGear  = 1U;
      UINT32      Lanes;
      UINT32      TargetGear;
      EFI_STATUS  PwrStatus;

      (VOID)MtkUfsDmeGet (DriverIf, MTK_UIC_PA_AVAILTXDATALANES, &TxLanes);
      (VOID)MtkUfsDmeGet (DriverIf, MTK_UIC_PA_AVAILRXDATALANES, &RxLanes);
      (VOID)MtkUfsDmeGet (DriverIf, MTK_UIC_PA_MAXRXHSGEAR, &MaxRxGear);

      Lanes = (TxLanes < RxLanes) ? TxLanes : RxLanes;
      if (Lanes == 0) Lanes = 1U;
      if (Lanes > 2U) Lanes = 2U;

      TargetGear = MaxRxGear;
      if (TargetGear == 0) TargetGear = 1U;
      if (TargetGear > 3U) TargetGear = 3U;

      PwrStatus = MtkUfsTrySwitchHsGear (Base, DriverIf, TargetGear, Lanes);
      if (EFI_ERROR (PwrStatus) && TargetGear > 1U) {
        TargetGear = 1U;
        PwrStatus  = MtkUfsTrySwitchHsGear (Base, DriverIf, TargetGear, Lanes);
      }

      if (!EFI_ERROR (PwrStatus)) {
        DEBUG ((DEBUG_WARN, "MtkUfsDxe: Switched link to HS-G%u x%u Rate-B\n", TargetGear, Lanes));
      } else {
        DEBUG ((DEBUG_WARN, "MtkUfsDxe: HS switch failed (%r, MaxG=%u Lanes=%u), staying PWM-G1\n",
                PwrStatus, MaxRxGear, Lanes));
      }
    }
  }

  return EFI_SUCCESS;
}

STATIC EDKII_UFS_HC_PLATFORM_PROTOCOL mMtkUfsHcPlatform = {
  EDKII_UFS_HC_PLATFORM_PROTOCOL_VERSION,
  NULL,
  MtkUfsHcPlatformCallback,
  EdkiiUfsCardRefClkFreqObsolete,
  FALSE,
  FALSE
};

STATIC
VOID
EFIAPI
MtkUfsExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  UINTN   Base = mMtkUfsHcPrivate.UfsHcBase;
  UINT32  IsVal;

  if (Base == 0) {
    return;
  }

  MmioWrite32 (Base + MTK_UFS_HC_IE_OFF, 0U);
  MemoryFence ();
  MmioWrite32 (Base + MTK_UFS_HC_UTRLRSR_OFF, 0U);
  MmioWrite32 (Base + MTK_UFS_HC_UTMRLRSR_OFF, 0U);
  for (UINTN Poll = 0; Poll < 1000U; Poll++) {
    if (MmioRead32 (Base + MTK_UFS_HC_UTRLRSR_OFF) == 0U &&
        MmioRead32 (Base + MTK_UFS_HC_UTMRLRSR_OFF) == 0U)
    {
      break;
    }
  }
  IsVal = MmioRead32 (Base + MTK_UFS_HC_IS_OFF);
  if (IsVal != 0) {
    MmioWrite32 (Base + MTK_UFS_HC_IS_OFF, IsVal);
  }
  MemoryFence ();
}

EFI_STATUS
EFIAPI
MtkUfsDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_HANDLE  ControllerHandle = NULL;
  EFI_STATUS  Status;
  UINT32      Hce;
  UINT32      Hcs;

  mMtkUfsHcPrivate.UfsHcBase = (UINTN)FixedPcdGet64 (PcdMatisseUfsHcBase);
  if (mMtkUfsHcPrivate.UfsHcBase == 0) {
    DEBUG ((DEBUG_ERROR, "MtkUfsDxe: PcdMatisseUfsHcBase is 0\n"));
    return EFI_DEVICE_ERROR;
  }

  Status = gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&mCpu);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "MtkUfsDxe: CpuArchProtocol missing (%r), DMA remains cached\n", Status));
    mCpu = NULL;
  }

  MtkUfsEnsureClkCgEarly (mMtkUfsHcPrivate.UfsHcBase);

  Hce = MmioRead32 (mMtkUfsHcPrivate.UfsHcBase + MTK_UFS_HC_ENABLE_OFF);
  Hcs = MmioRead32 (mMtkUfsHcPrivate.UfsHcBase + MTK_UFS_HC_HCS_OFF);
  /* 始终执行 MT6983 复位、HCE=0->1 与 LinkStartup，确保 UTRLRDY/UTMRLRDY 置位 */
  mMtkUfsHcPlatform.SkipHceReenable = FALSE;
  mMtkUfsHcPlatform.SkipLinkStartup = FALSE;

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &ControllerHandle,
                  &gEfiDevicePathProtocolGuid,
                  &mMtkUfsDevicePath,
                  &gEdkiiUfsHostControllerProtocolGuid,
                  &mMtkUfsHcPrivate.UfsHcProtocol,
                  &gEdkiiUfsHcPlatformProtocolGuid,
                  &mMtkUfsHcPlatform,
                  NULL
                  );

  if (!EFI_ERROR (Status)) {
    STATIC EFI_EVENT  mUfsExitBsEvent = NULL;
    gBS->CreateEventEx (
           EVT_NOTIFY_SIGNAL,
           TPL_NOTIFY,
           MtkUfsExitBootServices,
           NULL,
           &gEfiEventExitBootServicesGuid,
           &mUfsExitBsEvent
           );
  }

  DEBUG ((
    DEBUG_INFO,
    "MtkUfsDxe: Ctrl=%p @ 0x%lx HCE=0x%x HCS=0x%x Skip=%u XOUFS=0x%x -> %r\n",
    ControllerHandle,
    (UINT64)mMtkUfsHcPrivate.UfsHcBase,
    Hce,
    Hcs,
    mMtkUfsHcPlatform.SkipHceReenable ? 1U : 0U,
    MmioRead32 (mMtkUfsHcPrivate.UfsHcBase + MTK_REG_UFS_XOUFS_CTRL),
    Status
    ));

  return Status;
}
