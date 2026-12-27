/*
 * dive3d.h -- the 3D core of the dive window manager.
 *
 * Pure C99, depends only on libm. This is the code that makes dive a
 * *3D* window manager instead of a 2D one with a screensaver attached:
 *
 *   - Every window is a textured quad floating in a real 3D "desktop
 *     space" (X right, Y up, Z toward the viewer) with its own position
 *     and rotation (yaw / pitch / roll).
 *   - A perspective camera orbits the desktop; `project` maps a point
 *     in desktop space to screen pixels exactly the way OpenGL does.
 *   - Picking is a ray cast: a pointer position becomes a ray through
 *     the camera, and we intersect it with each (possibly rotated)
 *     window plane. That is what lets you grab a window that is
 *     tilted, twenty degrees off, or buried a metre behind another one.
 *   - Dragging in the X/Y plane is a ray/plane intersection against
 *     the plane z = window.z. Scrolling while you drag pushes the
 *     window along Z. Same maths everywhere: native build, tests,
 *     headless demo and the browser twin (web/app.js mirrors this API).
 *
 * Coordinate conventions
 *   Desktop space is right-handed: X right, Y up, Z out of the screen
 *   toward the viewer. Units are "pixels at z=0". The camera looks
 *   toward -Z by default. Screen pixels have Y *down*, so conversion
 *   happens in ray_from_screen() / project_point().
 *
 * Matrix convention: column-major, OpenGL style (m[col*4+row]).
 */
#ifndef DIVE3D_H
#define DIVE3D_H

#include <math.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct { float x, y, z; } vec3;
typedef struct { float m[16]; } mat4; /* column-major */

/* A window living in desktop space. `target`/`t_*` are where the
 * window wants to be; the visible fields spring toward them every
 * frame (see win3d_update), which is what gives dive its glide. */
typedef struct {
    int   id;
    vec3  pos;                 /* centre, desktop units */
    vec3  target;              /* spring goal for pos */
    vec3  vel;                 /* glide velocity (units/sec), used on release */
    float w, h;                /* size at z facing camera */
    float yaw, pitch, roll;    /* radians, visible */
    float t_yaw, t_pitch, t_roll; /* radians, spring goals */
    float opacity, t_opacity;
    int   dragging;            /* stiff spring while held */
    int   focused;
} win3d;

/* Orbiting perspective camera around `pivot`. */
typedef struct {
    vec3  pivot;
    float yaw, pitch;          /* orbit angles, radians */
    float dist;                /* distance from pivot */
    float fov_deg;             /* vertical field of view */
} camera3d;

/* ---- vec3 ------------------------------------------------------------ */
static inline vec3 v3(float x, float y, float z) { vec3 v = { x, y, z }; return v; }
static inline vec3 v3_add(vec3 a, vec3 b) { return v3(a.x + b.x, a.y + b.y, a.z + b.z); }
static inline vec3 v3_sub(vec3 a, vec3 b) { return v3(a.x - b.x, a.y - b.y, a.z - b.z); }
static inline vec3 v3_scale(vec3 a, float s) { return v3(a.x * s, a.y * s, a.z * s); }
static inline float v3_dot(vec3 a, vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline vec3 v3_cross(vec3 a, vec3 b) {
    return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}
static inline float v3_len(vec3 a) { return sqrtf(v3_dot(a, a)); }
static inline vec3 v3_norm(vec3 a) {
    float l = v3_len(a);
    return l > 1e-12f ? v3_scale(a, 1.0f / l) : v3(0, 0, 1);
}

/* ---- mat4 ------------------------------------------------------------ */
mat4 mat4_identity(void);
mat4 mat4_mul(mat4 a, mat4 b);                       /* a * b (b applied first) */
mat4 mat4_perspective(float fovy_rad, float aspect, float nearz, float farz);
mat4 mat4_lookat(vec3 eye, vec3 center, vec3 up);
mat4 mat4_translate(vec3 t);
mat4 mat4_rotate_x(float rad);
mat4 mat4_rotate_y(float rad);
mat4 mat4_rotate_z(float rad);
mat4 mat4_scale(float x, float y, float z);
vec3 mat4_transform_point(mat4 m, vec3 p);           /* w-divide included */
vec3 mat4_transform_dir(mat4 m, vec3 d);             /* no translation/w */

/* ---- camera ---------------------------------------------------------- */
void camera_defaults(camera3d *c);
vec3 camera_eye(const camera3d *c);
void camera_basis(const camera3d *c, vec3 *right, vec3 *up, vec3 *forward);
mat4 camera_view(const camera3d *c);
mat4 camera_proj(const camera3d *c, float vw, float vh);

/* Project a desktop-space point to screen pixels (y down).
 * Returns 0 if the point is behind the camera. `depth` (optional)
 * receives the view-space distance (larger = farther away). */
int project_point(const camera3d *cam, float vw, float vh, vec3 p,
                  float *sx, float *sy, float *depth);

/* Pointer (screen px, y down) -> world ray. */
void ray_from_screen(const camera3d *cam, float vw, float vh, float sx, float sy,
                     vec3 *origin, vec3 *dir);

/* ---- windows --------------------------------------------------------- */
void win3d_init(win3d *w, int id, vec3 pos, float width, float height);
mat4 win3d_model(const win3d *w);                    /* T * Rz * Ry * Rx * S */
void win3d_corners(const win3d *w, vec3 out[4]);     /* TL, TR, BR, BL (y-up: TL first) */
vec3 win3d_corner(const win3d *w, int i);

/* Ray vs (rotated) window plane. On hit returns 1 and fills *t (distance
 * along ray), *lx and *ly in desktop units relative to window centre. */
int win3d_raycast(const win3d *w, vec3 ro, vec3 rd, float *t, float *lx, float *ly);

/* Intersect a ray with the horizontal plane z == zc. Returns 0 if parallel. */
int ray_plane_z(vec3 ro, vec3 rd, float zc, vec3 *out);

/* All four projected corners + AABB. Returns 0 if any corner is behind. */
int win3d_project(const win3d *w, const camera3d *cam, float vw, float vh,
                  float corners_xy[4][2], float *minx, float *miny,
                  float *maxx, float *maxy);

/* Distance from camera along view forward (for sorting / focus order). */
float win3d_depth(const win3d *w, const camera3d *cam);

/* Spring the visible transform toward the target. Call every frame.
 * While dragging the spring is stiff (1:1 feel); after release any
 * `vel` keeps gliding with exponential decay, then the spring settles. */
void win3d_update(win3d *w, float dt);

/* Keep targets inside a sane desktop volume. */
void win3d_clamp_targets(win3d *w);
void win3d_snap_flat(win3d *w);       /* rotation -> 0 */
void win3d_push_z(win3d *w, float dz); /* scroll-wheel depth nudge */

/* Angle helper: wrap to [-pi, pi]. */
float dive_wrap_angle(float a);
float dive_clampf(float v, float lo, float hi);
float dive_lerpf(float a, float b, float t);

#ifdef __cplusplus
}
#endif
#endif /* DIVE3D_H */
