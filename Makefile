# SPDX-License-Identifier: GPL-2.0-only
.DELETE_ON_ERROR:
CC := gcc
LD := ld
OBJCOPY := objcopy
QEMU ?= qemu-system-x86_64
DISK ?= data.img
CFLAGS := -std=c11 -Os -Wall -Wextra -m64 -mno-red-zone -mgeneral-regs-only \
          -ffreestanding -fno-builtin -fno-stack-protector -fno-pie -fno-pic \
          -fno-asynchronous-unwind-tables -fno-unwind-tables -fcf-protection=none \
          -I. -MMD -MP
OBJECTS := build/boot.o build/kernel.o build/string.o build/fs.o build/shell.o
VM := $(QEMU) -machine pc -m 32M -boot order=d -cdrom build/usherb.iso \
      -drive file=$(DISK),format=raw,if=ide,index=0 -nic none -monitor none

.PHONY: all clean run run-serial test
all: build/usherb.iso $(DISK)

build:
	mkdir -p $@

build/%.o: %.c Makefile | build
	$(CC) $(CFLAGS) -c $< -o $@

build/boot.o: boot.S Makefile | build
	$(CC) -m64 -c $< -o $@

build/kernel.elf: $(OBJECTS) link.ld
	$(LD) -m elf_x86_64 --build-id=none -nostdlib -T link.ld -o $@ $(OBJECTS)

build/kernel.bin: build/kernel.elf
	$(OBJCOPY) -O binary $< $@
	wc -c $@

# BIOS loads 64 virtual 512-byte sectors directly at 0x7c00.
build/usherb.iso: build/kernel.bin
	mkdir -p build/iso
	cp $< build/iso/boot.bin
	test "$$(wc -c < build/iso/boot.bin)" -le 32768
	truncate -s 32768 build/iso/boot.bin
	xorriso -as mkisofs -quiet -V USHERB -no-pad -b boot.bin -no-emul-boot \
	    -boot-load-size 64 -o $@ build/iso

# Never overwrite or clean a persistent disk.
$(DISK):
	sh mkfs.sh "$@"

run: all
	$(VM) -serial stdio

run-serial: all
	$(VM) -display none -serial stdio

test: build/usherb.iso
	python3 tests/boot.py

clean:
	rm -rf build

-include $(OBJECTS:.o=.d)
