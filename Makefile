PREFIX ?= /usr/local
CFLAGS ?= -O2 -Wall -Wextra
WAYLAND_SCANNER ?= wayland-scanner

# Draws on Wayland and on X11, each when its libraries are installed. WAYLAND=0 or X11=0 leaves one out.
WAYLAND ?= $(shell pkg-config --exists wayland-client wayland-egl egl wayland-protocols && echo 1 || echo 0)
X11 ?= $(shell pkg-config --exists x11 xext xrandr gl && echo 1 || echo 0)

PKGS =
DEFS =
GEN =
ifeq ($(X11),1)
PKGS += x11 xext xrandr gl
DEFS += -DHAVE_X11
endif
ifeq ($(WAYLAND),1)
PKGS += wayland-client wayland-egl egl
DEFS += -DHAVE_WAYLAND
GEN = wlr-layer-shell-protocol.h wlr-layer-shell-protocol.c xdg-shell-protocol.c
ifneq ($(X11),1)
PKGS += opengl
endif
endif
GENERATED = wlr-layer-shell-protocol.h wlr-layer-shell-protocol.c xdg-shell-protocol.c

asciiwall: asciiwall.c $(GEN)
	@[ -n "$(DEFS)" ] || { echo "asciiwall: found neither the Wayland nor the X11 libraries (see README)" >&2; exit 1; }
	$(CC) $(CPPFLAGS) $(CFLAGS) $(DEFS) -I. $$(pkg-config --cflags $(PKGS)) -o $@ asciiwall.c $(filter %.c,$(GEN)) \
		$(LDFLAGS) $$(pkg-config --libs $(PKGS)) -lm

wlr-layer-shell-protocol.h: protocol/wlr-layer-shell-unstable-v1.xml
	$(WAYLAND_SCANNER) client-header $< $@
wlr-layer-shell-protocol.c: protocol/wlr-layer-shell-unstable-v1.xml
	$(WAYLAND_SCANNER) private-code $< $@
xdg-shell-protocol.c:            # layer-shell's popups refer to xdg_popup
	$(WAYLAND_SCANNER) private-code $$(pkg-config --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml $@

install: asciiwall
	install -Dm755 asciiwall $(DESTDIR)$(PREFIX)/bin/asciiwall
	install -Dm755 asciigrid.py $(DESTDIR)$(PREFIX)/bin/asciigrid

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/asciiwall $(DESTDIR)$(PREFIX)/bin/asciigrid

clean:
	rm -f asciiwall $(GENERATED)

.PHONY: install uninstall clean
