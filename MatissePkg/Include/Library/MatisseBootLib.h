// SPDX-License-Identifier: BSD-2-Clause-Patent
/** @file
  Redmi K50 Pro (matisse / MT6983) 多系统引导引擎与 Gzip 解压库接口
**/

#pragma once

#include <Uefi.h>

/**
  解压完整 RFC1952 Gzip 流 (Deflate Type 0/1/2) 到目标缓冲区。

  @param[in]  Src     输入 Gzip 字节流。
  @param[in]  SrcLen  输入长度（字节）。
  @param[out] Dst     输出解压缓冲区。
  @param[in]  DstCap  输出缓冲区容量（字节）。
  @param[out] OutLen  实际解压长度（字节）。
**/
EFI_STATUS
EFIAPI
MatisseGzipDecompress (
  IN  CONST UINT8  *Src,
  IN  UINTN        SrcLen,
  OUT UINT8        *Dst,
  IN  UINTN        DstCap,
  OUT UINTN        *OutLen
  );

/**
  从 UFS boot_a 偏移 8 MiB 读取主线 Linux 7.3 载荷，保留/裁剪 LK FDT 后按 ARM64 Boot Protocol 引导。
**/
EFI_STATUS
EFIAPI
MatisseBootMainlineLinux (
  VOID
  );

/**
  使用 UEFI 标准 EFI Stub (LoadImage/StartImage + LINUX_EFI_INITRD_MEDIA_GUID LoadFile2) 引导主线 Linux 7.3。
**/
EFI_STATUS
EFIAPI
MatisseBootMainlineLinuxEfiStub (
  VOID
  );

/**
  扫描 expdb 分区头部 2 MiB 与尾部 4 MiB，提取最新 MATS/Linux/PL_LOG 日志文本。
**/
EFI_STATUS
EFIAPI
MatisseReadExpdbLatestLog (
  OUT CHAR8  **OutBuf,
  OUT UINTN  *OutLen,
  OUT CHAR8  *OutTag,
  IN  UINTN  TagCap
  );

/**
  从 UFS boot_b 与 vendor_boot_a 读取原厂 Android 镜像，拼接 LK 动态 bootconfig 并引导。
**/
EFI_STATUS
EFIAPI
MatisseBootStockAndroid (
  VOID
  );

/**
  扫描所有 FAT/ESP 卷中的标准 EFI 引导文件并加载运行。
**/
EFI_STATUS
EFIAPI
MatisseBootEspEfiApp (
  VOID
  );

#define MATISSE_LAST_BOOT_LINUX    0U
#define MATISSE_LAST_BOOT_ANDROID  1U

/**
  从 UFS boot_a 安全固定偏移 (63 MiB) 读取上次启动的系统编号 (0=Linux, 1=Android)。
  若未初始化或校验失败，安全回退返回 MATISSE_LAST_BOOT_LINUX。
**/
UINT8
EFIAPI
MatisseReadLastBootTarget (
  VOID
  );

/**
  将本次启动的系统编号 (0=Linux, 1=Android) 持久化写入 UFS boot_a (63 MiB)。
  若磁盘记录已与目标一致，则跳过写盘以减少 UFS 擦写。
**/
EFI_STATUS
EFIAPI
MatisseSaveLastBootTarget (
  IN UINT8  Target
  );

/**
  清除 TOPRGU NONRST_REG2[3:0] 中的 Fastboot 标志，使 OS 普通重启回到 UEFI 菜单。
**/
VOID
EFIAPI
MatisseClearFastbootFlag (
  VOID
  );

/**
  读取并清除 TOPRGU NONRST_REG2[7:4] 一次性 BootNext 标志 (0=默认倒计时, 1=Linux, 2=Android, 0xF=停在菜单)。
**/
UINT8
EFIAPI
MatisseConsumeBootNextFlag (
  VOID
  );

/**
  设置 TOPRGU fastboot 标志并执行热复位直进 Fastboot 模式。
**/
VOID
EFIAPI
MatisseRebootToFastboot (
  VOID
  );

/**
  通过 PSCI SYSTEM_OFF 关机。
**/
VOID
EFIAPI
MatissePowerOff (
  VOID
  );
