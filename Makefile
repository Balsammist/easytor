PREFIX ?= /usr
VERSION ?= 0.2.3
LYREBIRD ?=
PT_CONFIG ?=
CC ?= cc
CFLAGS ?= -O2 -g
CXX ?= c++
CXXFLAGS ?= -O2 -g
WARN = -std=gnu17 -Wall -Wextra -Wpedantic -Werror
COMMON = gio-2.0 json-glib-1.0

.PHONY: all test clean
all: mostik-gui mostik-qr mostik-moat libdiscordbypass.so

mostik-gui: app.c language.c language.h camera.c camera.h camera-frame.h bridges.c bridges.h tor-control.c tor-control.h discord.c discord.h
	$(CC) $(CPPFLAGS) -DMOSTIK_VERSION='"$(VERSION)"' $(CFLAGS) $(WARN) $(LDFLAGS) app.c language.c camera.c bridges.c tor-control.c discord.c -o $@ $$(pkg-config --cflags --libs gtk4 $(COMMON))

VOICE_SOURCE = third_party/discord-linux-bypass
libdiscordbypass.so: $(VOICE_SOURCE)/discord_bypass.c $(VOICE_SOURCE)/sockmgr.c $(VOICE_SOURCE)/sockmgr.h $(VOICE_SOURCE)/fake_blob.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -Wall -fPIC -shared $(filter %.c,$^) -o $@ -ldl -pthread

mostik-moat: moat.c bridges.c bridges.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) moat.c bridges.c -o $@ $$(pkg-config --cflags --libs gio-unix-2.0 $(COMMON))

qr-bridges.o: bridges.c bridges.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -c bridges.c -o $@ $$(pkg-config --cflags $(COMMON))

mostik-qr: qr.cpp qr-bridges.o bridges.h camera-frame.h
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++20 -Wall -Wextra -Wpedantic -Werror $(LDFLAGS) qr.cpp qr-bridges.o -o $@ $$(pkg-config --cflags --libs gdk-pixbuf-2.0 zxing $(COMMON))

test-bridges: test-bridges.c bridges.c bridges.h tor-control.c tor-control.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) test-bridges.c bridges.c tor-control.c -o $@ $$(pkg-config --cflags --libs $(COMMON))

test: all test-bridges
	./test-bridges
	python3 test-integration.py

clean:
	rm -f mostik-gui mostik-qr mostik-moat test-bridges qr-bridges.o libdiscordbypass.so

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
