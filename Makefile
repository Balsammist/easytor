PREFIX ?= /usr
VERSION ?= 0.2.4
LYREBIRD ?=
PT_CONFIG ?=
CC ?= cc
CFLAGS ?= -O2 -g
CXX ?= c++
CXXFLAGS ?= -O2 -g
WARN = -std=gnu17 -Wall -Wextra -Wpedantic -Werror
COMMON = gio-2.0 json-glib-1.0
PKG_CONFIG ?= pkg-config

ifeq ($(WINDOWS),1)
EXE = .exe
QR_OBJECT = qr-bridges-win.o
GUI = Mostik.exe
PLATFORM = windows-platform.c
PLATFORM_LIBS = -liphlpapi -lws2_32 -luser32
GUI_LDFLAGS = -mwindows
CAMERA = camera-win.cpp
CAMERA_LIBS = -lmfplat -lmf -lmfreadwrite -lmfuuid -lole32
EXTRAS = mostik-tor.exe
MOAT_PKGS = $(COMMON)
TEST_FIXTURES = test-windows-fixture.exe
else
GUI = mostik-gui
QR_OBJECT = qr-bridges.o
DISCORD = discord.c
EXTRAS = libdiscordbypass.so
MOAT_PKGS = gio-unix-2.0 $(COMMON)
endif

.PHONY: all test clean
all: $(GUI) mostik-qr$(EXE) mostik-moat$(EXE) $(EXTRAS)

$(GUI): app.c language.c language.h camera.c camera.h camera-frame.h bridges.c bridges.h tor-control.c tor-control.h windows-platform.h $(DISCORD) $(PLATFORM)
	$(CC) $(CPPFLAGS) -DMOSTIK_VERSION='"$(VERSION)"' $(CFLAGS) $(WARN) $(LDFLAGS) $(GUI_LDFLAGS) $(filter %.c,$^) -o $@ $$($(PKG_CONFIG) --cflags --libs gtk4 $(COMMON)) $(PLATFORM_LIBS)

mostik-tor.exe: tor-supervisor.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -municode $< -o $@

VOICE_SOURCE = third_party/discord-linux-bypass
libdiscordbypass.so: $(VOICE_SOURCE)/discord_bypass.c $(VOICE_SOURCE)/sockmgr.c $(VOICE_SOURCE)/sockmgr.h $(VOICE_SOURCE)/fake_blob.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -Wall -fPIC -shared $(filter %.c,$^) -o $@ -ldl -pthread

mostik-moat$(EXE): moat.c bridges.c bridges.h $(PLATFORM)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) $(filter %.c,$^) -o $@ $$($(PKG_CONFIG) --cflags --libs $(MOAT_PKGS)) $(PLATFORM_LIBS)

$(QR_OBJECT): bridges.c bridges.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -c bridges.c -o $@ $$($(PKG_CONFIG) --cflags $(COMMON))

mostik-qr$(EXE): qr.cpp $(QR_OBJECT) bridges.h camera-frame.h $(CAMERA) camera-win.h
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++20 -Wall -Wextra -Wpedantic -Werror $(LDFLAGS) $(filter %.cpp %.o,$^) -o $@ $$($(PKG_CONFIG) --cflags --libs gdk-pixbuf-2.0 zxing $(COMMON)) $(CAMERA_LIBS)

test-bridges$(EXE): test-bridges.c bridges.c bridges.h tor-control.c tor-control.h $(PLATFORM)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) $(filter %.c,$^) -o $@ $$($(PKG_CONFIG) --cflags --libs $(COMMON)) $(PLATFORM_LIBS)

test-windows-fixture.exe: test-windows-fixture.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -municode $< -o $@ -lws2_32

test: all test-bridges$(EXE) $(TEST_FIXTURES)
	./test-bridges$(EXE)
ifeq ($(WINDOWS),1)
	python3 test-windows.py
else
	python3 test-integration.py
endif

clean:
	rm -f mostik-gui mostik-qr mostik-moat test-bridges qr-bridges.o qr-bridges-win.o libdiscordbypass.so Mostik.exe mostik-qr.exe mostik-moat.exe mostik-tor.exe test-bridges.exe test-windows-fixture.exe

.PHONY: test-offline
test-offline: all
	unshare --user --map-root-user --net env GIO_USE_NETWORK_MONITOR=netlink MOSTIK_ISOLATED_NETNS=1 python3 test-offline.py

.PHONY: install
install: all
	install -Dm755 mostik-gui "$(DESTDIR)$(PREFIX)/bin/mostik-gui"
	install -Dm755 mostik-qr "$(DESTDIR)$(PREFIX)/lib/mostik-gui/mostik-qr"
	install -Dm755 libdiscordbypass.so "$(DESTDIR)$(PREFIX)/lib/mostik-gui/libdiscordbypass.so"
	install -Dm644 $(VOICE_SOURCE)/LICENSE "$(DESTDIR)$(PREFIX)/share/licenses/mostik-gui/discord-linux-bypass.txt"
	install -Dm755 mostik-moat "$(DESTDIR)$(PREFIX)/lib/mostik-gui/mostik-moat"
	install -Dm644 style.css "$(DESTDIR)$(PREFIX)/share/mostik-gui/style.css"
	install -Dm644 io.github.balsammist.Mostik.desktop "$(DESTDIR)$(PREFIX)/share/applications/io.github.balsammist.Mostik.desktop"
	@if test -n "$(LYREBIRD)"; then install -Dm755 "$(LYREBIRD)" "$(DESTDIR)$(PREFIX)/lib/mostik-gui/lyrebird"; fi
	@if test -n "$(PT_CONFIG)"; then install -Dm644 "$(PT_CONFIG)" "$(DESTDIR)$(PREFIX)/share/mostik-gui/pt_config.json"; fi
