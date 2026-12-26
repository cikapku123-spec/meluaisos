# Meluis OS 17 - Build system
# Requires: x86_64-elf-gcc (or clang) + ld/lld, nasm not required (uses GAS .S), xorriso, curl
# On Ubuntu/WSL: sudo apt install build-essential xorriso mtools qemu-system-x86

CC      ?= x86_64-elf-gcc
LD      ?= x86_64-elf-ld
AS      ?= x86_64-elf-as

# Fallback to clang/lld if cross gcc not found (set CC=clang LD=ld.lld manually)
CFLAGS  := -std=gnu11 -ffreestanding -fno-stack-protector -fno-stack-check \
           -fno-lto -fno-pie -fno-pic -m64 -march=x86-64 -mno-80387 -mno-mmx \
           -mno-sse -mno-sse2 -mno-red-zone -mcmodel=kernel -MMD -MP \
           -Wall -Wextra -O2 -I./src

LDFLAGS := -nostdlib -static -z max-page-size=0x1000 -T linker.ld

C_SRCS  := src/main.c
S_SRCS  := src/isr.S
OBJS    := $(C_SRCS:.c=.o) $(S_SRCS:.S=.o)

KERNEL  := iso_root/boot/kernel.elf
ISO     := meluis-os17.iso

.PHONY: all clean iso run run-uefi

all: $(KERNEL)

$(KERNEL): $(OBJS) linker.ld | iso_root/boot
	$(LD) $(LDFLAGS) -o $@ $(OBJS)

iso_root/boot:
	mkdir -p iso_root/boot/limine

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

%.o: %.S
	$(CC) $(CFLAGS) -c $< -o $@

iso: $(ISO)

$(ISO): $(KERNEL)
	mkdir -p iso_root/boot/limine
	cp limine.conf iso_root/boot/limine/limine.conf
	@if [ ! -d limine-bin ]; then \
		echo "Downloading Limine v8.x-binary..."; \
		git clone https://github.com/limine-bootloader/limine.git --branch=v8.x-binary --depth=1 limine-bin; \
		$(MAKE) -C limine-bin; \
	fi
	cp limine-bin/limine-bios.sys limine-bin/limine-bios-cd.bin \
	   limine-bin/limine-uefi-cd.bin iso_root/boot/limine/
	mkdir -p iso_root/EFI/BOOT
	cp limine-bin/BOOTX64.EFI iso_root/EFI/BOOT/BOOTX64.EFI
	cp limine-bin/BOOTIA32.EFI iso_root/EFI/BOOT/BOOTIA32.EFI
	xorriso -as mkisofs -b boot/limine/limine-bios-cd.bin \
		-no-emul-boot -boot-load-size 4 -boot-info-table \
		--efi-boot boot/limine/limine-uefi-cd.bin \
		-efi-boot-part --efi-boot-image --protective-msdos-label \
		iso_root -o $(ISO)
	./limine-bin/limine bios-install $(ISO)
	@echo "Built $(ISO)"

run: $(ISO)
	qemu-system-x86_64 -M q35 -m 256M -cdrom $(ISO) -serial stdio

run-uefi: $(ISO)
	qemu-system-x86_64 -M q35 -m 256M -bios /usr/share/OVMF/OVMF_CODE.fd -cdrom $(ISO) -serial stdio

clean:
	rm -f $(OBJS) $(C_SRCS:.c=.d) $(KERNEL) $(ISO)
	rm -rf iso_root
