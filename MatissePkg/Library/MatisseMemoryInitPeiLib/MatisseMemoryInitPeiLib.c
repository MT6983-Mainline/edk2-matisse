// SPDX-License-Identifier: BSD-2-Clause-Patent
/** @file
  初始化 MT6983 低端与高端内存 HOB 并开启 AArch64 MMU
**/

#include <PiPei.h>
#include <Uefi.h>

#include <Guid/MemoryTypeInformation.h>
#include <Library/ArmMmuLib.h>
#include <Library/ArmPlatformLib.h>
#include <Library/DebugLib.h>
#include <Library/HobLib.h>
#include <Library/PcdLib.h>

STATIC
VOID
BuildMemoryTypeInformationHob (
  VOID
  )
{
  EFI_MEMORY_TYPE_INFORMATION  Info[10];

  Info[0].Type          = EfiACPIReclaimMemory;
  Info[0].NumberOfPages = PcdGet32 (PcdMemoryTypeEfiACPIReclaimMemory);
  Info[1].Type          = EfiACPIMemoryNVS;
  Info[1].NumberOfPages = PcdGet32 (PcdMemoryTypeEfiACPIMemoryNVS);
  Info[2].Type          = EfiReservedMemoryType;
  Info[2].NumberOfPages = PcdGet32 (PcdMemoryTypeEfiReservedMemoryType);
  Info[3].Type          = EfiRuntimeServicesData;
  Info[3].NumberOfPages = PcdGet32 (PcdMemoryTypeEfiRuntimeServicesData);
  Info[4].Type          = EfiRuntimeServicesCode;
  Info[4].NumberOfPages = PcdGet32 (PcdMemoryTypeEfiRuntimeServicesCode);
  Info[5].Type          = EfiBootServicesCode;
  Info[5].NumberOfPages = PcdGet32 (PcdMemoryTypeEfiBootServicesCode);
  Info[6].Type          = EfiBootServicesData;
  Info[6].NumberOfPages = PcdGet32 (PcdMemoryTypeEfiBootServicesData);
  Info[7].Type          = EfiLoaderCode;
  Info[7].NumberOfPages = PcdGet32 (PcdMemoryTypeEfiLoaderCode);
  Info[8].Type          = EfiLoaderData;
  Info[8].NumberOfPages = PcdGet32 (PcdMemoryTypeEfiLoaderData);
  Info[9].Type          = EfiMaxMemoryType;
  Info[9].NumberOfPages = 0;

  BuildGuidDataHob (&gEfiMemoryTypeInformationGuid, &Info, sizeof (Info));
}

EFI_STATUS
EFIAPI
MemoryPeim (
  IN EFI_PHYSICAL_ADDRESS  UefiMemoryBase,
  IN UINT64                UefiMemorySize
  )
{
  ARM_MEMORY_REGION_DESCRIPTOR  *MemoryTable;
  VOID                          *TranslationTableBase;
  UINTN                         TranslationTableSize;
  RETURN_STATUS                 Status;
  EFI_RESOURCE_ATTRIBUTE_TYPE   RamAttr;
  EFI_RESOURCE_ATTRIBUTE_TYPE   IoAttr;

  RamAttr = EFI_RESOURCE_ATTRIBUTE_PRESENT |
            EFI_RESOURCE_ATTRIBUTE_INITIALIZED |
            EFI_RESOURCE_ATTRIBUTE_WRITE_COMBINEABLE |
            EFI_RESOURCE_ATTRIBUTE_WRITE_THROUGH_CACHEABLE |
            EFI_RESOURCE_ATTRIBUTE_WRITE_BACK_CACHEABLE |
            EFI_RESOURCE_ATTRIBUTE_TESTED;

  IoAttr = EFI_RESOURCE_ATTRIBUTE_PRESENT |
           EFI_RESOURCE_ATTRIBUTE_INITIALIZED |
           EFI_RESOURCE_ATTRIBUTE_UNCACHEABLE;

  /* 1. 声明低端主系统内存 (0x51800000, size 279 MiB) */
  BuildResourceDescriptorHob (
    EFI_RESOURCE_SYSTEM_MEMORY,
    RamAttr,
    PcdGet64 (PcdSystemMemoryBase),
    PcdGet64 (PcdSystemMemorySize)
    );

  /* 2. 声明高端主系统内存 (0x100000000 .. 0x22F000000, size 4.73 GiB) */
  BuildResourceDescriptorHob (
    EFI_RESOURCE_SYSTEM_MEMORY,
    RamAttr,
    0x100000000ULL,
    0x12F000000ULL
    );

  /* 3. 保留 UEFI_FD + LK FDT 传递槽 (0x51000000 .. 0x51800000) */
  BuildResourceDescriptorHob (
    EFI_RESOURCE_MEMORY_RESERVED,
    RamAttr,
    0x51000000ULL,
    0x00800000ULL
    );
  BuildMemoryAllocationHob (
    0x51000000ULL,
    0x00800000ULL,
    EfiReservedMemoryType
    );

  /* 4. 保留 LK FDT 物理区域 (0x47C80000 .. 0x48080000) 供 Dxe 读取 */
  BuildResourceDescriptorHob (
    EFI_RESOURCE_MEMORY_RESERVED,
    RamAttr,
    0x47C80000ULL,
    0x00400000ULL
    );

  /* 5. 注册 OLED 帧缓冲为 MMIO/Uncached */
  BuildResourceDescriptorHob (
    EFI_RESOURCE_MEMORY_MAPPED_IO,
    IoAttr,
    0xFCB3F000ULL,
    0x034C0000ULL
    );

  /* 6. 初始化 MMU */
  ArmPlatformGetVirtualMemoryMap (&MemoryTable);
  Status = ArmConfigureMmu (MemoryTable, &TranslationTableBase, &TranslationTableSize);
  if (RETURN_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "MatisseMemoryInit: ArmConfigureMmu failed (%r)\n", Status));
    return EFI_DEVICE_ERROR;
  }

  if (FeaturePcdGet (PcdPrePiProduceMemoryTypeInformationHob)) {
    BuildMemoryTypeInformationHob ();
  }

  return EFI_SUCCESS;
}
