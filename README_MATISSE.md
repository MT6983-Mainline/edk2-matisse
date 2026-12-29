# EDK2 UEFI for Xiaomi Redmi K50 Pro (`matisse` / MediaTek MT6983)

This repository is based on upstream [`tianocore/edk2`](https://github.com/tianocore/edk2) with full commit history preserved, adding `MatissePkg` and build helpers for Xiaomi Redmi K50 Pro (`matisse` / MT6983).

## Key Features
- 4-entry UEFI boot menu with `LastBoot` persistence (Linux / Android / Fastboot / Reboot)
- LK low-slot Android boot handoff with watchdog safety
- Embedded dual-payload layout: UEFI FV at offset `0x0`, mainline Linux boot payload at offset `0x800000` (8 MiB)

## Build
```bash
git submodule update --init --recursive
./scripts/build_matisse_uefi.sh
```

See also:
- Kernel: https://github.com/MT6983-Mainline/linux
- Rootfs & userspace daemons: https://github.com/MT6983-Mainline/rootfs
- Denial apps fork: https://github.com/MT6983-Mainline/denial-apps
