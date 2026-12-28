# 🌊 dive — a 3D window manager for Linux

**The killer feature: windows live in three dimensions.** Not a 2D desktop with a
parallax screensaver on top — every window is a physical card floating in a real
3D space (X · Y · **Z**), with its own depth and rotation, that you can grab and
move **however and wherever you want**:

- **Drag** a window → moves in X/Y
- **Scroll while dragging** (or Super+wheel) → shoves it through **Z**, toward or away from you
- **Right-drag** → rotate it like a physical card (yaw/pitch)
- **Middle-drag / Shift-drag** → pure depth move
- **Drag empty space** → orbit the camera; wheel there → zoom
- Windows you fling keep gliding with inertia; everything springs smoothly

```
$ make demo        # the 3D core, headless — watch z=-480 become z=+40,
                   # same x/y, window grows 245px → 302px on screen
== scrolled browser +520 in Z (same x/y, much bigger on screen) ==
browser         430      160       40 |     851     226    1153     511 |   1704
```

---

## Ways to try it

### 1. In your browser (playable right now, zero dependencies)

```sh
make web        # or: npm start, or: node web/server.js
# → http://localhost:3000/
```

The browser twin (`web/`) is a faithful WebGL port of the native WM's 3D model —
same camera, same projection, same raycast picking, same springs (the JS mirrors
`src/dive3d.c` function-for-function). It has fake terminal/editor/browser/photos/
music windows so you can feel the depth immediately: click the terminal and type
`help`, `spawn`, `dive`. The right-hand panel exposes every window's six freedoms
(X/Y/Z + yaw/pitch/roll) as sliders, plus a live readout of where the window
actually lands on screen.

On touch: drag = X/Y, **pinch on a window = Z**, pinch on empty space = zoom.

### 2. Native Linux window manager (X11 + OpenGL, C)

```sh
# Debian/Ubuntu:
sudo apt install build-essential pkg-config \
    libx11-dev libxcomposite-dev libxdamage-dev libxfixes-dev libgl1-mesa-dev

# ALT Linux (apt-get there is RPM-based):
sudo apt-get install gcc pkg-config \
    libX11-devel libXcomposite-devel libXdamage-devel libXfixes-devel libGL-devel
# …or: sudo epm install libX11-devel libXcomposite-devel \
#          libXdamage-devel libXfixes-devel libGL-devel

make
./dive            # takes over your X session as the window manager
./dive xterm      # …or spawn apps on startup: ./dive xterm firefox
```

dive is a compositing WM: it manual-redirects every client with XComposite,
binds each client's pixmap as an OpenGL texture (GLX_EXT_texture_from_pixmap,
with an XGetImage fallback), and renders each window as a textured, lit quad in
3D space with a soft shadow on the back wall, fog-by-depth and a depth beam on
the focused window. Try it nested first (safe: your real session is untouched):

```sh
# Debian/Ubuntu: sudo apt install xserver-xephyr xterm
# ALT Linux:     sudo apt-get install xorg-xephyr xterm
Xephyr :1 -screen 1600x900x24 &
# wait for the nested server's socket before connecting to it:
while [ ! -e /tmp/.X11-unix/X1 ]; do sleep 0.2; done
DISPLAY=:1 ./dive xterm &
DISPLAY=:1 xterm &        # more windows, then Alt+wheel on them
```

Notes for nested testing: inside the Xephyr window use **Alt** instead of
Super — your host WM owns Super at the host level (dive accepts Alt for all
mouse grabs and key grabs). Xephyr may print harmless `/dev/input` warnings
(check its *last* line if it exits; run it in the foreground once to see).
Remove stale locks with `rm -f /tmp/.X1-lock /tmp/.X11-unix/X1` if a previous
`:1` server died uncleanly. Exit dive with Alt+Escape, then close the Xephyr
window. (`Xvfb :99` also works for a headless smoke test, but you can't see
or interact with it directly — Xephyr is the way to actually try the 3D.)

**Native controls** (Super = Mod4; Alt works for all mouse grabs):

| Gesture | Effect |
|---|---|
| Super+drag | move window in X/Y |
| **Super+wheel** | **push/pull window under pointer in Z** ⭐ |
| wheel while dragging | same, for the dragged window |
| Super+middle-drag | move in Z |
| Super+right-drag | rotate focused-under-pointer window |
| Super+Shift+drag | orbit camera |
| Super+wheel on empty space | dolly camera |
| Super+arrows / Super+PgUp/PgDn | move focused window (X/Y / Z) |
| Super+Shift+arrows | rotate focused window |
| Super+R | face focused window to camera |
| Super+F / Super+G | cascade / grid — in 3D, depths included |
| Super+Tab | cycle focus |
| Super+Q | close focused window |
| Super+Return | spawn terminal |
| Super+0 | reset camera |
| Super+Escape | quit |

Plain clicks are never swallowed: dive notes focus and replays the event to the
client untouched.

### 3. Native Wayland compositor (wlroots, C) — `make wayland`

If you live on Wayland, dive is also a full Wayland compositor built on
wlroots 0.19, sharing the same `src/dive3d.c` core. On Wayland dive owns
input outright, so pointer picking is an exact ray cast against the
rotated window planes — hover, focus and clicks land on the visible quad
even when a window is tilted or buried deep behind another (this fixes
the X11 build's 2D-input/3D-picture skew). Windows are drawn with dive's
own GLES2 shaders through wlroots' texture/FBO escape hatches, because
wlroots' render-pass API only draws axis-aligned rectangles.

```sh
# Debian/Ubuntu:
sudo apt install libwlroots-dev libwayland-dev libxkbcommon-dev \
    libpixman-1-dev libdrm-dev libglvnd-dev wayland-protocols
# Fedora:
sudo dnf install wlroots-devel wayland-devel libxkbcommon-devel \
    pixman-devel libdrm-devel mesa-libEGL-devel mesa-libGLES-devel
# ALT Linux:
sudo apt-get install libwlroots-devel libwayland-server-devel \
    libxkbcommon-devel libpixman-devel libdrm-devel libglvnd-devel wayland-protocols
# (on ALT most of these arrive as dependencies of libwlroots-devel;
#  X11 apps under dive also need the Xwayland server itself:
#  ALT: xorg-xwayland, Debian: xwayland)

make wayland        # builds ./dive-wayland
```

Try it nested first — from an X11 session:

```sh
WLR_BACKENDS=x11 ./dive-wayland
# dive prints its socket, e.g. WAYLAND_DISPLAY=wayland-1. In another
# terminal, point clients at dive (not at your host compositor):
WAYLAND_DISPLAY=wayland-1 weston-terminal &
```

(Paste carefully: anything typed while dive holds the foreground only
runs after dive exits — use a second terminal, or run dive with `&`.
One-command smoke test that spawns a client for you:
`WLR_BACKENDS=x11 DIVE_AUTOSTART=weston-terminal ./dive-wayland`.)

From a Wayland session (Weston, KWin, another wlroots compositor) use
`WLR_BACKENDS=wayland ./dive-wayland` instead;
`WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1 ./dive-wayland` is a smoke
test. On bare metal it uses DRM like any wlroots compositor (needs a
logind/seatd session).

**Wayland controls**: Super+drag moves, Super+wheel pushes/pulls in Z
(also mid-drag), Super+Alt+drag resizes, Super+Shift+drag rotates,
Super+drag on empty space orbits the camera, Super+I/K/J/L/Q/E and
Super+`[`/`]` tilt/yaw/roll the focused window, Super+`,`/`.` push/pull
it in Z, Super+T flatten, Super+F focus-follows-mouse, Super/Alt+Tab
cycle focus, Super+Enter spawns a terminal (`$DIVE_TERMINAL`, default
`weston-terminal`), Super+C / Alt+F4 close, Super+Esc quit. X11 apps run
through the built-in XWayland (needs the `Xwayland` binary installed).

Honest v1 limits: one output's worth of viewport is assumed, xdg popups
(menus) aren't rendered yet, outputs must be unrotated, and there's no
hardware cursor plane yet (a nested parent shows its cursor; on DRM
bare metal there is none yet).

---

## How it works

```
src/dive3d.h/.c   The whole 3D model, pure C99 + libm, no X/GL:
                  vec3/mat4, perspective camera, project/raycast/
                  drag-plane picking, spring+inertia window physics.
                  This is the part that's unit-tested (33 checks).
src/main.c        The native WM: XComposite manual redirect, Damage,
                  GLX texture-from-pixmap rendering, passive grabs for
                  3D drags, EWMH basics, fullscreen, cascade/grid.
src/config.h      Mod key, colours, terminal command.
web/              Browser twin: WebGL1 renderer, JS port of the same
                  maths, canvas-textured fake windows, 6-DOF panel.
tests/            Unit tests for dive3d (projection round-trips,
                  rotated-plane picking, drag plane, Z clamp, springs).
demo/headless.c   `make demo`: scripted drag/scroll/rotate/orbit
                  gestures printed as on-screen rectangles.
docs/DESIGN.md    Architecture notes, conventions, known limitations,
                  and the roadmap (Wayland port, server-side decorations…).
```

Picking is a **ray cast**: the pointer becomes a ray through the perspective
camera, intersected with each window's (possibly rotated) plane — so you can
grab a tilted window, or one buried behind another, exactly where you see it.
Dragging in X/Y is a ray∩plane test against `z = window.z`; the wheel simply
changes that z. One maths core drives the native WM, the tests, the headless
demo and the browser twin, so the gestures feel identical everywhere.

Desktop space is right-handed (X right, Y up, Z toward you), units are
"pixels at z=0". Windows spring toward their targets (stiff while held, glidy
on release, with fling velocity), can sit anywhere in
x ∈ [−1700,1700], y ∈ [−950,950], z ∈ [−950, ~1150] (and never cross the camera).

## Tests

```sh
make test    # dive3d tests: 33 passed, 0 failed
make demo    # narrative walkthrough of every gesture, numerically
```

## Status & honest limitations

v0.1. The 3D core is fully tested; the native WM compiles clean
(`-Wall -Wextra`) against both current and older X11 headers (the Makefile
probes for the 2-arg vs 5-arg `XCompositeNameWindowPixmap` and for
`XFixesSetWindowShapeInput`, so older libXcomposite/libXfixes — e.g. on
ALT Linux — build via fallbacks) and runs the
standard composited-WM playbook, but **has not yet had its first live X session
in this repo's CI** (there's no X server in the development sandbox) — the
browser twin is the battle-tested path today. Known v1 limitations, detailed in
`docs/DESIGN.md`:

- Input routing uses the X server's 2D stacking (restacked by depth ~10×/s), so
  a heavily rotated overlap can disagree with the picture by a few pixels.
- No server-side titlebars yet — clients draw their own (CSD), dive adds the
  focus glow; Super+drag moves from anywhere.
- No multi-monitor / RandR handling yet; single screen.
- X11 only for now; a Wayland port (wlroots) is the documented next step.

## License

MIT — see `LICENSE`.
