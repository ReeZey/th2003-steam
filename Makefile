CC      = i686-w64-mingw32-gcc
CFLAGS  = -O2 -Wall -Wextra -Wno-unused-parameter -Wno-cast-function-type -Wno-format-truncation -std=gnu11 -DWINVER=0x0601 -D_WIN32_WINNT=0x0601
LDFLAGS = -shared -static-libgcc -Wl,--enable-stdcall-fixup -Wl,--kill-at
LIBS    = -lws2_32 -lole32 -luuid -lshell32

SRC = src/main.c src/addr.c src/dplay.c src/steam.c

all: build/wsock32.dll build/dptest.exe build/th-cursor-lock

build/wsock32.dll: $(SRC) src/common.h src/wsock32.def
	@mkdir -p build
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(SRC) src/wsock32.def $(LIBS)

build/dptest.exe: tools/dptest.c
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ tools/dptest.c -lole32 -luuid

# Linux helper started by play-proton.sh (native build, needs libX11 + libXfixes headers)
build/th-cursor-lock: tools/th-cursor-lock.c
	@mkdir -p build
	gcc -O2 -Wall -Wextra -o $@ tools/th-cursor-lock.c -lX11 -lXfixes

# refresh the prebuilt files shipped in patch/
patch: build/wsock32.dll build/th-cursor-lock
	cp build/wsock32.dll build/th-cursor-lock patch/

.PHONY: all clean patch

clean:
	rm -rf build
