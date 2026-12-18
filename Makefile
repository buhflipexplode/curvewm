# SPDX-License-Identifier: 0BSD

PREFIX ?= /usr
BINDIR ?= $(PREFIX)/bin
MANDIR ?= $(PREFIX)/share/man
PKG_CONFIG ?= pkg-config
WAYLAND_SCANNER ?= wayland-scanner
CC ?= cc

WL_PKGS = wlroots-0.18 wayland-server xcb xkbcommon pixman-1 fcft libdrm libpng
X11_PKGS = xcb xcb-randr xcb-render xcb-keysyms xkbcommon pixman-1 fcft libpng
TEST_PKGS = pixman-1 fcft libpng
LAYER_SHELL_XML = protocols/wlr-layer-shell-unstable-v1.xml
OUTPUT_POWER_XML = protocols/wlr-output-power-management-unstable-v1.xml

CFLAGS ?= -O2
WARNFLAGS = -Wall -Wextra -Wno-unused-parameter
BASE_CFLAGS = -std=c11 -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 -I. -Isrc $(WARNFLAGS) $(CFLAGS)

SHARED_SRCS = src/ui_draw.c src/sys_telemetry.c src/layout.c src/bar_render.c
SHARED_HDRS = src/ui_draw.h src/sys_telemetry.h src/layout.h src/bar_render.h src/ipc_proto.h src/stb_image.h src/xcursor_file.h

TARGETS ?= curvewm curvewm-x11 curvewm-ctl curve-brightness curve-power-ctl yserver-wrap curve-dpms
GEN_HEADERS = xdg-shell-protocol.h wlr-layer-shell-unstable-v1-protocol.h \
	wlr-output-power-management-unstable-v1-protocol.h \
	wlr-output-power-management-unstable-v1-client-protocol.h \
	wlr-output-power-management-unstable-v1-protocol.c

all: $(TARGETS)

xdg-shell-protocol.h:
	xml="$$($(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml"; \
	$(WAYLAND_SCANNER) server-header "$$xml" $@

wlr-layer-shell-unstable-v1-protocol.h: $(LAYER_SHELL_XML)
	$(WAYLAND_SCANNER) server-header $(LAYER_SHELL_XML) $@

wlr-output-power-management-unstable-v1-protocol.h: $(OUTPUT_POWER_XML)
	$(WAYLAND_SCANNER) server-header $(OUTPUT_POWER_XML) $@

wlr-output-power-management-unstable-v1-client-protocol.h: $(OUTPUT_POWER_XML)
	$(WAYLAND_SCANNER) client-header $(OUTPUT_POWER_XML) $@

wlr-output-power-management-unstable-v1-protocol.c: $(OUTPUT_POWER_XML)
	$(WAYLAND_SCANNER) private-code $(OUTPUT_POWER_XML) $@

curvewm: src/curvewm.c $(SHARED_SRCS) $(SHARED_HDRS) xdg-shell-protocol.h wlr-layer-shell-unstable-v1-protocol.h wlr-output-power-management-unstable-v1-protocol.h
	$(CC) $(BASE_CFLAGS) -DWLR_USE_UNSTABLE $$($(PKG_CONFIG) --cflags $(WL_PKGS)) \
		-o $@ src/curvewm.c $(SHARED_SRCS) $(LDFLAGS) $$($(PKG_CONFIG) --libs $(WL_PKGS)) -lm

curve-dpms: src/curve-dpms.c wlr-output-power-management-unstable-v1-client-protocol.h wlr-output-power-management-unstable-v1-protocol.c
	$(CC) $(BASE_CFLAGS) $$($(PKG_CONFIG) --cflags wayland-client) \
		-o $@ src/curve-dpms.c wlr-output-power-management-unstable-v1-protocol.c \
		$(LDFLAGS) $$($(PKG_CONFIG) --libs wayland-client)

curvewm-x11: src/curvewm-x11.c src/x11_cursor.h $(SHARED_SRCS) $(SHARED_HDRS)
	$(CC) $(BASE_CFLAGS) $$($(PKG_CONFIG) --cflags $(X11_PKGS)) \
		-o $@ src/curvewm-x11.c $(SHARED_SRCS) $(LDFLAGS) $$($(PKG_CONFIG) --libs $(X11_PKGS)) -lm

curvewm-ctl: src/curvewm-ctl.c src/ipc_proto.h
	$(CC) $(BASE_CFLAGS) -o $@ src/curvewm-ctl.c $(LDFLAGS)

curve-brightness: src/curve-brightness.c src/ipc_proto.h
	$(CC) $(BASE_CFLAGS) -o $@ src/curve-brightness.c $(LDFLAGS)

curve-power-ctl: src/curve-power-ctl.c src/ipc_proto.h
	$(CC) $(BASE_CFLAGS) -o $@ src/curve-power-ctl.c $(LDFLAGS)

yserver-wrap: src/yserver-wrap.c
	$(CC) $(BASE_CFLAGS) -o $@ src/yserver-wrap.c $(LDFLAGS)

test-curvewm: tests/test_curvewm.c $(SHARED_SRCS) $(SHARED_HDRS)
	$(CC) $(BASE_CFLAGS) $$($(PKG_CONFIG) --cflags $(TEST_PKGS)) \
		-o $@ tests/test_curvewm.c $(SHARED_SRCS) $(LDFLAGS) $$($(PKG_CONFIG) --libs $(TEST_PKGS)) -lm

install: $(TARGETS)
	install -d $(DESTDIR)$(BINDIR) $(DESTDIR)$(MANDIR)/man1 $(DESTDIR)$(PREFIX)/share/licenses/curvewm \
		$(DESTDIR)$(PREFIX)/lib/curvewm \
		$(DESTDIR)$(PREFIX)/share/backgrounds/curve \
		$(DESTDIR)$(PREFIX)/share/applications \
		$(DESTDIR)$(PREFIX)/share/wayland-sessions $(DESTDIR)$(PREFIX)/share/xsessions \
		$(DESTDIR)$(PREFIX)/share/xdg-desktop-portal
	install -m 755 curvewm $(DESTDIR)$(BINDIR)/curvewm
	install -m 755 curvewm-ctl $(DESTDIR)$(BINDIR)/curvewm-ctl
	install -m 755 curve-brightness $(DESTDIR)$(BINDIR)/curve-brightness
	install -m 755 curve-power-ctl $(DESTDIR)$(BINDIR)/curve-power-ctl
	install -m 755 bin/curve-hotkey $(DESTDIR)$(BINDIR)/curve-hotkey
	ln -sf ../../bin/curve-hotkey $(DESTDIR)$(PREFIX)/lib/curvewm/curve-hotkey
	install -m 4755 yserver-wrap $(DESTDIR)$(PREFIX)/lib/curvewm/yserver-wrap
	install -m 755 curve-dpms $(DESTDIR)$(PREFIX)/lib/curvewm/curve-dpms
	install -m 755 bin/curve-logout $(DESTDIR)$(BINDIR)/curve-logout
	install -m 755 bin/startcurve $(DESTDIR)$(BINDIR)/startcurve
	install -m 755 bin/startcurve-x11 $(DESTDIR)$(BINDIR)/startcurve-x11
	install -m 755 bin/starty $(DESTDIR)$(BINDIR)/starty
	install -m 644 assets/twilight-ridge.jpg $(DESTDIR)$(PREFIX)/share/backgrounds/curve/twilight-ridge.jpg
	install -m 644 assets/ocean-horizon.jpg $(DESTDIR)$(PREFIX)/share/backgrounds/curve/ocean-horizon.jpg
	install -m 644 assets/misty-forest.jpg $(DESTDIR)$(PREFIX)/share/backgrounds/curve/misty-forest.jpg
	ln -sf twilight-ridge.jpg $(DESTDIR)$(PREFIX)/share/backgrounds/curve/default.jpg
	install -m 644 man/curvewm.1 $(DESTDIR)$(MANDIR)/man1/curvewm.1
	install -m 644 man/curvewm-x11.1 $(DESTDIR)$(MANDIR)/man1/curvewm-x11.1
	install -m 644 man/curvewm-ctl.1 $(DESTDIR)$(MANDIR)/man1/curvewm-ctl.1
	install -m 644 sessions/curve-logout.desktop $(DESTDIR)$(PREFIX)/share/applications/curve-logout.desktop
	install -m 644 sessions/curvewm.desktop $(DESTDIR)$(PREFIX)/share/wayland-sessions/curvewm.desktop
	install -m 644 sessions/curvewm-x11.desktop $(DESTDIR)$(PREFIX)/share/xsessions/curvewm-x11.desktop
	install -m 644 sessions/curvewm-portals.conf $(DESTDIR)$(PREFIX)/share/xdg-desktop-portal/curvewm-portals.conf
	install -m 644 COPYING $(DESTDIR)$(PREFIX)/share/licenses/curvewm/COPYING
	install -m 644 assets/WALLPAPERS.CC0 $(DESTDIR)$(PREFIX)/share/licenses/curvewm/WALLPAPERS.CC0
	if [ -f curvewm-x11 ]; then install -m 755 curvewm-x11 $(DESTDIR)$(BINDIR)/curvewm-x11; fi

check: $(TARGETS) test-curvewm
	./test-curvewm
	./curvewm -h >/dev/null 2>&1
	./curvewm-ctl -h >/dev/null 2>&1
	./curve-brightness -h >/dev/null 2>&1
	./curve-power-ctl -h >/dev/null 2>&1
	./curve-dpms -h >/dev/null 2>&1
	if [ -f curvewm-x11 ]; then ./curvewm-x11 -h >/dev/null 2>&1; fi
	./bin/curve-hotkey -h >/dev/null 2>&1
	./bin/curve-logout -h >/dev/null 2>&1
	if command -v oksh >/dev/null 2>&1; then oksh -n bin/startcurve && oksh -n bin/startcurve-x11 && oksh -n bin/starty && oksh -n bin/curve-hotkey && oksh -n bin/curve-logout; fi
	if command -v mandoc >/dev/null 2>&1; then mandoc -Tlint man/curvewm.1 && mandoc -Tlint man/curvewm-x11.1 && mandoc -Tlint man/curvewm-ctl.1; fi

clean:
	rm -f curvewm curvewm-x11 curvewm-ctl curve-brightness curve-power-ctl yserver-wrap curve-dpms test-curvewm $(GEN_HEADERS)

.PHONY: all install check clean
