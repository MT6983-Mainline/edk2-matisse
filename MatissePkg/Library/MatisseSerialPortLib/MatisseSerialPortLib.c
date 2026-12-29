// SPDX-License-Identifier: BSD-2-Clause-Patent
/** @file
  Redmi K50 Pro (matisse / MT6983) 帧缓冲控制台 + MATS 环形日志串口实现
**/

#include <Base.h>
#include <Library/BaseLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/IoLib.h>
#include <Library/MatisseDisplayHw.h>
#include <Library/PcdLib.h>
#include <Library/SerialPortLib.h>


#define FONT_SCALE          3U
#define CHAR_ADV_X          (9U * FONT_SCALE)   /* 27px */
#define CHAR_ADV_Y          (10U * FONT_SCALE)  /* 30px */
#define MARGIN_X            24U
#define HEADER_H            112U
#define MARGIN_BOTTOM       32U
#define BG_COLOR            0xFF0B131EU
#define HDR_COLOR           0xFF006064U
#define FG_COLOR            0xFFE8F5E9U
#define HDR_FG_COLOR        0xFFFFFFFFU

STATIC BOOLEAN  mInitialized = FALSE;
STATIC UINT64   mFbBase      = 0;
STATIC UINT32   mCurX        = MARGIN_X;
STATIC UINT32   mCurY        = HEADER_H + 12U;

/* 紧凑 8x8 ASCII 点阵 (覆盖 0x20 ' ' .. 0x7E '~') */
STATIC CONST UINT8 mFont8x8[95][8] = {
  {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /*   */
  {0x18,0x3C,0x3C,0x18,0x18,0x00,0x18,0x00}, /* ! */
  {0x36,0x36,0x14,0x00,0x00,0x00,0x00,0x00}, /* " */
  {0x36,0x36,0x7F,0x36,0x7F,0x36,0x36,0x00}, /* # */
  {0x0C,0x3E,0x03,0x1E,0x30,0x1F,0x0C,0x00}, /* $ */
  {0x00,0x63,0x33,0x18,0x0C,0x66,0x63,0x00}, /* % */
  {0x1C,0x36,0x1C,0x6E,0x3B,0x33,0x6E,0x00}, /* & */
  {0x06,0x06,0x03,0x00,0x00,0x00,0x00,0x00}, /* ' */
  {0x18,0x0C,0x06,0x06,0x06,0x0C,0x18,0x00}, /* ( */
  {0x06,0x0C,0x18,0x18,0x18,0x0C,0x06,0x00}, /* ) */
  {0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00}, /* * */
  {0x00,0x0C,0x0C,0x3F,0x0C,0x0C,0x00,0x00}, /* + */
  {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C,0x06}, /* , */
  {0x00,0x00,0x00,0x3F,0x00,0x00,0x00,0x00}, /* - */
  {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C,0x00}, /* . */
  {0x60,0x30,0x18,0x0C,0x06,0x03,0x01,0x00}, /* / */
  {0x3E,0x63,0x73,0x7B,0x6F,0x67,0x3E,0x00}, /* 0 */
  {0x0C,0x0E,0x0C,0x0C,0x0C,0x0C,0x3F,0x00}, /* 1 */
  {0x1E,0x33,0x30,0x1C,0x06,0x33,0x3F,0x00}, /* 2 */
  {0x1E,0x33,0x30,0x1C,0x30,0x33,0x1E,0x00}, /* 3 */
  {0x38,0x3C,0x36,0x33,0x7F,0x30,0x78,0x00}, /* 4 */
  {0x3F,0x03,0x1F,0x30,0x30,0x33,0x1E,0x00}, /* 5 */
  {0x1C,0x06,0x03,0x1F,0x33,0x33,0x1E,0x00}, /* 6 */
  {0x3F,0x33,0x30,0x18,0x0C,0x0C,0x0C,0x00}, /* 7 */
  {0x1E,0x33,0x33,0x1E,0x33,0x33,0x1E,0x00}, /* 8 */
  {0x1E,0x33,0x33,0x3E,0x30,0x18,0x0E,0x00}, /* 9 */
  {0x00,0x0C,0x0C,0x00,0x00,0x0C,0x0C,0x00}, /* : */
  {0x00,0x0C,0x0C,0x00,0x00,0x0C,0x0C,0x06}, /* ; */
  {0x18,0x0C,0x06,0x03,0x06,0x0C,0x18,0x00}, /* < */
  {0x00,0x00,0x3F,0x00,0x00,0x3F,0x00,0x00}, /* = */
  {0x06,0x0C,0x18,0x30,0x18,0x0C,0x06,0x00}, /* > */
  {0x1E,0x33,0x30,0x18,0x0C,0x00,0x0C,0x00}, /* ? */
  {0x3E,0x63,0x7B,0x7B,0x7B,0x03,0x1E,0x00}, /* @ */
  {0x0C,0x1E,0x33,0x33,0x3F,0x33,0x33,0x00}, /* A */
  {0x3F,0x66,0x66,0x3E,0x66,0x66,0x3F,0x00}, /* B */
  {0x3C,0x66,0x03,0x03,0x03,0x66,0x3C,0x00}, /* C */
  {0x1F,0x36,0x66,0x66,0x66,0x36,0x1F,0x00}, /* D */
  {0x7F,0x46,0x16,0x1E,0x16,0x46,0x7F,0x00}, /* E */
  {0x7F,0x46,0x16,0x1E,0x16,0x06,0x0F,0x00}, /* F */
  {0x3C,0x66,0x03,0x03,0x73,0x66,0x7C,0x00}, /* G */
  {0x33,0x33,0x33,0x3F,0x33,0x33,0x33,0x00}, /* H */
  {0x1E,0x0C,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, /* I */
  {0x78,0x30,0x30,0x30,0x33,0x33,0x1E,0x00}, /* J */
  {0x67,0x66,0x36,0x1E,0x36,0x66,0x67,0x00}, /* K */
  {0x0F,0x06,0x06,0x06,0x46,0x66,0x7F,0x00}, /* L */
  {0x63,0x77,0x7F,0x7F,0x6B,0x63,0x63,0x00}, /* M */
  {0x63,0x67,0x6F,0x7B,0x73,0x63,0x63,0x00}, /* N */
  {0x1C,0x36,0x63,0x63,0x63,0x36,0x1C,0x00}, /* O */
  {0x3F,0x66,0x66,0x3E,0x06,0x06,0x0F,0x00}, /* P */
  {0x1E,0x33,0x33,0x33,0x3B,0x1E,0x38,0x00}, /* Q */
  {0x3F,0x66,0x66,0x3E,0x36,0x66,0x67,0x00}, /* R */
  {0x1E,0x33,0x07,0x0E,0x38,0x33,0x1E,0x00}, /* S */
  {0x3F,0x2D,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, /* T */
  {0x33,0x33,0x33,0x33,0x33,0x33,0x3F,0x00}, /* U */
  {0x33,0x33,0x33,0x33,0x33,0x1E,0x0C,0x00}, /* V */
  {0x63,0x63,0x63,0x6B,0x7F,0x77,0x63,0x00}, /* W */
  {0x63,0x63,0x36,0x1C,0x1C,0x36,0x63,0x00}, /* X */
  {0x33,0x33,0x33,0x1E,0x0C,0x0C,0x1E,0x00}, /* Y */
  {0x7F,0x63,0x31,0x18,0x4C,0x66,0x7F,0x00}, /* Z */
  {0x1E,0x06,0x06,0x06,0x06,0x06,0x1E,0x00}, /* [ */
  {0x03,0x06,0x0C,0x18,0x30,0x60,0x40,0x00}, /* \ */
  {0x1E,0x18,0x18,0x18,0x18,0x18,0x1E,0x00}, /* ] */
  {0x08,0x1C,0x36,0x63,0x00,0x00,0x00,0x00}, /* ^ */
  {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFF}, /* _ */
  {0x0C,0x0C,0x18,0x00,0x00,0x00,0x00,0x00}, /* ` */
  {0x00,0x00,0x1E,0x30,0x3E,0x33,0x6E,0x00}, /* a */
  {0x07,0x06,0x06,0x3E,0x66,0x66,0x3B,0x00}, /* b */
  {0x00,0x00,0x1E,0x33,0x03,0x33,0x1E,0x00}, /* c */
  {0x38,0x30,0x30,0x3E,0x33,0x33,0x6E,0x00}, /* d */
  {0x00,0x00,0x1E,0x33,0x3F,0x03,0x1E,0x00}, /* e */
  {0x1C,0x36,0x06,0x0F,0x06,0x06,0x0F,0x00}, /* f */
  {0x00,0x00,0x6E,0x33,0x33,0x3E,0x30,0x1F}, /* g */
  {0x07,0x06,0x36,0x6E,0x66,0x66,0x67,0x00}, /* h */
  {0x0C,0x00,0x0E,0x0C,0x0C,0x0C,0x1E,0x00}, /* i */
  {0x30,0x00,0x30,0x30,0x30,0x33,0x33,0x1E}, /* j */
  {0x07,0x06,0x66,0x36,0x1E,0x36,0x67,0x00}, /* k */
  {0x0E,0x0C,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, /* l */
  {0x00,0x00,0x33,0x7F,0x7F,0x6B,0x63,0x00}, /* m */
  {0x00,0x00,0x1F,0x33,0x33,0x33,0x33,0x00}, /* n */
  {0x00,0x00,0x1E,0x33,0x33,0x33,0x1E,0x00}, /* o */
  {0x00,0x00,0x3B,0x66,0x66,0x3E,0x06,0x0F}, /* p */
  {0x00,0x00,0x6E,0x33,0x33,0x3E,0x30,0x78}, /* q */
  {0x00,0x00,0x3B,0x6E,0x66,0x06,0x0F,0x00}, /* r */
  {0x00,0x00,0x3E,0x03,0x1E,0x30,0x1F,0x00}, /* s */
  {0x08,0x0C,0x3E,0x0C,0x0C,0x2C,0x18,0x00}, /* t */
  {0x00,0x00,0x33,0x33,0x33,0x33,0x6E,0x00}, /* u */
  {0x00,0x00,0x33,0x33,0x33,0x1E,0x0C,0x00}, /* v */
  {0x00,0x00,0x63,0x6B,0x7F,0x7F,0x36,0x00}, /* w */
  {0x00,0x00,0x63,0x36,0x1C,0x36,0x63,0x00}, /* x */
  {0x00,0x00,0x33,0x33,0x33,0x3E,0x30,0x1F}, /* y */
  {0x00,0x00,0x3F,0x19,0x0C,0x26,0x3F,0x00}, /* z */
  {0x38,0x0C,0x0C,0x07,0x0C,0x0C,0x38,0x00}, /* { */
  {0x18,0x18,0x18,0x00,0x18,0x18,0x18,0x00}, /* | */
  {0x07,0x0C,0x0C,0x38,0x0C,0x0C,0x07,0x00}, /* } */
  {0x6E,0x3B,0x00,0x00,0x00,0x00,0x00,0x00}  /* ~ */
};

STATIC
VOID
SyncFbBaseFromState (
  IN volatile MATISSE_FB_SHARED_STATE  *State
  )
{
  if (State != NULL && State->Magic == MATISSE_FBSTATE_MAGIC) {
    UINT64  Base = ((UINT64)State->ActiveFbBaseHigh << 32) | (UINT64)State->ActiveFbBaseLow;
    if (Base != 0) {
      mFbBase = Base;
    }
  }
  if (mFbBase == 0) {
    mFbBase = MatisseGetActiveFbBase ();
  }
}

STATIC
VOID
FbFillRect (
  IN UINT32  X,
  IN UINT32  Y,
  IN UINT32  W,
  IN UINT32  H,
  IN UINT32  Color
  )
{
  UINT32           Width  = FixedPcdGet32 (PcdMatisseFbWidth);
  UINT32           Height = FixedPcdGet32 (PcdMatisseFbHeight);
  volatile UINT32  *Fb    = (volatile UINT32 *)(UINTN)mFbBase;

  for (UINT32 Row = Y; Row < Y + H && Row < Height; Row++) {
    UINT32  Base = Row * Width;
    for (UINT32 Col = X; Col < X + W && Col < Width; Col++) {
      Fb[Base + Col] = Color | 0xFF000000U;
    }
  }
}

STATIC
VOID
FbDrawGlyph (
  IN UINT32  X,
  IN UINT32  Y,
  IN CHAR8   Ch,
  IN UINT32  Fg,
  IN UINT32  Bg
  )
{
  UINT32           Width  = FixedPcdGet32 (PcdMatisseFbWidth);
  UINT32           Height = FixedPcdGet32 (PcdMatisseFbHeight);
  volatile UINT32  *Fb    = (volatile UINT32 *)(UINTN)mFbBase;
  UINT32           Idx    = (Ch >= 0x20 && Ch <= 0x7E) ? (UINT32)(Ch - 0x20) : 0;
  CONST UINT8      *Rows  = mFont8x8[Idx];

  for (UINT32 R = 0; R < 8; R++) {
    /* 注意：该 8x8 字库低位在左 (bit 0..7) */
    UINT8  Bits = Rows[R];
    for (UINT32 C = 0; C < 8; C++) {
      UINT32  Color = ((Bits & (1U << C)) != 0) ? (Fg | 0xFF000000U) : (Bg | 0xFF000000U);
      UINT32  Py    = Y + R * FONT_SCALE;
      UINT32  Px    = X + C * FONT_SCALE;
      for (UINT32 Sy = 0; Sy < FONT_SCALE; Sy++) {
        UINT32  Yy = Py + Sy;
        if (Yy >= Height) {
          continue;
        }
        for (UINT32 Sx = 0; Sx < FONT_SCALE; Sx++) {
          UINT32  Xx = Px + Sx;
          if (Xx < Width) {
            Fb[Yy * Width + Xx] = Color;
          }
        }
      }
    }
  }
}

STATIC
VOID
MatsAppendBytes (
  IN CONST UINT8  *Buffer,
  IN UINTN        NumberOfBytes
  )
{
  volatile UINT32  *Hdr  = (volatile UINT32 *)(UINTN)FixedPcdGet64 (PcdMatisseMatsBase);
  volatile UINT8   *Ring = (volatile UINT8 *)((UINTN)Hdr + MATISSE_MATS_RING_OFF);
  UINT32           Cursor;
  UINT32           Total;
  UINTN            Chunk;

  if (Hdr == NULL || NumberOfBytes == 0) {
    return;
  }

  if (Hdr[0] != MATISSE_MATS_MAGIC || Hdr[0x1000 / 4] != MATISSE_MATS_STAGE_EDK2) {
    Hdr[0]          = MATISSE_MATS_MAGIC;
    Hdr[1]          = 0;
    Hdr[2]          = 0;
    Hdr[0x1000 / 4] = MATISSE_MATS_STAGE_EDK2;
    MemoryFence ();
    WriteBackDataCacheRange ((VOID *)(UINTN)(Hdr + (0x1000 / 4)), 64U);
  }

  Cursor = Hdr[1] % MATISSE_MATS_RING_SZ;
  Total  = Hdr[2];
  for (UINTN i = 0; i < NumberOfBytes; i++) {
    Ring[(Cursor + i) % MATISSE_MATS_RING_SZ] = Buffer[i];
  }
  Hdr[1] = (UINT32)((Cursor + NumberOfBytes) % MATISSE_MATS_RING_SZ);
  Hdr[2] = (UINT32)(Total + NumberOfBytes);
  MemoryFence ();

  /* 强制将 MATS 头部与环形新增字节刷入 DRAM (PoC)，确保热复位不丢失 */
  WriteBackDataCacheRange ((VOID *)(UINTN)Hdr, 64U);
  if (NumberOfBytes >= MATISSE_MATS_RING_SZ) {
    WriteBackDataCacheRange ((VOID *)(UINTN)Ring, MATISSE_MATS_RING_SZ);
  } else if (Cursor + NumberOfBytes <= MATISSE_MATS_RING_SZ) {
    WriteBackDataCacheRange ((VOID *)(UINTN)(Ring + Cursor), NumberOfBytes);
  } else {
    Chunk = MATISSE_MATS_RING_SZ - Cursor;
    WriteBackDataCacheRange ((VOID *)(UINTN)(Ring + Cursor), Chunk);
    WriteBackDataCacheRange ((VOID *)(UINTN)Ring, NumberOfBytes - Chunk);
  }
}

STATIC
VOID
FbPutChar (
  IN CHAR8  Ch
  )
{
  UINT32  Width  = FixedPcdGet32 (PcdMatisseFbWidth);
  UINT32  Height = FixedPcdGet32 (PcdMatisseFbHeight);

  if (Ch == '\r') {
    mCurX = MARGIN_X;
    return;
  }

  if (Ch == '\n') {
    mCurX  = MARGIN_X;
    mCurY += CHAR_ADV_Y;
    if (mCurY + CHAR_ADV_Y >= Height - MARGIN_BOTTOM) {
      FbFillRect (0, HEADER_H, Width, Height - HEADER_H, BG_COLOR);
      mCurY = HEADER_H + 12U;
    }
    return;
  }

  if (mCurX + CHAR_ADV_X >= Width - MARGIN_X) {
    mCurX  = MARGIN_X;
    mCurY += CHAR_ADV_Y;
    if (mCurY + CHAR_ADV_Y >= Height - MARGIN_BOTTOM) {
      FbFillRect (0, HEADER_H, Width, Height - HEADER_H, BG_COLOR);
      mCurY = HEADER_H + 12U;
    }
  }

  FbDrawGlyph (mCurX, mCurY, Ch, FG_COLOR, BG_COLOR);
  mCurX += CHAR_ADV_X;
}

STATIC
VOID
FillSlotBackground64 (
  IN UINT64  SlotAddr,
  IN UINTN   SlotBytes,
  IN UINT32  Color
  )
{
  volatile UINT64  *Ptr   = (volatile UINT64 *)(UINTN)SlotAddr;
  UINT64           Packed = ((UINT64)(Color | 0xFF000000U) << 32) | (UINT64)(Color | 0xFF000000U);
  UINTN            Count  = SlotBytes / sizeof (UINT64);

  for (UINTN i = 0; i < Count; i++) {
    Ptr[i] = Packed;
  }
}

RETURN_STATUS
EFIAPI
SerialPortInitialize (
  VOID
  )
{
  volatile MATISSE_FB_SHARED_STATE  *State;
  UINT32                            Width;
  UINT32                            Height;
  UINTN                             SlotBytes;
  UINT64                            PoolBase;
  UINT64                            PoolEnd;
  CONST CHAR8                       *Banner = "Redmi K50 Pro (MT6983) - Official EDK2 UEFI";
  UINT32                            Bx;

  if (mInitialized) {
    return RETURN_SUCCESS;
  }

  State = MatisseGetFbSharedState ();
  if (State != NULL &&
      State->Magic == MATISSE_FBSTATE_MAGIC &&
      (State->Flags & MATISSE_FB_FLAG_INITED) != 0)
  {
    SyncFbBaseFromState (State);
    mCurX        = State->CurX;
    mCurY        = State->CurY;
    mInitialized = TRUE;
    return RETURN_SUCCESS;
  }

  Width     = FixedPcdGet32 (PcdMatisseFbWidth);
  Height    = FixedPcdGet32 (PcdMatisseFbHeight);
  SlotBytes = (UINTN)Width * (UINTN)Height * 4U;
  PoolBase  = FixedPcdGet64 (PcdMatisseFbPoolBase);
  PoolEnd   = PoolBase + FixedPcdGet64 (PcdMatisseFbPoolSize);

  /* 统一固定使用第一槽位 (0xFCB3F000)，接管 OVL0 与 OVL0_2L 全部活跃层并清空后两个槽位 */
  mFbBase      = FixedPcdGet64 (PcdMatisseFbBase);
  mCurX        = MARGIN_X;
  mCurY        = HEADER_H + 16U;
  mInitialized = TRUE;

  MatisseAdoptAllOverlays (mFbBase);

  for (UINT32 SlotIdx = 1; SlotIdx < 3; SlotIdx++) {
    UINT64  OtherSlot = PoolBase + (UINT64)SlotIdx * (UINT64)SlotBytes;
    if (OtherSlot != mFbBase && (OtherSlot + SlotBytes) <= PoolEnd) {
      FillSlotBackground64 (OtherSlot, SlotBytes, BG_COLOR);
    }
  }

  /* 清空当前槽位并绘制：72px 青蓝标题栏 + 36px 三等分 RGB 测试条 */
  FillSlotBackground64 (mFbBase, SlotBytes, BG_COLOR);
  FbFillRect (0, 0, Width, 72U, HDR_COLOR);
  Bx = MARGIN_X;
  for (CONST CHAR8 *p = Banner; *p != '\0'; p++) {
    FbDrawGlyph (Bx, 24U, *p, HDR_FG_COLOR, HDR_COLOR);
    Bx += CHAR_ADV_X;
  }
  FbFillRect (0,            72U, Width / 3U,               36U, 0xFFFF0000U);
  FbFillRect (Width / 3U,   72U, Width / 3U,               36U, 0xFF00FF00U);
  FbFillRect ((Width * 2U) / 3U, 72U, Width - (Width * 2U) / 3U, 36U, 0xFF0000FFU);

  if (State != NULL) {
    State->Magic            = MATISSE_FBSTATE_MAGIC;
    State->CurX             = mCurX;
    State->CurY             = mCurY;
    State->Flags            = MATISSE_FB_FLAG_INITED;
    State->ActiveFbBaseLow  = (UINT32)(mFbBase & 0xFFFFFFFFULL);
    State->ActiveFbBaseHigh = (UINT32)(mFbBase >> 32);
    State->LastFlushTick    = 0;
    MemoryFence ();
    MatisseFlushFbSharedState ();
  }

  MatisseTriggerDsiFlush ((UINTN)mFbBase, SlotBytes);
  return RETURN_SUCCESS;
}


STATIC
BOOLEAN
BufferContainsAscii (
  IN CONST UINT8  *Buffer,
  IN UINTN        Len,
  IN CONST CHAR8  *Needle
  )
{
  UINTN  NeedleLen;

  if (Buffer == NULL || Needle == NULL || *Needle == '\0') {
    return FALSE;
  }
  NeedleLen = AsciiStrLen (Needle);
  if (Len < NeedleLen) {
    return FALSE;
  }

  for (UINTN i = 0; i <= Len - NeedleLen; i++) {
    BOOLEAN  Match = TRUE;
    for (UINTN j = 0; j < NeedleLen; j++) {
      if ((CHAR8)Buffer[i + j] != Needle[j]) {
        Match = FALSE;
        break;
      }
    }
    if (Match) {
      return TRUE;
    }
  }
  return FALSE;
}

STATIC
VOID
FbShowAssertBanner (
  IN CONST UINT8  *Buffer,
  IN UINTN        NumberOfBytes
  )
{
  UINT32  Width   = FixedPcdGet32 (PcdMatisseFbWidth);
  UINT32  Margin  = 48U;
  UINT32  MaxCols = (Width > 2U * Margin) ? ((Width - 2U * Margin) / CHAR_ADV_X) : 40U;
  UINT32  X       = Margin;
  UINT32  Y       = 88U;
  UINTN   Shown   = 0;

  if (mFbBase == 0) {
    mFbBase = MatisseGetActiveFbBase ();
  }
  if (mFbBase == 0) {
    return;
  }

  /* 避开屏幕顶部圆角与居中前置摄像头挖孔，绘制于 Y=80..156 区域 */
  FbFillRect (0, 80U, Width, 76U, 0xFFAA0000U);
  for (UINTN i = 0; i < NumberOfBytes && Shown < (UINTN)(MaxCols * 2U); i++) {
    CHAR8  Ch = (CHAR8)Buffer[i];
    if (Ch == '\r' || Ch == '\n') {
      Ch = ' ';
    } else if (Ch < 0x20 || Ch > 0x7E) {
      continue;
    }
    if (X + CHAR_ADV_X >= Width - Margin) {
      if (Y >= 118U) {
        break;
      }
      X  = Margin;
      Y += CHAR_ADV_Y;
    }
    FbDrawGlyph (X, Y, Ch, 0xFFFFFFFFU, 0xFFAA0000U);
    X += CHAR_ADV_X;
    Shown++;
  }
  MatisseTriggerDsiFlush (0, 0);
}

UINTN
EFIAPI
SerialPortWrite (
  IN UINT8  *Buffer,
  IN UINTN  NumberOfBytes
  )
{
  volatile MATISSE_FB_SHARED_STATE  *State;
  BOOLEAN                           NeedFlush = FALSE;

  if (!mInitialized) {
    SerialPortInitialize ();
  }

  if (Buffer == NULL || NumberOfBytes == 0) {
    return 0;
  }

  /* 始终先落盘到 UEFI 独立 MATS 环形缓冲区 */
  MatsAppendBytes (Buffer, NumberOfBytes);

  State = MatisseGetFbSharedState ();

  if (BufferContainsAscii (Buffer, NumberOfBytes, "Exception at")) {
    UINT32  Width     = FixedPcdGet32 (PcdMatisseFbWidth);
    UINT32  Height    = FixedPcdGet32 (PcdMatisseFbHeight);
    UINTN   SlotBytes = (UINTN)Width * (UINTN)Height * 4U;

    if (mFbBase == 0) {
      mFbBase = MatisseGetActiveFbBase ();
    }
    if (State != NULL && State->Magic == MATISSE_FBSTATE_MAGIC) {
      State->Flags &= ~MATISSE_FB_FLAG_GOP_OWNED;
      State->Flags |= MATISSE_FB_FLAG_INITED;
      State->CurX   = 64U;
      State->CurY   = 180U;
      MemoryFence ();
      MatisseFlushFbSharedState ();
    }
    if (mFbBase != 0) {
      FillSlotBackground64 (mFbBase, SlotBytes, 0xFF3A0000U);
      mCurX = 64U;
      mCurY = 180U;
      FbShowAssertBanner (Buffer, NumberOfBytes);
      NeedFlush = TRUE;
    }
  } else if (BufferContainsAscii (Buffer, NumberOfBytes, "ASSERT")) {
    FbShowAssertBanner (Buffer, NumberOfBytes);
  }

  if (State != NULL &&
      State->Magic == MATISSE_FBSTATE_MAGIC &&
      (State->Flags & MATISSE_FB_FLAG_GOP_OWNED) != 0)
  {
    return NumberOfBytes;
  }

  if (State != NULL &&
      State->Magic == MATISSE_FBSTATE_MAGIC &&
      (State->Flags & MATISSE_FB_FLAG_INITED) != 0)
  {
    SyncFbBaseFromState (State);
    mCurX = State->CurX;
    mCurY = State->CurY;
  }

  for (UINTN i = 0; i < NumberOfBytes; i++) {
    FbPutChar ((CHAR8)Buffer[i]);
    if (Buffer[i] == '\n') {
      NeedFlush = TRUE;
    }
  }

  if (State != NULL && State->Magic == MATISSE_FBSTATE_MAGIC) {
    State->CurX = mCurX;
    State->CurY = mCurY;
    MemoryFence ();
    MatisseFlushFbSharedState ();
  }

  if (NeedFlush) {
    MatisseTriggerDsiFlushThrottled (33U);
  }

  return NumberOfBytes;
}

UINTN
EFIAPI
SerialPortRead (
  OUT UINT8  *Buffer,
  IN  UINTN  NumberOfBytes
  )
{
  return 0;
}

BOOLEAN
EFIAPI
SerialPortPoll (
  VOID
  )
{
  return FALSE;
}

RETURN_STATUS
EFIAPI
SerialPortSetControl (
  IN UINT32  Control
  )
{
  return RETURN_UNSUPPORTED;
}

RETURN_STATUS
EFIAPI
SerialPortGetControl (
  OUT UINT32  *Control
  )
{
  return RETURN_UNSUPPORTED;
}

RETURN_STATUS
EFIAPI
SerialPortSetAttributes (
  IN OUT UINT64              *BaudRate,
  IN OUT UINT32              *ReceiveFifoDepth,
  IN OUT UINT32              *Timeout,
  IN OUT EFI_PARITY_TYPE     *Parity,
  IN OUT UINT8               *DataBits,
  IN OUT EFI_STOP_BITS_TYPE  *StopBits
  )
{
  return RETURN_UNSUPPORTED;
}
