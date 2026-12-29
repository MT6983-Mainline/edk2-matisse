// SPDX-License-Identifier: BSD-2-Clause-Patent
/** @file
  Redmi K50 Pro (matisse / MT6983) 平台驱动：导出 LK FDT 至 UEFI 配置表并输出硬件诊断摘要
**/

#include <PiDxe.h>
#include <Uefi.h>

#include <Guid/Fdt.h>
#include <Library/ArmLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/FdtLib.h>
#include <Library/MatisseDisplayHw.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/UefiBootServicesTableLib.h>

EFI_STATUS
EFIAPI
MatissePlatformDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  UINT64      FdtPa;
  VOID        *FdtCopy;
  UINTN       FdtSize;
  EFI_STATUS  Status;
  UINTN       CurrentEl;
  UINT64      Midr;
  UINT64      Mmfr0;
  UINT64      CntFrq;
  UINT32      Tgran16;
  UINT64      ActiveFb;

  CurrentEl = ArmReadCurrentEL () >> 2;
  Midr      = ArmReadMidr ();
  __asm__ volatile ("mrs %0, id_aa64mmfr0_el1" : "=r" (Mmfr0));
  CntFrq    = ArmReadCntFrq ();
  Tgran16   = (UINT32)((Mmfr0 >> 20) & 0xFU);
  ActiveFb  = MatisseGetActiveFbBase ();

  FdtPa = *(volatile UINT64 *)(UINTN)FixedPcdGet64 (PcdMatisseLkFdtSlot);

  DEBUG ((
    DEBUG_INFO,
    "MatissePlatformDxe: EL=%u MIDR=0x%lx MMFR0=0x%lx TGran16=%u CNTFRQ=%luHz ActiveFB=0x%lx LK_FDT_X0=0x%lx\n",
    CurrentEl,
    Midr,
    Mmfr0,
    Tgran16,
    CntFrq,
    ActiveFb,
    FdtPa
    ));

  {
    UINTN  Ovl0Base   = (UINTN)FixedPcdGet64 (PcdMatisseDispOvl0Base);
    UINTN  Mutex0Base = (UINTN)FixedPcdGet64 (PcdMatisseDispMutexBase);
    UINTN  Dsi0Base   = (UINTN)FixedPcdGet64 (PcdMatisseDsi0Base);
    DEBUG ((
      DEBUG_INFO,
      "MatisseDispHw: OVL0(EN=0x%x ROI=0x%x CON=0x%x PITCH=0x%x ADDR=0x%x) MUTEX0_MOD=0x%x DSI0_INTSTA=0x%x\n",
      MmioRead32 (Ovl0Base + MATISSE_OVL_EN_OFF),
      MmioRead32 (Ovl0Base + 0x0020U),
      MmioRead32 (Ovl0Base + MATISSE_OVL_CON0_OFF),
      MmioRead32 (Ovl0Base + MATISSE_OVL_PITCH0_OFF),
      MmioRead32 (Ovl0Base + MATISSE_OVL_ADDR0_OFF),
      MmioRead32 (Mutex0Base + MATISSE_MUTEX_MOD0_OFF),
      MmioRead32 (Dsi0Base + MATISSE_DSI_INTSTA_OFF)
      ));
  }

  /* 仅在 mMatisseMemoryTable 已映射物理区间内校验 LK FDT，防止访问未映射区触发 Data Abort */
  BOOLEAN  InLkRegion  = (FdtPa >= 0x40000000ULL && FdtPa <= 0x4807FF00ULL);
  BOOLEAN  InUefiRam   = (FdtPa >= 0x51000000ULL && FdtPa <= 0x62EFFF00ULL);
  if ((InLkRegion || InUefiRam) && ((FdtPa & 3ULL) == 0)) {
    VOID    *RawFdt = (VOID *)(UINTN)FdtPa;
    UINT64  Limit   = InLkRegion ? 0x48080000ULL : 0x62F00000ULL;
    if (FdtCheckHeader (RawFdt) == 0) {
      FdtSize = (UINTN)FdtTotalSize (RawFdt);
      if (FdtSize >= 40U && FdtSize <= SIZE_4MB && (FdtPa + FdtSize) <= Limit) {
        FdtCopy = AllocateRuntimePages (EFI_SIZE_TO_PAGES (FdtSize));
        if (FdtCopy != NULL) {
          CopyMem (FdtCopy, RawFdt, FdtSize);
          Status = gBS->InstallConfigurationTable (&gFdtTableGuid, FdtCopy);
          DEBUG ((
            DEBUG_INFO,
            "MatissePlatformDxe: Installed LK FDT (%u bytes) @ %p -> %r\n",
            (UINT32)FdtSize,
            FdtCopy,
            Status
            ));
        }
      }
    } else {
      DEBUG ((DEBUG_WARN, "MatissePlatformDxe: LK FDT @ 0x%lx failed FdtCheckHeader\n", FdtPa));
    }
  } else {
    DEBUG ((DEBUG_WARN, "MatissePlatformDxe: No valid LK FDT pointer in slot (0x%lx)\n", FdtPa));
  }

  return EFI_SUCCESS;
}
