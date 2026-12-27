PKGS    = gtk4 vte-2.91-gtk4
PREFIX ?= $(HOME)/.local
APP_ID  = nl.davekok.StackTerm
VERSION = 0.1.2
# sizes that get the bolder small icon instead of the scalable one
SMALL_ICONS = 16 24 32 48

CFLAGS ?= -O2 -g
CFLAGS += -Wall -Wextra -DVERSION=\"$(VERSION)\" $(shell pkg-config --cflags $(PKGS))
LDLIBS += $(shell pkg-config --libs $(PKGS)) -lm

stackterm: main.c Makefile
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS) $(LDFLAGS)

# The desktop file must be named after the app ID: on Wayland, panels and
# docks find a window's icon through it.
install: stackterm
	install -Dm755 stackterm $(DESTDIR)$(PREFIX)/bin/stackterm
	sed -e 's|@BINDIR@|$(PREFIX)/bin|' -e 's|@APP_ID@|$(APP_ID)|' stackterm.desktop.in > $(APP_ID).desktop
	install -Dm644 $(APP_ID).desktop $(DESTDIR)$(PREFIX)/share/applications/$(APP_ID).desktop
	install -Dm644 $(APP_ID).svg $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/$(APP_ID).svg
	for size in $(SMALL_ICONS); do \
	    install -Dm644 $(APP_ID)-small.svg \
	        $(DESTDIR)$(PREFIX)/share/icons/hicolor/$${size}x$${size}/apps/$(APP_ID).svg; \
	done
	-update-desktop-database -q $(DESTDIR)$(PREFIX)/share/applications 2>/dev/null

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/stackterm \
	      $(DESTDIR)$(PREFIX)/share/applications/$(APP_ID).desktop \
	      $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/$(APP_ID).svg
	for size in $(SMALL_ICONS); do \
	    rm -f $(DESTDIR)$(PREFIX)/share/icons/hicolor/$${size}x$${size}/apps/$(APP_ID).svg; \
	done

clean:
	rm -f stackterm $(APP_ID).desktop

.PHONY: install uninstall clean
