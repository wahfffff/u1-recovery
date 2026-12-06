/* Framebuffer drawing for the U1 recovery UI.
 *
 * The panel is 480x800 at 32bpp with a triple-buffered virtual area
 * (yres_virtual = 2400).  Everything is drawn into a heap back buffer and
 * blitted once per frame, so a partial redraw can never show a torn menu.
 */
#ifndef BLRE_FB_H
#define BLRE_FB_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int fd;
    int w, h;             /* visible resolution */
    int stride;           /* bytes per line */
    int bpp;
    int yoffset_max;
    int pages;            /* yres_virtual / yres; see fb_present */
    int cur_page;         /* page the scanout was last pointed at */
    uint8_t *map;         /* mmap of the whole virtual area */
    size_t map_len;
    uint32_t *back;       /* w*h, 0x00RRGGBB; fb_pack turns it into device order */

    /* Channel layout the driver reported.  Colours in this program are written
     * as 0x00RRGGBB everywhere because that is the only order a human can read
     * in a header; the conversion to whatever the panel actually wants happens
     * in one place (fb_pack) instead of at every call site. */
    unsigned rshift, gshift, bshift, ashift;
    unsigned rbits, gbits, bbits, abits;
    int layout_known;     /* 0 when the driver reported an empty bitfield */
} fb_t;

typedef void (*fb_logfn)(const char *msg);

int fb_open(fb_t *fb, const char *path);
void fb_close(fb_t *fb);

/* Where the framebuffer module's diagnostics go.  It has to report whether the
 * driver lets the scanout be steered, and that answer is only useful if it ends
 * up in the same log as the rest of the boot. */
void fb_set_log(fb_logfn fn);

/* Put the current back buffer on the panel. */
void fb_present(fb_t *fb);

/* Kept for call sites that think in bands: the arguments are accepted for
 * readability only.  With page rotation every update carries the whole frame,
 * because the page coming back around would otherwise still hold the rows that
 * a band-only update skipped. */
void fb_present_rect(fb_t *fb, int y, int h);

/* Fill the whole back buffer.  Every screen starts with this: the back buffer
 * keeps whatever the last screen left in it, and with page rotation there is no
 * "current page" to be implicitly cleared, so a screen that only paints its own
 * rectangles shows the previous screen in the gaps. */
void fb_clear(fb_t *fb, uint32_t color);

/* drawing (clipped) */
void fb_fill(fb_t *fb, int x, int y, int w, int h, uint32_t color);
void fb_rect(fb_t *fb, int x, int y, int w, int h, uint32_t color, int thickness);
void fb_text(fb_t *fb, int x, int y, const char *s, uint32_t color);
void fb_text_bg(fb_t *fb, int x, int y, const char *s, uint32_t fg, uint32_t bg);
int fb_text_w(const char *s);
void fb_text_center(fb_t *fb, int y, const char *s, uint32_t color);

#endif
