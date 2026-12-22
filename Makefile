PREFIX ?= /usr
VERSION ?= 0.2.2
LYREBIRD ?=
PT_CONFIG ?=
CC ?= cc
CFLAGS ?= -O2 -g
CXX ?= c++
CXXFLAGS ?= -O2 -g
WARN = -std=gnu17 -Wall -Wextra -Wpedantic -Werror
COMMON = gio-2.0 json-glib-1.0

.PHONY: all test clean
all: easytor easytor-qr easytor-moat

easytor: app.c language.c language.h camera.c camera.h camera-frame.h bridges.c bridges.h tor-control.c tor-control.h
	$(CC) $(CPPFLAGS) -DEASYTOR_VERSION='"$(VERSION)"' $(CFLAGS) $(WARN) $(LDFLAGS) app.c language.c camera.c bridges.c tor-control.c -o $@ $$(pkg-config --cflags --libs gtk4 $(COMMON))

easytor-moat: moat.c bridges.c bridges.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) moat.c bridges.c -o $@ $$(pkg-config --cflags --libs gio-unix-2.0 $(COMMON))

qr-bridges.o: bridges.c bridges.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -c bridges.c -o $@ $$(pkg-config --cflags $(COMMON))

easytor-qr: qr.cpp qr-bridges.o bridges.h camera-frame.h
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++20 -Wall -Wextra -Wpedantic -Werror $(LDFLAGS) qr.cpp qr-bridges.o -o $@ $$(pkg-config --cflags --libs gdk-pixbuf-2.0 zxing $(COMMON))

test-bridges: test-bridges.c bridges.c bridges.h tor-control.c tor-control.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) test-bridges.c bridges.c tor-control.c -o $@ $$(pkg-config --cflags --libs $(COMMON))

test: all test-bridges
	./test-bridges
	python3 test-integration.py

clean:
	rm -f easytor easytor-qr easytor-moat test-bridges qr-bridges.o

.PHONY: test-offline
test-offline: all
	unshare --user --map-root-user --net env GIO_USE_NETWORK_MONITOR=netlink EASYTOR_ISOLATED_NETNS=1 python3 test-offline.py

.PHONY: install
install: all
	install -Dm755 easytor "$(DESTDIR)$(PREFIX)/bin/easytor"
	install -Dm755 easytor-qr "$(DESTDIR)$(PREFIX)/lib/easytor/easytor-qr"
	install -Dm755 easytor-moat "$(DESTDIR)$(PREFIX)/lib/easytor/easytor-moat"
	install -Dm644 style.css "$(DESTDIR)$(PREFIX)/share/easytor/style.css"
	install -Dm644 io.github.balsammist.EasyTor.desktop "$(DESTDIR)$(PREFIX)/share/applications/io.github.balsammist.EasyTor.desktop"
	@if test -n "$(LYREBIRD)"; then install -Dm755 "$(LYREBIRD)" "$(DESTDIR)$(PREFIX)/lib/easytor/lyrebird"; fi
	@if test -n "$(PT_CONFIG)"; then install -Dm644 "$(PT_CONFIG)" "$(DESTDIR)$(PREFIX)/share/easytor/pt_config.json"; fi
