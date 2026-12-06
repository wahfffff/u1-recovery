#include "fb.h"
#include "font8x16.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

int fb_open(fb_t *fb, const char *path)
{
    memset(fb, 0, sizeof(*fb));
    fb->fd = -1;

    int fd = open(path, O_RDWR);
    if (fd < 0)
        return -errno;

    struct fb_var_screeninfo vi;
    struct fb_fix_screeninfo fi;
    if (ioctl(fd, FBIOGET_VSCREENINFO, &vi) != 0 ||
        ioctl(fd, FBIOGET_FSCREENINFO, &fi) != 0) {
        int e = errno;
        close(fd);
        return -e;
    }

    fb->w = vi.xres;
    fb->h = vi.yres;
    fb->bpp = vi.bits_per_pixel;
    fb->stride = fi.line_length;
    fb->yoffset_max = vi.yres_virtual > vi.yres ? vi.yres_virtual - vi.yres : 0;
    fb->pages = vi.yres_virtual > vi.yres ? vi.yres_virtual / vi.yres : 1;
    if (fb->pages < 1)
        fb->pages = 1;
    fb->map_len = (size_t)fi.line_length * vi.yres_virtual;

    /* The panel does not necessarily store 0x00RRGGBB.  MTK's fb reports the
     * layout it wants in these bitfields, and a driver that forgets to fill them
     * reports length 0 for every channel -- so "all three lengths are non-zero"
     * is the test for whether the answer is usable at all. */
    fb->rshift = vi.red.offset;
    fb->rbits = vi.red.length;
    fb->gshift = vi.green.offset;
    fb->gbits = vi.green.length;
    fb->bshift = vi.blue.offset;
    fb->bbits = vi.blue.length;
    fb->ashift = vi.transp.offset;
    fb->abits = vi.transp.length;
    fb->layout_known = (vi.red.length && vi.green.length && vi.blue.length) ? 1 : 0;

    void *m = mmap(NULL, fb->map_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
        int e = errno;
        close(fd);
        return -e;
    }

    fb->fd = fd;
    fb->map = m;
    fb->back = calloc((size_t)fb->w * fb->h, sizeof(uint32_t));
    if (!fb->back) {
        munmap(m, fb->map_len);
        close(fd);
        return -ENOMEM;
    }

    /* Blanking is not our job, but a disabled panel would swallow every frame.
     * Both calls are best effort: an fb driver that does not implement them is
     * not a reason to refuse to draw. */
    ioctl(fd, FBIOBLANK, 0);
    {
        struct fb_var_screeninfo pan = vi;
        pan.yoffset = 0;
        pan.activate = FB_ACTIVATE_NOW;
        ioctl(fd, FBIOPAN_DISPLAY, &pan);
    }
    return 0;
}

void fb_close(fb_t *fb)
{
    free(fb->back);
    fb->back = NULL;
    if (fb->map && fb->map != MAP_FAILED)
        munmap(fb->map, fb->map_len);
    if (fb->fd >= 0)
        close(fb->fd);
    fb->fd = -1;
}

/* Draw into the page that is not on screen, then ask the driver to scan it.
 *
 * The panel is triple buffered (yres_virtual 2400 for 800 visible lines).  The
 * first version copied every frame into all three pages, on the theory that
 * whichever page the driver scanned would then hold the right picture.  The
 * picture was right and the panel still tore, because two of those copies were
 * landing on the page the controller was reading at that moment.
 *
 * Paging costs one ioctl and no extra copies.  It is only trusted once the
 * driver reports the offset back: an fb that returns 0 from FBIOPAN_DISPLAY and
 * ignores it would otherwise leave the panel frozen on the first frame, which is
 * a worse failure than the tearing this is fixing.
 */
static fb_logfn logger;
static int cur_page;          /* page believed to be on screen */
static int pan_works = -1;    /* -1 untried, 1 confirmed, 0 refused */

void fb_set_log(fb_logfn fn)
{
    logger = fn;
}

static void note(const char *fmt, ...)
{
    if (!logger)
        return;
    char b[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    logger(b);
}

static void blit_band(fb_t *fb, uint8_t *page, int y, int h)
{
    size_t pitch = (size_t)fb->w * 4;
    const uint8_t *src = (const uint8_t *)fb->back + (size_t)y * pitch;
    uint8_t *dst = page + (size_t)y * (size_t)fb->stride;
    for (int j = 0; j < h; j++)
        memcpy(dst + (size_t)j * (size_t)fb->stride,
               src + (size_t)j * pitch, pitch);
}

/* 1 = the scanout really moved, 0 = it accepted the ioctl without moving,
 * -1 = the ioctl failed (errno is handed back). */
static int pan_to(fb_t *fb, int page, int *err)
{
    struct fb_var_screeninfo v;
    if (ioctl(fb->fd, FBIOGET_VSCREENINFO, &v) != 0) {
        *err = errno;
        return -1;
    }
    uint32_t want = (uint32_t)page * (uint32_t)fb->h;
    v.yoffset = want;
    v.activate = FB_ACTIVATE_NOW;
    if (ioctl(fb->fd, FBIOPAN_DISPLAY, &v) != 0) {
        *err = errno;
        return -1;
    }
    if (ioctl(fb->fd, FBIOGET_VSCREENINFO, &v) != 0)
        return 1;
    return v.yoffset == want ? 1 : 0;
}

void fb_present_rect(fb_t *fb, int y, int h)
{
    (void)y;
    (void)h;
    if (!fb->map || !fb->back)
        return;

    size_t page_len = (size_t)fb->h * (size_t)fb->stride;

    if (fb->pages <= 1) {
        blit_band(fb, fb->map, 0, fb->h);
        __sync_synchronize();
        fb->cur_page = 0;
        return;
    }

    if (pan_works != 0) {
        int next = (cur_page + 1) % fb->pages;
        int err = 0;
        blit_band(fb, fb->map + page_len * (size_t)next, 0, fb->h);
        __sync_synchronize();
        int r = pan_to(fb, next, &err);
        if (r > 0) {
            if (pan_works < 0)
                note("pan: page %d at yoffset %d, %d pages, double buffered",
                     next, next * fb->h, fb->pages);
            pan_works = 1;
            cur_page = next;
            fb->cur_page = next;
            return;
        }
        if (pan_works < 0) {
            note("pan: unusable (%s); writing all %d pages, expect tearing",
                 r < 0 ? strerror(err) : "yoffset did not move", fb->pages);
            pan_works = 0;
        }
    }

    for (int p = 0; p < fb->pages; p++)
        blit_band(fb, fb->map + page_len * (size_t)p, 0, fb->h);
    __sync_synchronize();
    /* Every page now carries the frame, so whichever one is scanned shows it;
     * record 0 as the best guess for later readbacks. */
    fb->cur_page = 0;
}

void fb_present(fb_t *fb)
{
    fb_present_rect(fb, 0, fb->h);
}

/* Scale one 8-bit channel to a field of `bits` bits (top-aligned, the way fb
 * defines its fields: red.length 5 means the high 5 bits of the 8-bit value). */
static uint32_t scale8(unsigned v, unsigned bits)
{
    if (bits == 0)
        return 0;
    if (bits >= 8)
        return (uint32_t)v << (bits - 8);
    return (uint32_t)(v >> (8 - bits));
}

/* 0x00RRGGBB -> the word this framebuffer stores.
 *
 * A driver that reports no bitfield is treated as ARGB8888 with an opaque alpha,
 * which is what every Android fb without a custom format uses.  The alpha byte
 * matters: several MTK panels composite the fb with the bootloader's logo on the
 * first frames, and an alpha of 0 lets that backing show through, which looks
 * like the whole UI has the wrong colours. */
static uint32_t pack(const fb_t *fb, uint32_t rgb)
{
    if (!fb->layout_known)
        return rgb | 0xFF000000u;

    uint32_t out = scale8((rgb >> 16) & 0xFF, fb->rbits) << fb->rshift;
    out |= scale8((rgb >> 8) & 0xFF, fb->gbits) << fb->gshift;
    out |= scale8(rgb & 0xFF, fb->bbits) << fb->bshift;
    if (fb->abits == 8)
        out |= 0xFFu << fb->ashift;
    return out;
}

void fb_clear(fb_t *fb, uint32_t color)
{
    uint32_t v = pack(fb, color);
    size_t n = (size_t)fb->w * (size_t)fb->h;
    for (size_t i = 0; i < n; i++)
        fb->back[i] = v;
}

void fb_fill(fb_t *fb, int x, int y, int w, int h, uint32_t color)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > fb->w) w = fb->w - x;
    if (y + h > fb->h) h = fb->h - y;
    if (w <= 0 || h <= 0)
        return;
    uint32_t v = pack(fb, color);
    for (int j = 0; j < h; j++) {
        uint32_t *row = fb->back + (size_t)(y + j) * fb->w + x;
        for (int i = 0; i < w; i++)
            row[i] = v;
    }
}

void fb_rect(fb_t *fb, int x, int y, int w, int h, uint32_t color, int t)
{
    fb_fill(fb, x, y, w, t, color);
    fb_fill(fb, x, y + h - t, w, t, color);
    fb_fill(fb, x, y, t, h, color);
    fb_fill(fb, x + w - t, y, t, h, color);
}

int fb_text_w(const char *s)
{
    return (int)strlen(s) * FONT_W;
}

static void glyph(fb_t *fb, int x, int y, unsigned char c, uint32_t color)
{
    if (c < FONT_FIRST || c >= FONT_FIRST + FONT_COUNT)
        c = '?';
    const unsigned char *bits = font_bits[c - FONT_FIRST];
    uint32_t v = pack(fb, color);
    for (int row = 0; row < FONT_H; row++) {
        unsigned char b = bits[row];
        if (!b)
            continue;
        int py = y + row;
        if (py < 0 || py >= fb->h)
            continue;
        uint32_t *p = fb->back + (size_t)py * fb->w;
        for (int col = 0; col < FONT_W; col++) {
            if (b & (0x80 >> col)) {
                int px = x + col;
                if (px >= 0 && px < fb->w)
                    p[px] = v;
            }
        }
    }
}

void fb_text(fb_t *fb, int x, int y, const char *s, uint32_t color)
{
    for (; *s; s++, x += FONT_W)
        glyph(fb, x, y, (unsigned char)*s, color);
}

void fb_text_bg(fb_t *fb, int x, int y, const char *s, uint32_t fg, uint32_t bg)
{
    fb_fill(fb, x, y, fb_text_w(s), FONT_H, bg);
    fb_text(fb, x, y, s, fg);
}

void fb_text_center(fb_t *fb, int y, const char *s, uint32_t color)
{
    fb_text(fb, (fb->w - fb_text_w(s)) / 2, y, s, color);
}
