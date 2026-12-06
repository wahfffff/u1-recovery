#include "kbd.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

/* The panel colours, repeated here so the keyboard can be drawn by a module that
 * does not include main.c. */
#define K_BG     0x0E1116u
#define K_KEY    0x1F2731u
#define K_MOD    0x24333Fu
#define K_EDGE   0x4DA3FFu
#define K_TEXT   0xE6EDF3u
#define K_DIM    0x8B97A6u
#define K_WARN   0xD29922u

#define KH 44
#define KG 4

typedef struct {
    int code;
    int w;
} kk_t;

/* Three pages, and between them every printable ASCII character: 26 letters in
 * two cases, ten digits, space, and all 32 symbols.  A shell without "${}[]|~"
 * is a shell you cannot write a redirection in, so "the common symbols" is not a
 * useful middle ground. */

/* page 0: letters */
static const kk_t L0[] = {{'q', 43}, {'w', 43}, {'e', 43}, {'r', 43}, {'t', 43},
                          {'y', 43}, {'u', 43}, {'i', 43}, {'o', 43}, {'p', 43}};
static const kk_t L1[] = {{'a', 43}, {'s', 43}, {'d', 43}, {'f', 43}, {'g', 43},
                          {'h', 43}, {'j', 43}, {'k', 43}, {'l', 43}};
static const kk_t L2[] = {{K_SHIFT, 62}, {'z', 43}, {'x', 43}, {'c', 43},
                          {'v', 43},     {'b', 43}, {'n', 43}, {'m', 43},
                          {K_BS, 74}};

/* page 1: digits, and the symbols a path or an argument is made of */
static const kk_t D0[] = {{'1', 43}, {'2', 43}, {'3', 43}, {'4', 43}, {'5', 43},
                          {'6', 43}, {'7', 43}, {'8', 43}, {'9', 43}, {'0', 43}};
static const kk_t D1[] = {{'-', 43}, {'/', 43}, {':', 43}, {';', 43}, {'(', 43},
                          {')', 43}, {'_', 43}, {'&', 43}, {'@', 43}, {'~', 43}};
static const kk_t D2[] = {{'$', 43}, {'%', 43}, {'*', 43}, {'"', 43}, {'\'', 43},
                          {'?', 43}, {'!', 43}, {'+', 43}, {'=', 43}, {'#', 43}};

/* page 2: the rest of the punctuation */
static const kk_t S0[] = {{'<', 43}, {'>', 43}, {'[', 43}, {']', 43}, {'{', 43},
                          {'}', 43}, {'^', 43}, {'`', 43}, {'|', 43}, {'\\', 43}};
static const kk_t S1[] = {{';', 43}, {':', 43}, {'(', 43}, {')', 43}, {'[', 43},
                          {']', 43}, {'{', 43}, {'}', 43}, {'<', 43}, {'>', 43}};
static const kk_t S2[] = {{'!', 43}, {'?', 43}, {'*', 43}, {'&', 43}, {'%', 43},
                          {'$', 43}, {'#', 43}, {'@', 43}, {'+', 43}, {'=', 43}};

/* The bottom row never changes, so , . space enter and the page key stay under
 * the same finger on every page. */
static const kk_t BOT[] = {{K_PAGE, 62}, {',', 40}, {' ', 150}, {'.', 40},
                           {K_ENTER, 72}};

typedef struct {
    const kk_t *keys;
    int n;
    int lead;
} krow_t;

#define N(a) ((int)(sizeof(a) / sizeof((a)[0])))
#define R(a, l) {a, N(a), l}

static const krow_t pages[3][4] = {
    {R(L0, 7), R(L1, 26), R(L2, 5), R(BOT, 8)},
    {R(D0, 7), R(D1, 3), R(D2, 3), R(BOT, 8)},
    {R(S0, 7), R(S1, 3), R(S2, 3), R(BOT, 8)},
};

int kbd_height(void)
{
    return K_H;
}

static int key_y(int y0, int r)
{
    return y0 + r * (KH + KG);
}

static void label_for(int code, int shift, int page, char *out, size_t n)
{
    switch (code) {
    case K_BS:
        snprintf(out, n, "del");
        return;
    case K_ENTER:
        snprintf(out, n, "enter");
        return;
    case K_SHIFT:
        snprintf(out, n, shift ? "SHIFT" : "shift");
        return;
    case K_PAGE:
        snprintf(out, n, "%s", page == 0 ? "123" : page == 1 ? "#+=" : "abc");
        return;
    case ' ':
        snprintf(out, n, "space");
        return;
    default:
        if (code >= 'a' && code <= 'z')
            snprintf(out, n, "%c", shift ? toupper(code) : code);
        else
            snprintf(out, n, "%c", (char)code);
        return;
    }
}

void kbd_draw(fb_t *fb, int y0, int shift, int page)
{
    if (page < 0 || page > 2)
        page = 0;

    fb_fill(fb, 0, y0, fb->w, kbd_height(), K_BG);

    for (int r = 0; r < 4; r++) {
        int x = pages[page][r].lead;
        int y = key_y(y0, r);
        for (int i = 0; i < pages[page][r].n; i++) {
            int code = pages[page][r].keys[i].code;
            int w = pages[page][r].keys[i].w;
            int mod = (code == K_ENTER || code == K_BS || code == K_SHIFT ||
                       code == K_PAGE);
            int on = (code == K_SHIFT && shift);

            fb_fill(fb, x, y, w, KH, on ? K_EDGE : (mod ? K_MOD : K_KEY));
            fb_rect(fb, x, y, w, KH, mod ? K_DIM : K_KEY, 1);

            char lbl[8];
            label_for(code, shift, page, lbl, sizeof(lbl));
            int tw = fb_text_w(lbl);
            fb_text(fb, x + (w - tw) / 2, y + 14, lbl,
                    on ? K_BG : (mod ? K_WARN : K_TEXT));
            x += w + KG;
        }
    }
}

int kbd_tap(int x, int y, int y0, int shift, int page)
{
    if (page < 0 || page > 2)
        page = 0;

    for (int r = 0; r < 4; r++) {
        int ky = key_y(y0, r);
        if (y < ky || y >= ky + KH)
            continue;
        int kx = pages[page][r].lead;
        for (int i = 0; i < pages[page][r].n; i++) {
            int code = pages[page][r].keys[i].code;
            int w = pages[page][r].keys[i].w;
            if (x >= kx && x < kx + w) {
                if (code >= 'a' && code <= 'z')
                    return shift ? toupper(code) : code;
                return code;
            }
            kx += w + KG;
        }
    }
    return 0;
}
