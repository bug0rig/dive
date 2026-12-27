/* dive3d.c -- see dive3d.h. Pure C99 + libm, no X11/GL anywhere in here,
 * so the whole 3D model can be unit-tested headless (tests/) and driven
 * from the headless demo (demo/headless.c) on any machine. */
#include "dive3d.h"

#define DIVE_PI 3.14159265358979323846f

float dive_clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}
float dive_lerpf(float a, float b, float t) { return a + (b - a) * t; }
float dive_wrap_angle(float a) {
    while (a > DIVE_PI) a -= 2.0f * DIVE_PI;
    while (a < -DIVE_PI) a += 2.0f * DIVE_PI;
    return a;
}

/* ---- mat4 ------------------------------------------------------------ */
mat4 mat4_identity(void) {
    mat4 r;
    for (int i = 0; i < 16; i++) r.m[i] = 0.0f;
    r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.0f;
    return r;
}

mat4 mat4_mul(mat4 a, mat4 b) {
    mat4 r;
    for (int col = 0; col < 4; col++) {
        for (int row = 0; row < 4; row++) {
            float s = 0.0f;
            for (int k = 0; k < 4; k++) s += a.m[k * 4 + row] * b.m[col * 4 + k];
            r.m[col * 4 + row] = s;
        }
    }
    return r;
}

mat4 mat4_perspective(float fovy_rad, float aspect, float nearz, float farz) {
    mat4 r;
    for (int i = 0; i < 16; i++) r.m[i] = 0.0f;
    float f = 1.0f / tanf(fovy_rad * 0.5f);
    r.m[0] = f / aspect;
    r.m[5] = f;
    r.m[10] = (farz + nearz) / (nearz - farz);
    r.m[11] = -1.0f;
    r.m[14] = (2.0f * farz * nearz) / (nearz - farz);
    return r;
}

mat4 mat4_lookat(vec3 eye, vec3 center, vec3 up) {
    vec3 fwd = v3_norm(v3_sub(center, eye));
    vec3 right = v3_norm(v3_cross(fwd, up));
    vec3 true_up = v3_cross(right, fwd);
    mat4 r = mat4_identity();
    /* rows of the rotation part are right / true_up / -fwd (column-major storage) */
    r.m[0] = right.x;   r.m[4] = right.y;   r.m[8]  = right.z;
    r.m[1] = true_up.x; r.m[5] = true_up.y; r.m[9]  = true_up.z;
    r.m[2] = -fwd.x;    r.m[6] = -fwd.y;    r.m[10] = -fwd.z;
    r.m[12] = -v3_dot(right, eye);
    r.m[13] = -v3_dot(true_up, eye);
    r.m[14] =  v3_dot(fwd, eye);
    return r;
}

mat4 mat4_translate(vec3 t) {
    mat4 r = mat4_identity();
    r.m[12] = t.x; r.m[13] = t.y; r.m[14] = t.z;
    return r;
}

mat4 mat4_scale(float x, float y, float z) {
    mat4 r = mat4_identity();
    r.m[0] = x; r.m[5] = y; r.m[10] = z;
    return r;
}

static mat4 rot_axis(int axis, float rad) {
    float c = cosf(rad), s = sinf(rad);
    mat4 r = mat4_identity();
    if (axis == 0) { /* X */
        r.m[5] = c; r.m[6] = s; r.m[9] = -s; r.m[10] = c;
    } else if (axis == 1) { /* Y */
        r.m[0] = c; r.m[2] = -s; r.m[8] = s; r.m[10] = c;
    } else { /* Z */
        r.m[0] = c; r.m[1] = s; r.m[4] = -s; r.m[5] = c;
    }
    return r;
}
mat4 mat4_rotate_x(float rad) { return rot_axis(0, rad); }
mat4 mat4_rotate_y(float rad) { return rot_axis(1, rad); }
mat4 mat4_rotate_z(float rad) { return rot_axis(2, rad); }

vec3 mat4_transform_point(mat4 m, vec3 p) {
    float x = m.m[0] * p.x + m.m[4] * p.y + m.m[8]  * p.z + m.m[12];
    float y = m.m[1] * p.x + m.m[5] * p.y + m.m[9]  * p.z + m.m[13];
    float z = m.m[2] * p.x + m.m[6] * p.y + m.m[10] * p.z + m.m[14];
    float w = m.m[3] * p.x + m.m[7] * p.y + m.m[11] * p.z + m.m[15];
    if (fabsf(w) > 1e-12f) { x /= w; y /= w; z /= w; }
    return v3(x, y, z);
}

vec3 mat4_transform_dir(mat4 m, vec3 d) {
    float x = m.m[0] * d.x + m.m[4] * d.y + m.m[8]  * d.z;
    float y = m.m[1] * d.x + m.m[5] * d.y + m.m[9]  * d.z;
    float z = m.m[2] * d.x + m.m[6] * d.y + m.m[10] * d.z;
    return v3(x, y, z);
}

/* ---- camera ---------------------------------------------------------- */
void camera_defaults(camera3d *c) {
    c->pivot = v3(0, 0, 0);
    c->yaw = -0.14f;      /* a touch of orbit so depth reads instantly */
    c->pitch = 0.10f;
    c->dist = 1700.0f;
    c->fov_deg = 55.0f;
}

vec3 camera_eye(const camera3d *c) {
    float cp = cosf(c->pitch);
    vec3 dir = v3(sinf(c->yaw) * cp, sinf(c->pitch), cosf(c->yaw) * cp);
    return v3_add(c->pivot, v3_scale(dir, c->dist));
}

void camera_basis(const camera3d *c, vec3 *right, vec3 *up, vec3 *forward) {
    vec3 eye = camera_eye(c);
    vec3 fwd = v3_norm(v3_sub(c->pivot, eye));
    vec3 world_up = v3(0, 1, 0);
    vec3 r = v3_cross(fwd, world_up);
    if (v3_len(r) < 1e-6f) r = v3(1, 0, 0); /* looking straight down/up: clamp upstream */
    *right = v3_norm(r);
    *up = v3_cross(*right, fwd);
    *forward = fwd;
}

mat4 camera_view(const camera3d *c) {
    return mat4_lookat(camera_eye(c), c->pivot, v3(0, 1, 0));
}

mat4 camera_proj(const camera3d *c, float vw, float vh) {
    float aspect = vh > 0 ? vw / vh : 1.0f;
    return mat4_perspective(c->fov_deg * (DIVE_PI / 180.0f), aspect, 10.0f, 12000.0f);
}

int project_point(const camera3d *cam, float vw, float vh, vec3 p,
                  float *sx, float *sy, float *depth) {
    vec3 right, up, fwd;
    camera_basis(cam, &right, &up, &fwd);
    vec3 eye = camera_eye(cam);
    vec3 rel = v3_sub(p, eye);
    float vx = v3_dot(rel, right);
    float vy = v3_dot(rel, up);
    float vz = -v3_dot(rel, fwd); /* view space: camera looks down -Z */
    if (vz > -1.0f) return 0;     /* behind (or on) the camera plane */
    mat4 pm = camera_proj(cam, vw, vh);
    float aspect = vh > 0 ? vw / vh : 1.0f;
    (void)aspect;
    float f = pm.m[5];
    float ndc_x = (f / (vw / vh)) * vx / -vz;
    float ndc_y = f * vy / -vz;
    if (sx) *sx = (ndc_x * 0.5f + 0.5f) * vw;
    if (sy) *sy = (0.5f - ndc_y * 0.5f) * vh; /* NDC y up -> screen y down */
    if (depth) *depth = -vz;
    return 1;
}

void ray_from_screen(const camera3d *cam, float vw, float vh, float sx, float sy,
                     vec3 *origin, vec3 *dir) {
    vec3 right, up, fwd;
    camera_basis(cam, &right, &up, &fwd);
    float aspect = vh > 0 ? vw / vh : 1.0f;
    float tan_half = tanf(cam->fov_deg * (DIVE_PI / 180.0f) * 0.5f);
    float ndc_x = (sx / vw) * 2.0f - 1.0f;
    float ndc_y = 1.0f - (sy / vh) * 2.0f;
    vec3 d = v3_add(fwd,
             v3_add(v3_scale(right, ndc_x * tan_half * aspect),
                    v3_scale(up,    ndc_y * tan_half)));
    *origin = camera_eye(cam);
    *dir = v3_norm(d);
}

/* ---- windows --------------------------------------------------------- */
void win3d_init(win3d *w, int id, vec3 pos, float width, float height) {
    w->id = id;
    w->pos = pos; w->target = pos; w->vel = v3(0, 0, 0);
    w->w = width; w->h = height;
    w->yaw = w->pitch = w->roll = 0.0f;
    w->t_yaw = w->t_pitch = w->t_roll = 0.0f;
    w->opacity = w->t_opacity = 1.0f;
    w->dragging = 0; w->focused = 0;
}

mat4 win3d_model(const win3d *w) {
    mat4 m = mat4_translate(w->pos);
    m = mat4_mul(m, mat4_rotate_z(w->roll));
    m = mat4_mul(m, mat4_rotate_y(w->yaw));
    m = mat4_mul(m, mat4_rotate_x(w->pitch));
    m = mat4_mul(m, mat4_scale(w->w, w->h, 1.0f));
    return m;
}

/* Unit-quad corners in local space, y-up: TL, TR, BR, BL */
static const vec3 UNIT_CORNERS[4] = {
    { -0.5f,  0.5f, 0 }, { 0.5f,  0.5f, 0 }, { 0.5f, -0.5f, 0 }, { -0.5f, -0.5f, 0 }
};

vec3 win3d_corner(const win3d *w, int i) {
    vec3 all[4];
    win3d_corners(w, all);
    return all[i & 3];
}

void win3d_corners(const win3d *w, vec3 out[4]) {
    mat4 m = mat4_mul(mat4_translate(w->pos),
               mat4_mul(mat4_rotate_z(w->roll),
               mat4_mul(mat4_rotate_y(w->yaw),
               mat4_mul(mat4_rotate_x(w->pitch), mat4_scale(w->w, w->h, 1.0f)))));
    for (int i = 0; i < 4; i++) out[i] = mat4_transform_point(m, UNIT_CORNERS[i]);
}

int win3d_raycast(const win3d *w, vec3 ro, vec3 rd, float *t, float *lx, float *ly) {
    /* Rotation R = Rz*Ry*Rx. Its transpose is Rx^T*Ry^T*Rz^T, applied to
     * (ro-pos) and rd to get the ray in window-local space. */
    vec3 lo = v3_sub(ro, w->pos);
    vec3 ld = rd;
    /* inverse-rotate by roll, then yaw, then pitch (transposes) */
    lo = mat4_transform_dir(mat4_rotate_z(-w->roll), lo);
    ld = mat4_transform_dir(mat4_rotate_z(-w->roll), ld);
    lo = mat4_transform_dir(mat4_rotate_y(-w->yaw), lo);
    ld = mat4_transform_dir(mat4_rotate_y(-w->yaw), ld);
    lo = mat4_transform_dir(mat4_rotate_x(-w->pitch), lo);
    ld = mat4_transform_dir(mat4_rotate_x(-w->pitch), ld);
    if (fabsf(ld.z) < 1e-9f) return 0;          /* ray parallel to window plane */
    float tt = -lo.z / ld.z;
    if (tt <= 0.0f) return 0;                    /* window behind the ray origin */
    float hx = lo.x + ld.x * tt;
    float hy = lo.y + ld.y * tt;
    /* 2-unit tolerance: exact-corner hits (and fat-finger grabs) count */
    if (fabsf(hx) > w->w * 0.5f + 2.0f || fabsf(hy) > w->h * 0.5f + 2.0f) return 0;
    if (t) *t = tt;
    if (lx) *lx = hx;
    if (ly) *ly = hy;
    return 1;
}

int ray_plane_z(vec3 ro, vec3 rd, float zc, vec3 *out) {
    if (fabsf(rd.z) < 1e-9f) return 0;
    float t = (zc - ro.z) / rd.z;
    if (t < 0.0f) return 0;
    *out = v3_add(ro, v3_scale(rd, t));
    return 1;
}

int win3d_project(const win3d *w, const camera3d *cam, float vw, float vh,
                  float corners_xy[4][2], float *minx, float *miny,
                  float *maxx, float *maxy) {
    vec3 c[4];
    win3d_corners(w, c);
    float lo_x = 1e30f, lo_y = 1e30f, hi_x = -1e30f, hi_y = -1e30f;
    for (int i = 0; i < 4; i++) {
        float sx, sy;
        if (!project_point(cam, vw, vh, c[i], &sx, &sy, NULL)) return 0;
        if (corners_xy) { corners_xy[i][0] = sx; corners_xy[i][1] = sy; }
        if (sx < lo_x) lo_x = sx;
        if (sy < lo_y) lo_y = sy;
        if (sx > hi_x) hi_x = sx;
        if (sy > hi_y) hi_y = sy;
    }
    if (minx) *minx = lo_x;
    if (miny) *miny = lo_y;
    if (maxx) *maxx = hi_x;
    if (maxy) *maxy = hi_y;
    return 1;
}

float win3d_depth(const win3d *w, const camera3d *cam) {
    vec3 right, up, fwd;
    camera_basis(cam, &right, &up, &fwd);
    return v3_dot(v3_sub(w->pos, camera_eye(cam)), fwd);
}

void win3d_update(win3d *w, float dt) {
    if (dt <= 0.0f) return;
    if (dt > 0.1f) dt = 0.1f;
    float rate = w->dragging ? 22.0f : 7.5f;      /* stiff while held, glidy after */
    float k = 1.0f - expf(-rate * dt);

    /* Release glide: leftover velocity pushes the target, decaying fast. */
    if (!w->dragging) {
        float decay = expf(-3.2f * dt);
        w->target = v3_add(w->target, v3_scale(w->vel, dt));
        w->vel = v3_scale(w->vel, decay);
        if (v3_len(w->vel) < 1.0f) w->vel = v3(0, 0, 0);
    }

    vec3 prev = w->pos;
    w->pos.x = dive_lerpf(w->pos.x, w->target.x, k);
    w->pos.y = dive_lerpf(w->pos.y, w->target.y, k);
    w->pos.z = dive_lerpf(w->pos.z, w->target.z, k);

    /* Track velocity only while dragging, so a fling carries over on
     * release -- but the free spring chasing its own target must not
     * invent velocity and drift the target away forever. */
    if (w->dragging && dt > 0.0f) {
        vec3 inst = v3_scale(v3_sub(w->pos, prev), 1.0f / dt);
        w->vel.x = dive_lerpf(w->vel.x, inst.x, 0.5f);
        w->vel.y = dive_lerpf(w->vel.y, inst.y, 0.5f);
        w->vel.z = dive_lerpf(w->vel.z, inst.z, 0.5f);
    }

    /* Shortest-path angle springs (no long-way spins on reset). */
    w->yaw   += dive_wrap_angle(w->t_yaw   - w->yaw)   * k;
    w->pitch += dive_wrap_angle(w->t_pitch - w->pitch) * k;
    w->roll  += dive_wrap_angle(w->t_roll  - w->roll)  * k;
    w->opacity += (w->t_opacity - w->opacity) * k;
}

void win3d_clamp_targets(win3d *w) {
    w->target.x = dive_clampf(w->target.x, -1700.0f, 1700.0f);
    w->target.y = dive_clampf(w->target.y, -950.0f, 950.0f);
    w->target.z = dive_clampf(w->target.z, -950.0f, 1150.0f);
    w->t_yaw   = dive_clampf(w->t_yaw,   -1.35f, 1.35f);
    w->t_pitch = dive_clampf(w->t_pitch, -1.35f, 1.35f);
    w->t_roll  = dive_wrap_angle(w->t_roll);
}

void win3d_snap_flat(win3d *w) { w->t_yaw = w->t_pitch = w->t_roll = 0.0f; }

void win3d_push_z(win3d *w, float dz) {
    w->target.z += dz;
    win3d_clamp_targets(w);
}
