#!/usr/bin/env bash
set -euo pipefail

UEFI_ROOT="/home/cjh/workspace/MT6983-Mainline/uefi"
EDK2_DIR="$UEFI_ROOT/edk2"
PKG_DIR="$UEFI_ROOT/MatissePkg"
DEPS_BIN="$UEFI_ROOT/.local-deps/usr/bin"
MKBOOTIMG="/home/cjh/workspace/MT6983-Mainline/scripts/tools/mkbootimg/mkbootimg.py"
UNPACK="/home/cjh/workspace/MT6983-Mainline/scripts/tools/mkbootimg/unpack_bootimg.py"
MAINLINE_RD="/home/cjh/workspace/MT6983-Mainline/initramfs_phase2a/initramfs_phase2a.cpio.lz4"
if [ -f "/home/cjh/workspace/MT6983-Mainline/out/boot_matisse_7.3_uefi_payload.img" ]; then
  MAINLINE_BOOT_IMG="/home/cjh/workspace/MT6983-Mainline/out/boot_matisse_7.3_uefi_payload.img"
else
  MAINLINE_BOOT_IMG="/mnt/e/xiaomi/MT6983-Mainline/out/boot_matisse_7.3_shell.img"
fi
OUT_IMG="/home/cjh/workspace/MT6983-Mainline/out/boot_matisse_uefi.img"
WIN_OUT="/mnt/e/xiaomi/MT6983-Mainline/out/boot_matisse_uefi.img"
MEMMAP_CHK="$UEFI_ROOT/scripts/check_matisse_memmap.py"

export WORKSPACE="$UEFI_ROOT"
export PACKAGES_PATH="$UEFI_ROOT:$EDK2_DIR"
export EDK_TOOLS_PATH="$EDK2_DIR/BaseTools"
export CONF_PATH="$UEFI_ROOT/Conf"
export GCC_AARCH64_PREFIX="aarch64-linux-gnu-"
export IASL_PREFIX="$DEPS_BIN/"
export PATH="$DEPS_BIN:$EDK_TOOLS_PATH/BinWrappers/PosixLike:$PATH"

mkdir -p "$CONF_PATH" "$UEFI_ROOT/Build" /home/cjh/workspace/MT6983-Mainline/out /mnt/e/xiaomi/MT6983-Mainline/out

# 1. 验证上游 edk2 仓库干净，绝无本地修改
EDK_DIRTY=$(git -C "$EDK2_DIR" status --short)
if [ -n "$EDK_DIRTY" ]; then
  echo "ERROR: edk2 upstream working tree is dirty!"
  echo "$EDK_DIRTY"
  exit 1
fi

# 2. 编译 MatissePkg
set +u
source "$EDK2_DIR/edksetup.sh" >/dev/null 2>&1 || true
set -u
build -p MatissePkg/MatissePkg.dsc -a AARCH64 -t GCC -b DEBUG -n "$(nproc)"

FD_FILE="$WORKSPACE/Build/Matisse/DEBUG_GCC/FV/MATISSE_EFI.fd"
FD_SZ=$(stat -c%s "$FD_FILE")
echo "MATISSE_EFI.fd size: $FD_SZ bytes (slot limit 4194304)"
test "$FD_SZ" -le 4194304

# 3. 编译 BootShim
make -C "$PKG_DIR/BootShim" clean
make -C "$PKG_DIR/BootShim" UEFI_BASE=0x51000000 UEFI_SIZE=0x00400000
RELOC=$(aarch64-linux-gnu-readelf -r "$PKG_DIR/BootShim/BootShim.elf")
echo "$RELOC" | grep -q "There are no relocations in this file."
SHIM_SZ=$(stat -c%s "$PKG_DIR/BootShim/BootShim.bin")
echo "BootShim.bin size: $SHIM_SZ bytes"
test "$SHIM_SZ" -gt 64 -a "$SHIM_SZ" -lt 4096 -a $((SHIM_SZ % 16)) -eq 0
aarch64-linux-gnu-objdump -D -b binary -m aarch64 --start-address=0 --stop-address=0x20 "$FD_FILE" | grep -E "0:\s+.*\bb\b"

# 4. 拼接 BootShim + FD -> gzip -> Android Boot v4
SHIMMED="/tmp/matisse_uefi_shimmed.bin"
cat "$PKG_DIR/BootShim/BootShim.bin" "$FD_FILE" > "$SHIMMED"
gzip -9 -n -c "$SHIMMED" > /tmp/matisse_uefi.gz

python3 "$MKBOOTIMG" \
  --header_version 4 \
  --os_version 12.0.0 \
  --os_patch_level 2024-09 \
  --kernel /tmp/matisse_uefi.gz \
  --ramdisk "$MAINLINE_RD" \
  --output "$OUT_IMG"

IMG_SZ=$(stat -c%s "$OUT_IMG")
echo "UEFI base boot image size: $IMG_SZ bytes (slot offset limit 8388608)"
test "$IMG_SZ" -le 8388608

# 5. 在偏移 0x00800000 (8 MiB) 嵌入主线 Linux 7.3 载荷，并做双载荷逐字节断言
test -f "$MAINLINE_BOOT_IMG"
python3 - << PY
from pathlib import Path
out_p = Path("$OUT_IMG")
ml_p  = Path("$MAINLINE_BOOT_IMG")
uefi_bytes = out_p.read_bytes()
ml_bytes   = ml_p.read_bytes()
assert len(uefi_bytes) <= 0x800000
assert ml_bytes[:8] == b"ANDROID!"
combined = uefi_bytes + b"\x00" * (0x800000 - len(uefi_bytes)) + ml_bytes
assert len(combined) < 67108864, f"Combined boot_a size {len(combined)} >= 64 MiB!"
out_p.write_bytes(combined)
print(f"Combined boot_matisse_uefi.img size: {len(combined)} bytes ({len(combined)/1048576:.2f} MiB / 64 MiB)")
PY

rm -rf /tmp/verify_uefi_unpack
python3 "$UNPACK" --boot_img "$OUT_IMG" --out /tmp/verify_uefi_unpack
gzip -dc /tmp/verify_uefi_unpack/kernel > /tmp/verify_uefi_kernel.bin
cmp -s "$SHIMMED" /tmp/verify_uefi_kernel.bin
echo "解包解压 UEFI kernel 与 shimmed EDK2 镜像逐字节一致！"

python3 - << PY
from pathlib import Path
out_bytes = Path("$OUT_IMG").read_bytes()
ml_bytes  = Path("$MAINLINE_BOOT_IMG").read_bytes()
assert out_bytes[0x800000 : 0x800000 + len(ml_bytes)] == ml_bytes
print("偏移 +8MiB 主线 Linux 7.3 载荷逐字节一致！")
PY

hexdump -C -n 64 "$SHIMMED"
python3 -c '
import struct, sys
d = open(sys.argv[1], "rb").read(64)
assert d[0:4] == b"MZ@\xfa", f"Bad ARM64 header magic: {d[0:4]!r}"
assert d[0x38:0x3c] == b"ARMd", f"Bad ARM64 magic2: {d[0x38:0x3c]!r}"
print("Verified BootShim ARM64 header MZ@\xfa + ARMd")
' "$SHIMMED"

cp "$OUT_IMG" "$WIN_OUT"
rm -rf "$SHIMMED" /tmp/matisse_uefi.gz /tmp/verify_uefi_unpack /tmp/verify_uefi_kernel.bin

python3 "$MEMMAP_CHK"
test -z "$(git -C "$EDK2_DIR" status --short)"
echo "BUILD_AND_VERIFY_MATISSE_UEFI_OK"
