#ifndef BLRE_KBD_H
#define BLRE_KBD_H

#include "fb.h"

/* An on-screen keyboard, because this ramdisk has no input method and the
 * recovery is driven by a finger.  Four rows, two pages, and the only
 * modifier that matters for a shell: shift. */

#define K_BS    (-11)
#define K_ENTER (-12)
#define K_SHIFT (-13)
#define K_PAGE  (-14)
#define K_H     (4 * 44 + 3 * 4)

void kbd_draw(fb_t *fb, int y0, int shift, int page);
/* Returns an ASCII byte, or one of the K_* codes, or K_NONE when the tap hit
 * the gap between keys. */
int  kbd_tap(int x, int y, int y0, int shift, int page);
int  kbd_height(void);

#endif
