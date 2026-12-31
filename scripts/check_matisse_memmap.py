#!/usr/bin/env python3
"""
Redmi K50 Pro (matisse / MT6983) UEFI 内存布局离线安全校验脚本。
解析实机 runtime_fdt.dts 中所有 reserved-memory 区间，断言规划的 UEFI 区域
严格落在 8 GiB DRAM 内，且与 46 项保留区、mb_kernel、mb_dtb 零字节重叠。
"""

import re
import sys
from pathlib import Path

FDT_DTS = Path("/home/cjh/workspace/MT6983-Mainline/device-dump/runtime_fdt.dts")

DRAM_START = 0x40000000
DRAM_END = 0x240000000  # 8 GiB (0x40000000 + 0x200000000)

# 规划分配给 Matisse UEFI 的区域
UEFI_REGIONS = [
    ("UEFI_FD",         0x51000000, 0x51800000),   # 8 MiB
    ("UEFI_STACK_HEAP", 0x51800000, 0x51A00000),   # 2 MiB
    ("UEFI_LOW_RAM",    0x51A00000, 0x62F00000),   # 277 MiB
    ("UEFI_HIGH_RAM",   0x100000000, 0x22F000000), # 4.73 GiB
]

# LK 自身固定占用窗口
LK_RESERVED = [
    ("lk_mb_kernel", 0x40000000, 0x47C80000),
    ("lk_mb_dtb",    0x47C80000, 0x48080000),
]


def parse_reserved_memory(dts_path: Path):
    txt = dts_path.read_text(encoding="utf-8", errors="ignore")
    m = re.search(r"reserved-memory\s*\{(.*?)\n\t\};", txt, re.S)
    if not m:
        raise RuntimeError(f"未能在 {dts_path} 中找到 reserved-memory 节点")

    regions = []
    for name, body in re.findall(r"([a-zA-Z0-9_@,-]+)\s*\{([^}]*)\}", m.group(1), re.S):
        r = re.search(r"reg\s*=\s*<([^>]+)>", body)
        if not r:
            continue
        nums = [int(x, 0) for x in r.group(1).split()]
        if len(nums) >= 4:
            base = (nums[0] << 32) | nums[1]
            size = (nums[2] << 32) | nums[3]
            regions.append((name, base, base + size))
    return regions


def overlaps(a_start, a_end, b_start, b_end):
    return max(a_start, b_start) < min(a_end, b_end)


def main():
    reserved = parse_reserved_memory(FDT_DTS)
    print(f"已解析实机 reserved-memory 条目数: {len(reserved)}")
    if len(reserved) < 40:
        print(f"错误: 解析到的保留区数量异常少 ({len(reserved)})", file=sys.stderr)
        return 1

    # 核对关键调试窗口与显示窗口
    res_map = {name: (s, e) for name, s, e in reserved}
    pstore = res_map.get("mblock-11-pstore")
    fb = res_map.get("mblock-14-framebuffer")
    assert pstore == (0x48090000, 0x48090000 + 0xE0000), f"pstore 实测偏差: {pstore}"
    assert fb == (0xFCB3F000, 0xFCB3F000 + 0x34C0000), f"framebuffer 实测偏差: {fb}"
    print(f"[OK] pstore 核对一致: 0x{pstore[0]:x}..0x{pstore[1]:x} (size 0x{pstore[1]-pstore[0]:x})")
    print(f"[OK] framebuffer 核对一致: 0x{fb[0]:x}..0x{fb[1]:x} (size 0x{fb[1]-fb[0]:x})")

    all_protected = reserved + LK_RESERVED

    # 检查边界与重叠
    errors = 0
    for uname, ustart, uend in UEFI_REGIONS:
        if ustart < DRAM_START or uend > DRAM_END or ustart >= uend:
            print(f"[FAIL] {uname} (0x{ustart:x}..0x{uend:x}) 超出 8 GiB DRAM 范围!", file=sys.stderr)
            errors += 1
            continue
        for rname, rstart, rend in all_protected:
            if overlaps(ustart, uend, rstart, rend):
                print(
                    f"[FAIL] {uname} (0x{ustart:x}..0x{uend:x}) 与保护区 {rname} (0x{rstart:x}..0x{rend:x}) 重叠!",
                    file=sys.stderr,
                )
                errors += 1
        print(f"[OK] {uname:<16s} 0x{ustart:09x}..0x{uend:09x} ({(uend-ustart)/1048576:7.2f} MiB) -> 0 重叠")

    if errors:
        return 1
    print("MATISSE_MEMMAP_CHECK_PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
