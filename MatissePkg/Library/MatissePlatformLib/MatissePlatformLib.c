// SPDX-License-Identifier: BSD-2-Clause-Patent
/** @file
  Redmi K50 Pro (matisse / MT6983) 平台早期初始化与 8 核拓扑描述
**/

#include <Library/ArmLib.h>
#include <Library/ArmPlatformLib.h>
#include <Library/IoLib.h>
#include <Library/PcdLib.h>
#include <Ppi/ArmMpCoreInfo.h>

STATIC ARM_CORE_INFO mMatisseMpCoreInfoTable[] = {
  { 0x000, 0x0 }, /* Cluster 0, Core 0: Cortex-A510 */
  { 0x100, 0x0 }, /* Cluster 0, Core 1: Cortex-A510 */
  { 0x200, 0x0 }, /* Cluster 0, Core 2: Cortex-A510 */
  { 0x300, 0x0 }, /* Cluster 0, Core 3: Cortex-A510 */
  { 0x400, 0x0 }, /* Cluster 0, Core 4: Cortex-A710 */
  { 0x500, 0x0 }, /* Cluster 0, Core 5: Cortex-A710 */
  { 0x600, 0x0 }, /* Cluster 0, Core 6: Cortex-A710 */
  { 0x700, 0x0 }, /* Cluster 0, Core 7: Cortex-X2   */
};

EFI_BOOT_MODE
ArmPlatformGetBootMode (
  VOID
  )
{
  return BOOT_WITH_FULL_CONFIGURATION;
}

RETURN_STATUS
ArmPlatformInitialize (
  IN  UINTN  MpId
  )
{
  /* 二次确保 TOPRGU 看门狗处于关闭状态，避免长周期调试触发复位 */
  MmioWrite32 ((UINTN)FixedPcdGet64 (PcdMatisseToprguBase), 0x22000000U);
  return RETURN_SUCCESS;
}

STATIC
EFI_STATUS
PrePeiCoreGetMpCoreInfo (
  OUT UINTN          *CoreCount,
  OUT ARM_CORE_INFO  **ArmCoreTable
  )
{
  *CoreCount    = ARRAY_SIZE (mMatisseMpCoreInfoTable);
  *ArmCoreTable = mMatisseMpCoreInfoTable;
  return EFI_SUCCESS;
}

STATIC ARM_MP_CORE_INFO_PPI  mMpCoreInfoPpi = { PrePeiCoreGetMpCoreInfo };

STATIC EFI_PEI_PPI_DESCRIPTOR  mPlatformPpiTable[] = {
  {
    EFI_PEI_PPI_DESCRIPTOR_PPI | EFI_PEI_PPI_DESCRIPTOR_TERMINATE_LIST,
    &gArmMpCoreInfoPpiGuid,
    &mMpCoreInfoPpi
  }
};

VOID
ArmPlatformGetPlatformPpiList (
  OUT UINTN                   *PpiListSize,
  OUT EFI_PEI_PPI_DESCRIPTOR  **PpiList
  )
{
  *PpiListSize = sizeof (mPlatformPpiTable);
  *PpiList     = mPlatformPpiTable;
}
