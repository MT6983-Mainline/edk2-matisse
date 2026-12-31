/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Redmi K50 Pro (matisse / MT6983) BootShim：保存 LK FDT，置 fastboot 回落标志并重定位 UEFI FD */

.text
.global _Head

_Head:
    /* 标准 64 字节 ARM64 Linux Image Header (text_offset = 0) */
    .word   0xfa405a4d                      /* "MZ@\xfa" */
    b       _Start                          /* code1 */
    .quad   0x0                             /* text_offset = 0 */
    .quad   0x00600000                      /* image_size = 6 MiB */
    .quad   0xA                             /* flags: LE, 4K page */
    .quad   0x0                             /* res2 */
    .quad   0x0                             /* res3 */
    .quad   0x0                             /* res4 */
    .ascii  "ARM\x64"                       /* magic: "ARMd" */
    .word   0x0                             /* res5 */

.balign 16
_Start:
    /* 1. 屏蔽异常与中断 */
    msr     daifset, #0xf
    isb

    /* 2. 保存 LK 传入的 FDT PA (x0) 到固定安全物理槽位 0x517FF000 并刷入 DRAM */
    movz    x9, #0xf000
    movk    x9, #0x517f, lsl #16
    str     x0, [x9]
    dc      civac, x9
    dsb     sy

    /* 3. 第一时间关闭 TOPRGU (0x1C007000) 看门狗并预置 NONRST_REG2[3:0]=0x03 (热复位回 Fastboot 防变砖) */
    movz    x10, #0x7000
    movk    x10, #0x1c00, lsl #16
    movz    w11, #0x0000
    movk    w11, #0x2200, lsl #16
    str     w11, [x10]
    ldr     w12, [x10, #0x24]
    and     w12, w12, #~0xf
    orr     w12, w12, #0x3
    str     w12, [x10, #0x24]
    dsb     sy

    /* 4. 清除本次启动前的 UEFI MATS 头部与 FB 共享状态 (0x7FFD0000 / 0x7FFD1000) */
    movz    x13, #0x0000
    movk    x13, #0x7ffd, lsl #16
    stp     xzr, xzr, [x13]
    dc      civac, x13
    add     x14, x13, #0x1000
    stp     xzr, xzr, [x14]
    stp     xzr, xzr, [x14, #0x10]
    stp     xzr, xzr, [x14, #0x20]
    dc      civac, x14
    dsb     sy

    /* 5. 将紧随其后的 UEFI FD 拷贝到 UEFI_BASE (0x51000000) */
    adr     x4, _Payload
    movz    x5, #(UEFI_BASE & 0xffff)
    movk    x5, #((UEFI_BASE >> 16) & 0xffff), lsl #16
    movz    x6, #(UEFI_SIZE & 0xffff)
    movk    x6, #((UEFI_SIZE >> 16) & 0xffff), lsl #16
    add     x7, x5, x6

    cmp     x4, x5
    b.eq    _FlushIcache

_CopyLoop:
    ldp     x2, x3, [x4], #16
    stp     x2, x3, [x5], #16
    cmp     x5, x7
    b.lo    _CopyLoop

_FlushIcache:
    /* 6. 按 Cache 行将新拷贝的代码写回 PoU 并全量无效化 I-Cache */
    movz    x5, #(UEFI_BASE & 0xffff)
    movk    x5, #((UEFI_BASE >> 16) & 0xffff), lsl #16
    mov     x2, x5
1:
    cmp     x2, x7
    b.hs    2f
    dc      cvau, x2
    add     x2, x2, #64
    b       1b
2:
    dsb     ish
    ic      iallu
    dsb     ish
    isb

    /* 7. 清零 x0..x3（避免触发 PeilessSec TransferList 误识别），跳入 UEFI FD 入口 */
    mov     x0, xzr
    mov     x1, xzr
    mov     x2, xzr
    mov     x3, xzr
    br      x5

.balign 16
_Payload:
