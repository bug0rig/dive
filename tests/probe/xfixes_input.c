/* Compile probe (not linked): does the installed Xfixes.h offer
 * XFixesSetWindowShapeInput? The Makefile syntax-checks this file;
 * on failure it defines DIVE_XFIXES_NO_SHAPE_INPUT and src/main.c
 * falls back to XFixesSetWindowShapeRegion(..., ShapeInput, ...). */
#include <X11/extensions/Xfixes.h>

int dive_probe_xfixes_input(Display *d, Window w, XserverRegion r)
{
    XFixesSetWindowShapeInput(d, w, r);
    return 0;
}
