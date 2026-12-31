// SPDX-License-Identifier: BSD-2-Clause-Patent
/** @file
  Redmi K50 Pro (matisse / MT6983) 8/12/16 GiB 通用物理/虚拟内存映射表
  严格避让 runtime_fdt.dts 中 48 项保留区（含 aee_lk/BL31/tee/gz/pstore）
**/

#include <Library/ArmPlatformLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>

STATIC ARM_MEMORY_REGION_DESCRIPTOR mMatisseMemoryTable[] = {
  /* 1. LK 临时内核与 FDT 区域 (0x40000000 .. 0x48080000)，供读取 LK FDT 与 BootShim */
  {
    0x40000000ULL,
    0x40000000ULL,
    0x08080000ULL,
    ARM_MEMORY_REGION_ATTRIBUTE_WRITE_BACK
  },
  /* 1b. Linux pstore / ramoops 保留区只读映射 (0x48090000 .. 0x48170000, 896 KiB，不加入系统池) */
  {
    0x48090000ULL,
    0x48090000ULL,
    0x000E0000ULL,
    ARM_MEMORY_REGION_ATTRIBUTE_WRITE_BACK
  },
  /* 2. UEFI 固件设备槽位 FD (0x51000000 .. 0x51800000, 8 MiB 槽位含 FDT 传递页) */
  {
    0x51000000ULL,
    0x51000000ULL,
    0x00800000ULL,
    ARM_MEMORY_REGION_ATTRIBUTE_WRITE_BACK
  },
  /* 3. 低端 UEFI 主内存 (0x51800000 .. 0x62F00000, 279 MiB，安全无重叠) */
  {
    0x51800000ULL,
    0x51800000ULL,
    0x11700000ULL,
    ARM_MEMORY_REGION_ATTRIBUTE_WRITE_BACK
  },
  /* 3b. LK bootconfig / vendor_boot 临时只读映射区 (0x66F00000 .. 0x6B000000, 65 MiB, 不加入系统池) */
  {
    0x66F00000ULL,
    0x66F00000ULL,
    0x04100000ULL,
    ARM_MEMORY_REGION_ATTRIBUTE_WRITE_BACK
  },
  /* 4. MATS 物理环形日志区 (0x7FFBF000 .. 0x7FFFF000, 256 KiB) */
  {
    0x7FFBF000ULL,
    0x7FFBF000ULL,
    0x00040000ULL,
    ARM_MEMORY_REGION_ATTRIBUTE_WRITE_BACK
  },
  /* 5. OLED Framebuffer 池 (0xFCB3F000 .. 0xFFFFF000, 52.75 MiB, Uncached Normal) */
  {
    0xFCB3F000ULL,
    0xFCB3F000ULL,
    0x034C0000ULL,
    ARM_MEMORY_REGION_ATTRIBUTE_UNCACHED_UNBUFFERED
  },
  /* 6. 高端 UEFI 主内存 (0x100000000 .. 0x22F000000, 4.73 GiB，完全避开 0x22F000000 以上 TEE/Booker) */
  {
    0x100000000ULL,
    0x100000000ULL,
    0x12F000000ULL,
    ARM_MEMORY_REGION_ATTRIBUTE_WRITE_BACK
  },
  /* 7. GICv3 分发器与重分发器 (0x0C400000 .. 0x0C640000) */
  {
    0x0C400000ULL,
    0x0C400000ULL,
    0x00240000ULL,
    ARM_MEMORY_REGION_ATTRIBUTE_DEVICE
  },
  /* 8. SoC AP 外设区 (UART0/SPI/UFS/SSUSB 等: 0x11000000 .. 0x11400000) */
  {
    0x11000000ULL,
    0x11000000ULL,
    0x00400000ULL,
    ARM_MEMORY_REGION_ATTRIBUTE_DEVICE
  },
  /* 9. 显示子系统 MMIO (disp_mutex0/disp_ovl0/dsi0: 0x14000000 .. 0x14500000) */
  {
    0x14000000ULL,
    0x14000000ULL,
    0x00500000ULL,
    ARM_MEMORY_REGION_ATTRIBUTE_DEVICE
  },
  /* 10. VLP 外设区 (TOPRGU@0x1C007000, systimer, SPMI 等: 0x1C000000 .. 0x1C100000) */
  {
    0x1C000000ULL,
    0x1C000000ULL,
    0x00100000ULL,
    ARM_MEMORY_REGION_ATTRIBUTE_DEVICE
  },
  /* 结束哨兵 */
  { 0, 0, 0, 0 }
};

VOID
ArmPlatformGetVirtualMemoryMap (
  OUT ARM_MEMORY_REGION_DESCRIPTOR  **VirtualMemoryMap
  )
{
  ASSERT (VirtualMemoryMap != NULL);
  *VirtualMemoryMap = mMatisseMemoryTable;
}
