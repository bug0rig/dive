# dive design notes

## Goal

A Linux window manager whose windows are not stuck to a 2D plane. Every window
is a card in a 3D volume with six freedoms (position X/Y/Z, yaw/pitch/roll),
and the primary gestures operate directly on those freedoms:

| gesture | 3D operation |
|---|---|
| drag | translate in the plane parallel to the screen at the window's z |
| wheel (while dragging / Super+wheel) | translate along z |
| right-drag | rotate yaw/pitch |
| double-click | identity rotation |
| drag empty space | orbit camera |
| wheel on empty space | dolly camera |

"However and wherever you want" is literal: targets are clamped only to a
generous volume (x ±1700, y ±950, z −950…1150, and never through the camera),
rotations clamp at ±77° yaw/pitch (full roll), and cascade/grid arrangements
assign *depths*, not just slots.

## One maths core, three front-ends

`src/dive3d.{h,c}` is the entire model — vec3/mat4, camera, projection,
raycast picking, drag-plane intersection, spring/inertia update — in pure C99
with no X11 or GL dependency. It is consumed by:

- `src/main.c` — the native composited X11 WM. Renders each client's
  XComposite pixmap as a GL quad with `model = T(pos)·Rz·Ry·Rx·S(w,h,1)`.
- `demo/headless.c` — scripted gestures printed numerically (CI-friendly proof).
- `tests/test_dive3d.c` — 33 assertions: projection round-trips (project a
  corner → raycast back → recover local coords), rotated-plane picking,
  edge-on rejection, depth ordering, drag-plane stability, wheel-Z clamping,
  spring convergence, stiff-while-dragging.

`web/app.js` is a deliberate line-for-line JS port of dive3d (same formulas,
same constants, same clamps), rendering canvas-textured fake windows with
WebGL1. The duplication is intentional: the twin must run with zero build
step anywhere, while the C core can be verified headless. If you change a
constant in one, change it in the other (they are currently identical).

### Conventions

- Desktop space: right-handed, X right, **Y up**, **Z toward the viewer**.
  Screen pixels are Y-down; all conversion happens in `project_point` /
  `ray_from_screen`.
- Units are pixels-at-z=0. Default camera: orbit yaw −8°, pitch +6°,
  distance 1700, vertical FOV 55°. The slight default orbit is deliberate —
  depth should read instantly, before any input.
- Windows face +Z. Texture UV (0,0) is bottom-left; the GL flipY / canvas
  conventions are handled at upload so canvas y-down maps correctly.
- Rotation composition `R = Rz(roll)·Ry(yaw)·Rx(pitch)` everywhere
  (model matrix, raycast inverse, normals).

### Picking & dragging

Picking casts a ray from the camera through the pointer and intersects it
with each window's rotated plane (transform ray into window-local space,
intersect z=0, bounds-check ±w/2,±h/2 with a 2-unit grace). Nearest hit wins.
This is what makes grabbing a tilted or buried window exact.

X/Y dragging intersects the pointer ray with the plane `z = target.z` and
keeps the grab offset, so the grabbed point tracks the pointer 1:1 at any
depth or camera angle. Wheel changes `target.z`; the drag plane follows.

### Motion model

Each window has a visible transform and a target transform. Visible state
springs toward the target exponentially (rate 22/s while dragging for a 1:1
feel, 7.5/s free). While dragging, velocity is tracked from actual motion;
on release the target glides with that velocity decaying at 3.2/s — fling
windows and they slide, then settle. Angles spring along the shortest wrap
path so "snap flat" never spins the long way. `web/app.js` mirrors this
exactly (plus spawn-from-the-deep and minimize-to-dock tweens).

## Native WM architecture (`src/main.c`)

- **Become the WM** by selecting `SubstructureRedirectMask` on the root
  (fails loudly if another WM is running). Adopt pre-existing windows via
  `XQueryTree` (restart-safe).
- **Clients**: manual XComposite redirect + per-client XDamage
  (`XDamageReportRawRectangles`). Size grants honour ConfigureRequests but
  position is dive's business — clients live at (0,0) in X and are placed by
  the 3D model when rendering. `XCompositeNameWindowPixmap` names the
  pixmap (recreated on ConfigureNotify size changes) through a wrapper
  that supports **both** historical signatures — the old 2-argument form
  (still shipped by e.g. ALT Linux's libXcomposite) and the modern
  5-argument form. The Makefile probes the installed headers
  (`tests/probe/`) and defines the fallback automatically; the same probe
  mechanism selects `XFixesSetWindowShapeInput` vs the older
  `XFixesSetWindowShapeRegion(ShapeInput)` for the overlay input shape.
- **Output**: a fullscreen override-redirect GLX window. Its *input shape is
  emptied* (XFixesSetWindowShapeInput), so pointer events fall through to
  clients while pixels composite on top. Texture-from-pixmap
  (`GLX_EXT_texture_from_pixmap`, function pointers loaded via
  `glXGetProcAddressARB` to avoid a glxext.h dependency) is the fast path;
  an XGetImage+upload fallback covers drivers without it.
- **Rendering**: painter order by camera depth (far→near), depth test on,
  one fixed directional light + GL_COLOR_MATERIAL (so glColor alpha drives
  opacity fades), exponential fog by depth, soft shadow quads projected on
  the back wall, grid wall/floor and a z=0 "home plane" rectangle as spatial
  anchors, and a depth beam on the focused window.
- **Input**: passive grabs on the root. Super/Alt+Button1/2/3 (Async) start
  drags and immediately take a pointer grab; Super/Alt+wheel (Async) pushes
  Z. A separate AnyButton/AnyModifier **sync** grab exists only to note focus
  on plain clicks — every such event is replayed with
  `XAllowEvents(ReplayPointer)` so clients receive clicks and plain wheel
  scrolling untouched. (Getting this replay right is the difference between
  a WM and a pointer freeze; see the wheel handler.)
- **Stacking**: `XRestackWindows` by depth at ~10 Hz so the X server's 2D
  hit-testing approximately matches the 3D picture for unmodified clicks.
- **EWMH**: `_NET_SUPPORTED` (client list, active window, wm name/state,
  desktop count), `_NET_WM_STATE_FULLSCREEN` toggle, focus follows
  click-to-focus + Super+Tab. No pager/taskbar protocol beyond that yet.

### Known limitations (v1, honest list)

1. **2D input vs 3D picture skew.** Unmodified clicks route through X's
   stacking, which is restacked by *centre depth*. A window rotated 70°
   overlapping another can own pixels in the picture that X delivers to its
   neighbour (or vice versa). Fixed in the Wayland build (Roadmap #5),
   where the compositor owns input entirely and raycasts like the web twin.
2. **No server-side decorations.** Clients draw their own titlebars (CSD);
   dive adds a focus glow/border quad. Super+drag works from anywhere, so
   decoration-less clients (terminals) are still fully movable.
3. **Single screen, no RandR.** One 1920×1080-ish volume; multi-monitor is
   future work (each output would get its own camera frustum slice).
4. **Fixed-function GL** (immediate mode, glBegin/glEnd). Fine for GLX
   compat contexts everywhere; a shader rewrite comes with the Wayland port.
5. **Not yet live-X-tested.** The core is unit-tested and the WM compiles
   warning-free, but its first real session is still ahead of it (the dev
   sandbox has no X server). `Xvfb` nested instructions are in the README.

## Roadmap

1. Live-test under Xvfb + real Xorg; fix the inevitable first-session bugs.
2. Server-side titlebars drawn as a second quad (title text via a tiny
   bitmap-font texture atlas), with drag-from-titlebar and buttons.
3. Window resize gestures natively (corner grip like the web twin), snap
   assists (magnetic half/centre positions in X/Y, depth stops at z=0).
4. Multi-monitor: one desktop volume per output, windows migrate by drag.
5. **Wayland port on wlroots** — done in v1 (`src/wayland.c`, `make wayland`):
   the dive3d core dropped in unchanged; wlroots gives surfaces + input
   ownership, so input routing is an exact ray cast (limitation #1 is gone
   there). Since wlroots 0.18's render-pass API only draws axis-aligned
   rects, windows are drawn with dive's own GLES2 shaders (2D + external-OES
   variants) via `wlr_gles2_texture_get_attribs()` /
   `wlr_gles2_renderer_get_buffer_fbo()`, presented with
   `wlr_output_commit_state()`. Still todo: xdg popups, multi-output
   viewports, hardware cursor, fractional scaling, scene-graph transforms.

## Why X11 first?

Because it is the only stack where a *complete* compositing 3D WM can be
written, reviewed and compile-verified in a headless sandbox today, and where
the same core can be proven by tests before anyone's desktop is at stake. The
web twin exists for the same reason: instant playability while the native
build matures.
