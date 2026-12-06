/* Touch input for the recovery UI.
 *
 * The panel exposes two candidates (`axs_ts` on event3 and `mtk-tpd` on
 * event4, both INPUT_PROP_DIRECT), so the device is chosen at runtime by
 * looking for multi-touch position axes and reading their real ranges with
 * EVIOCGABS -- never by assuming a node name or a coordinate range.
 */
#ifndef BLRE_INPUT_H
#define BLRE_INPUT_H

typedef struct {
    int fd;
    char path[64];
    int minx, maxx, miny, maxy;
    int rawx, rawy;
    int touching;
    int dirty;
} touch_t;

/* Returns 0 and fills t on success, negative errno otherwise. */
int touch_open(touch_t *t);
void touch_close(touch_t *t);

/* Non-blocking: returns 1 and the screen point when a tap completes, 0 when
 * there is nothing to report, negative on error. */
int touch_poll(touch_t *t, int screen_w, int screen_h, int *x, int *y);

#endif
