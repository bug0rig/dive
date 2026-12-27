/* Compile probe (not linked): does the installed Xcomposite.h offer
 * the modern 5-argument XCompositeNameWindowPixmap?
 * The Makefile syntax-checks this file; on failure it defines
 * DIVE_COMPOSITE_OLD_API and src/main.c uses the 2-argument form. */
#include <X11/extensions/Xcomposite.h>

int dive_probe_composite5(Display *d, Window w)
{
    return (int)XCompositeNameWindowPixmap(d, w, (Pixmap)0, 1, 1);
}
