/* config.h -- dive tunables. Edit, recompile (make), done. */
#ifndef DIVE_CONFIG_H
#define DIVE_CONFIG_H

/* Super (Mod4) is the dive key, like a modern tiling WM. Alt also works
 * for mouse grabs (see grabalt in main.c) for people whose keyboards
 * give them no Super. (X11 build only; the Wayland build defines
 * DIVE_NO_X11_CONFIG and reads raw key events instead.) */
#ifndef DIVE_NO_X11_CONFIG
#include <X11/Xlib.h>
#define DIVE_MOD      Mod4Mask
#define DIVE_ALT      Mod1Mask
#endif

/* Spawned by Super+Return if set, else $TERMINAL, else xterm. */
#define DIVE_TERMINAL "xterm"

/* Colours (GL floats are set in main.c from these). */
#define DIVE_BG_R 0.027f
#define DIVE_BG_G 0.051f
#define DIVE_BG_B 0.094f
#define DIVE_FOCUS_R 0.34f
#define DIVE_FOCUS_G 0.90f
#define DIVE_FOCUS_B 1.00f

/* 3D feel (spring rates live in src/dive3d.c: win3d_update) */
#define DIVE_WHEEL_Z_STEP  140.0f    /* desktop units per wheel notch */
#define DIVE_Z_MIN        (-950.0f)
#define DIVE_Z_MAX_ABS    1150.0f

#endif
