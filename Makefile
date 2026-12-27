# dive — 3D window manager
#
#   make            build the native X11/OpenGL window manager (./dive)
#   make test       build + run the 3D-core unit tests (no X needed)
#   make demo       headless demo of the 3D core (no X needed)
#   make web        run the browser twin (node, no dependencies)
#   make wayland    build the wlroots Wayland compositor (./dive-wayland)
#   make install    install ./dive to $(PREFIX)/bin
#   make clean
#
# Native deps:
#   Debian/Ubuntu: sudo apt install build-essential pkg-config libx11-dev \
#       libxcomposite-dev libxdamage-dev libxfixes-dev libgl1-mesa-dev
#   ALT Linux:     sudo apt-get install gcc pkg-config libX11-devel \
#       libXcomposite-devel libXdamage-devel libXfixes-devel libGL-devel
#                  (or: sudo epm install libX11-devel libXcomposite-devel \
#       libXdamage-devel libXfixes-devel libGL-devel)

CC      ?= cc
CFLAGS  ?= -O2 -std=c99 -Wall -Wextra
PREFIX  ?= /usr/local

NATIVE_CFLAGS := $(shell pkg-config --cflags x11 xcomposite xdamage xfixes gl 2>/dev/null)
NATIVE_LIBS   := $(shell pkg-config --libs   x11 xcomposite xdamage xfixes gl 2>/dev/null)

# Header-version probes: some distros ship older X11 extension headers
# (e.g. ALT Linux's 2-argument XCompositeNameWindowPixmap, and libXfixes
# without XFixesSetWindowShapeInput). Syntax-check tiny probe files and
# define fallbacks in src/main.c accordingly. Silent when headers are
# absent entirely (the `dive` target then prints install instructions).
COMPOSITE_API := $(shell $(CC) $(NATIVE_CFLAGS) -fsyntax-only tests/probe/composite5.c 2>/dev/null && echo new || echo old)
ifeq ($(COMPOSITE_API),old)
CFLAGS += -DDIVE_COMPOSITE_OLD_API
endif
XFIXES_INPUT := $(shell $(CC) $(NATIVE_CFLAGS) -fsyntax-only tests/probe/xfixes_input.c 2>/dev/null && echo yes || echo no)
ifeq ($(XFIXES_INPUT),no)
CFLAGS += -DDIVE_XFIXES_NO_SHAPE_INPUT
endif
ifeq ($(strip $(NATIVE_LIBS)),)
NATIVE_LIBS := -lX11 -lXcomposite -lXdamage -lXfixes -lGL
endif

all: dive

dive: src/main.c src/dive3d.c src/dive3d.h src/config.h
	@if ! pkg-config --exists x11 xcomposite xdamage xfixes gl 2>/dev/null; then \
	  ok=1; \
	  for h in X11/Xlib.h X11/extensions/Xcomposite.h X11/extensions/Xdamage.h X11/extensions/Xfixes.h GL/gl.h GL/glx.h; do \
	    [ -f /usr/include/$$h ] || ok=0; \
	  done; \
	  if [ $$ok -eq 0 ]; then \
	    echo "*** dive needs X11 + GL development headers, which weren't all found."; \
	    echo "*** Debian/Ubuntu:  sudo apt install libx11-dev libxcomposite-dev libxdamage-dev libxfixes-dev libgl1-mesa-dev"; \
	    echo "*** Fedora:         sudo dnf install libX11-devel libXcomposite-devel libXdamage-devel libXfixes-devel mesa-libGL-devel"; \
	    echo "*** ALT Linux:      sudo apt-get install libX11-devel libXcomposite-devel libXdamage-devel libXfixes-devel libGL-devel"; \
	    echo "***            or:  sudo epm install libX11-devel libXcomposite-devel libXdamage-devel libXfixes-devel libGL-devel"; \
	    echo "*** (meanwhile: 'make test', 'make demo' and 'make web' need none of that)"; \
	    exit 1; \
	  fi; \
	fi
	$(CC) $(CFLAGS) $(NATIVE_CFLAGS) -o $@ src/main.c src/dive3d.c $(NATIVE_LIBS) -lm

# --- Wayland compositor (wlroots) -------------------------------------
# pkg-config module names for wlroots are versioned differently across
# distros (wlroots, wlroots-0.19, wlroots-0.18...): take the first that
# exists. dive needs wlroots >= 0.18 (render-pass era); ALT Linux 11
# ships 0.19.x as libwlroots-devel.
WAYLAND_PKGS   := wayland-server pixman-1 xkbcommon glesv2 egl libdrm
WLROOTS_PKG    := $(firstword $(shell for m in wlroots wlroots-0.19 wlroots-0.18; do pkg-config --exists $$m 2>/dev/null && echo $$m && break; done))
WAYLAND_CFLAGS := $(shell pkg-config --cflags $(WAYLAND_PKGS) 2>/dev/null)
WAYLAND_LIBS   := $(shell pkg-config --libs   $(WAYLAND_PKGS) 2>/dev/null)
WLROOTS_CFLAGS := $(shell pkg-config --cflags $(WLROOTS_PKG) 2>/dev/null)
WLROOTS_LIBS   := $(shell pkg-config --libs   $(WLROOTS_PKG) 2>/dev/null)

# wlroots' public headers include "xdg-shell-protocol.h", which no
# distro ships: generate it from the wayland-protocols XML with
# wayland-scanner (tinywl does the same) and put build/ on the include
# path for the wayland build only.
XDG_SHELL_XML := $(shell pkg-config --variable=pkgdatadir wayland-protocols 2>/dev/null)/stable/xdg-shell/xdg-shell.xml
ifeq ($(wildcard $(XDG_SHELL_XML)),)
XDG_SHELL_XML := /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml
endif

build/xdg-shell-protocol.h:
	@mkdir -p build
	@command -v wayland-scanner >/dev/null 2>&1 || { echo "*** wayland-scanner not found (Debian: libwayland-dev, ALT: libwayland-server-devel or wayland-devel)."; exit 1; }
	@[ -f "$(XDG_SHELL_XML)" ] || { echo "*** $(XDG_SHELL_XML) not found: install the wayland-protocols package."; exit 1; }
	wayland-scanner server-header "$(XDG_SHELL_XML)" $@

dive-wayland: build/xdg-shell-protocol.h src/wayland.c src/dive3d.c src/dive3d.h src/config.h
	@if [ -z "$(WLROOTS_PKG)" ] || [ -z "$(WAYLAND_LIBS)" ]; then \
	  echo "*** dive-wayland needs wlroots + Wayland development files."; \
	  echo "*** Debian/Ubuntu:  sudo apt install libwlroots-dev libwayland-dev libxkbcommon-dev libpixman-1-dev libdrm-dev libglvnd-dev wayland-protocols"; \
	  echo "*** Fedora:         sudo dnf install wlroots-devel wayland-devel libxkbcommon-devel pixman-devel libdrm-devel mesa-libEGL-devel mesa-libGLES-devel"; \
	  echo "*** ALT Linux:      sudo apt-get install libwlroots-devel libwayland-server-devel libxkbcommon-devel libpixman-devel libdrm-devel libglvnd-devel wayland-protocols"; \
	  echo "*** (on ALT most names arrive as dependencies of libwlroots-devel; the X11 'make' needs none of this)"; \
	  exit 1; \
	fi
	$(CC) $(CFLAGS) -std=c11 -DWLR_USE_UNSTABLE -Ibuild $(WAYLAND_CFLAGS) $(WLROOTS_CFLAGS) -o $@ src/wayland.c src/dive3d.c $(WAYLAND_LIBS) $(WLROOTS_LIBS) -lm

wayland: dive-wayland

# --- everything below runs without X11/GL -------------------------------
test: build/test_dive3d
	./build/test_dive3d

build/test_dive3d: tests/test_dive3d.c src/dive3d.c src/dive3d.h
	mkdir -p build
	$(CC) $(CFLAGS) -o $@ tests/test_dive3d.c src/dive3d.c -lm

build/dive_headless: demo/headless.c src/dive3d.c src/dive3d.h
	mkdir -p build
	$(CC) $(CFLAGS) -o $@ demo/headless.c src/dive3d.c -lm

demo: build/dive_headless
	./build/dive_headless

web:
	node web/server.js

install: dive
	install -d $(PREFIX)/bin
	install -m 0755 dive $(PREFIX)/bin/dive

clean:
	rm -rf build dive dive-wayland

.PHONY: all test demo web wayland install clean
