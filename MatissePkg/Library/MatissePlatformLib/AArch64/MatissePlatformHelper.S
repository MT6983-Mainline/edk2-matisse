// SPDX-License-Identifier: BSD-2-Clause-Patent
// Redmi K50 Pro (matisse / MT6983) SEC 早期硬件动作

#include <AsmMacroLib.h>

// 在建栈之前最早执行：关闭 TOPRGU (0x1C007000) 看门狗
ASM_FUNC(ArmPlatformPeiBootAction)
  MOV64 (x0, FixedPcdGet64 (PcdMatisseToprguBase))
  MOV32 (w1, 0x22000000)
  str   w1, [x0]
  dsb   sy
  ret

// 返回主核标识：MPIDR == 0 (Core 0)
ASM_FUNC(ArmPlatformIsPrimaryCore)
  MOV32 (x1, FixedPcdGet32 (PcdArmPrimaryCoreMask))
  and   x0, x0, x1
  MOV32 (x1, FixedPcdGet32 (PcdArmPrimaryCore))
  cmp   x0, x1
  cset  x0, eq
  ret

// 从 MPIDR_EL1 计算线性核号 (MT6983: Aff1 = 0..7, Aff0 = 0)
ASM_FUNC(ArmPlatformGetCorePosition)
  ubfx  x0, x0, #8, #8
  ret

// 返回主核 MPIDR
ASM_FUNC(ArmPlatformGetPrimaryCoreMpId)
  MOV32 (w0, FixedPcdGet32 (PcdArmPrimaryCore))
  ret
