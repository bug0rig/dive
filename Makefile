# dive — 3D window manager
#
#   make            build the native X11/OpenGL window manager (./dive)
#   make test       build + run the 3D-core unit tests (no X needed)
#   make demo       headless demo of the 3D core (no X needed)
#   make web        run the browser twin (node, no dependencies)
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
	rm -rf build dive

.PHONY: all test demo web install clean
