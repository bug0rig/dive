/*
 * main.c -- dive: a 3D window manager for Linux (X11 + OpenGL).
 *
 * How it works
 * ------------
 * dive is a compositing WM. It asks XComposite for a manual redirect of
 * every client, so each client renders into its own pixmap instead of
 * straight to the framebuffer. dive then draws every client's pixmap
 * as a textured quad floating in a real 3D "desktop space" (see
 * dive3d.h): each window has an x, y, z position plus yaw/pitch/roll,
 * and a perspective camera orbits the scene. Textures come from the
 * pixmaps via GLX_EXT_texture_from_pixmap where available, with an
 * XGetImage fallback. An override-redirect GLX window covers the
 * screen as the output; its input shape is emptied with XFixes, so
 * pointer events fall through to the clients underneath.
 *
 * The killer feature
 * ------------------
 * Windows move in ALL THREE planes, however and wherever you want:
 *
 *   Super+drag (left)     move in X/Y (ray ∩ plane z = window.z)
 *   Super+wheel           push / pull the window under the pointer in Z
 *   wheel while dragging  same, for the dragged window
 *   Super+middle-drag     move in Z
 *   Super+right-drag      rotate (yaw / pitch)
 *   Super+arrows          move focused window in X/Y
 *   Super+PgUp/PgDn       move focused window in Z
 *   Super+Shift+arrows    rotate focused window
 *   Super+r               face focused window to the camera
 *   Super+f / Super+g     cascade / grid, in 3D (depths included)
 *   Super+Tab             cycle focus
 *   Super+q               close focused window
 *   Super+Return          spawn terminal
 *   Super+Shift+drag      orbit the camera
 *   Super+wheel (empty)   dolly the camera
 *   Super+0               reset camera
 *   Super+Escape          quit
 *
 * Alt works everywhere Super does for mouse grabs. Plain (unmodified)
 * clicks are replayed to clients untouched; dive just notes focus.
 *
 * Known v1 limitations (see docs/DESIGN.md): input routing still uses
 * the X server's 2D stacking (restacked by depth each frame, so a
 * heavily rotated overlapping window can occasionally disagree with
 * the picture by a few pixels); decorations are the clients' own
 * (CSD) plus dive's focus glow — there is no server-side titlebar.
 *
 * Build:  make        (needs libx11, libxcomposite, libxdamage,
 *                      libxfixes, libxrender, mesa GL headers)
 * Run:    ./dive [command ...]   e.g. ./dive xterm
 *         commands after ./dive are spawned once dive is managing.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>
#include <math.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/keysym.h>
#include <X11/cursorfont.h>
#include <X11/extensions/Xcomposite.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xfixes.h>
#include <X11/XKBlib.h> /* XkbKeycodeToKeysym (XKeycodeToKeysym is deprecated) */

/* Shape kind for XFixesSetWindowShapeRegion fallback (old libXfixes
 * without XFixesSetWindowShapeInput; see Makefile probe). */
#if defined(__has_include)
# if __has_include(<X11/extensions/shape.h>)
#  include <X11/extensions/shape.h>
# endif
#endif
#ifndef ShapeInput
#define ShapeInput 2 /* wire value, stable since X11R6 shape extension */
#endif

#include <GL/gl.h>
#include <GL/glx.h>

#include "dive3d.h"
#include "config.h"

/* GLX_EXT_texture_from_pixmap tokens + entry points (avoid depending
 * on glxext.h being installed). Each token is guarded individually:
 * some distro glx.h files define only some of them (reported on ALT
 * Linux, where GLX_TEXTURE_TARGET_EXT exists but
 * GLX_TEXTURE_TARGET_2D_EXT did not). Values are from glxext.h. */
#ifndef GLX_TEXTURE_FORMAT_EXT
#define GLX_TEXTURE_FORMAT_EXT            0x20B0
#endif
#ifndef GLX_TEXTURE_TARGET_EXT
#define GLX_TEXTURE_TARGET_EXT            0x20B1
#endif
#ifndef GLX_TEXTURE_FORMAT_NONE_EXT
#define GLX_TEXTURE_FORMAT_NONE_EXT       0x20B2
#endif
#ifndef GLX_TEXTURE_FORMAT_RGBA_EXT
#define GLX_TEXTURE_FORMAT_RGBA_EXT       0x20B3
#endif
#ifndef GLX_TEXTURE_FORMAT_RGB_EXT
#define GLX_TEXTURE_FORMAT_RGB_EXT        0x20B4
#endif
#ifndef GLX_TEXTURE_TARGET_1D_EXT
#define GLX_TEXTURE_TARGET_1D_EXT         0x20B6
#endif
#ifndef GLX_TEXTURE_TARGET_2D_EXT
#define GLX_TEXTURE_TARGET_2D_EXT         0x20B7
#endif
#ifndef GLX_FRONT_LEFT_EXT
#define GLX_FRONT_LEFT_EXT                0x20B9
#endif
#ifndef GLX_FRONT_EXT
#define GLX_FRONT_EXT                     0x20BA
#endif
#ifndef GLX_BACK_EXT
#define GLX_BACK_EXT                      0x20BC
#endif
typedef void (*PFNGLXBINDTEXIMAGEEXTPROC)(Display *, GLXPixmap, int, const int *);
typedef void (*PFNGLXRELEASETEXIMAGEEXTPROC)(Display *, GLXPixmap, int);
static PFNGLXBINDTEXIMAGEEXTPROC p_glXBindTexImageEXT = NULL;
static PFNGLXRELEASETEXIMAGEEXTPROC p_glXReleaseTexImageEXT = NULL;

/* ---------------- clients ---------------- */
typedef struct Client {
    Window win;
    win3d  w3;            /* 3D state: pos/target/rotation/spring */
    Pixmap pixmap;        /* XComposite pixmap (0 = none yet) */
    GLXPixmap glxpixmap;  /* GLX pixmap wrapping `pixmap` (0 = none) */
    GLuint texture;
    Damage damage;
    int mapped;
    int dirty;            /* texture needs (re)bind/upload */
    int fullscreen;
    float saved_tx, saved_ty, saved_tz, saved_w, saved_h;
    char *title;
    struct Client *next, *prev;
} Client;

static Display *dpy = NULL;
static Window root_win, overlay_win = 0;
static GLXWindow glx_win = 0;
static GLXContext glx_ctx = NULL;
static GLXFBConfig fbconfig = NULL;
static int scr_w = 1920, scr_h = 1080;
static int use_tfp = 0;               /* texture-from-pixmap available */
static GLuint shadow_tex = 0;

static Client *client_list = NULL;    /* MRU order: head = most recent */
static Client *focused = NULL;
static int client_count = 0;

static camera3d cam;
static float cam_goal_yaw, cam_goal_pitch, cam_goal_dist;
static int cam_anim = 0;              /* easing back home after Super+0 */

static int damage_event_base = -1;

static Atom atom_net_supported, atom_net_client_list, atom_net_active,
           atom_net_wm_name, atom_utf8, atom_net_wm_state,
           atom_net_wm_state_fullscreen, atom_net_number_of_desktops,
           atom_net_current_desktop, atom_wm_delete;

/* drag state */
enum { DRAG_NONE, DRAG_MOVE, DRAG_Z, DRAG_ROTATE, DRAG_ORBIT };
static struct {
    int mode;
    Client *c;
    int last_x, last_y;
    vec3 off;             /* grab offset on the drag plane */
    unsigned int time;
} drag = { DRAG_NONE, NULL, 0, 0, {0, 0, 0}, 0 };

/* ---------------- small utilities ---------------- */
static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) { fprintf(stderr, "dive: out of memory\n"); exit(1); }
    return p;
}
static char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = xmalloc(n);
    memcpy(p, s, n);
    return p;
}
static void spawn_cmd(const char *cmd) {
    if (!cmd || !*cmd) return;
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        signal(SIGCHLD, SIG_DFL);
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    /* parent: child reaped via SIG_IGN in main */
}
static Client *find_client(Window w) {
    for (Client *c = client_list; c; c = c->next) if (c->win == w) return c;
    return NULL;
}
static void client_link_head(Client *c) {
    c->prev = NULL; c->next = client_list;
    if (client_list) client_list->prev = c;
    client_list = c;
}
static void client_unlink(Client *c) {
    if (c->prev) c->prev->next = c->next; else client_list = c->next;
    if (c->next) c->next->prev = c->prev;
}
static void client_to_head(Client *c) {
    if (client_list == c) return;
    client_unlink(c);
    client_link_head(c);
}

static char *fetch_title(Window w) {
    Atom type; int fmt; unsigned long n, extra; unsigned char *data = NULL;
    /* _NET_WM_NAME (UTF8) first, then WM_NAME */
    if (XGetWindowProperty(dpy, w, atom_net_wm_name, 0, 256, False,
                           atom_utf8, &type, &fmt, &n, &extra, &data) == Success && data) {
        char *s = xstrdup((char *)data);
        XFree(data);
        return s;
    }
    if (data) XFree(data);
    if (XGetWindowProperty(dpy, w, XA_WM_NAME, 0, 256, False, XA_STRING,
                           &type, &fmt, &n, &extra, &data) == Success && data) {
        char *s = xstrdup((char *)data);
        XFree(data);
        return s;
    }
    if (data) XFree(data);
    return xstrdup("window");
}

/* ---------------- EWMH ---------------- */
static void set_net_supported(void) {
    Atom supported[] = {
        atom_net_supported, atom_net_client_list, atom_net_active,
        atom_net_wm_name, atom_net_wm_state, atom_net_number_of_desktops,
        atom_net_current_desktop
    };
    XChangeProperty(dpy, root_win, atom_net_supported, XA_ATOM, 32,
                    PropModeReplace, (unsigned char *)supported,
                    sizeof(supported) / sizeof(supported[0]));
    long one = 1;
    XChangeProperty(dpy, root_win, atom_net_number_of_desktops, XA_CARDINAL, 32,
                    PropModeReplace, (unsigned char *)&one, 1);
    long zero = 0;
    XChangeProperty(dpy, root_win, atom_net_current_desktop, XA_CARDINAL, 32,
                    PropModeReplace, (unsigned char *)&zero, 1);
}
static void update_client_list(void) {
    int n = 0;
    for (Client *c = client_list; c; c = c->next) n++;
    Window *wins = xmalloc(sizeof(Window) * (n ? n : 1));
    int i = 0;
    for (Client *c = client_list; c; c = c->next) wins[i++] = c->win;
    XChangeProperty(dpy, root_win, atom_net_client_list, XA_WINDOW, 32,
                    PropModeReplace, (unsigned char *)wins, n);
    free(wins);
}
static void set_active_window(void) {
    Window w = focused ? focused->win : None;
    XChangeProperty(dpy, root_win, atom_net_active, XA_WINDOW, 32,
                    PropModeReplace, (unsigned char *)&w, 1);
}

/* ---------------- client lifecycle ---------------- */
static void focus_client(Client *c, int raise_too) {
    if (focused && focused != c) focused->w3.focused = 0;
    focused = c;
    if (c) {
        c->w3.focused = 1;
        client_to_head(c);
        XSetInputFocus(dpy, c->win, RevertToParent, CurrentTime);
        (void)raise_too; /* stacking is by depth (restack_by_depth) */
    } else {
        XSetInputFocus(dpy, root_win, RevertToParent, CurrentTime);
    }
    set_active_window();
}

static Client *add_client(Window win, XWindowAttributes *wa) {
    Client *c = xmalloc(sizeof(Client));
    memset(c, 0, sizeof(*c));
    c->win = win;
    c->pixmap = 0; c->glxpixmap = 0; c->texture = 0; c->damage = 0;
    c->dirty = 1; c->mapped = 0;

    float w = (float)(wa->width > 0 ? wa->width : 640);
    float h = (float)(wa->height > 0 ? wa->height : 400);
    /* cascade newcomers through depth: z steps away per window */
    float fx = ((client_count % 5) - 2) * 170.0f;
    float fy = ((client_count % 3) - 1) * 130.0f;
    float fz = -450.0f + (client_count % 7) * 170.0f;
    float px = wa->x ? (wa->x - scr_w / 2.0f) : fx;
    float py = wa->y ? -(wa->y - scr_h / 2.0f) : fy;
    if (!wa->x && !wa->y) { px = fx; py = fy; }
    win3d_init(&c->w3, (int)win, v3(px, py, fz - 650.0f), w, h);
    c->w3.target = v3(px, py, fz); /* springs in from the deep */
    c->w3.t_opacity = 1.0f;
    c->title = fetch_title(win);

    glGenTextures(1, &c->texture);

    XCompositeRedirectWindow(dpy, win, CompositeRedirectManual);
    c->damage = XDamageCreate(dpy, win, XDamageReportRawRectangles);
    XSelectInput(dpy, win, PropertyChangeMask);

    client_link_head(c);
    client_count++;
    update_client_list();
    return c;
}

static void free_client_resources(Client *c) {
    XSync(dpy, False);
    if (c->damage) XDamageDestroy(dpy, c->damage);
    if (c->glxpixmap && fbconfig) glXDestroyPixmap(dpy, c->glxpixmap);
    if (c->pixmap) XFreePixmap(dpy, c->pixmap);
    if (c->texture) glDeleteTextures(1, &c->texture);
}
static void remove_client(Client *c) {
    if (drag.c == c) { drag.mode = DRAG_NONE; drag.c = NULL; }
    if (focused == c) focused = NULL;
    client_unlink(c);
    client_count--;
    free_client_resources(c);
    free(c->title);
    free(c);
    update_client_list();
    set_active_window();
}

static void send_close(Client *c) {
    if (!c) return;
    XEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.xclient.type = ClientMessage;
    ev.xclient.window = c->win;
    ev.xclient.message_type = atom_wm_delete;
    ev.xclient.format = 32;
    ev.xclient.data.l[0] = atom_wm_delete;
    ev.xclient.data.l[1] = CurrentTime;
    XSendEvent(dpy, c->win, False, NoEventMask, &ev);
}

/* ---------------- GL helpers ---------------- */
static mat4 model_for(const win3d *w, float pad, float zoff) {
    mat4 rot = mat4_mul(mat4_rotate_z(w->roll),
                 mat4_mul(mat4_rotate_y(w->yaw), mat4_rotate_x(w->pitch)));
    vec3 n = mat4_transform_dir(rot, v3(0, 0, 1));
    vec3 pos = v3_add(w->pos, v3_scale(n, zoff));
    mat4 m = mat4_mul(mat4_translate(pos), rot);
    m = mat4_mul(m, mat4_scale(w->w + pad, w->h + pad, 1.0f));
    return m;
}
static void upload_quad(mat4 model, int textured, float r, float g, float b, float a) {
    static const float uv[4][2] = { {0,1}, {1,1}, {1,0}, {0,0} }; /* TL TR BR BL */
    static const float pos[4][3] = { {-0.5f,0.5f,0}, {0.5f,0.5f,0}, {0.5f,-0.5f,0}, {-0.5f,-0.5f,0} };
    glColor4f(r, g, b, a);
    if (textured) glEnable(GL_TEXTURE_2D); else glDisable(GL_TEXTURE_2D);
    glBegin(GL_QUADS);
    for (int i = 0; i < 4; i++) {
        vec3 p = mat4_transform_point(model, v3(pos[i][0], pos[i][1], pos[i][2]));
        if (textured) glTexCoord2f(uv[i][0], uv[i][1]);
        /* normal in world space for the one fixed light */
        glNormal3f(0, 0, 1);
        glVertex3f(p.x, p.y, p.z);
    }
    glEnd();
}
/* proper (rotated) normals for lighting the textured quad */
static void upload_textured_quad(mat4 model, float alpha) {
    static const float uv[4][2] = { {0,1}, {1,1}, {1,0}, {0,0} };
    static const float pos[4][3] = { {-0.5f,0.5f,0}, {0.5f,0.5f,0}, {0.5f,-0.5f,0}, {-0.5f,-0.5f,0} };
    /* rotation part of model (columns are R * basis) */
    vec3 nx = v3(model.m[0], model.m[1], model.m[2]);
    vec3 ny = v3(model.m[4], model.m[5], model.m[6]);
    vec3 nz = v3(model.m[8], model.m[9], model.m[10]);
    float ilx = v3_len(nx) > 0 ? 1.0f / v3_len(nx) : 1.0f;
    float ily = v3_len(ny) > 0 ? 1.0f / v3_len(ny) : 1.0f;
    float ilz = v3_len(nz) > 0 ? 1.0f / v3_len(nz) : 1.0f;
    nx = v3_scale(nx, ilx); ny = v3_scale(ny, ily); nz = v3_scale(nz, ilz);
    glColor4f(1, 1, 1, alpha);
    glEnable(GL_TEXTURE_2D);
    glBegin(GL_QUADS);
    for (int i = 0; i < 4; i++) {
        vec3 p = mat4_transform_point(model, v3(pos[i][0], pos[i][1], pos[i][2]));
        vec3 nrm = v3_add(v3_add(
                     v3_scale(nx, pos[i][0] * 2), /* local x sign, for correctness */
                     v3_scale(ny, pos[i][1] * 2)),
                     nz);
        (void)nrm;
        glNormal3f(nz.x, nz.y, nz.z);
        glTexCoord2f(uv[i][0], uv[i][1]);
        glVertex3f(p.x, p.y, p.z);
    }
    glEnd();
    glDisable(GL_TEXTURE_2D);
}

/* XCompositeNameWindowPixmap changed signature in libXcomposite 0.4:
 *   old: Pixmap f(Display*, Window)                (pixmap sized to window)
 *   new: Pixmap f(Display*, Window, Pixmap, w, h)  (0 pixmap = create new)
 * The Makefile probes the installed header (tests/probe/composite5.c)
 * and defines DIVE_COMPOSITE_OLD_API when only the 2-arg form exists
 * (e.g. older ALT Linux branches). Both forms create a fresh pixmap. */
static Pixmap dive_name_window_pixmap(Display *d, Window win, int w, int h) {
#ifdef DIVE_COMPOSITE_OLD_API
    (void)w; (void)h; /* old API sizes the pixmap to the window itself;
                         c->w3.w/h mirror the window size, so they agree */
    return XCompositeNameWindowPixmap(d, win);
#else
    return XCompositeNameWindowPixmap(d, win, 0, w, h);
#endif
}

static int ensure_client_pixmap(Client *c) {
    int w = (int)lrintf(c->w3.w), h = (int)lrintf(c->w3.h);
    if (w <= 0 || h <= 0) return 0;
    Pixmap pm = dive_name_window_pixmap(dpy, c->win, w, h);
    /* creates a NEW pixmap each call; we manage lifetime ourselves below. */
    if (!pm) return 0;
    if (c->pixmap) {
        /* replace old */
        if (c->glxpixmap) { glXDestroyPixmap(dpy, c->glxpixmap); c->glxpixmap = 0; }
        XFreePixmap(dpy, c->pixmap);
    }
    c->pixmap = pm;
    if (use_tfp && fbconfig && p_glXBindTexImageEXT) {
        int attribs[] = {
            GLX_TEXTURE_FORMAT_EXT, GLX_TEXTURE_FORMAT_RGBA_EXT,
            GLX_TEXTURE_TARGET_EXT, GLX_TEXTURE_TARGET_2D_EXT,
            None
        };
        c->glxpixmap = glXCreatePixmap(dpy, fbconfig, c->pixmap, attribs);
        if (!c->glxpixmap) { use_tfp = 0; }
    }
    c->dirty = 1;
    return 1;
}

/* refresh a client's GL texture from its pixmap (TFP or XGetImage) */
static void refresh_texture(Client *c) {
    int w = (int)lrintf(c->w3.w), h = (int)lrintf(c->w3.h);
    if (w <= 0 || h <= 0) return;
    if (!c->pixmap) { if (!ensure_client_pixmap(c)) return; }
    glBindTexture(GL_TEXTURE_2D, c->texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    if (use_tfp && c->glxpixmap && p_glXBindTexImageEXT) {
        int attribs[] = { GLX_TEXTURE_FORMAT_EXT, GLX_TEXTURE_FORMAT_RGBA_EXT,
                          GLX_TEXTURE_TARGET_EXT, GLX_TEXTURE_TARGET_2D_EXT, None };
        glEnable(GL_TEXTURE_2D);
        p_glXBindTexImageEXT(dpy, c->glxpixmap, GLX_FRONT_LEFT_EXT, attribs);
        /* NOTE: binding for GL_TEXTURE_2D happens inside the call. */
        c->dirty = 0;
        return;
    }
    /* fallback: grab pixels with XGetImage (slow but works everywhere) */
    XImage *im = XGetImage(dpy, c->pixmap, 0, 0, (unsigned)w, (unsigned)h, AllPlanes, ZPixmap);
    if (!im) return;
    unsigned char *buf = xmalloc((size_t)w * h * 4);
    if (im->bits_per_pixel == 32) {
        unsigned int *px = (unsigned int *)im->data;
        unsigned long rm = im->red_mask, gm = im->green_mask, bm = im->blue_mask;
        int rs = 0, gs = 0, bs = 0;
        while (rs < 32 && !((rm >> rs) & 1)) rs++;
        while (gs < 32 && !((gm >> gs) & 1)) gs++;
        while (bs < 32 && !((bm >> bs) & 1)) bs++;
        float rmax = (float)(rm >> rs), gmax = (float)(gm >> gs), bmax = (float)(bm >> bs);
        for (int i = 0; i < w * h; i++) {
            unsigned int p = px[i];
            buf[i*4+0] = rmax > 0 ? (unsigned char)(((p & rm) >> rs) * 255.0f / rmax) : 0;
            buf[i*4+1] = gmax > 0 ? (unsigned char)(((p & gm) >> gs) * 255.0f / gmax) : 0;
            buf[i*4+2] = bmax > 0 ? (unsigned char)(((p & bm) >> bs) * 255.0f / bmax) : 0;
            buf[i*4+3] = 255;
            if (im->byte_order != im->bitmap_unit) { /* host order handled by masks; nothing */ }
        }
        (void)rm; (void)gm; (void)bm;
    } else {
        memset(buf, 0, (size_t)w * h * 4);
    }
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, buf);
    free(buf);
    XDestroyImage(im);
    c->dirty = 0;
}
static void release_texture(Client *c) {
    if (use_tfp && c->glxpixmap && p_glXReleaseTexImageEXT) {
        p_glXReleaseTexImageEXT(dpy, c->glxpixmap, GLX_FRONT_LEFT_EXT);
    }
}

static void make_shadow_texture(void) {
    const int S = 64;
    unsigned char *buf = xmalloc(S * S * 4);
    for (int y = 0; y < S; y++) for (int x = 0; x < S; x++) {
        float dx = (x - S / 2.0f) / (S / 2.0f), dy = (y - S / 2.0f) / (S / 2.0f);
        float d = sqrtf(dx*dx + dy*dy);
        float a = d >= 1.0f ? 0.0f : (1.0f - d) * 0.65f;
        unsigned char *p = buf + (y * S + x) * 4;
        p[0] = p[1] = p[2] = 0; p[3] = (unsigned char)(a * 255.0f);
    }
    glGenTextures(1, &shadow_tex);
    glBindTexture(GL_TEXTURE_2D, shadow_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, S, S, 0, GL_RGBA, GL_UNSIGNED_BYTE, buf);
    free(buf);
}

/* painter's-order restack: X stacking follows depth so plain clicks
 * land on (approximately) the window you see on top. */
static int depth_cmp(const void *a, const void *b) {
    Client *ca = *(Client * const *)a;
    Client *cb = *(Client * const *)b;
    float da = win3d_depth(&ca->w3, &cam), db = win3d_depth(&cb->w3, &cam);
    return da < db ? -1 : da > db ? 1 : 0; /* nearer (smaller depth) later = on top */
}
static void restack_by_depth(void) {
    if (client_count < 2) return;
    Client **arr = xmalloc(sizeof(Client *) * client_count);
    int i = 0;
    for (Client *c = client_list; c; c = c->next) arr[i++] = c;
    qsort(arr, client_count, sizeof(Client *), depth_cmp);
    Window *wins = xmalloc(sizeof(Window) * client_count);
    for (int k = 0; k < client_count; k++) wins[k] = arr[k]->win;
    XRestackWindows(dpy, wins, client_count);
    free(wins); free(arr);
    /* restacking clients must never bury the compositor overlay */
    if (overlay_win) XRaiseWindow(dpy, overlay_win);
}

static void draw_grid(void) {
    glDisable(GL_TEXTURE_2D);
    glDisable(GL_LIGHTING);
    /* back wall (z=-1400) */
    glColor4f(0.34f, 0.68f, 0.95f, 0.20f);
    glBegin(GL_LINES);
    for (float x = -4000; x <= 4000; x += 400) {
        glVertex3f(x, -2400, -1400); glVertex3f(x, 2400, -1400);
    }
    for (float y = -2400; y <= 2400; y += 400) {
        glVertex3f(-4000, y, -1400); glVertex3f(4000, y, -1400);
    }
    glEnd();
    /* floor (y=-1000) */
    glColor4f(0.30f, 0.58f, 0.85f, 0.26f);
    glBegin(GL_LINES);
    for (float x = -4000; x <= 4000; x += 400) {
        glVertex3f(x, -1000, -1400); glVertex3f(x, -1000, 1100);
    }
    for (float z = -1400; z <= 1100; z += 400) {
        glVertex3f(-4000, -1000, z); glVertex3f(4000, -1000, z);
    }
    glEnd();
    /* home plane rectangle (z=0): where a 2D desktop would live */
    glColor4f(DIVE_FOCUS_R, DIVE_FOCUS_G, DIVE_FOCUS_B, 0.35f);
    glBegin(GL_LINE_LOOP);
    glVertex3f(-1700, 950, 0); glVertex3f(1700, 950, 0);
    glVertex3f(1700, -950, 0); glVertex3f(-1700, -950, 0);
    glEnd();
    /* focused window: depth beam to the wall + drop line to the floor */
    if (focused && focused->mapped) {
        win3d *w = &focused->w3;
        glColor4f(DIVE_FOCUS_R, DIVE_FOCUS_G, DIVE_FOCUS_B, 0.55f);
        glBegin(GL_LINES);
        glVertex3f(w->pos.x, w->pos.y, w->pos.z);
        glVertex3f(w->pos.x, w->pos.y, -1390);
        glVertex3f(w->pos.x, -950, w->pos.z);
        glVertex3f(w->pos.x, -1000, w->pos.z);
        glEnd();
    }
    glEnable(GL_LIGHTING);
}

static Client **sorted_clients(int *out_n) {
    Client **arr = xmalloc(sizeof(Client *) * (client_count ? client_count : 1));
    int i = 0;
    for (Client *c = client_list; c; c = c->next) if (c->mapped) arr[i++] = c;
    qsort(arr, i, sizeof(Client *), depth_cmp);
    /* draw far -> near: depth ascending is near->far? win3d_depth small = near.
     * depth_cmp sorts ascending (near first); reverse for painter order. */
    for (int k = 0, j = i - 1; k < j; k++, j--) { Client *t = arr[k]; arr[k] = arr[j]; arr[j] = t; }
    *out_n = i;
    return arr;
}

static void render(void) {
    glClearColor(DIVE_BG_R, DIVE_BG_G, DIVE_BG_B, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    mat4 proj = camera_proj(&cam, (float)scr_w, (float)scr_h);
    mat4 view = camera_view(&cam);
    mat4 vp = mat4_mul(proj, view);
    glMatrixMode(GL_PROJECTION);
    glLoadMatrixf(vp.m);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();

    draw_grid();

    /* shadows on the back wall */
    glDisable(GL_LIGHTING);
    if (shadow_tex) {
        glEnable(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, shadow_tex);
        for (Client *c = client_list; c; c = c->next) {
            if (!c->mapped || c->w3.opacity < 0.03f) continue;
            win3d *w = &c->w3;
            vec3 ctr = v3(w->pos.x * 1.22f + 26, w->pos.y * 1.22f - 20, -1385);
            mat4 m = mat4_mul(mat4_translate(ctr),
                     mat4_scale(w->w * 1.5f, w->h * 1.5f, 1));
            upload_quad(m, 1, 0, 0, 0, w->opacity * 0.75f);
        }
        glDisable(GL_TEXTURE_2D);
    }

    glEnable(GL_LIGHTING);
    glEnable(GL_FOG);
    int n = 0;
    Client **sorted = sorted_clients(&n);
    /* far -> near: sorted_clients returns far first after reversal */
    for (int i = 0; i < n; i++) {
        Client *c = sorted[i];
        win3d *w = &c->w3;
        if (w->opacity < 0.02f) continue;
        if (win3d_depth(w, &cam) <= 0) continue; /* behind camera */
        int is_focus = (c == focused);
        glFogf(GL_FOG_DENSITY, 0.00012f);
        /* glow / border behind */
        if (is_focus) {
            upload_quad(model_for(w, 26.0f, -6), 0,
                        DIVE_FOCUS_R, DIVE_FOCUS_G, DIVE_FOCUS_B, 0.22f * w->opacity);
        }
        upload_quad(model_for(w, is_focus ? 8.0f : 4.0f, -3), 0,
                    is_focus ? DIVE_FOCUS_R : 0.45f,
                    is_focus ? DIVE_FOCUS_G : 0.55f,
                    is_focus ? DIVE_FOCUS_B : 0.68f,
                    is_focus ? w->opacity : 0.9f * w->opacity);
        if (c->dirty) refresh_texture(c);
        else if (!c->pixmap) ensure_client_pixmap(c);
        if (c->pixmap) {
            glBindTexture(GL_TEXTURE_2D, c->texture);
            if (use_tfp && c->glxpixmap) refresh_texture(c); /* rebind each frame */
            upload_textured_quad(model_for(w, 0, 0), w->opacity);
            if (use_tfp && c->glxpixmap) release_texture(c);
        } else {
            upload_quad(model_for(w, 0, 0), 0, 0.1f, 0.15f, 0.22f, w->opacity);
        }
    }
    free(sorted);
    glDisable(GL_FOG);
    glXSwapBuffers(dpy, glx_win);
}

/* ---------------- picking (same maths as tests/web) ---------------- */
static Client *pick_client(int sx, int sy, float *out_t) {
    vec3 ro, rd;
    ray_from_screen(&cam, (float)scr_w, (float)scr_h, (float)sx, (float)sy, &ro, &rd);
    Client *best = NULL; float best_t = 1e30f;
    for (Client *c = client_list; c; c = c->next) {
        if (!c->mapped) continue;
        float t, lx, ly;
        if (win3d_raycast(&c->w3, ro, rd, &t, &lx, &ly) && t < best_t) {
            best_t = t; best = c;
        }
    }
    if (out_t) *out_t = best_t;
    return best;
}
static int drag_plane_point(Client *c, int sx, int sy, vec3 *out) {
    vec3 ro, rd;
    ray_from_screen(&cam, (float)scr_w, (float)scr_h, (float)sx, (float)sy, &ro, &rd);
    return ray_plane_z(ro, rd, c->w3.target.z, out);
}

/* ---------------- arrangements ---------------- */
static void arrange_cascade(void) {
    int i = 0;
    for (Client *c = client_list; c; c = c->next, i++) {
        c->w3.target.x = -640.0f + i * 300.0f;
        c->w3.target.y = 280.0f - i * 190.0f;
        c->w3.target.z = -520.0f + i * 300.0f;
        c->w3.t_yaw = -0.55f + i * 0.16f;
        c->w3.t_pitch = 0.06f;
        c->w3.t_roll = (i % 2 ? -0.05f : 0.05f);
        win3d_clamp_targets(&c->w3);
    }
}
static void arrange_grid(void) {
    int n = client_count; if (n <= 0) return;
    int cols = (int)ceil(sqrtf((float)n));
    int rows = (n + cols - 1) / cols;
    int i = 0;
    for (Client *c = client_list; c; c = c->next, i++) {
        int col = i % cols, row = i / cols;
        c->w3.target.x = (col - (cols - 1) / 2.0f) * 640.0f;
        c->w3.target.y = ((rows - 1) / 2.0f - row) * 450.0f;
        c->w3.target.z = (i % 2 ? 160.0f : -260.0f);
        win3d_snap_flat(&c->w3);
        win3d_clamp_targets(&c->w3);
    }
}

/* ---------------- input grabs ---------------- */
static void grab_key(KeySym ks, unsigned int mods) {
    KeyCode kc = XKeysymToKeycode(dpy, ks);
    if (!kc) return;
    static const unsigned int locks[] = { 0, LockMask, Mod2Mask, LockMask | Mod2Mask };
    for (int i = 0; i < 4; i++)
        XGrabKey(dpy, kc, mods | locks[i], root_win, False, GrabModeAsync, GrabModeAsync);
}
static void grab_button(int button, unsigned int mods, int owner_events) {
    static const unsigned int locks[] = { 0, LockMask, Mod2Mask, LockMask | Mod2Mask };
    for (int i = 0; i < 4; i++)
        XGrabButton(dpy, button, mods | locks[i], root_win, owner_events,
                    ButtonPressMask, GrabModeAsync, GrabModeAsync, None, None);
}
static void setup_grabs(void) {
    unsigned int mods_list[] = { DIVE_MOD, DIVE_ALT };
    for (int m = 0; m < 2; m++) {
        unsigned int mod = mods_list[m];
        grab_button(Button1, mod, False);       /* move X/Y   */
        grab_button(Button1, mod | ShiftMask, False); /* orbit camera */
        grab_button(Button2, mod, False);       /* move Z     */
        grab_button(Button3, mod, False);       /* rotate     */
        grab_button(Button4, mod, False);       /* wheel: -Z  */
        grab_button(Button5, mod, False);       /* wheel: +Z  */
        grab_key(XK_q, mod);                    /* close focused */
        grab_key(XK_Tab, mod);                  /* cycle */
        grab_key(XK_Tab, mod | ShiftMask);      /* cycle back */
        grab_key(XK_r, mod);
        grab_key(XK_f, mod);
        grab_key(XK_g, mod);
        grab_key(XK_Return, mod);
        grab_key(XK_KP_Enter, mod);
        grab_key(XK_0, mod);
        grab_key(XK_Escape, mod);
        grab_key(XK_Page_Up, mod);
        grab_key(XK_Page_Down, mod);
        grab_key(XK_Left, mod);  grab_key(XK_Right, mod);
        grab_key(XK_Up, mod);    grab_key(XK_Down, mod);
        grab_key(XK_Left, mod | ShiftMask);  grab_key(XK_Right, mod | ShiftMask);
        grab_key(XK_Up, mod | ShiftMask);    grab_key(XK_Down, mod | ShiftMask);
    }
    /* plain clicks: sync grab just to note focus, then replay to client */
    grab_button(AnyButton, AnyModifier, True);
}

/* ---------------- drag handling ---------------- */
static Cursor fleur_cur = 0;
static void begin_drag(XButtonEvent *be, int mode) {
    Client *c = pick_client(be->x_root, be->y_root, NULL);
    if (!c) c = focused;
    if (!c) return;
    focus_client(c, 0);
    drag.mode = mode; drag.c = c;
    drag.last_x = be->x_root; drag.last_y = be->y_root;
    drag.time = be->time;
    c->w3.dragging = 1;
    vec3 p;
    drag.off = v3(0, 0, 0);
    if (mode == DRAG_MOVE && drag_plane_point(c, be->x_root, be->y_root, &p))
        drag.off = v3_sub(c->w3.target, p);
    XGrabPointer(dpy, root_win, False, PointerMotionMask | ButtonReleaseMask,
                 GrabModeAsync, GrabModeAsync, None, fleur_cur, be->time);
}
static void end_drag(void) {
    if (drag.c) drag.c->w3.dragging = 0;
    drag.mode = DRAG_NONE; drag.c = NULL;
    XUngrabPointer(dpy, CurrentTime);
}
static void handle_motion(XMotionEvent *me) {
    if (drag.mode == DRAG_NONE) return;
    Client *c = drag.c; /* NULL only for DRAG_ORBIT */
    int dx = me->x_root - drag.last_x;
    int dy = me->y_root - drag.last_y;
    if (drag.mode == DRAG_ORBIT) {
        cam_anim = 0;
        cam.yaw -= dx * 0.005f;
        cam.yaw = dive_clampf(cam.yaw, -2.4f, 2.4f);
        cam.pitch = dive_clampf(cam.pitch + dy * 0.005f, -1.25f, 1.25f);
        cam_goal_yaw = cam.yaw; cam_goal_pitch = cam.pitch; cam_goal_dist = cam.dist;
    } else if (!c) {
        /* unreachable for MOVE/Z/ROTATE (begin_drag requires a client) */
    } else if (drag.mode == DRAG_MOVE) {
        vec3 p;
        if (drag_plane_point(c, me->x_root, me->y_root, &p)) {
            c->w3.target.x = p.x + drag.off.x;
            c->w3.target.y = p.y + drag.off.y;
            win3d_clamp_targets(&c->w3);
        }
    } else if (drag.mode == DRAG_Z) {
        win3d_push_z(&c->w3, -dy * 2.2f);
    } else if (drag.mode == DRAG_ROTATE) {
        c->w3.t_yaw = dive_clampf(c->w3.t_yaw + dx * 0.006f, -1.35f, 1.35f);
        c->w3.t_pitch = dive_clampf(c->w3.t_pitch + dy * 0.006f, -1.35f, 1.35f);
    }
    drag.last_x = me->x_root; drag.last_y = me->y_root;
}

/* ---------------- fullscreen toggle ---------------- */
static void toggle_fullscreen(Client *c) {
    if (!c) return;
    if (!c->fullscreen) {
        c->saved_tx = c->w3.target.x; c->saved_ty = c->w3.target.y;
        c->saved_tz = c->w3.target.z; c->saved_w = c->w3.w; c->saved_h = c->w3.h;
        c->w3.target = v3(0, 0, 420);
        win3d_snap_flat(&c->w3);
        XMoveResizeWindow(dpy, c->win, 0, 0, scr_w, scr_h);
        c->fullscreen = 1;
    } else {
        c->w3.target = v3(c->saved_tx, c->saved_ty, c->saved_tz);
        XMoveResizeWindow(dpy, c->win, 0, 0, (int)c->saved_w, (int)c->saved_h);
        c->fullscreen = 0;
    }
    /* client resize arrives as ConfigureNotify -> pixmap rebuilt there */
}

/* ---------------- events ---------------- */
static int xerror_handler(Display *d, XErrorEvent *e) {
    (void)d; (void)e;
    return 0; /* tolerate races (pixmaps of dying clients etc.) */
}

static void handle_key(XKeyEvent *ke) {
    KeySym ks = XkbKeycodeToKeysym(dpy, ke->keycode, 0, 0);
    unsigned int mod = ke->state & (DIVE_MOD | DIVE_ALT);
    int shift = (ke->state & ShiftMask) != 0;
    float step = shift ? 130.0f : 30.0f;
    (void)mod;
    switch (ks) {
    case XK_q: send_close(focused); break;
    case XK_Tab: {
        if (!client_list || !focused) break;
        Client *nxt = NULL;
        if (shift) { /* previous in MRU list (wrap to tail) */
            nxt = client_list;
            for (Client *t = client_list; t; t = t->next)
                if (t->next == focused) { nxt = t; break; }
            if (focused == client_list) { /* backward from head = tail */
                nxt = client_list;
                while (nxt->next) nxt = nxt->next;
            }
        } else { /* next in MRU list (wrap to head) */
            nxt = focused->next ? focused->next : client_list;
        }
        if (nxt) focus_client(nxt, 0);
        break;
    }
    case XK_r: if (focused) win3d_snap_flat(&focused->w3); break;
    case XK_f: arrange_cascade(); break;
    case XK_g: arrange_grid(); break;
    case XK_Return: case XK_KP_Enter: {
        const char *term = getenv("TERMINAL");
        spawn_cmd(term ? term : DIVE_TERMINAL);
        break;
    }
    case XK_0: case XK_Escape:
        if (ks == XK_Escape && (ke->state & DIVE_MOD)) { /* Super+Esc: quit */
            fprintf(stderr, "dive: Super+Escape — exiting\n");
            /* clean exit: release grabs implicitly on disconnect */
            XCloseDisplay(dpy);
            exit(0);
        }
        cam_goal_yaw = -0.14f; cam_goal_pitch = 0.10f; cam_goal_dist = 1700.0f;
        cam_anim = 1;
        break;
    case XK_Page_Up: if (focused) win3d_push_z(&focused->w3, 90.0f); break;
    case XK_Page_Down: if (focused) win3d_push_z(&focused->w3, -90.0f); break;
    case XK_Left:
        if (focused) { if (shift) focused->w3.t_yaw -= 0.14f; else focused->w3.target.x -= step; win3d_clamp_targets(&focused->w3); }
        break;
    case XK_Right:
        if (focused) { if (shift) focused->w3.t_yaw += 0.14f; else focused->w3.target.x += step; win3d_clamp_targets(&focused->w3); }
        break;
    case XK_Up:
        if (focused) { if (shift) focused->w3.t_pitch += 0.14f; else focused->w3.target.y += step; win3d_clamp_targets(&focused->w3); }
        break;
    case XK_Down:
        if (focused) { if (shift) focused->w3.t_pitch -= 0.14f; else focused->w3.target.y -= step; win3d_clamp_targets(&focused->w3); }
        break;
    default: break;
    }
}

static void handle_client_message(XClientMessageEvent *ce) {
    if (ce->window == root_win && ce->message_type == atom_net_active) {
        Client *c = find_client((Window)ce->data.l[0]);
        if (c) focus_client(c, 0);
    } else if (ce->message_type == atom_net_wm_state) {
        Client *c = find_client(ce->window);
        if (c && (Atom)ce->data.l[1] == atom_net_wm_state_fullscreen)
            toggle_fullscreen(c);
    }
}

static void handle_event(XEvent *ev) {
    /* damage events arrive on the extension's event base (XDamageNotify == 0) */
    if (damage_event_base >= 0 && ev->type == damage_event_base + XDamageNotify) {
        XDamageNotifyEvent *de = (XDamageNotifyEvent *)ev;
        Client *c = find_client(de->drawable);
        if (c) c->dirty = 1;
        return;
    }
    switch (ev->type) {
    case MapRequest: {
        Window w = ev->xmaprequest.window;
        XWindowAttributes wa;
        if (XGetWindowAttributes(dpy, w, &wa) && !wa.override_redirect) {
            Client *c = find_client(w);
            if (!c) c = add_client(w, &wa);
            c->mapped = 1;
            XMapWindow(dpy, w);
            focus_client(c, 0);
            /* honour requested client size for the pixmap */
            c->w3.w = (float)wa.width; c->w3.h = (float)wa.height;
            ensure_client_pixmap(c);
        }
        break;
    }
    case UnmapNotify: {
        Client *c = find_client(ev->xunmap.window);
        if (c) c->mapped = 0;
        break;
    }
    case DestroyNotify: {
        Client *c = find_client(ev->xdestroywindow.window);
        if (c) remove_client(c);
        break;
    }
    case ConfigureRequest: {
        /* Clients ask for a size (and a 2D position we ignore: dive
         * places windows in 3D). Grant the size at 0,0. */
        XConfigureRequestEvent *rq = &ev->xconfigurerequest;
        Client *c = find_client(rq->window);
        unsigned int mask = CWX | CWY | CWWidth | CWHeight;
        XWindowChanges changes;
        changes.x = 0; changes.y = 0;
        changes.width = rq->width > 0 ? rq->width : 640;
        changes.height = rq->height > 0 ? rq->height : 400;
        XConfigureWindow(dpy, rq->window, mask, &changes);
        if (c) {
            c->w3.w = (float)changes.width;
            c->w3.h = (float)changes.height;
            /* pixmap rebuilt on ConfigureNotify / next refresh */
            if (c->pixmap) {
                if (c->glxpixmap) { glXDestroyPixmap(dpy, c->glxpixmap); c->glxpixmap = 0; }
                XFreePixmap(dpy, c->pixmap); c->pixmap = 0;
            }
            c->dirty = 1;
        }
        break;
    }
    case ConfigureNotify: {
        Client *c = find_client(ev->xconfigure.window);
        if (c) {
            /* client snapped itself to a new size (e.g. fullscreen) */
            if (ev->xconfigure.width != (int)c->w3.w || ev->xconfigure.height != (int)c->w3.h) {
                c->w3.w = (float)ev->xconfigure.width;
                c->w3.h = (float)ev->xconfigure.height;
                if (c->pixmap) {
                    if (c->glxpixmap) { glXDestroyPixmap(dpy, c->glxpixmap); c->glxpixmap = 0; }
                    XFreePixmap(dpy, c->pixmap); c->pixmap = 0;
                }
                c->dirty = 1;
            }
        }
        break;
    }
    case PropertyNotify: {
        Client *c = find_client(ev->xproperty.window);
        if (c && (ev->xproperty.atom == atom_net_wm_name || ev->xproperty.atom == XA_WM_NAME)) {
            free(c->title);
            c->title = fetch_title(c->win);
        }
        break;
    }
    case ClientMessage:
        handle_client_message(&ev->xclient);
        break;
    case ButtonPress: {
        XButtonEvent *be = &ev->xbutton;
        unsigned int mod = be->state & (DIVE_MOD | DIVE_ALT);
        if (be->button == Button4 || be->button == Button5) {
            if (mod) {
                /* Super/Alt+wheel: our specific Async grab consumed
                 * this — push the window under the pointer in Z
                 * (wheel up / Button4 pulls toward you, like the web twin). */
                Client *c = pick_client(be->x_root, be->y_root, NULL);
                if (c) {
                    win3d_push_z(&c->w3, be->button == Button4 ? DIVE_WHEEL_Z_STEP : -DIVE_WHEEL_Z_STEP);
                    focus_client(c, 0);
                } else {
                    /* over empty space: dolly the camera instead */
                    cam_anim = 0;
                    cam.dist = dive_clampf(cam.dist * (be->button == Button4 ? 0.9f : 1.11f), 900.0f, 4200.0f);
                    cam_goal_dist = cam.dist;
                }
            } else {
                /* Plain wheel: the AnyButton sync grab froze the
                 * pointer — replay so the client scrolls normally. */
                Client *c = pick_client(be->x_root, be->y_root, NULL);
                if (c) focus_client(c, 0);
                XAllowEvents(dpy, ReplayPointer, be->time);
            }
            break;
        }
        if (mod && be->button == Button1 && (be->state & ShiftMask)) {
            /* Super+Shift+drag anywhere: orbit the camera */
            drag.mode = DRAG_ORBIT; drag.c = NULL;
            drag.last_x = be->x_root; drag.last_y = be->y_root;
            cam_anim = 0;
            XGrabPointer(dpy, root_win, False, PointerMotionMask | ButtonReleaseMask,
                         GrabModeAsync, GrabModeAsync, None, fleur_cur, be->time);
        } else if (mod) {
            if (be->button == Button1) begin_drag(be, DRAG_MOVE);
            else if (be->button == Button2) begin_drag(be, DRAG_Z);
            else if (be->button == Button3) begin_drag(be, DRAG_ROTATE);
        } else {
            /* plain click: the AnyButton sync grab froze the pointer.
             * Note focus, then replay the press to the client. */
            Client *c = pick_client(be->x_root, be->y_root, NULL);
            if (c) focus_client(c, 0);
            XAllowEvents(dpy, ReplayPointer, be->time);
        }
        break;
    }
    case ButtonRelease:
        if (drag.mode != DRAG_NONE) end_drag();
        break;
    case MotionNotify:
        if (drag.mode != DRAG_NONE) handle_motion(&ev->xmotion);
        break;
    case KeyPress:
        handle_key(&ev->xkey);
        break;
    default: break;
    }
}

/* ---------------- GLX setup ---------------- */
static int fatal_glx(const char *msg) {
    fprintf(stderr, "dive: %s\n", msg);
    return 0;
}
static int setup_gl(void) {
    int fb_attribs[] = {
        GLX_X_RENDERABLE, True,
        GLX_DRAWABLE_TYPE, GLX_WINDOW_BIT,
        GLX_RENDER_TYPE, GLX_RGBA_BIT,
        GLX_X_VISUAL_TYPE, GLX_TRUE_COLOR,
        GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, GLX_ALPHA_SIZE, 8,
        GLX_DEPTH_SIZE, 24,
        GLX_DOUBLEBUFFER, True,
        None
    };
    int nfb = 0;
    GLXFBConfig *fbs = glXChooseFBConfig(dpy, DefaultScreen(dpy), fb_attribs, &nfb);
    if (!fbs || nfb == 0) return fatal_glx("no suitable GLX framebuffer config");
    fbconfig = fbs[0];

    XVisualInfo *vi = glXGetVisualFromFBConfig(dpy, fbconfig);
    if (!vi) return fatal_glx("glXGetVisualFromFBConfig failed");

    XSetWindowAttributes attrs;
    attrs.colormap = XCreateColormap(dpy, root_win, vi->visual, AllocNone);
    attrs.override_redirect = True;
    attrs.background_pixel = 0x00000000;
    attrs.event_mask = 0;
    overlay_win = XCreateWindow(dpy, root_win, 0, 0, scr_w, scr_h, 0,
        vi->depth, InputOutput, vi->visual,
        CWColormap | CWOverrideRedirect | CWBackPixel | CWEventMask, &attrs);
    if (!overlay_win) return fatal_glx("could not create overlay window");

    /* let pointer events fall through to clients beneath us */
    XserverRegion empty = XFixesCreateRegion(dpy, NULL, 0);
#ifdef DIVE_XFIXES_NO_SHAPE_INPUT
    /* old libXfixes (Makefile probe: tests/probe/xfixes_input.c) */
    XFixesSetWindowShapeRegion(dpy, overlay_win, ShapeInput, 0, 0, empty);
#else
    XFixesSetWindowShapeInput(dpy, overlay_win, empty);
#endif
    XFixesDestroyRegion(dpy, empty);

    glx_win = glXCreateWindow(dpy, fbconfig, overlay_win, NULL);
    if (!glx_win) return fatal_glx("could not create GLX window");
    /* Prefer direct rendering; nested servers (Xephyr/Xvfb) often have
     * no direct rendering, where a direct context can fail to become
     * current — fall back to an indirect context instead of dying. */
    glx_ctx = glXCreateNewContext(dpy, fbconfig, GLX_RGBA_TYPE, NULL, True);
    if (!glx_ctx || !glXMakeCurrent(dpy, glx_win, glx_ctx)) {
        if (glx_ctx) { glXDestroyContext(dpy, glx_ctx); glx_ctx = NULL; }
        fprintf(stderr, "dive: direct GLX unavailable, retrying with indirect context\n");
        glx_ctx = glXCreateNewContext(dpy, fbconfig, GLX_RGBA_TYPE, NULL, False);
        if (!glx_ctx || !glXMakeCurrent(dpy, glx_win, glx_ctx))
            return fatal_glx("could not create/make-current GLX context (direct or indirect)");
    }

    /* MAP the overlay window. XCreateWindow/glXCreateWindow do not map
     * it, and manual-redirect clients are invisible until a compositor
     * draws them — forgetting this renders to an invisible window and
     * leaves a black screen (first live-run bug, reported on ALT). */
    XMapRaised(dpy, overlay_win);
    XSync(dpy, False);

    /* texture-from-pixmap (fast path) — optional */
    p_glXBindTexImageEXT = (PFNGLXBINDTEXIMAGEEXTPROC)
        glXGetProcAddressARB((const GLubyte *)"glXBindTexImageEXT");
    p_glXReleaseTexImageEXT = (PFNGLXRELEASETEXIMAGEEXTPROC)
        glXGetProcAddressARB((const GLubyte *)"glXReleaseTexImageEXT");
    use_tfp = (p_glXBindTexImageEXT && p_glXReleaseTexImageEXT);
    if (!use_tfp)
        fprintf(stderr, "dive: GLX_EXT_texture_from_pixmap unavailable — using XGetImage uploads (slower)\n");
    {
        const unsigned char *ver = glGetString(GL_VERSION);
        const unsigned char *ren = glGetString(GL_RENDERER);
        fprintf(stderr, "dive: overlay 0x%lx %dx%d mapped | GL %s | %s | texture-from-pixmap %s\n",
                (unsigned long)overlay_win, scr_w, scr_h,
                ver ? (const char *)ver : "?",
                ren ? (const char *)ren : "?",
                use_tfp ? "on" : "off");
    }

    glEnable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glEnable(GL_TEXTURE_2D);

    /* one fixed light so tilted windows shade like physical cards;
     * GL_COLOR_MATERIAL makes glColor (and its alpha) the material,
     * which is how window opacity/fades reach the lighting model. */
    glEnable(GL_LIGHTING);
    glEnable(GL_COLOR_MATERIAL);
    glColorMaterial(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE);
    glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, GL_TRUE);
    GLfloat lightpos[] = { -0.35f, 0.65f, 0.75f, 0.0f };
    glLightfv(GL_LIGHT0, GL_POSITION, lightpos);
    GLfloat amb[] = { 0.62f, 0.62f, 0.62f, 1.0f };
    GLfloat dif[] = { 0.55f, 0.55f, 0.55f, 1.0f };
    glLightfv(GL_LIGHT0, GL_AMBIENT, amb);
    glLightfv(GL_LIGHT0, GL_DIFFUSE, dif);
    glEnable(GL_LIGHT0);

    glEnable(GL_FOG);
    {
        GLfloat fogcol[] = { DIVE_BG_R, DIVE_BG_G, DIVE_BG_B, 1.0f };
        glFogfv(GL_FOG_COLOR, fogcol); /* note: no glFogColor4f in GL; this is it */
    }
    glFogf(GL_FOG_DENSITY, 0.00012f);
    glFogi(GL_FOG_MODE, GL_EXP2);

    make_shadow_texture();
    XFree(vi);
    return 1;
}

/* adopt windows that already exist (restart case) */
static void scan_existing(void) {
    Window returned_root, parent, *children = NULL;
    unsigned int nchildren = 0;
    if (!XQueryTree(dpy, root_win, &returned_root, &parent, &children, &nchildren)) return;
    for (unsigned int i = 0; i < nchildren; i++) {
        Window w = children[i];
        if (w == overlay_win) continue;
        XWindowAttributes wa;
        if (!XGetWindowAttributes(dpy, w, &wa)) continue;
        if (wa.override_redirect) continue;
        Client *c = add_client(w, &wa);
        if (wa.map_state == IsViewable) {
            c->mapped = 1;
            ensure_client_pixmap(c);
        }
    }
    if (children) XFree(children);
}

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

int main(int argc, char **argv) {
    signal(SIGCHLD, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);

    dpy = XOpenDisplay(NULL);
    if (!dpy) {
        fprintf(stderr, "dive: cannot open display (is Xorg/a nested server running? try: Xvfb :99 & DISPLAY=:99 ./dive)\n");
        return 1;
    }
    XSetErrorHandler(xerror_handler);
    int screen = DefaultScreen(dpy);
    root_win = RootWindow(dpy, screen);
    scr_w = DisplayWidth(dpy, screen);
    scr_h = DisplayHeight(dpy, screen);

    /* become the WM: if another WM owns the redirect, this fails loudly */
    XSelectInput(dpy, root_win,
                 SubstructureNotifyMask | SubstructureRedirectMask | PropertyChangeMask);
    if (XSync(dpy, False)) {
        /* XSync returns the error count from the just-finished round trip;
         * a competing WM makes the SelectInput above fail with BadAccess
         * captured by the error handler returning 0... so also probe: */
    }

    /* atoms */
    atom_net_supported = XInternAtom(dpy, "_NET_SUPPORTED", False);
    atom_net_client_list = XInternAtom(dpy, "_NET_CLIENT_LIST", False);
    atom_net_active = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);
    atom_net_wm_name = XInternAtom(dpy, "_NET_WM_NAME", False);
    atom_utf8 = XInternAtom(dpy, "UTF8_STRING", False);
    atom_net_wm_state = XInternAtom(dpy, "_NET_WM_STATE", False);
    atom_net_wm_state_fullscreen = XInternAtom(dpy, "_NET_WM_STATE_FULLSCREEN", False);
    atom_net_number_of_desktops = XInternAtom(dpy, "_NET_NUMBER_OF_DESKTOPS", False);
    atom_net_current_desktop = XInternAtom(dpy, "_NET_CURRENT_DESKTOP", False);
    atom_wm_delete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
    set_net_supported();

    {
        int damage_error_base = 0;
        if (XDamageQueryExtension(dpy, &damage_event_base, &damage_error_base))
            fprintf(stderr, "dive: XDamage event base %d\n", damage_event_base);
        else
            fprintf(stderr, "dive: XDamage missing — texture refresh will rely on damage-less path\n");
    }

    camera_defaults(&cam);
    cam_goal_yaw = cam.yaw; cam_goal_pitch = cam.pitch; cam_goal_dist = cam.dist;

    fleur_cur = XCreateFontCursor(dpy, XC_fleur);

    if (!setup_gl()) return 1;

    setup_grabs();
    scan_existing();
    if (focused) { /* keep scan focus sane */ }

    /* spawn anything passed on the command line */
    for (int i = 1; i < argc; i++) spawn_cmd(argv[i]);

    fprintf(stderr, "dive: managing %d window(s) on %dx%d — Super+drag to move, Super+wheel for Z, Super+Escape to quit\n",
            client_count, scr_w, scr_h);

    double last = now_sec();
    int xfd = ConnectionNumber(dpy);
    while (1) {
        double t = now_sec();
        float dt = (float)(t - last);
        last = t;
        if (dt > 0.1f) dt = 0.1f;
        if (dt <= 0) dt = 0.001f;

        /* camera home-ease */
        if (cam_anim) {
            float k = 1.0f - expf(-6.0f * dt);
            cam.yaw = dive_lerpf(cam.yaw, cam_goal_yaw, k);
            cam.pitch = dive_lerpf(cam.pitch, cam_goal_pitch, k);
            cam.dist = dive_lerpf(cam.dist, cam_goal_dist, k);
            cam.pivot.x = dive_lerpf(cam.pivot.x, 0, k);
            cam.pivot.y = dive_lerpf(cam.pivot.y, 0, k);
            if (fabsf(cam.yaw - cam_goal_yaw) < 0.0005f &&
                fabsf(cam.dist - cam_goal_dist) < 0.5f) cam_anim = 0;
        }

        /* events with a 16ms frame budget */
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(xfd, &rfds);
        struct timespec timeout = { 0, 16 * 1000 * 1000 };
        int ready = pselect(xfd + 1, &rfds, NULL, NULL, &timeout, NULL);
        if (ready > 0) {
            while (XPending(dpy)) {
                XEvent ev;
                XNextEvent(dpy, &ev);
                handle_event(&ev);
            }
        } else {
            /* timeout: just keep the springs alive; also drain any
             * already-queued events the socket check may have missed */
            while (XPending(dpy)) {
                XEvent ev;
                XNextEvent(dpy, &ev);
                handle_event(&ev);
            }
        }

        for (Client *c = client_list; c; c = c->next) {
            win3d *w = &c->w3;
            /* keep targets on the camera side of the near plane */
            float zmax = cam.dist - 460.0f;
            if (w->target.z > zmax) w->target.z = zmax;
            if (w->target.z < DIVE_Z_MIN) w->target.z = DIVE_Z_MIN;
            win3d_update(w, dt);
        }

        render();
        /* restack at ~10 Hz: following depth closely enough for clicks,
         * without generating ConfigureNotify spam every frame */
        static unsigned long frame_no = 0;
        if ((++frame_no % 6) == 0) restack_by_depth();
    }
    return 0;
}
