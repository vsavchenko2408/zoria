# Zoria OS — збірка ядра та завантажувального образу.
#   make          — зібрати zoria.iso
#   make run      — запустити в QEMU (BIOS, 4 ГБ RAM, як на SL500)
#   make clean    — прибрати все зібране

CXX      ?= g++
LD       ?= ld
LIMINE   ?= limine

CXXFLAGS := -std=c++20 -O2 -g -Wall -Wextra \
            -ffreestanding -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit \
            -fno-stack-protector -fno-stack-check -fno-PIC -fno-pie \
            -m64 -march=x86-64 -mno-80387 -mno-mmx -mno-sse -mno-sse2 \
            -mno-red-zone -mcmodel=kernel -nostdlib -nostdinc++ \
            -Ivendor -Isrc -Ivendor/uacpi/include

LDFLAGS  := -nostdlib -static -z max-page-size=0x1000 -z noexecstack -T linker.ld

.DEFAULT_GOAL := all
include user/Makefile.inc

SRCS := $(wildcard src/*.cpp)
ASMS := $(wildcard src/*.asm)
# uACPI (MIT) — бібліотека ACPI на C, вбудовується в ядро.
UACPI_SRCS := $(wildcard vendor/uacpi/source/*.c)
OBJS := $(SRCS:src/%.cpp=build/%.o) $(ASMS:src/%.asm=build/%.asm.o) $(UACPI_SRCS:vendor/uacpi/source/%.c=build/uacpi/%.o)

KCFLAGS := -std=gnu11 -O2 -ffreestanding -fno-stack-protector -fno-stack-check -fno-pic -fno-pie \
           -m64 -march=x86-64 -mno-80387 -mno-mmx -mno-sse -mno-sse2 -mno-red-zone -mcmodel=kernel \
           -nostdlib -Ivendor/uacpi/include

build/uacpi/%.o: vendor/uacpi/source/%.c
	@mkdir -p build/uacpi
	gcc $(KCFLAGS) -c $< -o $@

all: zoria.iso

build/%.o: src/%.cpp $(wildcard src/*.hpp)
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -c $< -o $@

build/%.asm.o: src/%.asm
	@mkdir -p build
	nasm -f elf64 $< -o $@

build/kernel: $(OBJS) linker.ld
	$(LD) $(LDFLAGS) $(OBJS) -o $@

# Завантажувач Limine (гілка v9.x-binary), завантажується один раз.
$(LIMINE)/limine:
	git clone --depth 1 --branch v9.x-binary https://github.com/limine-bootloader/limine.git $(LIMINE)
	$(MAKE) -C $(LIMINE)

# Initrd: усе з теки initrd/ пакується в tar-архів, який Limine завантажить у пам'ять.
build/initrd.tar: $(shell find initrd -type f 2>/dev/null) $(USER_APPS) build/bin/zcc build/zcc-rt.stamp
	rm -rf build/initrd_root
	mkdir -p build/initrd_root/bin
	cp -r initrd/. build/initrd_root/
	cp $(USER_APPS) build/bin/zcc build/initrd_root/bin/
	cp -r build/zcc-rt/. build/initrd_root/
	mkdir -p build/initrd_root/boot
	cp $(LIMINE)/limine-bios.sys build/initrd_root/boot/
	tar --format=ustar --owner=0 --group=0 -cf $@ -C build/initrd_root .

zoria.iso: build/kernel build/initrd.tar limine.conf $(LIMINE)/limine
	rm -rf build/iso_root
	mkdir -p build/iso_root/boot/limine build/iso_root/EFI/BOOT
	cp build/kernel build/iso_root/boot/kernel
	cp build/initrd.tar build/iso_root/boot/initrd.tar
	cp limine.conf $(LIMINE)/limine-bios.sys $(LIMINE)/limine-bios-cd.bin \
	   $(LIMINE)/limine-uefi-cd.bin build/iso_root/boot/limine/
	cp $(LIMINE)/BOOTX64.EFI build/iso_root/EFI/BOOT/
	xorriso -as mkisofs -R -r -J -b boot/limine/limine-bios-cd.bin \
	   -no-emul-boot -boot-load-size 4 -boot-info-table -hfsplus \
	   -apm-block-size 2048 --efi-boot boot/limine/limine-uefi-cd.bin \
	   -efi-boot-part --efi-boot-image --protective-msdos-label \
	   build/iso_root -o $@
	$(LIMINE)/limine bios-install $@

run: zoria.iso
	qemu-system-x86_64 -m 4G -cdrom zoria.iso -serial stdio -machine q35

clean:
	rm -rf build zoria.iso

.PHONY: all run clean
