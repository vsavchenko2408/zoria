# Збірка програм для Zoria (підключається з головного Makefile).
USER_CC      ?= gcc
USER_CFLAGS  := -std=c11 -O2 -Wall -Wextra -ffreestanding -fno-builtin -nostdlib \
                -fno-stack-protector -fno-pic -fno-pie -m64
USER_LDFLAGS := -nostdlib -static -z max-page-size=0x1000 -z noexecstack -T user/user.ld

USER_APPS := $(patsubst user/apps/%.c,build/bin/%,$(wildcard user/apps/*.c))
USER_LIB  := build/user/crt0.o build/user/libz.o build/user/zmath.o build/user/zgfx.o build/user/zimage.o build/user/zcrypto.o build/user/zx509.o build/user/ztls.o

build/user/crt0.o: user/lib/crt0.asm
	@mkdir -p build/user
	nasm -f elf64 $< -o $@

build/user/libz.o: user/lib/libz.c user/include/zoria.h abi/syscalls.h
	@mkdir -p build/user
	$(USER_CC) $(USER_CFLAGS) -c $< -o $@

build/user/zmath.o: user/lib/zmath.c user/include/zoria.h
	@mkdir -p build/user
	$(USER_CC) $(USER_CFLAGS) -c $< -o $@

build/user/zgfx.o: user/lib/zgfx.c user/include/zgfx.h user/include/zoria.h user/lib/font8x8.h user/lib/font_ext.h
	@mkdir -p build/user
	$(USER_CC) $(USER_CFLAGS) -c $< -o $@

build/user/zimage.o: user/lib/zimage.c user/include/zimage.h user/include/zoria.h
	@mkdir -p build/user
	$(USER_CC) $(USER_CFLAGS) -c $< -o $@

build/user/zcrypto.o: user/lib/zcrypto.c user/include/zcrypto.h user/include/zoria.h
	@mkdir -p build/user
	$(USER_CC) $(USER_CFLAGS) -c $< -o $@

build/user/zx509.o: user/lib/zx509.c user/include/zx509.h user/include/zcrypto.h user/include/zoria.h
	@mkdir -p build/user
	$(USER_CC) $(USER_CFLAGS) -c $< -o $@

build/user/ztls.o: user/lib/ztls.c user/include/zx509.h user/include/ztls.h user/include/zcrypto.h user/include/zoria.h
	@mkdir -p build/user
	$(USER_CC) $(USER_CFLAGS) -c $< -o $@

build/bin/%: user/apps/%.c $(USER_LIB) user/user.ld user/include/zoria.h user/include/zgfx.h
	@mkdir -p build/bin build/user
	$(USER_CC) $(USER_CFLAGS) -c $< -o build/user/$*.o
	ld $(USER_LDFLAGS) $(USER_LIB) build/user/$*.o -o $@
