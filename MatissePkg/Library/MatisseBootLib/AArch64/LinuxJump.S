// SPDX-License-Identifier: BSD-2-Clause-Patent
/** @file
  ARM64 Linux 移交零栈依赖跳板
  IN: x0 = FdtPa, x1 = KernelEntry
**/

#include <AsmMacroLib.h>

ASM_FUNC(MatisseJumpToLinuxAsm)
  mov   x19, x0
  mov   x20, x1

  msr   daifset, #0xf
  msr   cntp_ctl_el0, xzr
  msr   cntv_ctl_el0, xzr
  dsb   sy
  isb

  mrs   x2, CurrentEL
  cmp   x2, #8
  b.eq  2f

1:
  mrs   x2, sctlr_el1
  bic   x2, x2, #(1 << 0)
  bic   x2, x2, #(1 << 2)
  bic   x2, x2, #(1 << 12)
  msr   sctlr_el1, x2
  tlbi  vmalle1
  b     3f

2:
  mrs   x2, sctlr_el2
  bic   x2, x2, #(1 << 0)
  bic   x2, x2, #(1 << 2)
  bic   x2, x2, #(1 << 12)
  msr   sctlr_el2, x2
  tlbi  alle2

3:
  dsb   sy
  isb
  ic    iallu
  dsb   sy
  isb

  mov   x0, x19
  mov   x1, xzr
  mov   x2, xzr
  mov   x3, xzr
  br    x20
