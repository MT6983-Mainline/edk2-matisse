# UEFI Firmware for Xiaomi Redmi K50 Pro (`matisse` / MediaTek MT6983)

`MatissePkg` UEFI platform support and dual-payload boot build scripts for Xiaomi Redmi K50 Pro (`matisse` / MediaTek MT6983).

## Compatibility
- **Memory**: 8 GB / 12 GB / 16 GB (passes LK FDT directly to Linux for dynamic memory and high reserved-memory detection).
- **Partitions**: Dynamic GPT lookup for `boot_a`, `boot_b`, and `vendor_boot_a`.
- **Android dual-boot**: Assumes active slot **`_a`** and boots Android from **`boot_b` + `vendor_boot_a`**. Supports Gzip and uncompressed Android GKI kernels (LZ4 Android kernels are not yet supported).

## Build
```bash
git submodule update --init --recursive
./scripts/build_matisse_uefi.sh
```
