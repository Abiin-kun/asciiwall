PREFIX ?= /usr/local
CFLAGS ?= -O2 -Wall -Wextra
PKGS = x11 xext xrandr gl

asciiwall: asciiwall.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $$(pkg-config --cflags $(PKGS)) -o $@ $< $(LDFLAGS) $$(pkg-config --libs $(PKGS)) -lm

install: asciiwall
	install -Dm755 asciiwall $(DESTDIR)$(PREFIX)/bin/asciiwall
	install -Dm755 asciigrid.py $(DESTDIR)$(PREFIX)/bin/asciigrid

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/asciiwall $(DESTDIR)$(PREFIX)/bin/asciigrid

clean:
	rm -f asciiwall

.PHONY: install uninstall clean
