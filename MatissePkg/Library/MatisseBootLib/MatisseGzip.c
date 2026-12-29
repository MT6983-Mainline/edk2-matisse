// SPDX-License-Identifier: BSD-2-Clause-Patent
/** @file
  自包含 RFC1952 (Gzip) + RFC1951 (Deflate Type 0/1/2) 解压器
  同时支持 EDK2 构建与宿主机 (-DMATISSE_HOST_TEST) 单元测试
**/

#ifdef MATISSE_HOST_TEST
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

typedef int32_t   INT32;
typedef uint8_t   UINT8;
typedef uint16_t  UINT16;
typedef uint32_t  UINT32;
typedef uint64_t  UINT64;
typedef size_t    UINTN;
typedef int       EFI_STATUS;
typedef bool      BOOLEAN;

#define EFI_SUCCESS            0
#define EFI_INVALID_PARAMETER  (-1)
#define EFI_BUFFER_TOO_SMALL   (-2)
#define EFI_DEVICE_ERROR       (-3)
#define EFI_ERROR(x)           ((x) != 0)
#define CONST                  const
#define VOID                   void
#define TRUE                   true
#define FALSE                  false
#define STATIC                 static
#define IN
#define OUT
#define EFIAPI
#define ZeroMem(p, sz)         memset((p), 0, (sz))
#define CopyMem(d, s, sz)      memcpy((d), (s), (sz))
#else
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MatisseBootLib.h>
#endif

#define DEFLATE_MAX_BITS     15U
#define DEFLATE_MAX_LCODES   288U
#define DEFLATE_MAX_DCODES   32U
#define DEFLATE_FAST_BITS    9U
#define DEFLATE_FAST_SIZE    (1U << DEFLATE_FAST_BITS)
#define DEFLATE_FAST_MASK    (DEFLATE_FAST_SIZE - 1U)

typedef struct {
  CONST UINT8  *Src;
  UINTN        SrcLen;
  UINTN        BytePos;
  UINT64       BitBuf;
  UINT32       BitCount;
} BIT_STREAM;

typedef struct {
  UINT16  Count[DEFLATE_MAX_BITS + 1U];
  UINT16  Symbol[DEFLATE_MAX_LCODES];
  UINT16  FastTable[DEFLATE_FAST_SIZE];
} HUFF_TREE;

STATIC CONST UINT8  mCodelenOrder[19] = {
  16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

STATIC CONST UINT16 mLenBase[29] = {
  3, 4, 5, 6, 7, 8, 9, 10, 11, 13,
  15, 17, 19, 23, 27, 31, 35, 43, 51, 59,
  67, 83, 99, 115, 131, 163, 195, 227, 258
};

STATIC CONST UINT8  mLenExtra[29] = {
  0, 0, 0, 0, 0, 0, 0, 0, 1, 1,
  1, 1, 2, 2, 2, 2, 3, 3, 3, 3,
  4, 4, 4, 4, 5, 5, 5, 5, 0
};

STATIC CONST UINT16 mDistBase[30] = {
  1, 2, 3, 4, 5, 7, 9, 13, 17, 25,
  33, 49, 65, 97, 129, 193, 257, 385, 513, 769,
  1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
};

STATIC CONST UINT8  mDistExtra[30] = {
  0, 0, 0, 0, 1, 1, 2, 2, 3, 3,
  4, 4, 5, 5, 6, 6, 7, 7, 8, 8,
  9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};

STATIC
VOID
BsRefill (
  IN OUT BIT_STREAM  *Bs
  )
{
  while (Bs->BitCount <= 56U && Bs->BytePos < Bs->SrcLen) {
    Bs->BitBuf   |= ((UINT64)Bs->Src[Bs->BytePos++]) << Bs->BitCount;
    Bs->BitCount += 8U;
  }
}

STATIC
BOOLEAN
BsReadBits (
  IN OUT BIT_STREAM  *Bs,
  IN     UINT32      NumBits,
  OUT    UINT32      *OutVal
  )
{
  if (Bs->BitCount < NumBits) {
    BsRefill (Bs);
    if (Bs->BitCount < NumBits) {
      return FALSE;
    }
  }

  *OutVal       = (UINT32)(Bs->BitBuf & ((1ULL << NumBits) - 1ULL));
  Bs->BitBuf  >>= NumBits;
  Bs->BitCount -= NumBits;
  return TRUE;
}

STATIC
VOID
BsAlignByte (
  IN OUT BIT_STREAM  *Bs
  )
{
  UINT32  Discard = Bs->BitCount & 7U;
  if (Discard != 0) {
    Bs->BitBuf   >>= Discard;
    Bs->BitCount  -= Discard;
  }
  /* 把整字节未读的预取字节退回 BytePos 以便直接按字节读取 */
  while (Bs->BitCount >= 8U && Bs->BytePos > 0) {
    Bs->BytePos--;
    Bs->BitCount -= 8U;
  }
  Bs->BitBuf   = 0;
  Bs->BitCount = 0;
}

STATIC
UINT32
ReverseLowBits (
  IN UINT32  Code,
  IN UINT32  Len
  )
{
  UINT32  Rev = 0;

  for (UINT32 i = 0; i < Len; i++) {
    Rev   = (Rev << 1) | (Code & 1U);
    Code >>= 1;
  }
  return Rev;
}

STATIC
EFI_STATUS
BuildHuffmanTree (
  OUT HUFF_TREE    *Tree,
  IN  CONST UINT8  *Lengths,
  IN  UINT32       NumSyms
  )
{
  UINT16  Offsets[DEFLATE_MAX_BITS + 1U];
  UINT16  NextCode[DEFLATE_MAX_BITS + 1U];
  INT32   Left;
  UINT32  Code = 0;

  if (NumSyms > DEFLATE_MAX_LCODES) {
    return EFI_INVALID_PARAMETER;
  }

  ZeroMem (Tree->Count, sizeof (Tree->Count));
  ZeroMem (Tree->FastTable, sizeof (Tree->FastTable));
  for (UINT32 i = 0; i < NumSyms; i++) {
    if (Lengths[i] > DEFLATE_MAX_BITS) {
      return EFI_DEVICE_ERROR;
    }
    Tree->Count[Lengths[i]]++;
  }

  if (Tree->Count[0] == NumSyms) {
    return EFI_SUCCESS;
  }

  Left = 1;
  for (UINT32 Len = 1; Len <= DEFLATE_MAX_BITS; Len++) {
    Left <<= 1;
    Left  -= (INT32)Tree->Count[Len];
    if (Left < 0) {
      return EFI_DEVICE_ERROR;
    }
  }

  Offsets[1] = 0;
  for (UINT32 Len = 1; Len < DEFLATE_MAX_BITS; Len++) {
    Offsets[Len + 1U] = (UINT16)(Offsets[Len] + Tree->Count[Len]);
  }

  NextCode[0] = 0;
  for (UINT32 Bits = 1; Bits <= DEFLATE_MAX_BITS; Bits++) {
    Code           = (Code + Tree->Count[Bits - 1U]) << 1;
    NextCode[Bits] = (UINT16)Code;
  }

  for (UINT32 Sym = 0; Sym < NumSyms; Sym++) {
    UINT8  Len = Lengths[Sym];
    if (Len != 0) {
      Tree->Symbol[Offsets[Len]++] = (UINT16)Sym;
      if (Len <= DEFLATE_FAST_BITS) {
        UINT32  SymCode = NextCode[Len]++;
        UINT32  Rev     = ReverseLowBits (SymCode, Len);
        UINT32  Step    = 1U << Len;
        UINT16  Entry   = (UINT16)(((UINT32)Len << 12) | Sym);

        for (UINT32 Fill = Rev; Fill < DEFLATE_FAST_SIZE; Fill += Step) {
          Tree->FastTable[Fill] = Entry;
        }
      }
    }
  }

  return EFI_SUCCESS;
}

STATIC
BOOLEAN
DecodeHuffmanSymbol (
  IN OUT BIT_STREAM       *Bs,
  IN     CONST HUFF_TREE  *Tree,
  OUT    UINT32           *OutSym
  )
{
  INT32   Code  = 0;
  INT32   First = 0;
  INT32   Index = 0;
  UINT32  Bit   = 0;

  BsRefill (Bs);
  if (Bs->BitCount > 0) {
    UINT16  Fast = Tree->FastTable[Bs->BitBuf & DEFLATE_FAST_MASK];
    UINT32  FLen = (UINT32)(Fast >> 12);
    if (FLen != 0 && FLen <= Bs->BitCount) {
      *OutSym       = (UINT32)(Fast & 0x0FFFU);
      Bs->BitBuf  >>= FLen;
      Bs->BitCount -= FLen;
      return TRUE;
    }
  }

  for (UINT32 Len = 1; Len <= DEFLATE_MAX_BITS; Len++) {
    INT32  Count;
    if (!BsReadBits (Bs, 1U, &Bit)) {
      return FALSE;
    }
    Code |= (INT32)Bit;
    Count = (INT32)Tree->Count[Len];
    if (Code - Count < First) {
      *OutSym = Tree->Symbol[Index + (Code - First)];
      return TRUE;
    }
    Index += Count;
    First += Count;
    First <<= 1;
    Code  <<= 1;
  }
  return FALSE;
}

STATIC
VOID
BuildFixedTrees (
  OUT HUFF_TREE  *LitTree,
  OUT HUFF_TREE  *DistTree
  )
{
  UINT8   Lengths[DEFLATE_MAX_LCODES];
  UINT32  i;

  for (i = 0; i < 144U; i++)   Lengths[i] = 8U;
  for (;      i < 256U; i++)   Lengths[i] = 9U;
  for (;      i < 280U; i++)   Lengths[i] = 7U;
  for (;      i < 288U; i++)   Lengths[i] = 8U;
  BuildHuffmanTree (LitTree, Lengths, 288U);

  for (i = 0; i < 32U; i++)    Lengths[i] = 5U;
  BuildHuffmanTree (DistTree, Lengths, 32U);
}

STATIC
EFI_STATUS
DecodeHuffmanBlock (
  IN OUT BIT_STREAM       *Bs,
  IN     CONST HUFF_TREE  *LitTree,
  IN     CONST HUFF_TREE  *DistTree,
  OUT    UINT8            *Dst,
  IN     UINTN            DstCap,
  IN OUT UINTN            *OutPos
  )
{
  for (;;) {
    UINT32  Sym = 0;
    if (!DecodeHuffmanSymbol (Bs, LitTree, &Sym)) {
      return EFI_DEVICE_ERROR;
    }

    if (Sym < 256U) {
      if (*OutPos >= DstCap) {
        return EFI_BUFFER_TOO_SMALL;
      }
      Dst[(*OutPos)++] = (UINT8)Sym;
    } else if (Sym == 256U) {
      return EFI_SUCCESS;
    } else {
      UINT32  LenIdx = Sym - 257U;
      UINT32  Extra  = 0;
      UINT32  Len;
      UINT32  DistSym = 0;
      UINT32  Dist;
      UINTN   Pos;

      if (LenIdx >= 29U) {
        return EFI_DEVICE_ERROR;
      }
      if (mLenExtra[LenIdx] > 0 && !BsReadBits (Bs, mLenExtra[LenIdx], &Extra)) {
        return EFI_DEVICE_ERROR;
      }
      Len = mLenBase[LenIdx] + Extra;

      if (!DecodeHuffmanSymbol (Bs, DistTree, &DistSym) || DistSym >= 30U) {
        return EFI_DEVICE_ERROR;
      }
      Extra = 0;
      if (mDistExtra[DistSym] > 0 && !BsReadBits (Bs, mDistExtra[DistSym], &Extra)) {
        return EFI_DEVICE_ERROR;
      }
      Dist = mDistBase[DistSym] + Extra;

      Pos = *OutPos;
      if (Dist == 0 || (UINTN)Dist > Pos) {
        return EFI_DEVICE_ERROR;
      }
      if (Pos + (UINTN)Len > DstCap) {
        return EFI_BUFFER_TOO_SMALL;
      }

      if ((UINTN)Dist >= (UINTN)Len && Len >= 8U) {
        CopyMem (Dst + Pos, Dst + Pos - (UINTN)Dist, (UINTN)Len);
      } else {
        /* 严格逐字节前向拷贝，正确处理重叠回溯 (Dist < Len) */
        for (UINT32 k = 0; k < Len; k++) {
          Dst[Pos + k] = Dst[Pos + k - (UINTN)Dist];
        }
      }
      *OutPos = Pos + (UINTN)Len;
    }
  }
}

STATIC
EFI_STATUS
DecodeDynamicTrees (
  IN OUT BIT_STREAM  *Bs,
  OUT    HUFF_TREE   *LitTree,
  OUT    HUFF_TREE   *DistTree
  )
{
  UINT32     HLit  = 0;
  UINT32     HDist = 0;
  UINT32     HCLen = 0;
  UINT8      CodeLenLengths[19];
  UINT8      AllLengths[DEFLATE_MAX_LCODES + DEFLATE_MAX_DCODES];
  HUFF_TREE  CodeLenTree;
  UINT32     Total;
  UINT32     Idx = 0;
  EFI_STATUS Status;

  if (!BsReadBits (Bs, 5U, &HLit) ||
      !BsReadBits (Bs, 5U, &HDist) ||
      !BsReadBits (Bs, 4U, &HCLen))
  {
    return EFI_DEVICE_ERROR;
  }

  HLit  += 257U;
  HDist += 1U;
  HCLen += 4U;
  if (HLit > DEFLATE_MAX_LCODES || HDist > DEFLATE_MAX_DCODES) {
    return EFI_DEVICE_ERROR;
  }

  ZeroMem (CodeLenLengths, sizeof (CodeLenLengths));
  for (UINT32 i = 0; i < HCLen; i++) {
    UINT32  V = 0;
    if (!BsReadBits (Bs, 3U, &V)) {
      return EFI_DEVICE_ERROR;
    }
    CodeLenLengths[mCodelenOrder[i]] = (UINT8)V;
  }

  Status = BuildHuffmanTree (&CodeLenTree, CodeLenLengths, 19U);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Total = HLit + HDist;
  ZeroMem (AllLengths, sizeof (AllLengths));
  while (Idx < Total) {
    UINT32  Sym = 0;
    UINT32  Rep = 0;
    UINT8   Val = 0;

    if (!DecodeHuffmanSymbol (Bs, &CodeLenTree, &Sym)) {
      return EFI_DEVICE_ERROR;
    }

    if (Sym < 16U) {
      AllLengths[Idx++] = (UINT8)Sym;
    } else {
      if (Sym == 16U) {
        if (Idx == 0 || !BsReadBits (Bs, 2U, &Rep)) {
          return EFI_DEVICE_ERROR;
        }
        Rep += 3U;
        Val  = AllLengths[Idx - 1U];
      } else if (Sym == 17U) {
        if (!BsReadBits (Bs, 3U, &Rep)) {
          return EFI_DEVICE_ERROR;
        }
        Rep += 3U;
        Val  = 0U;
      } else if (Sym == 18U) {
        if (!BsReadBits (Bs, 7U, &Rep)) {
          return EFI_DEVICE_ERROR;
        }
        Rep += 11U;
        Val  = 0U;
      } else {
        return EFI_DEVICE_ERROR;
      }

      if (Idx + Rep > Total) {
        return EFI_DEVICE_ERROR;
      }
      while (Rep-- > 0) {
        AllLengths[Idx++] = Val;
      }
    }
  }

  if (AllLengths[256] == 0) {
    return EFI_DEVICE_ERROR;
  }

  Status = BuildHuffmanTree (LitTree, AllLengths, HLit);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  return BuildHuffmanTree (DistTree, &AllLengths[HLit], HDist);
}

STATIC
UINT32
ComputeCrc32 (
  IN CONST UINT8  *Buf,
  IN UINTN        Len
  )
{
  STATIC UINT32   mCrcTable[256];
  STATIC BOOLEAN  mCrcTableReady = FALSE;
  UINT32          Crc            = 0xFFFFFFFFU;

  if (!mCrcTableReady) {
    for (UINT32 n = 0; n < 256U; n++) {
      UINT32  c = n;
      for (UINT32 k = 0; k < 8U; k++) {
        c = ((c & 1U) != 0) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
      }
      mCrcTable[n] = c;
    }
    mCrcTableReady = TRUE;
  }

  for (UINTN i = 0; i < Len; i++) {
    Crc = mCrcTable[(Crc ^ Buf[i]) & 0xFFU] ^ (Crc >> 8);
  }
  return ~Crc;
}

EFI_STATUS
EFIAPI
MatisseGzipDecompress (
  IN  CONST UINT8  *Src,
  IN  UINTN        SrcLen,
  OUT UINT8        *Dst,
  IN  UINTN        DstCap,
  OUT UINTN        *OutLen
  )
{
  UINTN       Pos;
  UINT8       Flags;
  BIT_STREAM  Bs;
  UINTN       OutPos = 0;
  EFI_STATUS  Status;
  UINT32      BFinal = 0;

  if (Src == NULL || Dst == NULL || OutLen == NULL || SrcLen < 18U) {
    return EFI_INVALID_PARAMETER;
  }

  if (Src[0] != 0x1FU || Src[1] != 0x8BU || Src[2] != 0x08U) {
    return EFI_INVALID_PARAMETER;
  }

  Flags = Src[3];
  Pos   = 10U;

  if ((Flags & 0xE0U) != 0) {
    return EFI_DEVICE_ERROR;
  }
  if ((Flags & 0x04U) != 0) {
    UINT16  XLen;
    if (Pos + 2U > SrcLen) return EFI_DEVICE_ERROR;
    XLen = (UINT16)Src[Pos] | ((UINT16)Src[Pos + 1U] << 8);
    Pos += 2U + (UINTN)XLen;
  }
  if ((Flags & 0x08U) != 0) {
    while (Pos < SrcLen && Src[Pos] != 0) Pos++;
    Pos++;
  }
  if ((Flags & 0x10U) != 0) {
    while (Pos < SrcLen && Src[Pos] != 0) Pos++;
    Pos++;
  }
  if ((Flags & 0x02U) != 0) {
    Pos += 2U;
  }

  if (Pos + 8U > SrcLen) {
    return EFI_DEVICE_ERROR;
  }

  Bs.Src      = Src;
  Bs.SrcLen   = SrcLen;
  Bs.BytePos  = Pos;
  Bs.BitBuf   = 0;
  Bs.BitCount = 0;

  do {
    UINT32     BType = 0;
    HUFF_TREE  LitTree;
    HUFF_TREE  DistTree;

    if (!BsReadBits (&Bs, 1U, &BFinal) || !BsReadBits (&Bs, 2U, &BType)) {
      return EFI_DEVICE_ERROR;
    }

    if (BType == 0U) {
      UINT16  Len;
      UINT16  NLen;

      BsAlignByte (&Bs);
      if (Bs.BytePos + 4U > Bs.SrcLen) {
        return EFI_DEVICE_ERROR;
      }
      Len  = (UINT16)Bs.Src[Bs.BytePos] | ((UINT16)Bs.Src[Bs.BytePos + 1U] << 8);
      NLen = (UINT16)Bs.Src[Bs.BytePos + 2U] | ((UINT16)Bs.Src[Bs.BytePos + 3U] << 8);
      Bs.BytePos += 4U;
      if ((UINT16)(Len ^ 0xFFFFU) != NLen || Bs.BytePos + Len > Bs.SrcLen) {
        return EFI_DEVICE_ERROR;
      }
      if (OutPos + Len > DstCap) {
        return EFI_BUFFER_TOO_SMALL;
      }
      CopyMem (Dst + OutPos, Bs.Src + Bs.BytePos, (UINTN)Len);
      OutPos     += (UINTN)Len;
      Bs.BytePos += (UINTN)Len;
    } else if (BType == 1U) {
      BuildFixedTrees (&LitTree, &DistTree);
      Status = DecodeHuffmanBlock (&Bs, &LitTree, &DistTree, Dst, DstCap, &OutPos);
      if (EFI_ERROR (Status)) {
        return Status;
      }
    } else if (BType == 2U) {
      Status = DecodeDynamicTrees (&Bs, &LitTree, &DistTree);
      if (EFI_ERROR (Status)) {
        return Status;
      }
      Status = DecodeHuffmanBlock (&Bs, &LitTree, &DistTree, Dst, DstCap, &OutPos);
      if (EFI_ERROR (Status)) {
        return Status;
      }
    } else {
      return EFI_DEVICE_ERROR;
    }
  } while (BFinal == 0);

  BsAlignByte (&Bs);
  if (Bs.BytePos + 8U <= SrcLen) {
    UINT32  ExpCrc = (UINT32)Bs.Src[Bs.BytePos] |
                     ((UINT32)Bs.Src[Bs.BytePos + 1U] << 8) |
                     ((UINT32)Bs.Src[Bs.BytePos + 2U] << 16) |
                     ((UINT32)Bs.Src[Bs.BytePos + 3U] << 24);
    UINT32  ExpLen = (UINT32)Bs.Src[Bs.BytePos + 4U] |
                     ((UINT32)Bs.Src[Bs.BytePos + 5U] << 8) |
                     ((UINT32)Bs.Src[Bs.BytePos + 6U] << 16) |
                     ((UINT32)Bs.Src[Bs.BytePos + 7U] << 24);
    if (ExpLen != (UINT32)(OutPos & 0xFFFFFFFFU)) {
      return EFI_DEVICE_ERROR;
    }
    if (ExpCrc != ComputeCrc32 (Dst, OutPos)) {
      return EFI_DEVICE_ERROR;
    }
  }

  *OutLen = OutPos;
  return EFI_SUCCESS;
}
