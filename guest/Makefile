CC ?= cc
PKG_CONFIG ?= pkg-config
WAYLAND_SCANNER ?= wayland-scanner
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra

SERVER_PACKAGES = wayland-server xkbcommon
CLIENT_PACKAGES = wayland-client
WAYLAND_PROTOCOLS_DIR = $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)
XDG_SHELL_XML = $(WAYLAND_PROTOCOLS_DIR)/stable/xdg-shell/xdg-shell.xml

.PHONY: all clean
all: macdisplay-wayland macdisplay-demo

macdisplay-wayland: compositor.c xdg-shell-server-protocol.h xdg-shell-protocol.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(shell $(PKG_CONFIG) --cflags $(SERVER_PACKAGES)) \
		$(LDFLAGS) -o $@ compositor.c xdg-shell-protocol.c \
		$(shell $(PKG_CONFIG) --libs $(SERVER_PACKAGES)) $(LDLIBS)

macdisplay-demo: demo.c xdg-shell-client-protocol.h xdg-shell-protocol.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(shell $(PKG_CONFIG) --cflags $(CLIENT_PACKAGES)) \
		$(LDFLAGS) -o $@ demo.c xdg-shell-protocol.c \
		$(shell $(PKG_CONFIG) --libs $(CLIENT_PACKAGES)) $(LDLIBS)

xdg-shell-server-protocol.h: $(XDG_SHELL_XML)
	$(WAYLAND_SCANNER) server-header $< $@

xdg-shell-client-protocol.h: $(XDG_SHELL_XML)
	$(WAYLAND_SCANNER) client-header $< $@

xdg-shell-protocol.c: $(XDG_SHELL_XML)
	$(WAYLAND_SCANNER) private-code $< $@

clean:
	rm -f macdisplay-wayland macdisplay-demo xdg-shell-server-protocol.h \
		xdg-shell-client-protocol.h xdg-shell-protocol.c
