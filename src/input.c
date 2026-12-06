#include "input.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define MAX_EVENTS 32

static int bit_set(const unsigned long *bits, int idx)
{
    return (bits[idx / (int)(8 * sizeof(long))] >> (idx % (int)(8 * sizeof(long)))) & 1UL;
}

typedef struct {
    int fd;
    char path[64];
    int has_mt;
    int maxx, maxy;
} candidate_t;

static int describe(int fd, candidate_t *c)
{
    unsigned long evbits[8] = {0};
    if (ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0)
        return -1;
    if (!bit_set(evbits, EV_ABS))
        return -1;

    unsigned long absbits[8] = {0};
    if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits) < 0)
        return -1;

    int mt = bit_set(absbits, ABS_MT_POSITION_X) && bit_set(absbits, ABS_MT_POSITION_Y);
    int st = bit_set(absbits, ABS_X) && bit_set(absbits, ABS_Y);
    if (!mt && !st)
        return -1;

    struct input_absinfo ax = {0}, ay = {0};
    int xcode = mt ? ABS_MT_POSITION_X : ABS_X;
    int ycode = mt ? ABS_MT_POSITION_Y : ABS_Y;
    if (ioctl(fd, EVIOCGABS(xcode), &ax) < 0)
        return -1;
    if (ioctl(fd, EVIOCGABS(ycode), &ay) < 0)
        return -1;
    if (ax.maximum <= ax.minimum || ay.maximum <= ay.minimum)
        return -1;

    c->has_mt = mt;
    c->maxx = ax.maximum;
    c->maxy = ay.maximum;
    return 0;
}

int touch_open(touch_t *t)
{
    memset(t, 0, sizeof(*t));
    t->fd = -1;

    candidate_t best;
    memset(&best, 0, sizeof(best));
    best.fd = -1;

    for (int i = 0; i < MAX_EVENTS; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0)
            continue;
        candidate_t c;
        memset(&c, 0, sizeof(c));
        c.fd = fd;
        snprintf(c.path, sizeof(c.path), "%s", path);
        if (describe(fd, &c) == 0) {
            /* Prefer a real multi-touch panel; the keypad and the jack detector
             * never advertise ABS_MT at all, so this is a strict narrowing. */
            if (best.fd < 0 || (c.has_mt && !best.has_mt)) {
                if (best.fd >= 0)
                    close(best.fd);
                best = c;
                if (c.has_mt)
                    break;
                continue;
            }
        }
        close(fd);
    }

    if (best.fd < 0)
        return -ENODEV;

    t->fd = best.fd;
    snprintf(t->path, sizeof(t->path), "%s", best.path);
    t->maxx = best.maxx;
    t->maxy = best.maxy;
    t->minx = 0;
    t->miny = 0;
    return 0;
}

void touch_close(touch_t *t)
{
    if (t->fd >= 0)
        close(t->fd);
    t->fd = -1;
}

int touch_poll(touch_t *t, int screen_w, int screen_h, int *x, int *y)
{
    if (t->fd < 0)
        return -1;

    struct input_event ev[16];
    ssize_t n = read(t->fd, ev, sizeof(ev));
    if (n < 0)
        return (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -errno;
    if (n == 0)
        return 0;

    int count = (int)(n / (ssize_t)sizeof(struct input_event));
    int released = 0;

    for (int i = 0; i < count; i++) {
        int type = ev[i].type;
        int code = ev[i].code;
        int value = ev[i].value;

        if (type == EV_ABS) {
            if (code == ABS_MT_POSITION_X || code == ABS_X) {
                t->rawx = value;
                t->dirty = 1;
            } else if (code == ABS_MT_POSITION_Y || code == ABS_Y) {
                t->rawy = value;
                t->dirty = 1;
            } else if (code == ABS_MT_TRACKING_ID && value < 0) {
                released = 1;
            }
        } else if (type == EV_KEY) {
            if (code == BTN_TOUCH) {
                if (value)
                    t->touching = 1;
                else
                    released = 1;
            }
        }
    }

    if (!released)
        return 0;

    released = 0;
    t->touching = 0;
    if (t->maxx <= 0 || t->maxy <= 0)
        return 0;

    int sx = t->rawx * screen_w / t->maxx;
    int sy = t->rawy * screen_h / t->maxy;
    if (sx < 0) sx = 0;
    if (sy < 0) sy = 0;
    if (sx >= screen_w) sx = screen_w - 1;
    if (sy >= screen_h) sy = screen_h - 1;

    *x = sx;
    *y = sy;
    return 1;
}
