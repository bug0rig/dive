/* headless.c -- dive's 3D core with no display server at all.
 *
 * Simulates a small desktop, then performs the exact gestures the real
 * WM offers (drag in X/Y, scroll to push in Z, rotate, snap flat,
 * orbit the camera) and prints where each window lands on screen.
 * Run it anywhere:  make demo
 */
#include <stdio.h>
#include <string.h>
#include "../src/dive3d.h"

static const char *NAMES[4] = { "terminal", "editor", "browser", "photos" };

static void show(const char *step, win3d wins[], int n, const camera3d *cam) {
    printf("\n== %s ==\n", step);
    printf("%-10s %8s %8s %8s | %7s %7s %7s %7s | %6s\n",
           "window", "x", "y", "z", "scrL", "scrT", "scrR", "scrB", "depth");
    for (int i = 0; i < n; i++) {
        float mnx, mny, mxx, mxy;
        int ok = win3d_project(&wins[i], cam, 1600, 900, NULL, &mnx, &mny, &mxx, &mxy);
        printf("%-10s %8.0f %8.0f %8.0f | %7.0f %7.0f %7.0f %7.0f | %6.0f %s\n",
               NAMES[i], wins[i].pos.x, wins[i].pos.y, wins[i].pos.z,
               ok ? mnx : -1, ok ? mny : -1, ok ? mxx : -1, ok ? mxy : -1,
               win3d_depth(&wins[i], cam), ok ? "" : " (behind camera!)");
    }
}

/* Simulate dragging window w by (dx_px, dy_px) screen pixels, exactly
 * like the WM does: ray through the new pointer pos ∩ plane z=w.z,
 * keeping the grab offset. */
static void drag_xy(win3d *w, const camera3d *cam, float from_sx, float from_sy,
                    float to_sx, float to_sy) {
    vec3 ro, rd, p0, p1;
    ray_from_screen(cam, 1600, 900, from_sx, from_sy, &ro, &rd);
    if (!ray_plane_z(ro, rd, w->target.z, &p0)) return;
    vec3 off = v3_sub(w->target, p0);
    ray_from_screen(cam, 1600, 900, to_sx, to_sy, &ro, &rd);
    if (!ray_plane_z(ro, rd, w->target.z, &p1)) return;
    w->target = v3_add(p1, off);
    win3d_clamp_targets(w);
}

static void settle(win3d wins[], int n) {
    for (int i = 0; i < 240; i++)
        for (int j = 0; j < n; j++) win3d_update(&wins[j], 1.0f / 60);
}

int main(void) {
    camera3d cam; camera_defaults(&cam);
    win3d w[4];
    win3d_init(&w[0], 1, v3(-420, 140, 260), 680, 440);   /* terminal, front-left  */
    win3d_init(&w[1], 2, v3(-180,-120,-160), 720, 470);   /* editor, mid           */
    w[1].t_yaw = -0.32f;
    win3d_init(&w[2], 3, v3( 430, 160,-480), 760, 500);   /* browser, back-right   */
    w[2].t_yaw = 0.38f; w[2].t_pitch = -0.10f;
    win3d_init(&w[3], 4, v3( 380,-190,  60), 560, 380);   /* photos, front-right   */
    w[3].t_yaw = 0.18f; w[3].t_roll = -0.07f;
    settle(w, 4);
    show("initial desktop (windows already live at different depths)", w, 4, &cam);

    /* 1. Drag the terminal 260px right / 120px down (X/Y on its z plane) */
    float sx, sy;
    project_point(&cam, 1600, 900, w[0].pos, &sx, &sy, NULL);
    drag_xy(&w[0], &cam, sx, sy, sx + 260, sy + 120);
    settle(w, 4);
    show("dragged terminal in X/Y (z unchanged)", w, 4, &cam);

    /* 2. THE killer feature: scroll while holding -> push browser toward you */
    win3d_push_z(&w[2], 520);
    settle(w, 4);
    show("scrolled browser +520 in Z (same x/y, much bigger on screen)", w, 4, &cam);

    /* 3. Rotate the editor like a physical card */
    w[1].t_yaw = 0.85f; w[1].t_pitch = 0.30f; w[1].t_roll = -0.12f;
    settle(w, 4);
    show("rotated editor (yaw 49deg, pitch 17deg, roll -7deg)", w, 4, &cam);

    /* 4. Picking: ray through the middle of the screen hits which window? */
    {
        vec3 ro, rd; float best_t = 1e30f; int best = -1; float lx, ly;
        ray_from_screen(&cam, 1600, 900, 800, 450, &ro, &rd);
        for (int i = 0; i < 4; i++) {
            float t;
            if (win3d_raycast(&w[i], ro, rd, &t, &lx, &ly) && t < best_t) { best_t = t; best = i; }
        }
        printf("\ncentre-of-screen raycast -> %s", best >= 0 ? NAMES[best] : "(nothing)");
        if (best >= 0) printf(" at local (%.0f, %.0f), %.0f units away", lx, ly, best_t);
        printf("\n(this is how dive grabs the right rotated/buried window)\n");
    }

    /* 5. Orbit the camera 35 degrees: parallax proves real depth */
    cam.yaw += 0.61f;
    show("camera orbited +35deg (note the parallax between depths)", w, 4, &cam);

    /* 6. Snap everything flat */
    for (int i = 0; i < 4; i++) win3d_snap_flat(&w[i]);
    settle(w, 4);
    show("snap-flat: every window faces the camera again", w, 4, &cam);

    printf("\nTry it for real:  make web     (browser twin, playable now)\n");
    printf("                 make         (native X11/GLX window manager)\n");
    return 0;
}
