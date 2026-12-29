// SPDX-License-Identifier: BSD-2-Clause-Patent
/** @file
  Redmi K50 Pro (matisse / MT6983) 显示硬件与 MATS 共享状态公共辅助
  严格 1:1 复刻原厂 LK Scenario 0x12 Dual-Pipe (MUTEX1+MUTEX0 + OVL0/OVL1 + DSI0)
**/

#pragma once

#include <Library/CacheMaintenanceLib.h>
#include <Library/IoLib.h>
#include <Library/PcdLib.h>

#define MATISSE_OVL_EN_OFF             0x000CU
#define MATISSE_OVL_SRC_CON_OFF        0x002CU
#define MATISSE_OVL_CON0_OFF           0x0030U
#define MATISSE_OVL_PITCH0_OFF         0x0044U
#define MATISSE_OVL_ADDR0_OFF          0x0F40U
#define MATISSE_OVL_CON(n)             (0x0030U + (0x20U * (n)))
#define MATISSE_OVL_PITCH(n)           (0x0044U + (0x20U * (n)))
#define MATISSE_OVL_ADDR(n)            (0x0F40U + (0x20U * (n)))
#define MATISSE_OVL_LAYER_COUNT        4U

#define MATISSE_MUTEX_CFG_OFF          0x0008U
#define MATISSE_MUTEX_EN0_OFF          0x0020U
#define MATISSE_MUTEX_MOD0_OFF         0x0030U
#define MATISSE_DSI_START_OFF          0x0000U
#define MATISSE_DSI_INTSTA_OFF         0x000CU
#define MATISSE_DSI_CON_CTRL_OFF       0x0010U
#define MATISSE_DSI_CMDQ_SIZE_OFF      0x0060U
#define MATISSE_DSI_CMD_TYPE1_HS_OFF   0x006CU
#define MATISSE_DSI_CMDQ0_OFF          0x0D00U
#define MATISSE_DSI_WAIT_EVERY_LINE    BIT24
#define MATISSE_DSI_HFP_HS_EN          BIT16
#define MATISSE_DSI_RAMWR_CMDQ0        0x002C3909U
#define MATISSE_DSI_CMDQ_SIZE_VAL      0x00008001U
#define MATISSE_DSI_BUSY_BIT           BIT31

/* 独立于 Linux earlylog (0x7FFBF000) 的 UEFI MATS 日志与跨模块共享状态区 (0x7FFD0000) */
#define MATISSE_MATS_MAGIC             0x5354414DU /* "MATS" */
#define MATISSE_MATS_STAGE_EDK2        0x45444B32U /* "EDK2" */
#define MATISSE_MATS_RING_OFF          0x2000U
#define MATISSE_MATS_RING_SZ           0xE000U

#define MATISSE_FBSTATE_OFF            0x1010U
#define MATISSE_FBSTATE_MAGIC          0x46425354U /* "FBST" */
#define MATISSE_FB_FLAG_INITED         BIT0
#define MATISSE_FB_FLAG_GOP_OWNED      BIT1

typedef struct {
  UINT32  Magic;
  UINT32  CurX;
  UINT32  CurY;
  UINT32  Flags;
  UINT32  ActiveFbBaseLow;
  UINT32  ActiveFbBaseHigh;
  UINT64  LastFlushTick;
} MATISSE_FB_SHARED_STATE;

/**
  获取 UEFI MATS 共享区首地址（由 PcdMatisseMatsBase 提供，默认 0x7FFD0000）。
**/
STATIC
inline
volatile MATISSE_FB_SHARED_STATE *
MatisseGetFbSharedState (
  VOID
  )
{
  UINTN  MatsBase = (UINTN)FixedPcdGet64 (PcdMatisseMatsBase);

  if (MatsBase == 0) {
    return NULL;
  }
  return (volatile MATISSE_FB_SHARED_STATE *)(MatsBase + MATISSE_FBSTATE_OFF);
}

/**
  将 MATS 共享头与显示状态所在 Cache Line 刷入 DRAM (PoC)。
**/
STATIC
inline
VOID
MatisseFlushFbSharedState (
  VOID
  )
{
  UINTN  MatsBase = (UINTN)FixedPcdGet64 (PcdMatisseMatsBase);

  if (MatsBase != 0) {
    WriteBackDataCacheRange ((VOID *)(MatsBase + 0x1000U), 64U);
  }
}

/**
  SimpleFbDxe 就绪后标记 GOP 已接管显示，阻止后续 SerialPortWrite 覆写屏幕。
**/
STATIC
inline
VOID
MatisseMarkGopOwned (
  VOID
  )
{
  volatile MATISSE_FB_SHARED_STATE  *State = MatisseGetFbSharedState ();

  if (State != NULL) {
    State->Magic  = MATISSE_FBSTATE_MAGIC;
    State->Flags |= (MATISSE_FB_FLAG_INITED | MATISSE_FB_FLAG_GOP_OWNED);
    MemoryFence ();
    MatisseFlushFbSharedState ();
  }
}

/**
  接管单个已上电的 OVL 控制器：遍历 L0..L3，保留 LK 原有像素格式配置，
  仅开启 Alpha 通道 (BIT8 | 0xFF) 并统一 PITCH 与 ADDR。
**/
STATIC
inline
VOID
MatisseAdoptSingleOverlay (
  IN UINTN   OvlBase,
  IN UINT64  FbAddr,
  IN UINT32  Stride
  )
{
  UINT64  PoolBase = FixedPcdGet64 (PcdMatisseFbPoolBase);
  UINT64  PoolSize = FixedPcdGet64 (PcdMatisseFbPoolSize);
  UINT32  Enabled;
  UINT32  Layer;
  UINT32  Addr;
  UINT32  Con;

  if (OvlBase == 0 || (MmioRead32 (OvlBase + MATISSE_OVL_EN_OFF) & 1U) == 0) {
    return;
  }

  Enabled = MmioRead32 (OvlBase + MATISSE_OVL_SRC_CON_OFF);
  for (Layer = 0; Layer < MATISSE_OVL_LAYER_COUNT; Layer++) {
    if ((Enabled & (1U << Layer)) == 0) {
      continue;
    }

    Addr = MmioRead32 (OvlBase + MATISSE_OVL_ADDR (Layer));
    if ((UINT64)Addr >= PoolBase && (UINT64)Addr < (PoolBase + PoolSize)) {
      Con  = MmioRead32 (OvlBase + MATISSE_OVL_CON (Layer));
      Con |= (BIT8 | 0xFFU);
      MmioWrite32 (OvlBase + MATISSE_OVL_CON (Layer), Con);
      MmioWrite32 (OvlBase + MATISSE_OVL_PITCH (Layer), Stride);
      MmioWrite32 (OvlBase + MATISSE_OVL_ADDR (Layer), (UINT32)FbAddr);
    }
  }
  MemoryFence ();
}

/**
  同时接管 Dual-Pipe 左右管线四路 OVL：
  左半屏 (OVL0 + OVL0_2L) -> FbAddr (如 0xFCB3F000)
  右半屏 (OVL1 + OVL1_2L) -> FbAddr + (Width / 2) * 4 (如 0xFCB3FB40)
**/
STATIC
inline
VOID
MatisseAdoptAllOverlays (
  IN UINT64  FbAddr
  )
{
  UINT32  Width     = FixedPcdGet32 (PcdMatisseFbWidth);
  UINT32  Stride    = Width * 4U;
  UINT64  LeftAddr  = FbAddr;
  UINT64  RightAddr = FbAddr + (UINT64)(Width / 2U) * 4ULL;

  MatisseAdoptSingleOverlay ((UINTN)FixedPcdGet64 (PcdMatisseDispOvl0Base), LeftAddr, Stride);
  MatisseAdoptSingleOverlay ((UINTN)FixedPcdGet64 (PcdMatisseDispOvl0_2LBase), LeftAddr, Stride);
  MatisseAdoptSingleOverlay ((UINTN)FixedPcdGet64 (PcdMatisseDispOvl1Base), RightAddr, Stride);
  MatisseAdoptSingleOverlay ((UINTN)FixedPcdGet64 (PcdMatisseDispOvl1_2LBase), RightAddr, Stride);
}

/**
  探测当前 LK 留下的活跃帧缓冲物理地址：
  读取 disp_ovl0@0x14002000 + 0x0F40，若落在 [0xFCB3F000, 0xFEE67000] 且 4KB 对齐则直接复用，
  否则回落到 PcdMatisseFbBase (0xFCB3F000)。
**/
STATIC
inline
UINT64
MatisseGetActiveFbBase (
  VOID
  )
{
  UINTN   Ovl0Base = (UINTN)FixedPcdGet64 (PcdMatisseDispOvl0Base);
  UINT64  PoolBase = FixedPcdGet64 (PcdMatisseFbPoolBase);
  UINT64  PoolSize = FixedPcdGet64 (PcdMatisseFbPoolSize);
  UINT32  RegAddr;

  if (Ovl0Base != 0) {
    RegAddr = MmioRead32 (Ovl0Base + MATISSE_OVL_ADDR0_OFF);
    if ((RegAddr & 0xFFFU) == 0 &&
        (UINT64)RegAddr >= PoolBase &&
        (UINT64)RegAddr <= (PoolBase + PoolSize - (1440ULL * 3200ULL * 4ULL)))
    {
      return (UINT64)RegAddr;
    }
  }

  return FixedPcdGet64 (PcdMatisseFbBase);
}

/**
  等待 DSI0 Command Mode 完成上一帧传输 (DSI_INTSTA[31] DSI_BUSY == 0)，
  超时 TimeoutMs 毫秒自动退出。
**/
STATIC
inline
VOID
MatisseWaitDsiIdle (
  IN UINT32  TimeoutMs
  )
{
  UINTN   Dsi0Base = (UINTN)FixedPcdGet64 (PcdMatisseDsi0Base);
  UINT64  Freq;
  UINT64  Start;
  UINT64  Deadline;
  UINT64  Now;

  if (Dsi0Base == 0 || TimeoutMs == 0) {
    return;
  }

  if ((MmioRead32 (Dsi0Base + MATISSE_DSI_INTSTA_OFF) & MATISSE_DSI_BUSY_BIT) == 0) {
    return;
  }

  __asm__ volatile ("mrs %0, cntfrq_el0" : "=r" (Freq));
  if (Freq == 0) {
    Freq = 13000000ULL;
  }
  __asm__ volatile ("mrs %0, cntvct_el0" : "=r" (Start));
  Deadline = Start + (Freq * (UINT64)TimeoutMs) / 1000ULL;

  while ((MmioRead32 (Dsi0Base + MATISSE_DSI_INTSTA_OFF) & MATISSE_DSI_BUSY_BIT) != 0) {
    __asm__ volatile ("mrs %0, cntvct_el0" : "=r" (Now));
    if (Now >= Deadline) {
      break;
    }
  }
}

/**
  严格 1:1 复刻原厂 LK Scenario 0x12 Dual-Pipe 同步刷帧序列：
  1. 可选 Clean Cache 到 PoC + 等待 DSI_BUSY == 0；
  2. 先触发右管线 MUTEX1 (0x14401000: CFG=0, EN0=1)；
  3. 再触发左管线 MUTEX0 (0x14001000: CFG=0, EN0=1)；
  4. DSI0 帧头与高速空白控制 (0x10 &= ~BIT24, 0x6C |= BIT16, CMDQ0=0x2C3909, CMDQ_SIZE=0x8001)；
  5. DSI0_START 0->1 发帧，等空闲后清 0x6C BIT16。
**/
STATIC
inline
VOID
MatisseTriggerDsiFlush (
  IN UINTN  FlushStart,
  IN UINTN  FlushLength
  )
{
  UINTN                             Mutex0Base = (UINTN)FixedPcdGet64 (PcdMatisseDispMutexBase);
  UINTN                             Mutex1Base = (UINTN)FixedPcdGet64 (PcdMatisseDispMutex1Base);
  UINTN                             Dsi0Base   = (UINTN)FixedPcdGet64 (PcdMatisseDsi0Base);
  volatile MATISSE_FB_SHARED_STATE  *State     = MatisseGetFbSharedState ();
  UINT64                            Now;

  if (FlushLength > 0) {
    WriteBackDataCacheRange ((VOID *)FlushStart, FlushLength);
  }

  MatisseWaitDsiIdle (30U);
  MemoryFence ();

  /* 1. 先触发右管线 MUTEX1 (0x14401000) */
  if (Mutex1Base != 0) {
    MmioWrite32 (Mutex1Base + MATISSE_MUTEX_CFG_OFF, 0U);
    MmioWrite32 (Mutex1Base + MATISSE_MUTEX_EN0_OFF, 1U);
  }

  /* 2. 再触发左管线 MUTEX0 (0x14001000) */
  if (Mutex0Base != 0) {
    MmioWrite32 (Mutex0Base + MATISSE_MUTEX_CFG_OFF, 0U);
    MmioWrite32 (Mutex0Base + MATISSE_MUTEX_EN0_OFF, 1U);
  }

  /* 3. DSI0 Command Mode 帧头与触发发帧 */
  if (Dsi0Base != 0) {
    UINT32  ConCtrl;
    UINT32  CmdType1Hs;
    UINT32  StartReg;

    ConCtrl = MmioRead32 (Dsi0Base + MATISSE_DSI_CON_CTRL_OFF);
    MmioWrite32 (Dsi0Base + MATISSE_DSI_CON_CTRL_OFF, ConCtrl & ~MATISSE_DSI_WAIT_EVERY_LINE);

    CmdType1Hs = MmioRead32 (Dsi0Base + MATISSE_DSI_CMD_TYPE1_HS_OFF);
    MmioWrite32 (Dsi0Base + MATISSE_DSI_CMD_TYPE1_HS_OFF, CmdType1Hs | MATISSE_DSI_HFP_HS_EN);

    MmioWrite32 (Dsi0Base + MATISSE_DSI_CMDQ0_OFF, MATISSE_DSI_RAMWR_CMDQ0);
    MmioWrite32 (Dsi0Base + MATISSE_DSI_CMDQ_SIZE_OFF, MATISSE_DSI_CMDQ_SIZE_VAL);

    StartReg = MmioRead32 (Dsi0Base + MATISSE_DSI_START_OFF);
    MmioWrite32 (Dsi0Base + MATISSE_DSI_START_OFF, StartReg & ~1U);
    StartReg = MmioRead32 (Dsi0Base + MATISSE_DSI_START_OFF);
    MmioWrite32 (Dsi0Base + MATISSE_DSI_START_OFF, StartReg | 1U);
    MemoryFence ();

    MatisseWaitDsiIdle (30U);
    CmdType1Hs = MmioRead32 (Dsi0Base + MATISSE_DSI_CMD_TYPE1_HS_OFF);
    MmioWrite32 (Dsi0Base + MATISSE_DSI_CMD_TYPE1_HS_OFF, CmdType1Hs & ~MATISSE_DSI_HFP_HS_EN);
    MemoryFence ();
  }

  if (State != NULL) {
    __asm__ volatile ("mrs %0, cntvct_el0" : "=r" (Now));
    State->LastFlushTick = Now;
  }
}

/**
  按 MinIntervalMs 毫秒节流触发 DSI 刷帧，避免 SEC/早期 DXE 密集日志冲击显示管线。
**/
STATIC
inline
VOID
MatisseTriggerDsiFlushThrottled (
  IN UINT32  MinIntervalMs
  )
{
  volatile MATISSE_FB_SHARED_STATE  *State = MatisseGetFbSharedState ();
  UINT64                            Freq;
  UINT64                            Now;
  UINT64                            MinTicks;

  if (State != NULL && MinIntervalMs > 0) {
    __asm__ volatile ("mrs %0, cntfrq_el0" : "=r" (Freq));
    if (Freq == 0) {
      Freq = 13000000ULL;
    }
    __asm__ volatile ("mrs %0, cntvct_el0" : "=r" (Now));
    MinTicks = (Freq * (UINT64)MinIntervalMs) / 1000ULL;
    if (State->LastFlushTick != 0 && (Now - State->LastFlushTick) < MinTicks) {
      return;
    }
  }

  MatisseTriggerDsiFlush (0, 0);
}
