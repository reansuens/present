PREFIX ?= $(HOME)/.local
BINDIR ?= $(PREFIX)/bin
CC ?= cc
CFLAGS ?= -O2 -Wall

WP := $(shell pkg-config --variable=pkgdatadir wayland-protocols)
LIBS := $(shell pkg-config --cflags --libs wayland-client wayland-cursor) -lm
PROTOS := xdg-shell viewporter toplevel-list capture-source copy-capture layer-shell
GEN_H := $(PROTOS:%=build/%.h)
GEN_C := $(PROTOS:%=build/%.c)

all: build/wsmirror

build:
	mkdir -p build

# one header and one source file per protocol
define protocol
build/$(1).h: $(2) | build
	wayland-scanner client-header $$< $$@
build/$(1).c: $(2) | build
	wayland-scanner private-code $$< $$@
endef
$(eval $(call protocol,xdg-shell,$(WP)/stable/xdg-shell/xdg-shell.xml))
$(eval $(call protocol,viewporter,$(WP)/stable/viewporter/viewporter.xml))
$(eval $(call protocol,toplevel-list,$(WP)/staging/ext-foreign-toplevel-list/ext-foreign-toplevel-list-v1.xml))
$(eval $(call protocol,capture-source,$(WP)/staging/ext-image-capture-source/ext-image-capture-source-v1.xml))
$(eval $(call protocol,copy-capture,$(WP)/staging/ext-image-copy-capture/ext-image-copy-capture-v1.xml))
$(eval $(call protocol,layer-shell,protocols/wlr-layer-shell-unstable-v1.xml))

build/wsmirror: src/wsmirror.c $(GEN_H) $(GEN_C)
	$(CC) $(CFLAGS) -Ibuild src/wsmirror.c $(GEN_C) -o $@ $(LIBS)

install: all
	install -Dm755 bin/present $(DESTDIR)$(BINDIR)/present
	install -Dm755 build/wsmirror $(DESTDIR)$(BINDIR)/wsmirror

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/present $(DESTDIR)$(BINDIR)/wsmirror

clean:
	rm -rf build

.PHONY: all install uninstall clean
