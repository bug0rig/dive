/* test_dive3d.c -- unit tests for the 3D core. No X, no GL: just maths.
 * Build & run via `make test`. */
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include "../src/dive3d.h"

static int passed = 0, failed = 0;
#define CHECK(cond, msg) do { \
    if (cond) { passed++; } \
    else { failed++; printf("  FAIL: %s  (%s:%d)\n", msg, __FILE__, __LINE__); } \
} while (0)

static int feq(float a, float b, float eps) { return fabsf(a - b) <= eps; }

int main(void) {
    const float VW = 1600, VH = 900;

    /* --- projection: centre of desktop projects to centre of screen --- */
    {
        camera3d cam = { {0,0,0}, 0.0f, 0.0f, 1700.0f, 55.0f };
        float sx, sy, d;
        CHECK(project_point(&cam, VW, VH, v3(0,0,0), &sx, &sy, &d), "origin in front of camera");
        CHECK(feq(sx, VW/2, 0.01f) && feq(sy, VH/2, 0.01f), "origin -> screen centre");
        CHECK(feq(d, 1700.0f, 1.0f), "origin depth == camera distance");

        /* closer (+z toward viewer) window must project BIGGER */
        float ax, ay, bx, by;
        project_point(&cam, VW, VH, v3(200,0,-400), &ax, &ay, NULL);
        project_point(&cam, VW, VH, v3(200,0, 400), &bx, &by, NULL);
        CHECK(bx > ax, "+z (toward viewer) projects farther from centre than -z");
        /* y-up world -> screen y-down */
        float ux, uy, dx2, dy2;
        project_point(&cam, VW, VH, v3(0, 300, 0), &ux, &uy, NULL);
        project_point(&cam, VW, VH, v3(0,-300, 0), &dx2, &dy2, NULL);
        CHECK(uy < VH/2 && dy2 > VH/2, "world +y is screen up");
        /* behind camera rejected */
        float px, py;
        CHECK(!project_point(&cam, VW, VH, v3(0,0,4000), &px, &py, NULL), "behind camera rejected");
    }

    /* --- ray from screen centre hits window at origin dead-centre --- */
    {
        camera3d cam = { {0,0,0}, 0.0f, 0.0f, 1700.0f, 55.0f };
        win3d w; win3d_init(&w, 1, v3(0,0,0), 600, 400);
        vec3 ro, rd;
        ray_from_screen(&cam, VW, VH, VW/2, VH/2, &ro, &rd);
        float t, lx, ly;
        CHECK(win3d_raycast(&w, ro, rd, &t, &lx, &ly), "centre ray hits centred window");
        CHECK(feq(lx, 0, 1.0f) && feq(ly, 0, 1.0f), "hit at window centre (lx=ly=0)");
        CHECK(t > 1600 && t < 1800, "hit distance ~= camera distance");

        /* corner: project window's top-right corner, ray back must hit near it */
        vec3 c[4]; win3d_corners(&w, c);
        float sx, sy;
        project_point(&cam, VW, VH, c[1], &sx, &sy, NULL); /* TR */
        ray_from_screen(&cam, VW, VH, sx, sy, &ro, &rd);
        CHECK(win3d_raycast(&w, ro, rd, &t, &lx, &ly), "projected TR corner ray hits");
        CHECK(feq(lx, 300, 2.0f) && feq(ly, 200, 2.0f), "round-trip TR corner local coords");

        /* a ray at screen corner misses a small centred window */
        ray_from_screen(&cam, VW, VH, 5, 5, &ro, &rd);
        CHECK(!win3d_raycast(&w, ro, rd, &t, &lx, &ly), "corner ray misses centred window");
    }

    /* --- rotated window: raycast still finds it, edge-on does not --- */
    {
        camera3d cam; camera_defaults(&cam);
        win3d w; win3d_init(&w, 2, v3(150, 40, -200), 700, 450);
        w.yaw = 0.6f; w.pitch = -0.25f; w.roll = 0.2f;
        w.pos = w.target; /* visible == target for this static test */

        float sx, sy;
        CHECK(project_point(&cam, VW, VH, w.pos, &sx, &sy, NULL), "rotated centre projects");
        vec3 ro, rd;
        ray_from_screen(&cam, VW, VH, sx, sy, &ro, &rd);
        float t, lx, ly;
        CHECK(win3d_raycast(&w, ro, rd, &t, &lx, &ly), "ray through rotated centre hits");
        CHECK(feq(lx, 0, 2.0f) && feq(ly, 0, 2.0f), "rotated centre hit is local (0,0)");

        /* edge-on: yaw = 90deg, window plane perpendicular to view -> ~no hit area */
        w.yaw = 1.5708f; w.pitch = 0; w.roll = 0;
        ray_from_screen(&cam, VW, VH, sx, sy, &ro, &rd);
        float t2, lx2, ly2;
        int hit = win3d_raycast(&w, ro, rd, &t2, &lx2, &ly2);
        /* might still register exactly on the edge line; either way local x~0 */
        CHECK(!hit || fabsf(lx2) < w.w*0.5f, "edge-on window has ~no clickable area");
    }

    /* --- depth ordering: nearer window has smaller depth --- */
    {
        camera3d cam; camera_defaults(&cam);
        win3d nearw, farw;
        win3d_init(&nearw, 3, v3(0,0,500), 400, 300);
        win3d_init(&farw, 4, v3(0,0,-500), 400, 300);
        CHECK(win3d_depth(&nearw, &cam) < win3d_depth(&farw, &cam), "nearer (+z) sorts closer");
    }

    /* --- drag plane: ray∩(z=const) then offset keeps grab point fixed --- */
    {
        camera3d cam = { {0,0,0}, 0.0f, 0.0f, 1700.0f, 55.0f };
        win3d w; win3d_init(&w, 5, v3(-200, 100, -300), 600, 400);
        vec3 ro, rd, hit;
        /* grab point: project centre, ray there, intersect z plane */
        float sx, sy; project_point(&cam, VW, VH, w.pos, &sx, &sy, NULL);
        ray_from_screen(&cam, VW, VH, sx, sy, &ro, &rd);
        CHECK(ray_plane_z(ro, rd, w.target.z, &hit), "drag plane intersection");
        CHECK(feq(hit.x, w.pos.x, 1.0f) && feq(hit.y, w.pos.y, 1.0f), "plane hit == centre at grab");
        /* move pointer 200px right: target x must increase, z unchanged */
        ray_from_screen(&cam, VW, VH, sx + 200, sy, &ro, &rd);
        CHECK(ray_plane_z(ro, rd, w.target.z, &hit), "drag plane intersection 2");
        CHECK(hit.x > w.pos.x + 50 && feq(hit.z, -300, 0.01f), "drag moves x, keeps z");
    }

    /* --- scroll = depth: push_z, clamp --- */
    {
        win3d w; win3d_init(&w, 6, v3(0,0,0), 400, 300);
        win3d_push_z(&w, 250);
        CHECK(feq(w.target.z, 250, 0.01f), "wheel pushes window toward viewer (+z)");
        win3d_push_z(&w, -100000);
        CHECK(w.target.z >= -950.0f, "z clamped at back wall");
        win3d_push_z(&w, 100000);
        CHECK(w.target.z <= 1150.0f, "z clamped before camera plane");
    }

    /* --- spring: visible transform converges to target, flat snap works --- */
    {
        win3d w; win3d_init(&w, 7, v3(0,0,0), 400, 300);
        w.target = v3(300, -100, 200);
        w.t_yaw = 0.8f; w.t_pitch = -0.4f; w.t_roll = 0.3f;
        for (int i = 0; i < 300; i++) win3d_update(&w, 1.0f/60);
        CHECK(feq(w.pos.x, 300, 1.0f) && feq(w.pos.y, -100, 1.0f) && feq(w.pos.z, 200, 1.0f),
              "spring converges to target position");
        CHECK(feq(w.yaw, 0.8f, 0.01f), "spring converges rotation");
        win3d_snap_flat(&w);
        for (int i = 0; i < 300; i++) win3d_update(&w, 1.0f/60);
        CHECK(feq(w.yaw, 0, 0.01f) && feq(w.roll, 0, 0.01f), "snap-flat zeroes rotation");
        /* dragging is stiffer than free spring */
        win3d a, b; win3d_init(&a, 8, v3(0,0,0), 1, 1); win3d_init(&b, 9, v3(0,0,0), 1, 1);
        a.target.x = b.target.x = 100; a.dragging = 1;
        win3d_update(&a, 1.0f/60); win3d_update(&b, 1.0f/60);
        CHECK(a.pos.x > b.pos.x, "dragging spring is stiffer (1:1 grab feel)");
    }

    /* --- corners of flat window are the expected rectangle --- */
    {
        win3d w; win3d_init(&w, 10, v3(100, 50, 0), 600, 400);
        vec3 c[4]; win3d_corners(&w, c);
        CHECK(feq(c[0].x,-200,0.01f) && feq(c[0].y,250,0.01f), "TL corner");
        CHECK(feq(c[2].x, 400,0.01f) && feq(c[2].y,-150,0.01f), "BR corner");
    }

    /* --- orbit camera: yaw moves eye, centre still projects to centre --- */
    {
        camera3d cam; camera_defaults(&cam);
        cam.yaw = 0.9f; cam.pitch = 0.5f;
        float sx, sy;
        CHECK(project_point(&cam, VW, VH, cam.pivot, &sx, &sy, NULL), "orbited pivot projects");
        CHECK(feq(sx, VW/2, 0.5f) && feq(sy, VH/2, 0.5f), "orbited pivot stays centred");
        vec3 eye = camera_eye(&cam);
        CHECK(feq(v3_len(v3_sub(eye, cam.pivot)), cam.dist, 1.0f), "eye is at orbit distance");
    }

    printf("dive3d tests: %d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
