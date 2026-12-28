/*
 * dive/wayland.c — native Wayland compositor for dive, built on wlroots.
 *
 * On Wayland there is no X-style override-redirect overlay to draw into:
 * this program *is* the compositor. Clients (xdg-shell and XWayland)
 * hand us buffers; we draw each client's GL texture as a textured quad
 * in 3D space with our own GLES2 shaders, render the scene into a
 * wlroots allocator buffer, and present it via wlr_output_commit_state().
 *
 * Why not wlroots' render-pass API? Since wlroots 0.18 the pass API only
 * draws axis-aligned rectangles — there is no way to ask it for a
 * perspective-transformed, rotated quad. So we use its two documented
 * GLES2 escape hatches:
 *
 *   - wlr_gles2_texture_get_attribs()    → the client's GL texture id
 *     (GL_TEXTURE_2D for SHM/dmabuf-as-2D, GL_TEXTURE_EXTERNAL_OES for
 *     EGLImage/dmabuf clients; both shader variants are compiled here)
 *   - wlr_gles2_renderer_get_buffer_fbo() → an FBO wrapping our output
 *     buffer, which we render into and then commit.
 *
 * Texture orientation: wlroots' own GLES2 pass maps the destination
 * rect's top-left corner to uv (0,0) for an untransformed texture
 * (see set_tex_matrix() in wlroots' render/gles2/pass.c), so our quad
 * uses TL(0,0) TR(1,0) BR(1,1) BL(0,1) in y-up desktop space.
 *
 * Input routing is exact: the pointer position is un-projected through
 * the camera and ray-cast against the rotated window planes
 * (win3d_raycast), so hover/focus/buttons land on the visible quad even
 * when a window is tilted or pushed deep in Z. Surface-local coords
 * sent to clients come from the ray/plane hit point (lx, ly relative to
 * the window centre, y up) → (lx + w/2, h/2 - ly).
 *
 * Controls (same spirit as the X11 build):
 *   Super+left-drag        move window on its screen plane
 *   Super+Alt+left-drag    resize window
 *   Super+Shift+left-drag  rotate window (yaw/pitch)
 *   Super+left-drag (bg)   orbit camera
 *   Super+wheel            push/pull window in Z (also while dragging)
 *   Super+I/K/J/L          pitch/yaw the focused window
 *   Super+Q/E              yaw focused window
 *   Super+[ ]              roll focused window
 *   Super+, / .            push focused window away / toward viewer
 *   Super+T                flatten focused window
 *   Super+F                toggle focus-follows-mouse
 *   Super+Tab / Alt+Tab    cycle focus (Shift = backwards)
 *   Super+Enter            spawn terminal ($DIVE_TERMINAL or weston-terminal)
 *   Super+C / Alt+F4       close focused window
 *   Super+Esc              quit
 *
 * Running (any wlroots backend works):
 *   ./dive-wayland                                   # DRM if session allows
 *   WLR_BACKENDS=x11 ./dive-wayland                  # nested in X11
 *   WLR_BACKENDS=wayland ./dive-wayland              # nested in Weston/etc.
 *   WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1 ./dive-wayland  # smoke test
 * Then point clients at the socket it prints, e.g.:
 *   WAYLAND_DISPLAY=wayland-1 weston-terminal &
 *
 * Build: `make dive-wayland` (needs wlroots >= 0.18, wayland-server,
 * xkbcommon, pixman-1, libdrm and GLESv2 development packages).
 *
 * Known v1 limitations: single "viewport" shared by all outputs (fine
 * for one monitor), xdg popups are not rendered yet, outputs are
 * assumed unrotated, and there is no hardware cursor plane (nested
 * parents show their own cursor; DRM sessions show none yet).
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef WLR_USE_UNSTABLE
#define WLR_USE_UNSTABLE 1
#endif
#define DIVE_NO_X11_CONFIG 1

#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <wayland-server-core.h>
#include <pixman.h>
#include <xkbcommon/xkbcommon.h>
#include <linux/input-event-codes.h>
#include <drm_fourcc.h>

#include <wlr/backend.h>
#include <wlr/backend/drm.h>
#include <wlr/backend/headless.h>
#include <wlr/backend/x11.h>
#include <wlr/render/allocator.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/egl.h>
#include <wlr/render/gles2.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_shm.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>
#include <wlr/xwayland/xwayland.h>

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#include "dive3d.h"
#include "config.h"

/* wl_pointer.axis vertical scrolling is protocol value 0 in every
 * libwayland version (newer headers renamed the enum entry from
 * WL_POINTER_AXIS_VERTICAL to WL_POINTER_AXIS_VERTICAL_SCROLL;
 * comparing against the old name breaks there, against the new
 * name breaks on older headers — the value is stable). */
#define DIVE_AXIS_VERTICAL ((enum wl_pointer_axis)0)


/* ------------------------------------------------------------------ */
/* helpers                                                             */

static void *xcalloc(size_t n, size_t sz) {
	void *p = calloc(n, sz);
	if (!p) { perror("dive-wayland: calloc"); exit(1); }
	return p;
}
static char *xstrdup_null(const char *s) {
	if (!s) return NULL;
	char *p = strdup(s);
	if (!p) { perror("dive-wayland: strdup"); exit(1); }
	return p;
}
static int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

/* ------------------------------------------------------------------ */
/* state                                                               */

enum dive_grab_kind {
	GRAB_NONE = 0,
	GRAB_MOVE,
	GRAB_RESIZE,
	GRAB_ROTATE,
	GRAB_ORBIT,
};

enum dive_window_kind { WIN_XDG, WIN_XWAYLAND };

struct dive_server;
struct dive_window;

struct dive_window {
	struct wl_list link;
	struct dive_server *server;
	enum dive_window_kind kind;
	struct wlr_surface *surface;
	struct wlr_xdg_surface *xdg_surface;
	struct wlr_xdg_toplevel *toplevel;
	struct wlr_xwayland_surface *xwl_surface;
	win3d win;
	char *title;
	char *app_id;
	bool mapped;
	bool placed;
	bool dead;
	bool surface_attached;
	bool role_attached;

	/* surface listeners */
	struct wl_listener on_commit;
	struct wl_listener on_map;
	struct wl_listener on_unmap;
	struct wl_listener on_surface_destroy;
	/* xdg listeners */
	struct wl_listener on_xdg_destroy;      /* wlr_xdg_surface destroy */
	struct wl_listener on_toplevel_destroy;
	struct wl_listener on_req_move;
	struct wl_listener on_req_resize;
	struct wl_listener on_set_title;
	struct wl_listener on_set_app_id;
	/* xwayland listeners */
	struct wl_listener on_xwl_destroy;
	struct wl_listener on_xwl_close;
	struct wl_listener on_xwl_configure;
	struct wl_listener on_xwl_set_title;
	struct wl_listener on_xwl_map_request;
	struct wl_listener on_xwl_activate;
	struct wl_listener on_xwl_associate;
};

struct dive_output {
	struct wl_list link;
	struct dive_server *server;
	struct wlr_output *output;
	struct wl_listener on_frame;
	struct wl_listener on_destroy;
	struct wlr_buffer *buffers[2];
	int next_buffer;
	int buf_w, buf_h;
};

struct dive_keyboard {
	struct wl_list link;
	struct dive_server *server;
	struct wlr_keyboard *kb;
	struct wl_listener on_key;
	struct wl_listener on_modifiers;
	struct wl_listener on_destroy;
	bool consumed[1024]; /* by evdev keycode: swallows the release too */
};

struct dive_pointer_dev {
	struct dive_server *server;
	struct wlr_pointer *pointer;
	struct wl_listener motion;
	struct wl_listener motion_abs;
	struct wl_listener button;
	struct wl_listener axis;
	struct wl_listener dev_destroy;
};

struct dive_glprog {
	GLuint prog;
	GLint a_pos, a_uv, u_mvp, u_tex, u_color;
};

struct dive_server {
	struct wl_display *display;
	struct wl_event_loop *loop;
	struct wl_event_source *tick_source;
	struct wlr_backend *backend;
	struct wlr_renderer *renderer;
	struct wlr_allocator *allocator;
	struct wlr_session *session;
	struct wlr_seat *seat;
	struct wlr_compositor *compositor;
	struct wlr_xdg_shell *xdg_shell;
	struct wlr_xwayland *xwayland;

	struct wl_list outputs;     /* struct dive_output */
	struct wl_list keyboards;   /* struct dive_keyboard */
	struct wl_list windows;     /* struct dive_window, head = topmost */
	struct dive_window *focused;
	struct dive_window *hovered;
	struct wlr_keyboard *current_keyboard;
	int next_window_id;
	int cascade;

	camera3d camera;
	int viewport_w, viewport_h;

	/* pointer state, output pixels (top-left origin, y down) */
	double px, py;
	struct wlr_surface *ptr_focus_surface;
	struct dive_window *ptr_focus_window;
	uint32_t buttons_down;       /* bits: button - BTN_LEFT */
	bool btn_forwarded[8];
	enum dive_grab_kind grab_kind;
	struct dive_window *grab_window;
	float grab_off_x, grab_off_y;        /* hit - target.pos at grab (MOVE) */
	double grab_sx, grab_sy;             /* screen pos at grab (RESIZE) */
	float grab_w, grab_h;                /* window size at grab (RESIZE) */
	double last_sx, last_sy;             /* previous motion (ROTATE/ORBIT) */

	int pointer_count;
	bool follow_mouse;
	bool dirty;
	char *term_cmd;

	struct dive_glprog gp_tex2d, gp_tex_ext, gp_solid;
	GLuint vbo_quad, vbo_quad_pos;

	struct dive_window **sort_buf;
	size_t sort_cap;
	/* off-screen render target for readback presentation */
	GLuint fb_tex, fb_fbo, fb_depth_rb;
	int fb_w, fb_h;
	unsigned char *fb_readback;
	size_t fb_readback_cap;
	bool fb_readback_logged;
	bool frame_logged;

	struct wl_listener on_new_output;
	struct wl_listener on_new_input;
	struct wl_listener on_new_xdg_surface;
	struct wl_listener on_new_xwayland_surface;
	struct wl_listener on_xwayland_ready;
};

/* forward declarations */
static void window_teardown(struct dive_window *w);
static void focus_window(struct dive_server *s, struct dive_window *w);
static void schedule_all(struct dive_server *s);
static void configure_size(struct dive_window *w);
static void update_seat_capabilities(struct dive_server *s);

/* ------------------------------------------------------------------ */
/* picking                                                             */

static int viewport_w_of(struct dive_server *s) { return s->viewport_w > 0 ? s->viewport_w : 1280; }
static int viewport_h_of(struct dive_server *s) { return s->viewport_h > 0 ? s->viewport_h : 800; }

/* Ray vs one window. Always fills lx/ly when the ray hits the plane
 * (values may be outside the rect); returns 1 only if inside. */
static int pick_on(struct dive_server *s, struct dive_window *w, double sx, double sy,
	float *lx, float *ly) {
	vec3 ro, rd;
	ray_from_screen(&s->camera, (float)viewport_w_of(s), (float)viewport_h_of(s),
		(float)sx, (float)sy, &ro, &rd);
	float t;
	return win3d_raycast(&w->win, ro, rd, &t, lx, ly);
}

static struct dive_window *pick(struct dive_server *s, double sx, double sy,
	float *lx_out, float *ly_out) {
	vec3 ro, rd;
	ray_from_screen(&s->camera, (float)viewport_w_of(s), (float)viewport_h_of(s),
		(float)sx, (float)sy, &ro, &rd);
	struct dive_window *best = NULL;
	float best_t = 1e30f, best_lx = 0, best_ly = 0;
	struct dive_window *w;
	wl_list_for_each(w, &s->windows, link) {
		if (w->dead || !w->mapped || !w->surface) continue;
		float t, lx, ly;
		if (win3d_raycast(&w->win, ro, rd, &t, &lx, &ly) && t < best_t) {
			best_t = t; best = w; best_lx = lx; best_ly = ly;
		}
	}
	if (best) {
		if (lx_out) *lx_out = best_lx;
		if (ly_out) *ly_out = best_ly;
	}
	return best;
}

/* desktop-local (centre-relative, y up) → surface pixels (origin TL) */
static void surface_local(struct dive_window *w, float lx, float ly, double *sx, double *sy) {
	double x = (double)(lx + w->win.w * 0.5f);
	double y = (double)(w->win.h * 0.5f - ly);
	if (x < 0) x = 0;
	if (y < 0) y = 0;
	if (x > w->win.w) x = w->win.w;
	if (y > w->win.h) y = w->win.h;
	*sx = x; *sy = y;
}

/* ------------------------------------------------------------------ */
/* window bookkeeping                                                  */

static void adopt_size(struct dive_window *w) {
	int nw = 0, nh = 0;
	if (w->kind == WIN_XDG && w->xdg_surface) {
		struct wlr_box g = w->xdg_surface->current.geometry;
		if (g.width > 0 && g.height > 0) { nw = g.width; nh = g.height; }
	}
	if (w->kind == WIN_XWAYLAND && w->xwl_surface) {
		nw = w->xwl_surface->width;
		nh = w->xwl_surface->height;
	}
	if (!nw && w->surface) {
		nw = w->surface->current.width;
		nh = w->surface->current.height;
	}
	if (nw >= 40 && nh >= 40) {
		w->win.w = (float)nw;
		w->win.h = (float)nh;
	}
}

static void configure_size(struct dive_window *w) {
	int cw = clampi((int)lroundf(w->win.w), 120, 16000);
	int ch = clampi((int)lroundf(w->win.h), 80, 16000);
	if (w->kind == WIN_XDG && w->toplevel) {
		wlr_xdg_toplevel_set_size(w->toplevel, cw, ch);
	} else if (w->kind == WIN_XWAYLAND && w->xwl_surface) {
		wlr_xwayland_surface_configure(w->xwl_surface, 0, 0,
			(uint16_t)clampi(cw, 1, 65535), (uint16_t)clampi(ch, 1, 65535));
	}
}

static void place_new(struct dive_server *s, struct dive_window *w) {
	int idx = s->cascade++;
	w->win.pos.x = -220.0f + (float)(idx % 6) * 80.0f;
	w->win.pos.y = 90.0f - (float)(idx % 4) * 55.0f;
	w->win.pos.z = -80.0f - (float)(idx % 5) * 90.0f;
	w->win.target = w->win.pos;
	w->win.vel = v3(0, 0, 0);
	w->win.yaw = w->win.pitch = w->win.roll = 0;
	w->win.t_yaw = w->win.t_pitch = w->win.t_roll = 0;
	win3d_clamp_targets(&w->win);
}

static void raise_window(struct dive_server *s, struct dive_window *w) {
	wl_list_remove(&w->link);
	wl_list_insert(&s->windows, &w->link);
}

static void focus_window(struct dive_server *s, struct dive_window *w) {
	struct dive_window *prev = s->focused;
	if (prev == w) {
		if (w) raise_window(s, w);
		return;
	}
	if (prev && !prev->dead) {
		prev->win.focused = 0;
		if (prev->kind == WIN_XDG && prev->toplevel)
			wlr_xdg_toplevel_set_activated(prev->toplevel, false);
		if (prev->kind == WIN_XWAYLAND && prev->xwl_surface)
			wlr_xwayland_surface_activate(prev->xwl_surface, false);
	}
	s->focused = w;
	if (!w) {
		wlr_seat_keyboard_clear_focus(s->seat);
		return;
	}
	w->win.focused = 1;
	if (w->kind == WIN_XDG && w->toplevel)
		wlr_xdg_toplevel_set_activated(w->toplevel, true);
	if (w->kind == WIN_XWAYLAND && w->xwl_surface)
		wlr_xwayland_surface_activate(w->xwl_surface, true);
	if (w->surface && s->current_keyboard)
		wlr_seat_keyboard_notify_enter(s->seat, w->surface,
			s->current_keyboard->keycodes, s->current_keyboard->num_keycodes,
			&s->current_keyboard->modifiers);
	raise_window(s, w);
	s->dirty = true;
}

static void close_window(struct dive_window *w) {
	if (w->kind == WIN_XDG && w->toplevel) {
		wlr_xdg_toplevel_send_close(w->toplevel);
	} else if (w->kind == WIN_XWAYLAND && w->xwl_surface) {
		wlr_xwayland_surface_close(w->xwl_surface);
	}
}

/* Single teardown entry point (role destroy, with surface destroy as a
 * backstop). Safe because wlroots emits a object's destroy signal before
 * freeing it, and role objects are destroyed before their wl_surface. */
static void window_teardown(struct dive_window *w) {
	if (!w || w->dead) return;
	w->dead = true;
	struct dive_server *s = w->server;
	bool was_focused = (s && s->focused == w);
	if (s) {
		if (s->focused == w) s->focused = NULL;
		if (s->hovered == w) s->hovered = NULL;
		if (s->grab_window == w) { s->grab_window = NULL; s->grab_kind = GRAB_NONE; }
		if (s->ptr_focus_window == w) { s->ptr_focus_window = NULL; s->ptr_focus_surface = NULL; }
	}

	if (w->surface_attached) {
		wl_list_remove(&w->on_commit.link);
		wl_list_remove(&w->on_map.link);
		wl_list_remove(&w->on_unmap.link);
		wl_list_remove(&w->on_surface_destroy.link);
		w->surface_attached = false;
	}
	if (w->kind == WIN_XDG) {
		if (w->xdg_surface)
			wl_list_remove(&w->on_xdg_destroy.link);
		if (w->toplevel) {
			wl_list_remove(&w->on_toplevel_destroy.link);
			wl_list_remove(&w->on_req_move.link);
			wl_list_remove(&w->on_req_resize.link);
					wl_list_remove(&w->on_set_title.link);
			wl_list_remove(&w->on_set_app_id.link);
		}
	} else {
		wl_list_remove(&w->on_xwl_destroy.link);
		wl_list_remove(&w->on_xwl_close.link);
		wl_list_remove(&w->on_xwl_configure.link);
		wl_list_remove(&w->on_xwl_set_title.link);
		wl_list_remove(&w->on_xwl_map_request.link);
		wl_list_remove(&w->on_xwl_activate.link);
		wl_list_remove(&w->on_xwl_associate.link);
	}
	w->role_attached = false;
	wl_list_remove(&w->link);
	free(w->title);
	free(w->app_id);
	free(w);

	if (s) {
		if (was_focused) {
			struct dive_window *next = wl_list_empty(&s->windows) ? NULL
				: wl_container_of(s->windows.next, next, link);
			if (next && !next->dead)
				focus_window(s, next);
			else
				wlr_seat_keyboard_clear_focus(s->seat);
		}
		s->dirty = true;
		schedule_all(s);
	}
}

/* ------------------------------------------------------------------ */
/* surface / role event handlers                                       */

static void surface_commit(struct wl_listener *l, void *data) {
	(void)data;
	struct dive_window *w = wl_container_of(l, w, on_commit);
	if (w->dead) return;
	adopt_size(w);
	w->server->dirty = true;
	schedule_all(w->server);
}

static void surface_map(struct wl_listener *l, void *data) {
	(void)data;
	struct dive_window *w = wl_container_of(l, w, on_map);
	if (w->dead) return;
	struct dive_server *s = w->server;
	w->mapped = true;
	adopt_size(w);
	if (!w->placed) {
		place_new(s, w);
		w->placed = true;
		configure_size(w);
	}
	focus_window(s, w);
	wlr_log(WLR_INFO, "window mapped (%dx%d)", (int)w->win.w, (int)w->win.h);
	s->dirty = true;
	schedule_all(s);
}

static void surface_unmap(struct wl_listener *l, void *data) {
	(void)data;
	struct dive_window *w = wl_container_of(l, w, on_unmap);
	if (w->dead) return;
	struct dive_server *s = w->server;
	w->mapped = false;
	wlr_log(WLR_INFO, "window unmapped (%dx%d)", (int)w->win.w, (int)w->win.h);
	if (s->focused == w) focus_window(s, NULL);
	if (s->hovered == w) s->hovered = NULL;
	s->dirty = true;
	schedule_all(s);
}

static void surface_destroy(struct wl_listener *l, void *data) {
	(void)data;
	struct dive_window *w = wl_container_of(l, w, on_surface_destroy);
	window_teardown(w);
}

static void attach_surface(struct dive_window *w) {
	if (w->surface_attached || !w->surface) return;
	w->on_commit.notify = surface_commit;
	wl_signal_add(&w->surface->events.commit, &w->on_commit);
	w->on_map.notify = surface_map;
	wl_signal_add(&w->surface->events.map, &w->on_map);
	w->on_unmap.notify = surface_unmap;
	wl_signal_add(&w->surface->events.unmap, &w->on_unmap);
	w->on_surface_destroy.notify = surface_destroy;
	wl_signal_add(&w->surface->events.destroy, &w->on_surface_destroy);
	w->surface_attached = true;
}

/* --- xdg --- */
static void xdg_surface_destroy(struct wl_listener *l, void *data) {
	(void)data;
	struct dive_window *w = wl_container_of(l, w, on_xdg_destroy);
	window_teardown(w);
}
static void toplevel_destroy(struct wl_listener *l, void *data) {
	(void)data;
	struct dive_window *w = wl_container_of(l, w, on_toplevel_destroy);
	if (!w->dead) w->toplevel = NULL;
}

/* grabs (defined below) */
static void start_grab(struct dive_server *s, enum dive_grab_kind kind, struct dive_window *w);

static void req_move(struct wl_listener *l, void *data) {
	(void)data;
	struct dive_window *w = wl_container_of(l, w, on_req_move);
	if (w->dead) return;
	focus_window(w->server, w);
	start_grab(w->server, GRAB_MOVE, w);
}
static void req_resize(struct wl_listener *l, void *data) {
	(void)data;
	struct dive_window *w = wl_container_of(l, w, on_req_resize);
	if (w->dead) return;
	focus_window(w->server, w);
	start_grab(w->server, GRAB_RESIZE, w);
}
static void set_title_xdg(struct wl_listener *l, void *data) {
	(void)data;
	struct dive_window *w = wl_container_of(l, w, on_set_title);
	if (w->dead || !w->toplevel) return;
	free(w->title);
	w->title = xstrdup_null(w->toplevel->title);
}
static void set_app_id_xdg(struct wl_listener *l, void *data) {
	(void)data;
	struct dive_window *w = wl_container_of(l, w, on_set_app_id);
	if (w->dead || !w->toplevel) return;
	free(w->app_id);
	w->app_id = xstrdup_null(w->toplevel->app_id);
}

/* --- xwayland --- */
static void xwl_destroy(struct wl_listener *l, void *data) {
	(void)data;
	struct dive_window *w = wl_container_of(l, w, on_xwl_destroy);
	window_teardown(w);
}
static void xwl_close(struct wl_listener *l, void *data) {
	(void)data;
	struct dive_window *w = wl_container_of(l, w, on_xwl_close);
	if (!w->dead) close_window(w);
}
static void xwl_configure(struct wl_listener *l, void *data) {
	struct dive_window *w = wl_container_of(l, w, on_xwl_configure);
	struct wlr_xwayland_surface_configure_event *ev = data;
	if (w->dead || !w->xwl_surface) return;
	/* Client-initiated geometry: accept the size, keep our position. */
	if (ev->width >= 120 && ev->height >= 80) {
		w->win.w = ev->width;
		w->win.h = ev->height;
	}
	wlr_xwayland_surface_configure(w->xwl_surface, ev->x, ev->y, ev->width, ev->height);
	w->server->dirty = true;
}
static void xwl_set_title(struct wl_listener *l, void *data) {
	(void)data;
	struct dive_window *w = wl_container_of(l, w, on_xwl_set_title);
	if (w->dead || !w->xwl_surface) return;
	free(w->title);
	w->title = xstrdup_null(w->xwl_surface->title);
}
static void xwl_map_request(struct wl_listener *l, void *data) {
	(void)data;
	struct dive_window *w = wl_container_of(l, w, on_xwl_map_request);
	if (w->dead || !w->xwl_surface) return;
	adopt_size(w);
	configure_size(w);
}
static void xwl_activate(struct wl_listener *l, void *data) {
	(void)data;
	struct dive_window *w = wl_container_of(l, w, on_xwl_activate);
	if (!w->dead) focus_window(w->server, w);
}
static void xwl_associate(struct wl_listener *l, void *data) {
	(void)data;
	struct dive_window *w = wl_container_of(l, w, on_xwl_associate);
	if (w->dead || !w->xwl_surface) return;
	w->surface = w->xwl_surface->surface;
	attach_surface(w);
}

/* ------------------------------------------------------------------ */
/* grabs + pointer input                                               */

static void release_ptr_focus(struct dive_server *s) {
	if (s->ptr_focus_surface) {
		wlr_seat_pointer_notify_clear_focus(s->seat);
		s->ptr_focus_surface = NULL;
		s->ptr_focus_window = NULL;
	}
}

static void compute_move_offset(struct dive_server *s, struct dive_window *w) {
	vec3 ro, rd, hit;
	ray_from_screen(&s->camera, (float)viewport_w_of(s), (float)viewport_h_of(s),
		(float)s->px, (float)s->py, &ro, &rd);
	if (ray_plane_z(ro, rd, w->win.target.z, &hit)) {
		s->grab_off_x = hit.x - w->win.target.x;
		s->grab_off_y = hit.y - w->win.target.y;
	} else {
		s->grab_off_x = 0;
		s->grab_off_y = 0;
	}
}

static void start_grab(struct dive_server *s, enum dive_grab_kind kind, struct dive_window *w) {
	s->grab_kind = kind;
	s->grab_window = w;
	s->last_sx = s->px;
	s->last_sy = s->py;
	s->grab_sx = s->px;
	s->grab_sy = s->py;
	if (w) {
		s->grab_w = w->win.w;
		s->grab_h = w->win.h;
		w->win.dragging = 1;
	}
	if (kind == GRAB_MOVE && w) compute_move_offset(s, w);
	release_ptr_focus(s);
	s->dirty = true;
}

static void end_grab(struct dive_server *s) {
	if (s->grab_window) s->grab_window->win.dragging = 0;
	s->grab_kind = GRAB_NONE;
	s->grab_window = NULL;
	s->dirty = true;
}

static void grab_motion(struct dive_server *s, double x, double y) {
	double dx = x - s->last_sx;
	double dy = y - s->last_sy;
	struct dive_window *w = s->grab_window;
	switch (s->grab_kind) {
	case GRAB_MOVE:
		if (w) {
			vec3 ro, rd, hit;
			ray_from_screen(&s->camera, (float)viewport_w_of(s), (float)viewport_h_of(s),
				(float)x, (float)y, &ro, &rd);
			if (ray_plane_z(ro, rd, w->win.target.z, &hit)) {
				w->win.target.x = hit.x - s->grab_off_x;
				w->win.target.y = hit.y - s->grab_off_y;
				win3d_clamp_targets(&w->win);
			}
		}
		break;
	case GRAB_RESIZE:
		if (w) {
			float nw = s->grab_w + (float)(x - s->grab_sx);
			float nh = s->grab_h + (float)(y - s->grab_sy);
			if (nw < 120.0f) nw = 120.0f;
			if (nh < 80.0f) nh = 80.0f;
			if (nw > 8000.0f) nw = 8000.0f;
			if (nh > 8000.0f) nh = 8000.0f;
			w->win.w = nw;
			w->win.h = nh;
			configure_size(w);
		}
		break;
	case GRAB_ROTATE:
		if (w) {
			w->win.t_yaw += (float)dx * 0.0045f;
			w->win.t_pitch += (float)dy * 0.0045f;
			win3d_clamp_targets(&w->win);
		}
		break;
	case GRAB_ORBIT:
		s->camera.yaw -= (float)dx * 0.003f;
		s->camera.pitch += (float)dy * 0.003f;
		if (s->camera.pitch < -1.2f) s->camera.pitch = -1.2f;
		if (s->camera.pitch > 1.2f) s->camera.pitch = 1.2f;
		break;
	default:
		break;
	}
	s->last_sx = x;
	s->last_sy = y;
	s->dirty = true;
}

static void dive_pointer_motion(struct dive_server *s, uint32_t time_msec, double x, double y) {
	if (s->viewport_w > 0 && s->viewport_h > 0) {
		if (x < 0) x = 0;
		if (y < 0) y = 0;
		if (x > s->viewport_w) x = s->viewport_w;
		if (y > s->viewport_h) y = s->viewport_h;
	}
	s->px = x;
	s->py = y;

	if (s->grab_kind != GRAB_NONE) {
		grab_motion(s, x, y);
		return;
	}

	float lx = 0, ly = 0;
	struct dive_window *hit = pick(s, x, y, &lx, &ly);

	/* While a plain (non-grab) button is held, keep events flowing to
	 * the surface that got the press, like any other compositor. */
	if (s->buttons_down && s->ptr_focus_window && !s->ptr_focus_window->dead) {
		struct dive_window *fw = s->ptr_focus_window;
		float flx = 0, fly = 0;
		pick_on(s, fw, x, y, &flx, &fly);
		hit = fw; lx = flx; ly = fly;
	}

	s->hovered = hit;
	if (hit && hit->surface) {
		double sx, sy;
		surface_local(hit, lx, ly, &sx, &sy);
		if (s->ptr_focus_surface != hit->surface) {
			wlr_seat_pointer_notify_enter(s->seat, hit->surface, sx, sy);
			s->ptr_focus_surface = hit->surface;
			s->ptr_focus_window = hit;
		} else {
			wlr_seat_pointer_notify_motion(s->seat, time_msec, sx, sy);
		}
		if (s->follow_mouse) focus_window(s, hit);
	} else {
		release_ptr_focus(s);
	}
	s->dirty = true;
}

static void dive_pointer_button(struct dive_server *s, uint32_t time_msec,
	uint32_t button, bool pressed) {
	int idx = (int)button - (int)BTN_LEFT;
	bool idx_ok = idx >= 0 && idx < 8;
	uint32_t mods = s->current_keyboard ? wlr_keyboard_get_modifiers(s->current_keyboard) : 0;
	bool super = (mods & WLR_MODIFIER_LOGO) != 0;
	bool alt = (mods & WLR_MODIFIER_ALT) != 0;
	bool shift = (mods & WLR_MODIFIER_SHIFT) != 0;

	float lx = 0, ly = 0;
	struct dive_window *hit = pick(s, s->px, s->py, &lx, &ly);

	if (pressed) {
		if (idx_ok) s->buttons_down |= (1u << idx);
		if (button == BTN_LEFT && super) {
			if (hit) focus_window(s, hit);
			if (shift && hit)
				start_grab(s, GRAB_ROTATE, hit);
			else if (alt && hit)
				start_grab(s, GRAB_RESIZE, hit);
			else if (hit)
				start_grab(s, GRAB_MOVE, hit);
			else
				start_grab(s, GRAB_ORBIT, NULL);
			if (idx_ok) s->btn_forwarded[idx] = false;
			s->dirty = true;
			return;
		}
		if (hit && hit->surface) {
			focus_window(s, hit);
			double sx, sy;
			surface_local(hit, lx, ly, &sx, &sy);
			wlr_seat_pointer_notify_enter(s->seat, hit->surface, sx, sy);
			s->ptr_focus_surface = hit->surface;
			s->ptr_focus_window = hit;
			wlr_seat_pointer_notify_button(s->seat, time_msec, button,
				WL_POINTER_BUTTON_STATE_PRESSED);
			if (idx_ok) s->btn_forwarded[idx] = true;
		} else {
			focus_window(s, NULL);
			if (idx_ok) s->btn_forwarded[idx] = false;
		}
	} else {
		if (idx_ok) s->buttons_down &= ~(1u << idx);
		if (s->grab_kind != GRAB_NONE) {
			if (button == BTN_LEFT) end_grab(s);
			if (idx_ok) s->btn_forwarded[idx] = false;
			s->dirty = true;
			return;
		}
		if (idx_ok && s->btn_forwarded[idx]) {
			wlr_seat_pointer_notify_button(s->seat, time_msec, button,
				WL_POINTER_BUTTON_STATE_RELEASED);
			s->btn_forwarded[idx] = false;
		}
	}
}

static void dive_pointer_axis(struct dive_server *s, uint32_t time_msec,
	enum wl_pointer_axis axis, double value, int32_t value_discrete,
	enum wl_pointer_axis_source source,
	enum wl_pointer_axis_relative_direction rel_dir) {
	uint32_t mods = s->current_keyboard ? wlr_keyboard_get_modifiers(s->current_keyboard) : 0;
	bool super = (mods & WLR_MODIFIER_LOGO) != 0;

	if (axis == DIVE_AXIS_VERTICAL && super) {
		float lx = 0, ly = 0;
		struct dive_window *t = pick(s, s->px, s->py, &lx, &ly);
		if (!t) t = s->grab_window;
		if (!t) t = s->focused;
		if (t && !t->dead) {
			float dz;
			if (value_discrete != 0)
				dz = -(float)value_discrete * DIVE_WHEEL_Z_STEP;
			else
				dz = -(float)value * (DIVE_WHEEL_Z_STEP / 12.0f);
			win3d_push_z(&t->win, dz);
			win3d_clamp_targets(&t->win);
			if (s->grab_kind == GRAB_MOVE && s->grab_window == t)
				compute_move_offset(s, t);
			s->dirty = true;
			return;
		}
	}

	float lx = 0, ly = 0;
	struct dive_window *hit = pick(s, s->px, s->py, &lx, &ly);
	if (hit && hit->surface && s->ptr_focus_surface == hit->surface) {
		wlr_seat_pointer_notify_axis(s->seat, time_msec, axis, value,
			value_discrete, source, rel_dir);
	}
}

/* --- raw device dispatchers --- */
static void ptr_motion(struct wl_listener *l, void *data) {
	struct dive_pointer_dev *pd = wl_container_of(l, pd, motion);
	struct wlr_pointer_motion_event *ev = data;
	dive_pointer_motion(pd->server, ev->time_msec,
		pd->server->px + ev->delta_x, pd->server->py + ev->delta_y);
}
static void ptr_motion_abs(struct wl_listener *l, void *data) {
	struct dive_pointer_dev *pd = wl_container_of(l, pd, motion_abs);
	struct wlr_pointer_motion_absolute_event *ev = data;
	struct dive_server *s = pd->server;
	int vw = 1280, vh = 800;
	if (!wl_list_empty(&s->outputs)) {
		struct dive_output *dpo = wl_container_of(s->outputs.next, dpo, link);
		if (dpo->output->width > 0) vw = dpo->output->width;
		if (dpo->output->height > 0) vh = dpo->output->height;
	}
	dive_pointer_motion(s, ev->time_msec, ev->x * vw, ev->y * vh);
}
static void ptr_button(struct wl_listener *l, void *data) {
	struct dive_pointer_dev *pd = wl_container_of(l, pd, button);
	struct wlr_pointer_button_event *ev = data;
	dive_pointer_button(pd->server, ev->time_msec, ev->button,
		ev->state == WL_POINTER_BUTTON_STATE_PRESSED);
}
static void ptr_axis(struct wl_listener *l, void *data) {
	struct dive_pointer_dev *pd = wl_container_of(l, pd, axis);
	struct wlr_pointer_axis_event *ev = data;
	dive_pointer_axis(pd->server, ev->time_msec, ev->orientation, ev->delta,
		ev->delta_discrete, ev->source, ev->relative_direction);
}
static void ptr_dev_destroy(struct wl_listener *l, void *data) {
	(void)data;
	struct dive_pointer_dev *pd = wl_container_of(l, pd, dev_destroy);
	wl_list_remove(&pd->motion.link);
	wl_list_remove(&pd->motion_abs.link);
	wl_list_remove(&pd->button.link);
	wl_list_remove(&pd->axis.link);
	wl_list_remove(&pd->dev_destroy.link);
	pd->server->pointer_count--;
	update_seat_capabilities(pd->server);
	free(pd);
}

/* wlroots does not announce seat capabilities on its own: compositors
 * must call wlr_seat_set_capabilities() when devices appear/disappear,
 * or clients never create wl_pointer/wl_keyboard objects (Xwayland
 * dereferences its NULL pointer and crashes). */
static void update_seat_capabilities(struct dive_server *s) {
	uint32_t caps = 0;
	if (!wl_list_empty(&s->keyboards))
		caps |= WL_SEAT_CAPABILITY_KEYBOARD;
	if (s->pointer_count > 0)
		caps |= WL_SEAT_CAPABILITY_POINTER;
	wlr_seat_set_capabilities(s->seat, caps);
}

/* ------------------------------------------------------------------ */
/* keyboard + keybindings                                              */

static void spawn_cmd(const char *cmdline) {
	char cmd[1024];
	snprintf(cmd, sizeof(cmd), "%s >/dev/null 2>&1 &", cmdline);
	int rc = system(cmd);
	(void)rc;
}

static void spawn_terminal(struct dive_server *s) {
	spawn_cmd(s->term_cmd);
}

static void cycle_focus(struct dive_server *s, int dir) {
	if (wl_list_empty(&s->windows)) return;
	struct dive_window *cur = s->focused;
	struct dive_window *next = NULL;
	if (!cur || cur->dead) {
		next = wl_container_of(s->windows.next, next, link);
	} else if (dir > 0) {
		next = cur->link.next != &s->windows
			? wl_container_of(cur->link.next, next, link) : NULL;
		if (!next) next = wl_container_of(s->windows.next, next, link);
	} else {
		next = cur->link.prev != &s->windows
			? wl_container_of(cur->link.prev, next, link) : NULL;
		if (!next) next = wl_container_of(s->windows.prev, next, link);
	}
	if (next && !next->dead) focus_window(s, next);
}

#define TILT_STEP 0.14f   /* ~8 degrees, radians */
#define ROLL_STEP 0.10f

static bool handle_keybinding(struct dive_server *s, xkb_keysym_t sym, uint32_t mods) {
	bool super = (mods & WLR_MODIFIER_LOGO) != 0;
	bool alt = (mods & WLR_MODIFIER_ALT) != 0;
	bool shift = (mods & WLR_MODIFIER_SHIFT) != 0;
	if (!super && !alt) return false;

	if (alt && sym == XKB_KEY_F4) {
		if (s->focused) close_window(s->focused);
		return true;
	}
	if (alt && (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab)) {
		cycle_focus(s, shift ? -1 : 1);
		return true;
	}
	if (!super) return false;

	struct dive_window *f = (s->focused && !s->focused->dead) ? s->focused : NULL;
	bool dirty = false;

	if (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab) {
		cycle_focus(s, shift ? -1 : 1);
		return true;
	}
	if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
		spawn_terminal(s);
		return true;
	}
	if (sym == XKB_KEY_Escape) {
		wl_display_terminate(s->display);
		return true;
	}
	if (sym == XKB_KEY_c || sym == XKB_KEY_C) {
		if (f) close_window(f);
		return true;
	}
	if (sym == XKB_KEY_f || sym == XKB_KEY_F) {
		s->follow_mouse = !s->follow_mouse;
		wlr_log(WLR_INFO, "focus-follows-mouse: %s", s->follow_mouse ? "on" : "off");
		return true;
	}
	if (!f) return true; /* swallow Super+key even with nothing focused */

	if (sym == XKB_KEY_t || sym == XKB_KEY_T) {
		win3d_snap_flat(&f->win);
		dirty = true;
	} else if (sym == XKB_KEY_q || sym == XKB_KEY_Q) {
		f->win.t_yaw -= TILT_STEP; dirty = true;
	} else if (sym == XKB_KEY_e || sym == XKB_KEY_E) {
		f->win.t_yaw += TILT_STEP; dirty = true;
	} else if (sym == XKB_KEY_i || sym == XKB_KEY_I) {
		f->win.t_pitch += TILT_STEP; dirty = true;
	} else if (sym == XKB_KEY_k || sym == XKB_KEY_K) {
		f->win.t_pitch -= TILT_STEP; dirty = true;
	} else if (sym == XKB_KEY_j || sym == XKB_KEY_J) {
		f->win.t_yaw -= TILT_STEP; dirty = true;
	} else if (sym == XKB_KEY_l || sym == XKB_KEY_L) {
		f->win.t_yaw += TILT_STEP; dirty = true;
	} else if (sym == XKB_KEY_bracketleft) {
		f->win.t_roll -= ROLL_STEP; dirty = true;
	} else if (sym == XKB_KEY_bracketright) {
		f->win.t_roll += ROLL_STEP; dirty = true;
	} else if (sym == XKB_KEY_comma || sym == XKB_KEY_less) {
		win3d_push_z(&f->win, -DIVE_WHEEL_Z_STEP); dirty = true;
	} else if (sym == XKB_KEY_period || sym == XKB_KEY_greater) {
		win3d_push_z(&f->win, DIVE_WHEEL_Z_STEP); dirty = true;
	} else {
		return false;
	}
	if (dirty) {
		win3d_clamp_targets(&f->win);
		s->dirty = true;
		schedule_all(s);
	}
	return true;
}

static void kb_key(struct wl_listener *l, void *data) {
	struct dive_keyboard *dkb = wl_container_of(l, dkb, on_key);
	struct wlr_keyboard_key_event *ev = data;
	struct dive_server *s = dkb->server;
	s->current_keyboard = dkb->kb;
	/* wlroots 0.19: the backend updates xkb state after emitting the
	 * key event, so modifiers read here reflect all previously held
	 * keys — exactly what bindings need. */
	uint32_t keycode = ev->keycode;
	if (ev->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
		xkb_keysym_t sym = xkb_state_key_get_one_sym(dkb->kb->xkb_state, keycode + 8);
		uint32_t mods = wlr_keyboard_get_modifiers(dkb->kb);
		if (handle_keybinding(s, sym, mods)) {
			if (keycode < 1024) dkb->consumed[keycode] = true;
			return;
		}
	} else {
		if (keycode < 1024 && dkb->consumed[keycode]) {
			dkb->consumed[keycode] = false;
			return;
		}
	}
	wlr_seat_keyboard_notify_key(s->seat, ev->time_msec, ev->keycode, ev->state);
}

static void kb_modifiers(struct wl_listener *l, void *data) {
	(void)data;
	struct dive_keyboard *dkb = wl_container_of(l, dkb, on_modifiers);
	struct dive_server *s = dkb->server;
	s->current_keyboard = dkb->kb;
	wlr_seat_set_keyboard(s->seat, dkb->kb);
	wlr_seat_keyboard_notify_modifiers(s->seat, &dkb->kb->modifiers);
}

static void kb_destroy(struct wl_listener *l, void *data) {
	(void)data;
	struct dive_keyboard *dkb = wl_container_of(l, dkb, on_destroy);
	wl_list_remove(&dkb->on_key.link);
	wl_list_remove(&dkb->on_modifiers.link);
	wl_list_remove(&dkb->on_destroy.link);
	wl_list_remove(&dkb->link);
	if (dkb->server->current_keyboard == dkb->kb)
		dkb->server->current_keyboard = NULL;
	update_seat_capabilities(dkb->server);
	free(dkb);
}

static void add_keyboard(struct dive_server *s, struct wlr_input_device *device) {
	struct dive_keyboard *dkb = xcalloc(1, sizeof(*dkb));
	dkb->server = s;
	dkb->kb = wlr_keyboard_from_input_device(device);

	struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	struct xkb_keymap *keymap = xkb_keymap_new_from_names(context,
		&(struct xkb_rule_names){
			.rules = getenv("XKB_DEFAULT_RULES"),
			.model = getenv("XKB_DEFAULT_MODEL"),
			.layout = getenv("XKB_DEFAULT_LAYOUT"),
			.variant = getenv("XKB_DEFAULT_VARIANT"),
			.options = getenv("XKB_DEFAULT_OPTIONS"),
		}, XKB_KEYMAP_COMPILE_NO_FLAGS);
	if (keymap) {
		wlr_keyboard_set_keymap(dkb->kb, keymap);
		xkb_keymap_unref(keymap);
	}
	xkb_context_unref(context);
	wlr_keyboard_set_repeat_info(dkb->kb, 25, 600);

	dkb->on_modifiers.notify = kb_modifiers;
	wl_signal_add(&dkb->kb->events.modifiers, &dkb->on_modifiers);
	dkb->on_key.notify = kb_key;
	wl_signal_add(&dkb->kb->events.key, &dkb->on_key);
	dkb->on_destroy.notify = kb_destroy;
	wl_signal_add(&device->events.destroy, &dkb->on_destroy);

	wlr_seat_set_keyboard(s->seat, dkb->kb);
	s->current_keyboard = dkb->kb;
	wl_list_insert(&s->keyboards, &dkb->link);

	if (s->focused && s->focused->surface)
		wlr_seat_keyboard_notify_enter(s->seat, s->focused->surface,
			dkb->kb->keycodes, dkb->kb->num_keycodes, &dkb->kb->modifiers);
	update_seat_capabilities(s);
}

/* ------------------------------------------------------------------ */
/* GL setup                                                            */

static const char *tex_vert_src =
	"attribute vec2 a_pos;\n"
	"attribute vec2 a_uv;\n"
	"uniform mat4 u_mvp;\n"
	"uniform vec4 u_color;\n"
	"varying vec2 v_uv;\n"
	"varying vec4 v_color;\n"
	"void main(void) {\n"
	"  v_uv = a_uv;\n"
	"  v_color = u_color;\n"
	"  gl_Position = u_mvp * vec4(a_pos, 0.0, 1.0);\n"
	"}\n";
static const char *tex_frag_src =
	"precision mediump float;\n"
	"uniform sampler2D u_tex;\n"
	"varying vec2 v_uv;\n"
	"varying vec4 v_color;\n"
	"void main(void) { gl_FragColor = texture2D(u_tex, v_uv) * v_color; }\n";
static const char *tex_ext_frag_src =
	"#extension GL_OES_EGL_image_external : require\n"
	"precision mediump float;\n"
	"uniform samplerExternalOES u_tex;\n"
	"varying vec2 v_uv;\n"
	"varying vec4 v_color;\n"
	"void main(void) { gl_FragColor = texture2D(u_tex, v_uv) * v_color; }\n";
static const char *solid_vert_src =
	"attribute vec2 a_pos;\n"
	"uniform mat4 u_mvp;\n"
	"uniform vec4 u_color;\n"
	"varying vec4 v_color;\n"
	"void main(void) {\n"
	"  v_color = u_color;\n"
	"  gl_Position = u_mvp * vec4(a_pos, 0.0, 1.0);\n"
	"}\n";
static const char *solid_frag_src =
	"precision mediump float;\n"
	"varying vec4 v_color;\n"
	"void main(void) { gl_FragColor = v_color; }\n";

static GLuint compile_shader(GLenum type, const char *src) {
	GLuint sh = glCreateShader(type);
	glShaderSource(sh, 1, &src, NULL);
	glCompileShader(sh);
	GLint ok = 0;
	glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char buf[1024];
		glGetShaderInfoLog(sh, sizeof(buf), NULL, buf);
		wlr_log(WLR_ERROR, "shader compile failed: %s", buf);
	}
	return sh;
}

static void fill_glprog(struct dive_glprog *g, const char *vs, const char *fs) {
	g->prog = glCreateProgram();
	glAttachShader(g->prog, compile_shader(GL_VERTEX_SHADER, vs));
	glAttachShader(g->prog, compile_shader(GL_FRAGMENT_SHADER, fs));
	glLinkProgram(g->prog);
	GLint ok = 0;
	glGetProgramiv(g->prog, GL_LINK_STATUS, &ok);
	if (!ok) {
		char buf[1024];
		glGetProgramInfoLog(g->prog, sizeof(buf), NULL, buf);
		wlr_log(WLR_ERROR, "program link failed: %s", buf);
	}
	g->a_pos = glGetAttribLocation(g->prog, "a_pos");
	g->a_uv = glGetAttribLocation(g->prog, "a_uv");
	g->u_mvp = glGetUniformLocation(g->prog, "u_mvp");
	g->u_tex = glGetUniformLocation(g->prog, "u_tex");
	g->u_color = glGetUniformLocation(g->prog, "u_color");
}

static void gl_init(struct dive_server *s) {
	fill_glprog(&s->gp_tex2d, tex_vert_src, tex_frag_src);
	fill_glprog(&s->gp_tex_ext, tex_vert_src, tex_ext_frag_src);
	fill_glprog(&s->gp_solid, solid_vert_src, solid_frag_src);

	/* unit quad, y-up desktop space; TL samples uv (0,0) */
	static const float quad_verts[6 * 4] = {
		-0.5f,  0.5f, 0.0f, 0.0f,   /* TL */
		 0.5f,  0.5f, 1.0f, 0.0f,   /* TR */
		 0.5f, -0.5f, 1.0f, 1.0f,   /* BR */
		-0.5f,  0.5f, 0.0f, 0.0f,   /* TL */
		 0.5f, -0.5f, 1.0f, 1.0f,   /* BR */
		-0.5f, -0.5f, 0.0f, 1.0f,   /* BL */
	};
	static const float quad_pos[6 * 2] = {
		-0.5f,  0.5f,
		 0.5f,  0.5f,
		 0.5f, -0.5f,
		-0.5f,  0.5f,
		 0.5f, -0.5f,
		-0.5f, -0.5f,
	};
	glGenBuffers(1, &s->vbo_quad);
	glBindBuffer(GL_ARRAY_BUFFER, s->vbo_quad);
	glBufferData(GL_ARRAY_BUFFER, sizeof(quad_verts), quad_verts, GL_STATIC_DRAW);
	glGenBuffers(1, &s->vbo_quad_pos);
	glBindBuffer(GL_ARRAY_BUFFER, s->vbo_quad_pos);
	glBufferData(GL_ARRAY_BUFFER, sizeof(quad_pos), quad_pos, GL_STATIC_DRAW);
	glBindBuffer(GL_ARRAY_BUFFER, 0);
}

static void draw_solid_quad(struct dive_server *s, mat4 mvp,
	float r, float g, float b, float a) {
	struct dive_glprog *gp = &s->gp_solid;
	glUseProgram(gp->prog);
	glBindBuffer(GL_ARRAY_BUFFER, s->vbo_quad_pos);
	if (gp->a_pos >= 0) {
		glEnableVertexAttribArray((GLuint)gp->a_pos);
		glVertexAttribPointer((GLuint)gp->a_pos, 2, GL_FLOAT, GL_FALSE,
			2 * (GLsizei)sizeof(float), (const GLvoid *)0);
	}
	if (gp->u_mvp >= 0) glUniformMatrix4fv(gp->u_mvp, 1, GL_FALSE, mvp.m);
	if (gp->u_color >= 0) glUniform4f(gp->u_color, r, g, b, a);
	glDrawArrays(GL_TRIANGLES, 0, 6);
	if (gp->a_pos >= 0) glDisableVertexAttribArray((GLuint)gp->a_pos);
	glBindBuffer(GL_ARRAY_BUFFER, 0);
}

static void draw_textured_quad(struct dive_server *s, struct dive_glprog *gp,
	GLenum target, GLuint tex, mat4 mvp, float opacity) {
	glUseProgram(gp->prog);
	glBindBuffer(GL_ARRAY_BUFFER, s->vbo_quad);
	if (gp->a_pos >= 0) {
		glEnableVertexAttribArray((GLuint)gp->a_pos);
		glVertexAttribPointer((GLuint)gp->a_pos, 2, GL_FLOAT, GL_FALSE,
			4 * (GLsizei)sizeof(float), (const GLvoid *)0);
	}
	if (gp->a_uv >= 0) {
		glEnableVertexAttribArray((GLuint)gp->a_uv);
		glVertexAttribPointer((GLuint)gp->a_uv, 2, GL_FLOAT, GL_FALSE,
			4 * (GLsizei)sizeof(float), (const GLvoid *)(2 * sizeof(float)));
	}
	if (gp->u_mvp >= 0) glUniformMatrix4fv(gp->u_mvp, 1, GL_FALSE, mvp.m);
	if (gp->u_color >= 0) glUniform4f(gp->u_color, 1.0f, 1.0f, 1.0f, opacity);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(target, tex);
	glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	if (gp->u_tex >= 0) glUniform1i(gp->u_tex, 0);
	glDrawArrays(GL_TRIANGLES, 0, 6);
	glBindTexture(target, 0);
	if (gp->a_pos >= 0) glDisableVertexAttribArray((GLuint)gp->a_pos);
	if (gp->a_uv >= 0) glDisableVertexAttribArray((GLuint)gp->a_uv);
	glBindBuffer(GL_ARRAY_BUFFER, 0);
}

/* ------------------------------------------------------------------ */
/* rendering                                                           */

static const camera3d *g_sort_cam;
static int win_depth_cmp(const void *a, const void *b) {
	struct dive_window *wa = *(struct dive_window *const *)a;
	struct dive_window *wb = *(struct dive_window *const *)b;
	float da = win3d_depth(&wa->win, g_sort_cam);
	float db = win3d_depth(&wb->win, g_sort_cam);
	if (da < db) return 1;   /* far first */
	if (da > db) return -1;
	return 0;
}

static struct wlr_buffer *make_output_buffer(struct dive_server *s, int w, int h) {
	static uint64_t mods[] = { DRM_FORMAT_MOD_INVALID, DRM_FORMAT_MOD_LINEAR };
	struct wlr_drm_format fmt = {
		.format = DRM_FORMAT_XRGB8888,
		.len = sizeof(mods) / sizeof(mods[0]),
		.capacity = sizeof(mods) / sizeof(mods[0]),
		.modifiers = mods,
	};
	struct wlr_buffer *buf = wlr_allocator_create_buffer(s->allocator, w, h, &fmt);
	if (!buf) {
		fmt.format = DRM_FORMAT_ARGB8888;
		buf = wlr_allocator_create_buffer(s->allocator, w, h, &fmt);
	}
	return buf;
}

static struct wlr_buffer *acquire_buffer(struct dive_server *s,
	struct dive_output *dpo, int w, int h) {
	if (dpo->buffers[0] && dpo->buf_w == w && dpo->buf_h == h) {
		struct wlr_buffer *buf = dpo->buffers[dpo->next_buffer];
		dpo->next_buffer ^= 1;
		return buf;
	}
	for (int i = 0; i < 2; i++) {
		if (dpo->buffers[i]) {
			wlr_buffer_drop(dpo->buffers[i]);
			dpo->buffers[i] = NULL;
		}
	}
	dpo->buffers[0] = make_output_buffer(s, w, h);
	dpo->buffers[1] = make_output_buffer(s, w, h);
	dpo->buf_w = w;
	dpo->buf_h = h;
	dpo->next_buffer = 1;
	if (!dpo->buffers[0] && !dpo->buffers[1]) {
		wlr_log(WLR_ERROR, "failed to allocate %dx%d output buffer", w, h);
		return NULL;
	}
	return dpo->buffers[0];
}

/* Off-screen render target used when the allocator buffer has no
 * dmabuf FBO (SHM allocator under nested X11/headless backends):
 * wlroots' GLES2 FBO helper only handles dmabuf buffers. */
static bool ensure_own_fb(struct dive_server *s, int w, int h) {
	if (s->fb_fbo && s->fb_w == w && s->fb_h == h)
		return true;
	if (s->fb_fbo) { glDeleteFramebuffers(1, &s->fb_fbo); s->fb_fbo = 0; }
	if (s->fb_tex) { glDeleteTextures(1, &s->fb_tex); s->fb_tex = 0; }
	if (s->fb_depth_rb) { glDeleteRenderbuffers(1, &s->fb_depth_rb); s->fb_depth_rb = 0; }
	glGenTextures(1, &s->fb_tex);
	glBindTexture(GL_TEXTURE_2D, s->fb_tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glBindTexture(GL_TEXTURE_2D, 0);
	glGenRenderbuffers(1, &s->fb_depth_rb);
	glBindRenderbuffer(GL_RENDERBUFFER, s->fb_depth_rb);
	glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, w, h);
	glBindRenderbuffer(GL_RENDERBUFFER, 0);
	glGenFramebuffers(1, &s->fb_fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, s->fb_fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->fb_tex, 0);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, s->fb_depth_rb);
	GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	s->fb_w = w;
	s->fb_h = h;
	if (status != GL_FRAMEBUFFER_COMPLETE) {
		wlr_log(WLR_ERROR, "off-screen FBO incomplete (0x%x)", status);
		return false;
	}
	return true;
}

/* Read our off-screen render target back into a non-dmabuf allocator
 * buffer (SHM): GL readback is bottom-up RGBA, buffer memory is
 * top-down BGRA(X), so rows are flipped and R/B swapped while copying. */
static bool copy_fb_to_buffer(struct dive_server *s, struct wlr_buffer *buf, int w, int h) {
	void *data = NULL;
	uint32_t format = 0;
	size_t stride = 0;
	if (!wlr_buffer_begin_data_ptr_access(buf, WLR_BUFFER_DATA_PTR_ACCESS_WRITE,
			&data, &format, &stride))
		return false;
	if (format != DRM_FORMAT_XRGB8888 && format != DRM_FORMAT_ARGB8888) {
		wlr_log(WLR_ERROR, "readback: unexpected buffer format 0x%08x", format);
		wlr_buffer_end_data_ptr_access(buf);
		return false;
	}
	size_t need = (size_t)w * (size_t)h * 4u;
	if (s->fb_readback_cap < need) {
		unsigned char *nb = realloc(s->fb_readback, need);
		if (!nb) {
			wlr_buffer_end_data_ptr_access(buf);
			return false;
		}
		s->fb_readback = nb;
		s->fb_readback_cap = need;
	}
	glBindFramebuffer(GL_FRAMEBUFFER, s->fb_fbo);
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, s->fb_readback);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	size_t rowbytes = (size_t)w * 4u;
	for (int y = 0; y < h; y++) {
		const unsigned char *src = s->fb_readback + (size_t)(h - 1 - y) * rowbytes;
		unsigned char *dst = (unsigned char *)data + (size_t)y * stride;
		for (int x = 0; x < w; x++) {
			dst[0] = src[2];
			dst[1] = src[1];
			dst[2] = src[0];
			dst[3] = src[3];
			src += 4;
			dst += 4;
		}
	}
	wlr_buffer_end_data_ptr_access(buf);
	return true;
}

static void render_output(struct dive_output *dpo) {
	struct dive_server *s = dpo->server;
	struct wlr_output *output = dpo->output;
	int w = output->width, h = output->height;
	if (w <= 0 || h <= 0) return;
	s->viewport_w = w;
	s->viewport_h = h;

	struct wlr_buffer *buf = acquire_buffer(s, dpo, w, h);
	if (!buf) return;

	/* make wlroots' EGL context current, saving the previous one */
	struct wlr_egl *egl = wlr_gles2_renderer_get_egl(s->renderer);
	EGLDisplay prev_dpy = eglGetCurrentDisplay();
	EGLContext prev_ctx = eglGetCurrentContext();
	EGLSurface prev_draw = eglGetCurrentSurface(EGL_DRAW);
	EGLSurface prev_read = eglGetCurrentSurface(EGL_READ);
	if (!eglMakeCurrent(wlr_egl_get_display(egl), EGL_NO_SURFACE, EGL_NO_SURFACE,
			wlr_egl_get_context(egl))) {
		wlr_log(WLR_ERROR, "failed to make EGL current for rendering");
		return;
	}

	GLuint fbo = wlr_gles2_renderer_get_buffer_fbo(s->renderer, buf);
	bool direct_fbo = fbo != 0;
	if (!direct_fbo) {
		/* Allocator buffer is not dmabuf-backed (SHM allocator under
		 * the nested X11/headless backends): wlroots' GLES2 FBO helper
		 * only handles dmabuf buffers, so it returned 0. Render into
		 * our own FBO and read back into the buffer after drawing. */
		if (!s->fb_readback_logged) {
			s->fb_readback_logged = true;
			wlr_log(WLR_INFO, "output buffer has no dmabuf FBO; using readback presentation");
		}
		if (ensure_own_fb(s, w, h))
			fbo = s->fb_fbo;
	}
	if (!s->frame_logged) {
		s->frame_logged = true;
		struct wlr_dmabuf_attributes dmabuf_attrs;
		bool is_dmabuf = wlr_buffer_get_dmabuf(buf, &dmabuf_attrs);
		wlr_log(WLR_INFO, "first frame: %s presentation, output buffer %s (%dx%d)",
			direct_fbo ? "direct-FBO" : "readback",
			is_dmabuf ? "dmabuf-backed" : "data-ptr (shm/dumb)", w, h);
	}
	bool copied = false;
	if (fbo) {
		glBindFramebuffer(GL_FRAMEBUFFER, fbo);
		glViewport(0, 0, w, h);
		glClearColor(DIVE_BG_R, DIVE_BG_G, DIVE_BG_B, 1.0f);
		glEnable(GL_DEPTH_TEST);
		glDepthFunc(GL_LEQUAL);
		glEnable(GL_BLEND);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

		mat4 view = camera_view(&s->camera);
		mat4 proj = camera_proj(&s->camera, (float)w, (float)h);
		mat4 pv = mat4_mul(proj, view);

		/* collect mapped windows, draw far → near */
		size_t n = 0, cap = 0;
		struct dive_window *it;
		wl_list_for_each(it, &s->windows, link) {
			if (it->dead || !it->mapped || !it->surface) continue;
			if (n == cap) {
				size_t ncap = cap ? cap * 2 : 16;
				struct dive_window **nb = realloc(s->sort_buf, ncap * sizeof(*nb));
				if (!nb) break;
				s->sort_buf = nb;
				cap = ncap;
				s->sort_cap = cap;
			}
			s->sort_buf[n++] = it;
		}
		g_sort_cam = &s->camera;
		if (n > 1)
			qsort(s->sort_buf, n, sizeof(*s->sort_buf), win_depth_cmp);

		for (size_t i = 0; i < n; i++) {
			struct dive_window *win = s->sort_buf[i];
			if (win->dead) continue;
			float op = win->win.opacity;
			if (op < 0.0f) op = 0.0f;
			if (op > 1.0f) op = 1.0f;

			/* border: slightly larger quad behind the window */
			{
				win3d tmp = win->win;
				tmp.w += 14.0f;
				tmp.h += 14.0f;
				mat4 model = win3d_model(&tmp);
				mat4 mvp = mat4_mul(pv, model);
				glDepthMask(GL_FALSE);
				if (win == s->focused)
					draw_solid_quad(s, mvp, DIVE_FOCUS_R, DIVE_FOCUS_G, DIVE_FOCUS_B, op);
				else
					draw_solid_quad(s, mvp, 0.18f, 0.20f, 0.24f, op);
				glDepthMask(GL_TRUE);
			}

			struct wlr_texture *tex = wlr_surface_get_texture(win->surface);
			if (!tex || !wlr_texture_is_gles2(tex)) continue;
			struct wlr_gles2_texture_attribs attribs = {0};
			wlr_gles2_texture_get_attribs(tex, &attribs);
			if (!attribs.tex) continue;
			mat4 model = win3d_model(&win->win);
			mat4 mvp = mat4_mul(pv, model);
			if (attribs.target == GL_TEXTURE_EXTERNAL_OES) {
				draw_textured_quad(s, &s->gp_tex_ext, attribs.target,
					attribs.tex, mvp, op);
			} else {
				draw_textured_quad(s, &s->gp_tex2d, attribs.target,
					attribs.tex, mvp, op);
			}
		}
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		if (!direct_fbo)
			copied = copy_fb_to_buffer(s, buf, w, h);
	}

	if (prev_ctx != EGL_NO_CONTEXT)
		eglMakeCurrent(prev_dpy, prev_draw, prev_read, prev_ctx);
	if (!fbo || (!direct_fbo && !copied)) {
		if (fbo)
			wlr_log(WLR_ERROR, "readback into output buffer failed");
		return;
	}

	pixman_region32_t damage;
	pixman_region32_init_rect(&damage, 0, 0, w, h);
	struct wlr_output_state state;
	wlr_output_state_init(&state);
	wlr_output_state_set_buffer(&state, buf);
	wlr_output_state_set_damage(&state, &damage);
	bool ok = wlr_output_commit_state(output, &state);
	wlr_output_state_finish(&state);
	pixman_region32_fini(&damage);
	if (!ok)
		wlr_log(WLR_ERROR, "wlr_output_commit_state failed");
}

static void output_frame(struct wl_listener *l, void *data) {
	(void)data;
	struct dive_output *dpo = wl_container_of(l, dpo, on_frame);
	render_output(dpo);
}

static void output_destroy(struct wl_listener *l, void *data) {
	(void)data;
	struct dive_output *dpo = wl_container_of(l, dpo, on_destroy);
	wl_list_remove(&dpo->on_frame.link);
	wl_list_remove(&dpo->on_destroy.link);
	wl_list_remove(&dpo->link);
	for (int i = 0; i < 2; i++)
		if (dpo->buffers[i]) wlr_buffer_drop(dpo->buffers[i]);
	free(dpo);
}

static void schedule_all(struct dive_server *s) {
	struct dive_output *dpo;
	wl_list_for_each(dpo, &s->outputs, link)
		wlr_output_schedule_frame(dpo->output);
}

static void on_new_output(struct wl_listener *l, void *data) {
	struct dive_server *s = wl_container_of(l, s, on_new_output);
	struct wlr_output *output = data;
	struct dive_output *dpo = xcalloc(1, sizeof(*dpo));
	dpo->server = s;
	dpo->output = output;

	if (!wlr_output_init_render(output, s->allocator, s->renderer)) {
		wlr_log(WLR_ERROR, "wlr_output_init_render failed for %s", output->name);
		free(dpo);
		return;
	}

	struct wlr_output_state state;
	wlr_output_state_init(&state);
	/* Only pick a mode if the backend has not already: some backends
	 * (X11) reject predefined modes and require custom ones, while
	 * others advertise fixed modes where custom ones may smear.
	 * Leaving an existing mode alone sidesteps both. */
	if (output->width <= 0 || output->height <= 0) {
		struct wlr_output_mode *mode = wlr_output_preferred_mode(output);
		int32_t mw = mode ? (int32_t)mode->width : 1280;
		int32_t mh = mode ? (int32_t)mode->height : 800;
		int32_t mrefresh = mode ? (int32_t)mode->refresh : 0;
		wlr_output_state_set_custom_mode(&state, mw, mh, mrefresh);
	}
	wlr_output_state_set_enabled(&state, true);
	if (!wlr_output_commit_state(output, &state))
		wlr_log(WLR_ERROR, "failed to enable output %s", output->name);
	wlr_output_state_finish(&state);

	dpo->on_frame.notify = output_frame;
	wl_signal_add(&output->events.frame, &dpo->on_frame);
	dpo->on_destroy.notify = output_destroy;
	wl_signal_add(&output->events.destroy, &dpo->on_destroy);
	wl_list_insert(&s->outputs, &dpo->link);

	if (output->width > 0 && output->height > 0) {
		s->viewport_w = output->width;
		s->viewport_h = output->height;
		if (s->px == 0 && s->py == 0) {
			s->px = output->width / 2.0;
			s->py = output->height / 2.0;
		}
	}
	wlr_log(WLR_INFO, "output %s: %dx%d", output->name, output->width, output->height);
	s->dirty = true;
	wlr_output_schedule_frame(output);
}

/* ------------------------------------------------------------------ */
/* new input / new windows                                             */

static void on_new_input(struct wl_listener *l, void *data) {
	struct dive_server *s = wl_container_of(l, s, on_new_input);
	struct wlr_input_device *device = data;
	switch (device->type) {
	case WLR_INPUT_DEVICE_KEYBOARD:
		add_keyboard(s, device);
		break;
	case WLR_INPUT_DEVICE_POINTER: {
		struct dive_pointer_dev *pd = xcalloc(1, sizeof(*pd));
		pd->server = s;
		pd->pointer = wlr_pointer_from_input_device(device);
		pd->motion.notify = ptr_motion;
		wl_signal_add(&pd->pointer->events.motion, &pd->motion);
		pd->motion_abs.notify = ptr_motion_abs;
		wl_signal_add(&pd->pointer->events.motion_absolute, &pd->motion_abs);
		pd->button.notify = ptr_button;
		wl_signal_add(&pd->pointer->events.button, &pd->button);
		pd->axis.notify = ptr_axis;
		wl_signal_add(&pd->pointer->events.axis, &pd->axis);
		pd->dev_destroy.notify = ptr_dev_destroy;
		wl_signal_add(&device->events.destroy, &pd->dev_destroy);
		s->pointer_count++;
		update_seat_capabilities(s);
		break;
	}
	default:
		wlr_log(WLR_INFO, "ignoring input device type %d", (int)device->type);
		break;
	}
}

static struct dive_window *window_new(struct dive_server *s, enum dive_window_kind kind,
	struct wlr_surface *surface, int want_w, int want_h) {
	struct dive_window *w = xcalloc(1, sizeof(*w));
	w->server = s;
	w->kind = kind;
	w->surface = surface;
	win3d_init(&w->win, s->next_window_id++, v3(0, 0, 0),
		(float)want_w, (float)want_h);
	w->win.opacity = 1.0f;
	w->win.t_opacity = 1.0f;
	wl_list_insert(&s->windows, &w->link);
	attach_surface(w);
	return w;
}

static void on_new_xdg_surface(struct wl_listener *l, void *data) {
	struct dive_server *s = wl_container_of(l, s, on_new_xdg_surface);
	struct wlr_xdg_surface *xs = data;
	if (xs->role != WLR_XDG_SURFACE_ROLE_TOPLEVEL) {
		/* popups: not rendered in v1 */
		return;
	}
	int iw = xs->surface && xs->surface->current.width > 0
		? xs->surface->current.width : 700;
	int ih = xs->surface && xs->surface->current.height > 0
		? xs->surface->current.height : 460;

	struct dive_window *w = window_new(s, WIN_XDG, xs->surface, iw, ih);
	w->xdg_surface = xs;
	w->toplevel = xs->toplevel;
	w->title = xstrdup_null(xs->toplevel->title);
	w->app_id = xstrdup_null(xs->toplevel->app_id);

	w->on_xdg_destroy.notify = xdg_surface_destroy;
	wl_signal_add(&xs->events.destroy, &w->on_xdg_destroy);
	w->on_toplevel_destroy.notify = toplevel_destroy;
	wl_signal_add(&xs->toplevel->events.destroy, &w->on_toplevel_destroy);
	w->on_req_move.notify = req_move;
	wl_signal_add(&xs->toplevel->events.request_move, &w->on_req_move);
	w->on_req_resize.notify = req_resize;
	wl_signal_add(&xs->toplevel->events.request_resize, &w->on_req_resize);
	w->on_set_title.notify = set_title_xdg;
	wl_signal_add(&xs->toplevel->events.set_title, &w->on_set_title);
	w->on_set_app_id.notify = set_app_id_xdg;
	wl_signal_add(&xs->toplevel->events.set_app_id, &w->on_set_app_id);
	w->role_attached = true;

	configure_size(w);
}

static void on_new_xwayland_surface(struct wl_listener *l, void *data) {
	struct dive_server *s = wl_container_of(l, s, on_new_xwayland_surface);
	struct wlr_xwayland_surface *xs = data;

	int iw = xs->width > 0 ? xs->width : 700;
	int ih = xs->height > 0 ? xs->height : 460;
	struct dive_window *w = window_new(s, WIN_XWAYLAND, xs->surface, iw, ih);
	w->xwl_surface = xs;
	w->title = xstrdup_null(xs->title);

	w->on_xwl_destroy.notify = xwl_destroy;
	wl_signal_add(&xs->events.destroy, &w->on_xwl_destroy);
	w->on_xwl_close.notify = xwl_close;
	wl_signal_add(&xs->events.request_close, &w->on_xwl_close);
	w->on_xwl_configure.notify = xwl_configure;
	wl_signal_add(&xs->events.request_configure, &w->on_xwl_configure);
	w->on_xwl_set_title.notify = xwl_set_title;
	wl_signal_add(&xs->events.set_title, &w->on_xwl_set_title);
	w->on_xwl_map_request.notify = xwl_map_request;
	wl_signal_add(&xs->events.map_request, &w->on_xwl_map_request);
	w->on_xwl_activate.notify = xwl_activate;
	wl_signal_add(&xs->events.request_activate, &w->on_xwl_activate);
	w->on_xwl_associate.notify = xwl_associate;
	wl_signal_add(&xs->events.associate, &w->on_xwl_associate);
	w->role_attached = true;

	configure_size(w);
}

static void on_xwayland_ready(struct wl_listener *l, void *data) {
	(void)data;
	struct dive_server *s = wl_container_of(l, s, on_xwayland_ready);
	if (s->xwayland && s->xwayland->display_name) {
		setenv("DISPLAY", s->xwayland->display_name, 1);
		wlr_log(WLR_INFO, "XWayland ready on DISPLAY=%s", s->xwayland->display_name);
	}
}

/* ------------------------------------------------------------------ */
/* tick + signals                                                      */

static bool win3d_settled(const win3d *w) {
	return fabsf(w->pos.x - w->target.x) < 0.05f
		&& fabsf(w->pos.y - w->target.y) < 0.05f
		&& fabsf(w->pos.z - w->target.z) < 0.05f
		&& fabsf(w->yaw - w->t_yaw) < 0.0005f
		&& fabsf(w->pitch - w->t_pitch) < 0.0005f
		&& fabsf(w->roll - w->t_roll) < 0.0005f
		&& fabsf(w->opacity - w->t_opacity) < 0.002f
		&& v3_len(w->vel) < 0.5f;
}

static int tick_cb(void *data) {
	struct dive_server *s = data;
	bool anim = false;
	struct dive_window *w;
	wl_list_for_each(w, &s->windows, link) {
		if (w->dead) continue;
		w->win.dragging = (w == s->grab_window) ? 1 : 0;
		win3d_update(&w->win, 1.0f / 60.0f);
		if (!win3d_settled(&w->win)) anim = true;
	}
	if (anim || s->dirty || s->grab_kind != GRAB_NONE) {
		s->dirty = false;
		schedule_all(s);
	}
	return 16;
}

static int signal_cb(int sig, void *data) {
	(void)sig;
	struct dive_server *s = data;
	wl_display_terminate(s->display);
	return 0;
}

/* ------------------------------------------------------------------ */
/* main                                                                */

int main(int argc, char *argv[]) {
	(void)argc;
	(void)argv;
	wlr_log_init(WLR_INFO, NULL);

	struct dive_server *s = xcalloc(1, sizeof(*s));
	wl_list_init(&s->outputs);
	wl_list_init(&s->keyboards);
	wl_list_init(&s->windows);
	camera_defaults(&s->camera);
	s->viewport_w = 1280;
	s->viewport_h = 800;
	s->px = 640;
	s->py = 400;
	s->term_cmd = xstrdup_null(getenv("DIVE_TERMINAL"));
	if (!s->term_cmd || !*s->term_cmd) {
		free(s->term_cmd);
		s->term_cmd = xstrdup_null("weston-terminal");
	}

	s->display = wl_display_create();
	if (!s->display) {
		wlr_log(WLR_ERROR, "failed to create wl_display");
		return 1;
	}
	s->loop = wl_display_get_event_loop(s->display);
	wl_event_loop_add_signal(s->loop, SIGINT, signal_cb, s);
	wl_event_loop_add_signal(s->loop, SIGTERM, signal_cb, s);
	wl_event_loop_add_signal(s->loop, SIGHUP, signal_cb, s);

	s->backend = wlr_backend_autocreate(s->loop, &s->session);
	if (!s->backend) {
		wlr_log(WLR_ERROR, "failed to create backend (try WLR_BACKENDS=x11 or =wayland for nesting)");
		return 1;
	}
	s->renderer = wlr_renderer_autocreate(s->backend);
	if (!s->renderer) {
		wlr_log(WLR_ERROR, "failed to create renderer");
		return 1;
	}
	if (!wlr_renderer_is_gles2(s->renderer)) {
		wlr_log(WLR_ERROR, "dive needs a GLES2 renderer (try WLR_RENDERER=gles2)");
		return 1;
	}
	wlr_log(WLR_INFO, "backend: %s",
		wlr_backend_is_x11(s->backend) ? "x11" :
		wlr_backend_is_drm(s->backend) ? "drm" :
		wlr_backend_is_headless(s->backend) ? "headless" : "other");
	s->allocator = wlr_allocator_autocreate(s->backend, s->renderer);
	if (!s->allocator) {
		wlr_log(WLR_ERROR, "failed to create buffer allocator");
		return 1;
	}

	/* compile shaders with the renderer's EGL context current */
	{
		struct wlr_egl *egl = wlr_gles2_renderer_get_egl(s->renderer);
		EGLDisplay prev_dpy = eglGetCurrentDisplay();
		EGLContext prev_ctx = eglGetCurrentContext();
		EGLSurface prev_draw = eglGetCurrentSurface(EGL_DRAW);
		EGLSurface prev_read = eglGetCurrentSurface(EGL_READ);
		if (!eglMakeCurrent(wlr_egl_get_display(egl), EGL_NO_SURFACE,
				EGL_NO_SURFACE, wlr_egl_get_context(egl))) {
			wlr_log(WLR_ERROR, "failed to make EGL current for shader setup");
			return 1;
		}
		gl_init(s);
		if (prev_ctx != EGL_NO_CONTEXT)
		eglMakeCurrent(prev_dpy, prev_draw, prev_read, prev_ctx);
	}

	s->compositor = wlr_compositor_create(s->display, 6, s->renderer);
	wlr_subcompositor_create(s->display);
	wlr_data_device_manager_create(s->display);
	/* wlroots >= 0.18 does not create wl_shm implicitly: without it,
	 * SHM clients (weston-terminal, Xwayland) dereference a NULL wl_shm
	 * and segfault on connect. */
	wlr_shm_create_with_renderer(s->display, 1, s->renderer);

	s->seat = wlr_seat_create(s->display, "seat0");

	s->xdg_shell = wlr_xdg_shell_create(s->display, 3);
	s->on_new_xdg_surface.notify = on_new_xdg_surface;
	wl_signal_add(&s->xdg_shell->events.new_surface, &s->on_new_xdg_surface);

	s->xwayland = wlr_xwayland_create(s->display, s->compositor, false);
	if (s->xwayland) {
		s->on_new_xwayland_surface.notify = on_new_xwayland_surface;
		wl_signal_add(&s->xwayland->events.new_surface, &s->on_new_xwayland_surface);
		s->on_xwayland_ready.notify = on_xwayland_ready;
		wl_signal_add(&s->xwayland->events.ready, &s->on_xwayland_ready);
		if (s->xwayland->display_name)
			setenv("DISPLAY", s->xwayland->display_name, 1);
	} else {
		wlr_log(WLR_ERROR, "XWayland unavailable; X11 clients (xterm) won't run, native Wayland clients still will");
	}

	s->on_new_output.notify = on_new_output;
	wl_signal_add(&s->backend->events.new_output, &s->on_new_output);
	s->on_new_input.notify = on_new_input;
	wl_signal_add(&s->backend->events.new_input, &s->on_new_input);

	const char *sock = wl_display_add_socket_auto(s->display);
	if (!sock) {
		wlr_log(WLR_ERROR, "failed to add Wayland socket: %s", strerror(errno));
		return 1;
	}
	setenv("WAYLAND_DISPLAY", sock, 1);

	if (!wlr_backend_start(s->backend)) {
		wlr_log(WLR_ERROR, "failed to start backend");
		return 1;
	}

	s->tick_source = wl_event_loop_add_timer(s->loop, tick_cb, s);
	if (s->tick_source)
		wl_event_source_timer_update(s->tick_source, 16);

	wlr_log(WLR_INFO, "dive-wayland running (3D Wayland compositor). WAYLAND_DISPLAY=%s", sock);
	wlr_log(WLR_INFO, "clients: open ANOTHER terminal, then: WAYLAND_DISPLAY=%s weston-terminal &", sock);
	wlr_log(WLR_INFO, "(or restart with DIVE_AUTOSTART=weston-terminal; Super+Esc quits dive)");

	const char *autostart = getenv("DIVE_AUTOSTART");
	if (autostart && *autostart) {
		wlr_log(WLR_INFO, "DIVE_AUTOSTART: spawning '%s'", autostart);
		spawn_cmd(autostart);
	}

	wl_display_run(s->display);
	wlr_log(WLR_INFO, "dive-wayland exiting");
	return 0;
}
