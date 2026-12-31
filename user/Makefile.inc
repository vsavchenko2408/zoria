# Збірка програм для Zoria (підключається з головного Makefile).
USER_CC      ?= gcc
USER_CFLAGS  := -std=c11 -O2 -Wall -Wextra -ffreestanding -fno-builtin -nostdlib \
                -fno-stack-protector -fno-pic -fno-pie -m64 \
                -nostdinc -I user/include -isystem $(shell $(USER_CC) -print-file-name=include)
USER_LDFLAGS := -nostdlib -static -z max-page-size=0x1000 -z noexecstack -T user/user.ld

USER_APPS := $(patsubst user/apps/%.c,build/bin/%,$(wildcard user/apps/*.c))
USER_LIB  := build/user/crt0.o build/user/setjmp.o build/user/libc.o build/user/libz.o build/user/zmath.o build/user/zgfx.o build/user/zimage.o build/user/zwebp.o build/user/zcrypto.o build/user/zx509.o build/user/ztls.o

build/user/crt0.o: user/lib/crt0.asm
	@mkdir -p build/user
	nasm -f elf64 $< -o $@

build/user/setjmp.o: user/lib/setjmp.asm
	@mkdir -p build/user
	nasm -f elf64 $< -o $@

build/user/libc.o: user/lib/libc.c $(wildcard user/include/*.h user/include/sys/*.h)
	@mkdir -p build/user
	$(USER_CC) $(USER_CFLAGS) -c $< -o $@

build/user/libz.o: user/lib/libz.c user/include/zoria.h abi/syscalls.h
	@mkdir -p build/user
	$(USER_CC) $(USER_CFLAGS) -c $< -o $@

build/user/zmath.o: user/lib/zmath.c user/include/zoria.h
	@mkdir -p build/user
	$(USER_CC) $(USER_CFLAGS) -c $< -o $@

build/user/zgfx.o: user/lib/zgfx.c user/include/zgfx.h user/include/zoria.h user/lib/font8x8.h user/lib/font_ext.h user/lib/font8x16.h
	@mkdir -p build/user
	$(USER_CC) $(USER_CFLAGS) -c $< -o $@

build/user/zimage.o: user/lib/zimage.c user/include/zimage.h user/include/zoria.h
	@mkdir -p build/user
	$(USER_CC) $(USER_CFLAGS) -c $< -o $@

build/user/zwebp.o: user/lib/zwebp.c user/include/zimage.h vendor/simplewebp/simplewebp.h
	@mkdir -p build/user
	$(USER_CC) $(USER_CFLAGS) -w -c $< -o $@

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

# ---------- zcc: компілятор C усередині Зорі (TinyCC, vendor/zcc) ----------
ZCC_DIR := vendor/zcc
ZCC_SRCS := $(wildcard $(ZCC_DIR)/*.c $(ZCC_DIR)/*.h)
USER_LIBOBJS := $(filter-out build/user/crt0.o,$(USER_LIB))

build/bin/zcc: $(ZCC_SRCS) $(USER_LIB) user/user.ld
	@mkdir -p build/bin build/user
	$(USER_CC) $(USER_CFLAGS) -w -D__zoria__ -DONE_SOURCE=1 -I $(ZCC_DIR) -c $(ZCC_DIR)/tcc.c -o build/user/zcc.o
	ld $(USER_LDFLAGS) $(USER_LIB) build/user/zcc.o -o $@

# Що потрібно zcc, щоб зібрати програму: заголовки, crt, libc.a, libtcc1.a.
ZCC_RT := build/zcc-rt
build/zcc-rt.stamp: $(USER_LIB) $(wildcard user/include/*.h user/include/sys/*.h) abi/syscalls.h $(wildcard $(ZCC_DIR)/include/*.h $(ZCC_DIR)/lib/*)
	rm -rf $(ZCC_RT) && mkdir -p $(ZCC_RT)/lib/zcc/include $(ZCC_RT)/include/sys build/user/zrt
	cp build/user/crt0.o $(ZCC_RT)/lib/crt1.o
	printf '' > build/user/zrt/empty.asm && nasm -f elf64 build/user/zrt/empty.asm -o $(ZCC_RT)/lib/crti.o && cp $(ZCC_RT)/lib/crti.o $(ZCC_RT)/lib/crtn.o
	ar rcs $(ZCC_RT)/lib/libc.a $(USER_LIBOBJS)
	for f in libtcc1 va_list builtin stdatomic; do $(USER_CC) $(USER_CFLAGS) -w -I $(ZCC_DIR)/include -c $(ZCC_DIR)/lib/$$f.c -o build/user/zrt/$$f.o || exit 1; done
	for f in alloca atomic; do $(USER_CC) -c $(ZCC_DIR)/lib/$$f.S -o build/user/zrt/$$f.o || exit 1; done
	ar rcs $(ZCC_RT)/lib/zcc/libtcc1.a build/user/zrt/libtcc1.o build/user/zrt/va_list.o build/user/zrt/builtin.o build/user/zrt/stdatomic.o build/user/zrt/alloca.o build/user/zrt/atomic.o
	cp $(ZCC_DIR)/include/*.h $(ZCC_RT)/lib/zcc/include/
	cp user/include/*.h $(ZCC_RT)/include/ && cp user/include/sys/*.h $(ZCC_RT)/include/sys/
	cp abi/syscalls.h $(ZCC_RT)/include/zoria-abi.h
	sed -i 's|"../../abi/syscalls.h"|"zoria-abi.h"|' $(ZCC_RT)/include/zoria.h
	sed -i 's|"\.\./include/|"|' $(ZCC_RT)/include/*.h
	touch $@
