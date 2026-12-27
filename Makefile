# SPDX-License-Identifier: GPL-3.0-only
WARN = -std=c11 -Wall -Wextra -Wpedantic -Werror
INCLUDES = -Iinclude -Icore/include
BOARD = drivers/au1300
MIPS = "$(CLANG_BIN)/clang" -target mipsel-pc-wince6.0-gnu -march=mips2 -Os \
       -ffreestanding -fno-builtin -nostdlibinc $(WARN) $(CFLAGS) $(INCLUDES) -isystem "$(CE_INCLUDE)"

.PHONY: check mips au1300
check:
	mkdir -p build
	$(CC) $(WARN) $(CFLAGS) $(INCLUDES) -Itests -pthread tests/test.c src/transport.c src/driver.c core/src/transport.c -o build/test
	./build/test
	$(CC) $(WARN) $(CFLAGS) $(INCLUDES) -I$(BOARD) tests/test_ehci.c $(BOARD)/ehci.c core/src/aoa.c -o build/test_ehci
	./build/test_ehci

mips:
	@test -n "$(CLANG_BIN)" && test -n "$(CE_INCLUDE)" || { echo "Set CLANG_BIN and CE_INCLUDE"; exit 1; }
	mkdir -p build
	$(MIPS) -c src/transport.c -o build/transport.obj
	$(MIPS) -c src/driver.c -o build/driver.obj
	"$(CLANG_BIN)/llvm-lib" /out:build/rtaa_wince.lib build/transport.obj build/driver.obj

# Seven letters keep the MIPS PE export tables word-aligned with Clang Retro.
au1300: mips
	"$(CLANG_BIN)/llvm-dlltool" -m r4000 -d $(BOARD)/coredll.def -l build/coredll.lib
	$(MIPS) -nostdlib -fuse-ld=lld -shared $(BOARD)/aausb.c $(BOARD)/ehci.c core/src/aoa.c \
	    build/driver.obj $(BOARD)/aausb.def build/coredll.lib \
	    -Wl,-e,DllMain,--no-insert-timestamp -o build/rtaausb.dll
