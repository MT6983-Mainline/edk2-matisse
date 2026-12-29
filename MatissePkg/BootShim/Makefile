CROSS   ?= aarch64-linux-gnu-
CC      := $(CROSS)gcc
OBJCOPY := $(CROSS)objcopy
READELF := $(CROSS)readelf

UEFI_BASE ?= 0x51000000
UEFI_SIZE ?= 0x00400000

all: BootShim.bin

BootShim.elf: BootShim.S
	$(CC) -ffreestanding -nostdlib -fPIE -fvisibility=hidden -mgeneral-regs-only \
		-DUEFI_BASE=$(UEFI_BASE) -DUEFI_SIZE=$(UEFI_SIZE) \
		-Wl,-Ttext=0x40000000 -Wl,-e,_Head -Wl,--build-id=none -Wl,--no-dynamic-linker -static $< -o $@

BootShim.bin: BootShim.elf
	$(OBJCOPY) -O binary -R .note* -R .comment $< $@
	$(READELF) -r $<

clean:
	rm -f BootShim.elf BootShim.bin
