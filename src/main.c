/* U1 Recovery - a from-scratch recovery UI for the MT6750 "U1".
 *
 * Nothing here comes from TWRP.  The boot image this ships in keeps the
 * device's own kernel and recovery_dtbo -- the two pieces that describe the
 * panel and the storage -- and swaps only the ramdisk, which this program
 * lives in.  The UI is a plain framebuffer menu driven by evdev touch.
 */
/* glibc only declares the pty helpers under _XOPEN_SOURCE >= 500, which this
 * build does not define.  An implicit declaration of ptsname() returns int and
 * truncates its char* on aarch64, so the slave device path handed to open()
 * would be a truncated pointer rather than "/dev/pts/N".  Declaring the three
 * here is narrower than defining _XOPEN_SOURCE, which would also switch off
 * the gnu extensions the rest of this file uses. */
extern int grantpt(int);
extern int unlockpt(int);
extern char *ptsname(int);

#include "fb.h"
#include "input.h"
#include "api.h"
#include "kbd.h"
#include "sysroot.h"
#include "sparse.h"

#include <dirent.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <signal.h>
#include <termios.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/fs.h>

/* ------------------------------------------------------------------ palette */
enum { C_BG = 0x0E1116, C_PANEL = 0x171D26, C_PANEL2 = 0x1F2731,
       C_SEL = 0x24333F, C_TEXT = 0xE6EDF3, C_DIM = 0x8B97A6,
       C_ACCENT = 0x4DA3FF, C_OK = 0x3FB950, C_WARN = 0xD29922, C_ERR = 0xF85149 };

/* Six rows on the menu, so the buttons are slightly shorter than they were with
 * five; the last one still has to clear the log panel at fb.h-152. */
#define BTN_H 66
#define BTN_GAP 6
#define ROWS 5

/* Lists start below the header chips instead of at the menu's first row.  They
 * used to begin at 74 while `< back` occupies 66..110, so the chip sat on top
 * of the first entry. */
#define LIST_TOP 118
#define LIST_ACT_Y 560
#define LIST_ACT_H 70
#define LIST_ACT_W 210
#define LIST_ACT_X1 20
#define LIST_ACT_X2 242

static fb_t fb;
static touch_t touch;

/* --------------------------------------------------------------------- log */
#define LOG_LINES 256
#define LOG_SHOW 8
static char logbuf[LOG_LINES][128];
static int log_head, log_count;

/* Recovery has no shell in this ramdisk, so the only way to read what happened
 * after the fact is to write it where it can be pulled.  Two sinks exist on
 * purpose: /tmp is tmpfs and needs nothing mounted, so a log survives the case
 * that matters most -- /data never coming up.  /data is the copy that outlives
 * the reboot. */
static int logfds[2] = { -1, -1 };

/* /data is only mounted further down, and the failures worth reading happen
 * before that.  /dev/kmsg is always there and, unlike a file in the ramdisk,
 * survives the reboot: a black screen on this boot is still readable as
 * `dmesg | grep u1rec` once Android is back up. */
static int kmsgfd = -1;

static void log_line(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(logbuf[log_head], sizeof(logbuf[0]), fmt, ap);
    va_end(ap);
    /* The panel renders this with an 8x16 bitmap font that has no glyph for a
     * control byte, so a stray \r comes out as '?'.  Progress arrives as
     * "\rNN%" chunks, which is correct in a terminal and garbage here. */
    for (char *p = logbuf[log_head]; *p; p++)
        if ((unsigned char)*p < 0x20)
            *p = ' ';
    char line[160];
    int n = snprintf(line, sizeof(line), "%s\n", logbuf[log_head]);
    if (n > 0) {
        for (size_t i = 0; i < sizeof(logfds) / sizeof(logfds[0]); i++)
            if (logfds[i] >= 0)
                (void)!write(logfds[i], line, (size_t)n);
    }
    if (kmsgfd >= 0) {
        char line[200];
        int n = snprintf(line, sizeof(line), "u1rec: %s\n", logbuf[log_head]);
        if (n > 0)
            (void)!write(kmsgfd, line, (size_t)n);
    }
    log_head = (log_head + 1) % LOG_LINES;
    if (log_count < LOG_LINES)
        log_count++;
}

/* The framebuffer module decides whether it can page the scanout, and that
 * answer has to land in this log rather than in a printf nobody can read on a
 * device with no shell. */
static void fb_log_bridge(const char *msg)
{
    log_line("%s", msg);
}

/* ------------------------------------------------- clock, battery, signature */
/* Who built this image.  It goes into both logs and into the header, because a
 * recovery that cannot say where it came from is indistinguishable from a stray
 * one picked up on a forum -- and this one is flashed over the vendor recovery,
 * so "which build am I looking at" is a question that will actually be asked. */
#define AUTHOR "wahfffff"
#define U1VER  "0.3"

/* One line, trailing whitespace gone.  Everything below reads sysfs or a
 * property file, all of which are one short line or nothing at all. */
static int read_line(const char *path, char *buf, size_t n)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t r = read(fd, buf, n - 1);
    close(fd);
    if (r <= 0)
        return -1;
    buf[r] = 0;
    while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == '\r' || buf[r - 1] == ' '))
        buf[--r] = 0;
    return (int)r;
}

/* The RTC counts UTC; the panel has to show what the owner's own clock says.
 * Android stores the zone name and not the offset, and this ramdisk has no
 * tzdata to resolve one, so the zones a phone can plausibly carry are mapped
 * directly.  An unknown zone falls back to UTC rather than to a guess.
 *
 * /data/u1rec.tz, if present, holds a whole number of minutes and wins: that is
 * how a device in a zone outside this table gets the right clock without
 * recompiling.  When neither file can be read yet (the header is drawn before
 * /data is mounted) the answer is the market this device shipped in, and it is
 * deliberately not cached so the real value is picked up once /data is up. */
static int tz_minutes(void)
{
    static int cached = -9999;
    if (cached != -9999)
        return cached;

    char buf[64];
    if (read_line("/data/u1rec.tz", buf, sizeof buf) > 0) {
        cached = atoi(buf);
        return cached;
    }

    if (read_line("/data/property/persist.sys.timezone", buf, sizeof buf) > 0) {
        static const struct { const char *name; short min; } zones[] = {
            {"Asia/Shanghai", 480},    {"Asia/Chongqing", 480},
            {"Asia/Harbin", 480},      {"Asia/Hong_Kong", 480},
            {"Asia/Macau", 480},       {"Asia/Taipei", 480},
            {"Asia/Singapore", 480},   {"Asia/Kuala_Lumpur", 480},
            {"Australia/Perth", 480},  {"Asia/Tokyo", 540},
            {"Asia/Seoul", 540},       {"Asia/Bangkok", 420},
            {"Asia/Jakarta", 420},     {"Asia/Ho_Chi_Minh", 420},
            {"Asia/Kolkata", 330},     {"Asia/Calcutta", 330},
            {"Asia/Dhaka", 360},       {"Asia/Karachi", 300},
            {"Asia/Dubai", 240},       {"Europe/Moscow", 180},
            {"Europe/London", 0},      {"UTC", 0},
            {"Europe/Berlin", 60},     {"Europe/Paris", 60},
            {"Europe/Madrid", 60},     {"America/New_York", -300},
            {"America/Chicago", -360}, {"America/Denver", -420},
            {"America/Los_Angeles", -480},
        };
        int m = 0;
        for (size_t i = 0; i < sizeof(zones) / sizeof(zones[0]); i++)
            if (strcmp(buf, zones[i].name) == 0) {
                m = zones[i].min;
                break;
            }
        cached = m;
        return cached;
    }

    return 480;
}

/* Seconds since the epoch.  sysfs exposes the RTC as a plain number, which
 * needs no ioctl and no rtc driver specifics; clock_gettime is the fallback for
 * a kernel without that attribute.  A flat RTC reads 0, and 1970 is worse than
 * an honest placeholder, hence the floor. */
static long epoch_now(void)
{
    char buf[32];
    if (read_line("/sys/class/rtc/rtc0/since_epoch", buf, sizeof buf) > 0) {
        long v = atol(buf);
        if (v > 1600000000L)
            return v;
    }
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0 && ts.tv_sec > 1600000000L)
        return (long)ts.tv_sec;
    return 0;
}

static void fmt_clock(char *out, size_t n)
{
    long t = epoch_now();
    if (t <= 0) {
        snprintf(out, n, "--:--");
        return;
    }
    time_t loc = (time_t)(t + (long)tz_minutes() * 60);
    struct tm tm;
    if (!gmtime_r(&loc, &tm)) {
        snprintf(out, n, "--:--");
        return;
    }
    snprintf(out, n, "%02d:%02d", tm.tm_hour, tm.tm_min);
}

/* Percentage, or -1 when no supply reports one.  `charging` is set for both
 * Charging and Full: on this panel the useful question is "is it gaining". */
static int battery_pct(int *charging)
{
    char buf[48];
    int pct = -1;

    if (read_line("/sys/class/power_supply/battery/capacity", buf, sizeof buf) > 0)
        pct = atoi(buf);

    if (charging) {
        *charging = 0;
        if (read_line("/sys/class/power_supply/battery/status", buf, sizeof buf) > 0 &&
            (strcmp(buf, "Charging") == 0 || strcmp(buf, "Full") == 0))
            *charging = 1;
    }

    /* Some MTK trees name the pack something else; take the first supply that
     * answers so the header is not blank on those. */
    if (pct < 0) {
        DIR *d = opendir("/sys/class/power_supply");
        struct dirent *e;
        while (d && (e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.')
                continue;
            char p[160];
            snprintf(p, sizeof(p), "/sys/class/power_supply/%s/capacity", e->d_name);
            if (read_line(p, buf, sizeof buf) > 0) {
                pct = atoi(buf);
                break;
            }
        }
        if (d)
            closedir(d);
    }
    return pct;
}

/* ------------------------------------------------------------------ screens */
enum screen { S_MENU, S_LIST, S_CONFIRM, S_BUSY, S_FILES, S_BACKUP,
              S_TERM, S_PROMPT, S_EDIT, S_REBOOT };
static enum screen screen = S_MENU;
/* Text entry: there is no on-screen keyboard in this ramdisk, so strings arrive
 * from the API (input / bs / enter) instead of from a touch panel. */
#define PROMPT_MAX 120
static char prompt_title[80];
static char prompt_sub[120];
static char prompt_buf[PROMPT_MAX + 1];
static int prompt_len;
static int prompt_kind; /* 1 new file, 2 new dir, 3 shell line, 4 rename */
/* The path a rename prompt was opened on; the new name is only a name. */
static char prompt_src[256];
static char term_cwd[160] = "/";
#define ED_LINES 1024
#define ED_COLS  120
#define ED_BYTES (128 * 1024)
#define ED_TOP   196
#define ED_ROWS  24

static char ed_path[256];
static char ed_line[ED_LINES][ED_COLS];
static int ed_n, ed_cy, ed_cx, ed_top;
static int ed_dirty;
static char ed_note[96];
static int kb_shift, kb_page;
static void kbd_apply(int code);
static void kbd_shell_key(int code);
static void kbd_redraw(void);

static void draw_term(void);
static void draw_prompt(void);
static void prompt_commit(void);
static void draw_edit(void);
static void draw_reboot(void);
static void edit_open(const char *path);
static void edit_key(int code);
static void edit_tool(int i);
static void edit_move(int i);
static void rb_go(int which);
static void fm_edit_selected(void);
static void fm_rename_selected(void);
static int api_input(const char *text, char *out, size_t n, char *err, size_t en);
static int api_bs(char *out, size_t n, char *err, size_t en);
static int api_enter(char *out, size_t n, char *err, size_t en);

/* Defined further down, but the busy handler has to be able to return to
 * whichever screen started the operation, and the file operations read these
 * before the section that defines them. */
static void draw_files(void);
static void draw_backup(void);
static void draw_list(void);
static void fm_open(const char *path);
static void fm_refresh(void);
static int rm_rf(const char *path);
static int copy_any(const char *src, const char *dst, int *count);

enum list_mode { L_RESTORE, L_FLASH, L_ONE, L_PART };
static enum list_mode list_mode = L_RESTORE;
/* The image a partition is being picked for, while L_PART is up. */
static char flash_src[256];
static void open_list(enum list_mode mode);
static void open_partlist(void);

enum confirm_op { CF_RESTORE, CF_FLASH, CF_WIPE, CF_FM_DEL };
static enum confirm_op confirm_op = CF_FLASH;
/* Full path of the image a confirm screen is about, so the file browser and the
 * two fixed lists can share one confirm screen instead of three. */
static char confirm_src[256];
/* The partition a flash was aimed at by the picker.  Empty when the two
 * fixed lists derive it from the file name. */
static char confirm_part[64];

static const char *menu_items[] = {
    "Backup partitions",
    "Restore backup",
    "Flash image",
    "Files",
    "Terminal",
    "Wipe data",
    "Reboot",
};
#define MENU_N ((int)(sizeof(menu_items) / sizeof(menu_items[0])))

static char list_dir[128];
static char list_files[32][128];
static long long list_mtime[32];
static long long list_size[32];
static int list_count, list_sel, list_scroll;
/* Why the list is empty, when the reason is worth naming.  A screen that does
 * not change after a tap is indistinguishable from a dead button, so every
 * path into the list ends on the list, saying what happened. */
static char list_note[128];

/* A backup is now one directory per run, so the restore screen lists sets and a
 * set opens into its own list of images.  A row is therefore not always the
 * thing on disk: `list_files` is what gets drawn (a formatted timestamp, a file
 * name) and `list_entry` is the name that is opened or deleted. */
static char list_entry[32][128];
static int list_items[32];      /* partitions inside a set */
static int list_is_set[32];     /* 1 = row is a folder, 0 = a loose .img */
static int list_back_to_sets;

/* Which partitions a backup run copies.  The picker owns this and the forked
 * child inherits it, so the selection never has to be serialised into argv. */
#define PART_MAX 40
static char part_names[PART_MAX][64];
static int part_on[PART_MAX];
static int part_n, part_cur, part_scroll;
static int parts_ready;

/* Set when an operation should end on the restore list instead of the screen it
 * started from -- a finished backup is only useful once you can see it. */
static int busy_to_list;

static char confirm_file[128];
static char confirm_sub[128];
static char confirm_warn1[96];
static char confirm_warn2[96];
static int confirm_choice;
/* Where "no, go back" returns to.  The confirm screen is now reached from three
 * places, so going back to the menu unconditionally would lose the list the
 * user was looking at. */
static enum screen confirm_back = S_MENU;

static int busy_pipe = -1;
static enum screen busy_back = S_MENU;
static pid_t busy_pid = -1;
static char busy_name[64];
static int busy_spin;
static char busy_accum[256];

static int data_mounted;
static int data_ro = 1;
static char data_state[64] = "data: not mounted";

static int menu_y(int i) { return 74 + i * (BTN_H + BTN_GAP); }
static int list_y(int i) { return LIST_TOP + i * (BTN_H + BTN_GAP); }

/* ------------------------------------------------------------------ drawing */
static void draw_log_panel(int top)
{
    fb_fill(&fb, 0, top, fb.w, fb.h - top, C_PANEL);
    int shown = log_count < LOG_SHOW ? log_count : LOG_SHOW;
    for (int i = 0; i < shown; i++) {
        int idx = (log_head - shown + i + LOG_LINES) % LOG_LINES;
        fb_text(&fb, 12, top + 10 + i * 16, logbuf[idx], C_DIM);
    }
    if (!shown)
        fb_text(&fb, 12, top + 10, "ready", C_DIM);
}

static void text_right(int y, const char *s, uint32_t color)
{
    fb_text(&fb, fb.w - 16 - fb_text_w(s), y, s, color);
}

/* The subtitle is remembered rather than passed back in, so the clock can repaint
 * the band on its own without knowing which screen is underneath. */
static const char *header_sub;

static void draw_header_band(void)
{
    fb_fill(&fb, 0, 0, fb.w, 64, C_PANEL);
    fb_fill(&fb, 0, 64, fb.w, 2, C_ACCENT);

    fb_text(&fb, 16, 12, "U1 Recovery", C_TEXT);
    fb_text(&fb, 16 + fb_text_w("U1 Recovery") + 14, 12, "by " AUTHOR, C_DIM);
    if (header_sub)
        fb_text(&fb, 16, 36, header_sub, C_DIM);

    char s[20];
    fmt_clock(s, sizeof(s));
    text_right(12, s, C_TEXT);

    int chg = 0;
    int pct = battery_pct(&chg);
    if (pct >= 0)
        snprintf(s, sizeof(s), "%d%%%s", pct, chg ? "+" : "");
    else
        snprintf(s, sizeof(s), "no battery");
    text_right(36, s, chg ? C_OK : C_DIM);
}

static void draw_header(const char *sub)
{
    header_sub = sub;
    draw_header_band();
}

/* The clock and the battery move on their own schedule.  When the minute rolls
 * over the whole screen is repainted rather than just the header band: with page
 * rotation the frame that comes back around still holds the *previous* screen
 * outside the band, so a band-only update is not a smaller update, it is a wrong
 * one.  One full frame per minute costs nothing. */

static void draw_button(int y, const char *label, const char *hint, int hot)
{
    fb_fill(&fb, 20, y, fb.w - 40, BTN_H, hot ? C_SEL : C_PANEL2);
    fb_rect(&fb, 20, y, fb.w - 40, BTN_H, hot ? C_ACCENT : C_PANEL2, 2);
    fb_text(&fb, 40, y + 26, label, C_TEXT);
    if (hint)
        fb_text(&fb, 40, y + 42, hint, C_DIM);
}

static void draw_menu(void)
{
    fb_clear(&fb, C_BG);
    draw_header(data_state);
    static const char *hints[] = {
        "boot, recovery, vendor -> /data/backup",
        "pick a .img that Backup wrote",
        "pick a .img, then the partition to overwrite",
        "browse /data, /system and the sdcards - read only",
        "interactive shell, on-screen keyboard",
        "mke2fs /data - destroys everything",
        "system, recovery, bootloader, download, off",
    };
    for (int i = 0; i < MENU_N; i++)
        draw_button(menu_y(i), menu_items[i], hints[i], 0);
    draw_log_panel(fb.h - 152);
    fb_present(&fb);
}

/* "2026-11-28 17:43  15.9 MiB".  The modification time is the thing that tells
 * one backup from another, so it is on the row rather than only in the sort. */
static void fmt_size(long long size, char *out, size_t n)
{
    if (size >= (1 << 20))
        snprintf(out, n, "%.1f MiB", (double)size / (1024.0 * 1024.0));
    else
        snprintf(out, n, "%lld KiB", size / 1024);
}

static void fmt_when(long long mt, long long size, char *out, size_t n)
{
    char sz[24];
    fmt_size(size, sz, sizeof(sz));

    if (mt <= 0) {
        snprintf(out, n, "%s", sz);
        return;
    }
    time_t loc = (time_t)(mt + (long)tz_minutes() * 60);
    struct tm tm;
    if (!gmtime_r(&loc, &tm)) {
        snprintf(out, n, "%s", sz);
        return;
    }
    snprintf(out, n, "%04d-%02d-%02d %02d:%02d  %s", tm.tm_year + 1900,
             tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, sz);
}

/* A set directory is named "YYYYMMDD-HHMMSS": it sorts as a string, which is
 * how the list orders it, but nobody wants to read six-digit fields.  The row
 * shows a date instead, so two runs an hour apart are told apart at a glance. */
static void stamp_text(const char *name, char *out, size_t n)
{
    size_t len = strlen(name);
    if (len >= 15 && name[8] == '-' && isdigit((unsigned char)name[0]) &&
        isdigit((unsigned char)name[9]))
        snprintf(out, n, "%.4s-%.2s-%.2s  %.2s:%.2s", name, name + 4, name + 6,
                 name + 9, name + 11);
    else
        snprintf(out, n, "%s", name);
}

static void draw_list(void)
{
    fb_clear(&fb, C_BG);
    draw_header(list_dir);

    fb_fill(&fb, 0, 66, 110, 44, C_PANEL2);
    fb_text(&fb, 14, 80, "<back", C_ACCENT);

    if (list_scroll > 0) {
        fb_fill(&fb, fb.w - 140, 66, 48, 44, C_PANEL2);
        fb_text(&fb, fb.w - 124, 80, "^", C_ACCENT);
    }
    if (list_scroll + ROWS < list_count) {
        fb_fill(&fb, fb.w - 84, 66, 48, 44, C_PANEL2);
        fb_text(&fb, fb.w - 68, 80, "v", C_ACCENT);
    }

    for (int i = 0; i < ROWS; i++) {
        int idx = list_scroll + i;
        int y = list_y(i);
        if (idx >= list_count)
            break;
        int sel = idx == list_sel;
        fb_fill(&fb, 20, y, fb.w - 40, BTN_H, sel ? C_SEL : C_PANEL2);
        fb_rect(&fb, 20, y, fb.w - 40, BTN_H, sel ? C_ACCENT : C_PANEL2, 2);
        fb_text(&fb, 40, y + 14, list_files[idx], C_TEXT);
        char meta[80];
        if (list_is_set[idx]) {
            char sz[24];
            fmt_size(list_size[idx], sz, sizeof(sz));
            snprintf(meta, sizeof(meta), "%d partition%s, %s", list_items[idx],
                     list_items[idx] == 1 ? "" : "s", sz);
        } else {
            fmt_when(list_mtime[idx], list_size[idx], meta, sizeof(meta));
        }
        fb_text(&fb, 40, y + 44, meta, C_DIM);
    }
    if (list_count == 0) {
        fb_text(&fb, 40, list_y(0) + 14, "(nothing here)", C_DIM);
        const char *hint = list_mode == L_RESTORE ? "run Backup first"
                         : list_mode == L_ONE     ? "this backup holds no image"
                                                  : "adb push into /data/local/tmp";
        fb_text(&fb, 40, list_y(0) + 44, list_note[0] ? list_note : hint,
                list_note[0] ? C_WARN : C_DIM);
    }

    /* Tap to select, then one of these.  Acting on the row that was tapped is
     * how a delete becomes a one-tap mistake on a screen with no undo. */
    int can = list_sel >= 0 && list_sel < list_count;
    const char *primary = list_mode == L_PART ? "Flash here"
                        : (list_mode == L_RESTORE && can && list_is_set[list_sel])
                              ? "Open"
                              : "Restore";
    const char *labels[2] = {primary, "Delete"};
    int xs[2] = {LIST_ACT_X1, LIST_ACT_X2};
    for (int i = 0; i < 2; i++) {
        fb_fill(&fb, xs[i], LIST_ACT_Y, LIST_ACT_W, LIST_ACT_H,
                can ? C_PANEL2 : C_PANEL);
        fb_rect(&fb, xs[i], LIST_ACT_Y, LIST_ACT_W, LIST_ACT_H,
                can ? C_ACCENT : C_PANEL, 2);
        fb_text(&fb, xs[i] + 34, LIST_ACT_Y + 24, labels[i], can ? C_TEXT : C_DIM);
    }

    if (list_note[0] && list_count > 0)
        fb_text(&fb, 20, 706, list_note, C_WARN);
    fb_present(&fb);
}

static void draw_confirm(void)
{
    fb_clear(&fb, C_BG);
    draw_header("confirm");
    fb_fill(&fb, 20, 80, fb.w - 40, 170, C_PANEL);
    fb_text(&fb, 40, 100, confirm_sub, C_TEXT);
    fb_text(&fb, 40, 126, confirm_file, C_ACCENT);
    fb_text(&fb, 40, 158, confirm_warn1[0] ? confirm_warn1
                                           : "This writes raw bytes to flash.", C_WARN);
    fb_text(&fb, 40, 182, confirm_warn2[0] ? confirm_warn2 : "There is no undo.", C_WARN);

    for (int i = 0; i < 2; i++) {
        int y = 270 + i * (BTN_H + BTN_GAP);
        int sel = confirm_choice == i;
        fb_fill(&fb, 20, y, fb.w - 40, BTN_H, sel ? C_SEL : C_PANEL2);
        fb_rect(&fb, 20, y, fb.w - 40, BTN_H, sel ? C_ACCENT : C_PANEL2, 2);
        fb_text(&fb, 40, y + 38, i == 0 ? "YES, do it" : "no, go back",
                i == 0 ? C_ERR : C_TEXT);
    }
    draw_log_panel(fb.h - 152);
    fb_present(&fb);
}

/* "boot 89% (14 MiB)" -> 89, or -1 when the current step reports nothing.
 * A backup is three progress runs back to back, so the bar restarts per
 * partition; the label above it says which one is running. */
static int busy_percent(void)
{
    char *pc = strchr(busy_accum, '%');
    if (!pc)
        return -1;
    char *b = pc;
    while (b > busy_accum && b[-1] >= '0' && b[-1] <= '9')
        b--;
    if (b == pc)
        return -1;
    int v = atoi(b);
    return v < 0 ? 0 : v > 100 ? 100 : v;
}

static void draw_busy(void)
{
    static const char *spin[] = {"|", "/", "-", "\\"};

    /* This screen used to be drawn straight over the menu, because nothing
     * cleared the back buffer between screens: the panel carried the previous
     * menu's buttons *and* the progress text, which is unreadable at exactly the
     * moment it matters. */
    fb_clear(&fb, C_BG);
    draw_header(busy_name);

    fb_fill(&fb, 20, 80, fb.w - 40, 180, C_PANEL);
    fb_rect(&fb, 20, 80, fb.w - 40, 180, C_PANEL2, 1);

    fb_text(&fb, 40, 100, spin[busy_spin & 3], C_ACCENT);
    fb_text(&fb, 60, 100, "working, do not remove power", C_TEXT);
    fb_text(&fb, 40, 128, busy_accum[0] ? busy_accum : "starting...", C_DIM);

    int pct = busy_percent();
    if (pct >= 0) {
        fb_fill(&fb, 40, 160, fb.w - 80, 18, C_PANEL2);
        fb_fill(&fb, 40, 160, (fb.w - 80) * pct / 100, 18, C_ACCENT);
        char b[24];
        snprintf(b, sizeof(b), "%d%%", pct);
        fb_text(&fb, 40, 190, b, C_TEXT);
        fb_text(&fb, 92, 190, "written to flash", C_DIM);
    } else {
        fb_text(&fb, 40, 190, "this step reports no percentage", C_DIM);
    }

    draw_log_panel(fb.h - 152);
    fb_present(&fb);
}

static void repaint(void)
{
    switch (screen) {
    case S_MENU: draw_menu(); break;
    case S_LIST: draw_list(); break;
    case S_CONFIRM: draw_confirm(); break;
    case S_BUSY: draw_busy(); break;
    case S_FILES: draw_files(); break;
    case S_BACKUP: draw_backup(); break;
    case S_TERM: draw_term(); break;
    case S_PROMPT: draw_prompt(); break;
    case S_EDIT: draw_edit(); break;
    case S_REBOOT: draw_reboot(); break;
    }
}

/* ------------------------------------------------------------------- system */
static int run(const char *what, char *const argv[])
{
    pid_t p = fork();
    if (p < 0) {
        log_line("%s: fork failed (%s)", what, strerror(errno));
        return -1;
    }
    if (p == 0) {
        execv(argv[0], argv);
        _exit(127);
    }
    int status = 0;
    waitpid(p, &status, 0);
    int rc = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    log_line("%s: %s (%d)", what, rc == 0 ? "ok" : "failed", rc);
    return rc;
}

/* This ramdisk never shipped a /dev/block/by-name tree of its own, and the
 * stock recovery.fstab names the block device directly, so the alias cannot be
 * assumed.  Look for it in the three places it can be, then fall back to the
 * node the stock fstab used. */
static const char *userdata_node(void)
{
    static const char *fixed[] = {
        "/dev/block/by-name/userdata",
        "/dev/block/platform/bootdevice/by-name/userdata",
        "/dev/block/platform/mtk-msdc.0/by-name/userdata",
        "/dev/block/platform/mtk-msdc.0/11230000.mmc/by-name/userdata",
        "/dev/block/mmcblk0p30",
    };
    for (unsigned i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++)
        if (access(fixed[i], F_OK) == 0)
            return fixed[i];

    static char found[192];
    DIR *p = opendir("/dev/block/platform");
    if (p) {
        struct dirent *e;
        while ((e = readdir(p)) != NULL) {
            if (e->d_name[0] == '.')
                continue;
            snprintf(found, sizeof(found), "/dev/block/platform/%s/by-name/userdata",
                     e->d_name);
            if (access(found, F_OK) == 0) {
                closedir(p);
                return found;
            }
            snprintf(found, sizeof(found),
                     "/dev/block/platform/%s/11230000.mmc/by-name/userdata", e->d_name);
            if (access(found, F_OK) == 0) {
                closedir(p);
                return found;
            }
        }
        closedir(p);
    }
    return NULL;
}

/* Mounted read-write.  This used to be read-only with a remount on demand, but
 * a file manager that can rename, edit and delete is a file manager that writes
 * on almost every action, and the remount kept failing in ways each screen then
 * had to explain.  The mount is still a plain mount: no format, no fsck, no
 * mkfs -- the risk that mattered was never "rw", it was "mkfs". */
static void ensure_data(void)
{
    if (data_mounted)
        return;
    mkdir("/data", 0755);

    const char *dev = userdata_node();
    if (!dev) {
        snprintf(data_state, sizeof(data_state), "data: no userdata node");
        log_line("no userdata block device (tried by-name, platform/*/by-name, mmcblk0p30)");
        return;
    }
    log_line("userdata node %s", dev);

    /* The fifth argument is filesystem-specific options, not mount flags.  It
     * used to carry "rw", which is a VFS flag; ext4 rejected the unknown token
     * with EINVAL and the failure read exactly like "this is not ext4". */
    static const char *types[] = {"ext4", "f2fs"};
    for (unsigned i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
        if (mount(dev, "/data", types[i], 0, NULL) == 0) {
            data_mounted = 1;
            data_ro = 0;
            snprintf(data_state, sizeof(data_state), "data: %s rw", types[i]);
            log_line("mounted /data rw (%s) from %s", types[i], dev);
            return;
        }
        log_line("mount /data as %s rw failed: %s", types[i], strerror(errno));
    }

    /* Read-write is what the screens want, but a /data that only mounts read
     * only is still worth browsing, and saying "ro" is better than "no data". */
    for (unsigned i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
        if (mount(dev, "/data", types[i], MS_RDONLY, NULL) == 0) {
            data_mounted = 1;
            data_ro = 1;
            snprintf(data_state, sizeof(data_state), "data: %s ro", types[i]);
            log_line("mounted /data ro (%s) from %s: rw was refused", types[i], dev);
            return;
        }
    }
    snprintf(data_state, sizeof(data_state), "data: mount failed");
}

/* Only Backup needs this, and it is a remount of an already-mounted fs -- no
 * format, no mkfs, nothing that can lose an existing file. */
static int data_writable(void)
{
    if (!data_mounted)
        return 0;
    if (!data_ro)
        return 1;
    /* MS_REMOUNT replaces the mount flags, so dropping MS_RDONLY is the whole
     * request; the fstype has to stay NULL or the kernel looks for a new mount
     * instead of changing this one. */
    if (mount(NULL, "/data", NULL, MS_REMOUNT, NULL) == 0) {
        data_ro = 0;
        snprintf(data_state, sizeof(data_state), "data: rw");
        log_line("remounted /data rw for this operation");
        return 1;
    }
    log_line("remount /data rw failed: %s", strerror(errno));
    return 0;
}

/* Straight copy, used for the backup direction.  A partition read into a file
 * is always raw, so there is no header to interpret here and trying to would
 * be wrong: the first four bytes of an ext4 image are not a magic number. */
static int copy_range(const char *src, const char *dst, const char *label)
{
    int in = open(src, O_RDONLY);
    if (in < 0) {
        printf("%s: open %s: %s", label, src, strerror(errno));
        return -1;
    }
    unsigned long long size = 0;
    if (ioctl(in, BLKGETSIZE64, &size) != 0)
        size = 0;

    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
        printf("%s: open %s: %s", label, dst, strerror(errno));
        close(in);
        return -1;
    }

    static unsigned char buf[1024 * 128];
    unsigned long long done = 0;
    int rc = 0;
    while (size == 0 || done < size) {
        size_t want = sizeof(buf);
        if (size && (unsigned long long)want > size - done)
            want = (size_t)(size - done);
        ssize_t n = read(in, buf, want);
        if (n <= 0)
            break;
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w <= 0) { rc = -1; break; }
            off += w;
        }
        if (rc)
            break;
        done += (unsigned long long)n;
        if (size)
            printf("\r%s %llu%% (%llu MiB)", label,
                   (unsigned long long)(done * 100 / size), done >> 20);
        else
            printf("\r%s %llu MiB", label, done >> 20);
        fflush(stdout);
    }
    close(in);
    close(out);
    printf("\n%s: %llu MiB %s", label, done >> 20, rc == 0 ? "done" : "FAILED");
    return rc;
}

static int write_all(int fd, const void *buf, size_t n)
{
    const unsigned char *p = buf;
    size_t put = 0;
    while (put < n) {
        ssize_t w = write(fd, p + put, n - put);
        if (w <= 0)
            return -1;
        put += (size_t)w;
    }
    return 0;
}

/* Progress goes through stderr-free stdout because the recovery UI reads the
 * child's pipe: one line per chunk is enough to prove it has not stalled. */
static void sparse_progress_log(unsigned long long done, unsigned long long total,
                                void *ctx)
{
    const char *label = ctx;
    if (total)
        printf("\r%s %llu%% (%llu MiB)", label,
               (unsigned long long)(done * 100 / total), done >> 20);
    else
        printf("\r%s %llu MiB", label, done >> 20);
    fflush(stdout);
}

/* Copy src to dst, converting an Android sparse image to a raw one on the
 * way.  Returns 0 on success.
 *
 * The capacity check lives here and not in the caller because only after
 * reading the header is the size known: a sparse file is smaller on disk than
 * the raw image it expands to, so comparing the file size would let an image
 * that does not fit through. */
static int copy_image(const char *src, const char *dst, const char *label,
                      unsigned long long cap)
{
    int in = open(src, O_RDONLY);
    if (in < 0) {
        printf("%s: open %s: %s", label, src, strerror(errno));
        return -1;
    }

    unsigned char head[SPARSE_HEADER_BYTES];
    ssize_t got = read(in, head, sizeof head);
    int is_sparse = got > 0 && sparse_is(head, (size_t)got);

    struct sparse_header sh;
    unsigned long long total = 0;
    char err[128];

    if (is_sparse) {
        if (sparse_parse_header(head, (size_t)got, &sh, err, sizeof err) != 0) {
            printf("%s: %s", label, err);
            close(in);
            return -1;
        }
        total = sh.raw_size;
        if (sh.file_hdr_sz != SPARSE_HEADER_BYTES) {
            /* A larger file header would mean fields this parser does not
             * know about; the chunk stream starts after it either way. */
            if (lseek(in, (off_t)sh.file_hdr_sz, SEEK_SET) < 0) {
                printf("%s: cannot seek past the file header", label);
                close(in);
                return -1;
            }
        }
    } else {
        if (lseek(in, 0, SEEK_SET) < 0) {
            printf("%s: cannot rewind %s", label, src);
            close(in);
            return -1;
        }
        unsigned long long size = 0;
        if (ioctl(in, BLKGETSIZE64, &size) != 0)
            size = 0;
        total = size;
    }

    if (cap && total > cap) {
        printf("%s: image expands to %llu MiB but %s holds %llu MiB - refused",
               label, total >> 20, dst, cap >> 20);
        close(in);
        return -1;
    }

    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
        printf("%s: open %s: %s", label, dst, strerror(errno));
        close(in);
        return -1;
    }

    unsigned long long done = 0;
    int rc;

    if (is_sparse) {
        printf("\r%s sparse -> raw, %llu MiB", label, total >> 20);
        rc = sparse_expand(in, out, &sh, err, sizeof err,
                           sparse_progress_log, (void *)label);
        if (rc != 0) {
            printf("\n%s: %s", label, err);
            done = 0;
        } else {
            done = sh.raw_size;
        }
    } else {
        static unsigned char buf[1024 * 128];
        rc = 0;
        done = 0;
        while (total == 0 || done < total) {
            size_t want = sizeof buf;
            if (total && (unsigned long long)want > total - done)
                want = (size_t)(total - done);
            ssize_t n = read(in, buf, want);
            if (n <= 0)
                break;
            if (write_all(out, buf, (size_t)n) != 0) {
                printf("%s: write failed: %s", label, strerror(errno));
                rc = -1;
                break;
            }
            done += (unsigned long long)n;
            if (total)
                printf("\r%s %llu%% (%llu MiB)", label,
                       (unsigned long long)(done * 100 / total), done >> 20);
            else
                printf("\r%s %llu MiB", label, done >> 20);
            fflush(stdout);
        }
    }

    close(in);
    if (close(out) != 0 && rc == 0) {
        printf("\n%s: close failed: %s", label, strerror(errno));
        rc = -1;
    }
    printf("\n%s: %llu MiB %s", label, done >> 20, rc == 0 ? "done" : "FAILED");
    return rc;
}

/**
 * The device path for a backup file: the file name is the partition name.
 * That is the only convention in this tool, and it is what makes a restore
 * safe -- you cannot silently write boot.img into recovery.
 *
 * This used to also require the name to be one of twelve hard-coded partitions.
 * Once a backup can contain any partition the picker offers, that list stops
 * being a safety check and starts being a bug: the set would hold a partition
 * the restore screen then refused to open.  What actually keeps this safe is
 * that the name has to be a real, writable node under /dev/block/by-name --
 * which every caller still checks -- so the only thing left to enforce here is
 * that the name is a plain identifier and cannot walk out of that directory.
 */
static int part_from_name(const char *name, char *out, size_t n)
{
    char stem[64];
    snprintf(stem, sizeof(stem), "%s", name);

    char *dot = strrchr(stem, '.');
    if (!dot || strcasecmp(dot, ".img") != 0)
        return -1;
    *dot = 0;
    if (!stem[0])
        return -1;
    for (const char *p = stem; *p; p++)
        if (!(isalnum((unsigned char)*p) || *p == '_' || *p == '-'))
            return -1;
    snprintf(out, n, "%s", stem);
    return 0;
}

static int part_path(const char *file, const char *dir, char *out, size_t n)
{
    (void)dir;
    char stem[64];
    if (part_from_name(file, stem, sizeof(stem)) != 0)
        return -1;
    snprintf(out, n, "/dev/block/by-name/%s", stem);
    return access(out, W_OK) == 0 ? 0 : -1;
}

/* Full path in, writable device node out.  Both the fixed lists and the file
 * browser end here, so there is one definition of "this file may be flashed". */
static int dev_for_file(const char *path, char *dev, size_t dn, char *part,
                        size_t pn)
{
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    if (part_from_name(base, part, pn) != 0)
        return -1;
    snprintf(dev, dn, "/dev/block/by-name/%s", part);
    return access(dev, W_OK) == 0 ? 0 : -1;
}

/* ---------------------------------------------------------------- child ops */
enum op { OP_BACKUP, OP_RESTORE, OP_FLASH, OP_WIPE,
          OP_FM_COPY, OP_FM_MOVE, OP_FM_DEL };
static enum op cur_op = OP_BACKUP;
static char cur_arg[256];
static char cur_arg2[256];

/* Shared by the button and the API, so the two cannot drift apart.
 *
 * Every run gets its own directory, named for the moment it started.  The old
 * shape wrote boot.img into one flat /data/backup and overwrote the previous
 * backup without ever saying so -- which is why "ordered by time" was not a
 * thing the restore screen could answer.  One directory per run makes the order
 * real, and makes a set something that can be deleted as a single thing. */
static void stamp_now(char *out, size_t n)
{
    time_t loc = (time_t)(epoch_now() + (long)tz_minutes() * 60);
    struct tm tm;
    if (gmtime_r(&loc, &tm))
        snprintf(out, n, "%04d%02d%02d-%02d%02d%02d", tm.tm_year + 1900,
                 tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    else
        snprintf(out, n, "%ld", (long)epoch_now());
}

/* One pass over /dev/block/by-name.  Sorted, because a picker whose rows move
 * between visits is a picker you mis-tap. */
static void parts_scan(void)
{
    part_n = 0;
    part_cur = -1;
    part_scroll = 0;
    parts_ready = 1;

    DIR *d = opendir("/dev/block/by-name");
    if (!d) {
        log_line("partitions: /dev/block/by-name: %s", strerror(errno));
        return;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL && part_n < PART_MAX) {
        if (e->d_name[0] == '.')
            continue;
        snprintf(part_names[part_n], sizeof(part_names[part_n]), "%s", e->d_name);
        part_n++;
    }
    closedir(d);

    for (int i = 1; i < part_n; i++) {
        char tmp[64];
        snprintf(tmp, sizeof(tmp), "%s", part_names[i]);
        int j = i - 1;
        while (j >= 0 && strcmp(part_names[j], tmp) > 0) {
            snprintf(part_names[j + 1], sizeof(part_names[j + 1]), "%s",
                     part_names[j]);
            j--;
        }
        snprintf(part_names[j + 1], sizeof(part_names[j + 1]), "%s", tmp);
    }

    /* boot/recovery/vendor are what the button has always copied, so the
     * default keeps doing exactly that and every other partition is opt-in. */
    for (int i = 0; i < part_n; i++)
        part_on[i] = strcmp(part_names[i], "boot") == 0 ||
                     strcmp(part_names[i], "recovery") == 0 ||
                     strcmp(part_names[i], "vendor") == 0;
}

static void parts_ensure(void)
{
    if (!parts_ready)
        parts_scan();
}

static int parts_selected(void)
{
    int n = 0;
    for (int i = 0; i < part_n; i++)
        n += part_on[i] ? 1 : 0;
    return n;
}

static int backup_all(void)
{
    if (mkdir("/data/backup", 0755) != 0 && errno != EEXIST) {
        log_line("backup: mkdir /data/backup: %s", strerror(errno));
        return -1;
    }

    parts_ensure();
    if (parts_selected() == 0) {
        /* Clearing every box means "nothing", not "fall back to the default".
         * A backup that quietly copies partitions the user unticked is worse
         * than one that refuses. */
        printf("backup: no partition selected");
        return -1;
    }

    char stamp[32];
    stamp_now(stamp, sizeof(stamp));

    char dir[160];
    for (int suffix = 0;; suffix++) {
        if (suffix == 0)
            snprintf(dir, sizeof(dir), "/data/backup/%s", stamp);
        else
            snprintf(dir, sizeof(dir), "/data/backup/%s-%d", stamp, suffix);
        if (mkdir(dir, 0755) == 0)
            break;
        if (errno != EEXIST || suffix > 8) {
            log_line("backup: mkdir %s: %s", dir, strerror(errno));
            return -1;
        }
    }

    int failed = 0, done = 0;
    for (int i = 0; i < part_n; i++) {
        if (!part_on[i])
            continue;
        char src[96], dst[256];
        snprintf(src, sizeof(src), "/dev/block/by-name/%s", part_names[i]);
        snprintf(dst, sizeof(dst), "%s/%s.img", dir, part_names[i]);
        if (copy_range(src, dst, part_names[i]) != 0) {
            failed++;
            unlink(dst);
        } else {
            done++;
        }
    }

    if (done == 0) {
        /* A set holding nothing is a row the user can do nothing with. */
        rmdir(dir);
        printf("backup: nothing copied");
        return -1;
    }
    log_line("backup: %d partition%s into %s", done, done == 1 ? "" : "s", dir);
    return failed ? -1 : 0;
}

static void op_backup(void)
{
    ensure_data();
    if (!data_writable()) {
        printf("backup: /data is not writable, nothing written");
        return;
    }
    if (backup_all() != 0) {
        printf("backup: at least one partition failed, see log");
        return;
    }
    printf("backup: finished");
}

static void op_restore(const char *file)
{
    char dev[128], part[64];
    if (dev_for_file(file, dev, sizeof(dev), part, sizeof(part)) != 0) {
        printf("restore: %s does not name a writable partition", file);
        return;
    }
    unsigned long long cap = 0;
    int dfd = open(dev, O_RDONLY);
    if (dfd >= 0) {
        if (ioctl(dfd, BLKGETSIZE64, &cap) != 0)
            cap = 0;
        close(dfd);
    }
    copy_image(file, dev, part, cap);
}

static void op_flash(const char *file, const char *part)
{
    char dev[128], derived[64];
    if (part && *part) {
        snprintf(dev, sizeof(dev), "/dev/block/by-name/%s", part);
    } else {
        /* The fixed list still has no picker, so the name is the only signal
         * there; the file browser sends the chosen partition explicitly. */
        if (dev_for_file(file, dev, sizeof(dev), derived, sizeof(derived)) != 0) {
            printf("flash: %s does not name a writable partition", file);
            return;
        }
        part = derived;
    }

    struct stat ds, ss;
    if (stat(dev, &ds) != 0 || !S_ISBLK(ds.st_mode)) {
        printf("flash: %s is not a block device (%s)", dev, strerror(errno));
        return;
    }
    if (stat(file, &ss) != 0 || !S_ISREG(ss.st_mode)) {
        printf("flash: %s is not a regular file", file);
        return;
    }

    /* A partition smaller than the image accepts bytes until it is full and
     * then fails, leaving a half-written partition.  Saying so up front is the
     * difference between a message and a brick.  The check moved into
     * copy_image because a sparse file's size on disk is not the size it
     * expands to, and only that number can be compared with the partition. */
    unsigned long long cap = 0;
    int dfd = open(dev, O_RDONLY);
    if (dfd >= 0) {
        if (ioctl(dfd, BLKGETSIZE64, &cap) != 0)
            cap = 0;
        close(dfd);
    }

    log_line("flash %s -> %s (%llu MiB on disk)", file, dev,
             (unsigned long long)ss.st_size >> 20);
    copy_image(file, dev, part, cap);
}

static void op_wipe(void)
{
    const char *mkfs = "/sbin/mke2fs_static";
    if (access(mkfs, X_OK) != 0) {
        printf("wipe: %s missing from the ramdisk", mkfs);
        return;
    }
    char *argv[] = {(char *)mkfs, "-t", "ext4", "-F",
                    "/dev/block/by-name/userdata", NULL};
    run("mke2fs", argv);
    printf("wipe: done");
}

static void op_fm_copy(void)
{
    ensure_data();
    if (data_mounted && (strncmp(cur_arg, "/data", 5) == 0 ||
                         strncmp(cur_arg2, "/data", 5) == 0))
        if (!data_writable())
            printf("copy: /data is not writable\n");
    int n = 0;
    int rc = copy_any(cur_arg, cur_arg2, &n);
    printf("copy: %d item%s %s", n, n == 1 ? "" : "s",
           rc == 0 ? "done" : "FAILED");
}

static void op_fm_move(void)
{
    ensure_data();
    if (data_mounted && (strncmp(cur_arg, "/data", 5) == 0 ||
                         strncmp(cur_arg2, "/data", 5) == 0))
        if (!data_writable())
            printf("move: /data is not writable\n");
    if (rename(cur_arg, cur_arg2) == 0) {
        printf("move: done");
        return;
    }
    int n = 0;
    int rc = copy_any(cur_arg, cur_arg2, &n);
    if (rc == 0 && rm_rf(cur_arg) != 0)
        rc = -1;
    printf("move: %d item%s %s", n, n == 1 ? "" : "s",
           rc == 0 ? "done" : "FAILED");
}

static void op_fm_del(void)
{
    ensure_data();
    if (data_mounted && strncmp(cur_arg, "/data", 5) == 0)
        if (!data_writable())
            printf("delete: /data is not writable\n");
    int rc = rm_rf(cur_arg);
    printf("delete: %s", rc == 0 ? "done" : "FAILED");
}

static void child_main(void)
{
    switch (cur_op) {
    case OP_BACKUP: op_backup(); break;
    case OP_RESTORE: op_restore(cur_arg); break;
    case OP_FLASH: op_flash(cur_arg, cur_arg2); break;
    case OP_WIPE: op_wipe(); break;
    case OP_FM_COPY: op_fm_copy(); break;
    case OP_FM_MOVE: op_fm_move(); break;
    case OP_FM_DEL: op_fm_del(); break;
    }
    fflush(stdout);
}

static void spawn2(enum op op, const char *name, const char *arg,
                   const char *arg2)
{
    cur_op = op;
    cur_arg[0] = 0;
    cur_arg2[0] = 0;
    if (arg)
        snprintf(cur_arg, sizeof(cur_arg), "%s", arg);
    if (arg2)
        snprintf(cur_arg2, sizeof(cur_arg2), "%s", arg2);

    int fds[2];
    if (pipe(fds) != 0) {
        log_line("pipe: %s", strerror(errno));
        return;
    }
    pid_t p = fork();
    if (p < 0) {
        log_line("fork: %s", strerror(errno));
        close(fds[0]); close(fds[1]);
        return;
    }
    if (p == 0) {
        close(fds[0]);
        dup2(fds[1], STDOUT_FILENO);
        dup2(fds[1], STDERR_FILENO);
        close(fds[1]);
        child_main();
        _exit(0);
    }
    close(fds[1]);
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    busy_pipe = fds[0];
    busy_pid = p;
    snprintf(busy_name, sizeof(busy_name), "%s", name);
    busy_accum[0] = 0;
    busy_spin = 0;
    /* Where to go back to when the child exits: the confirm screen is only
     * ever a detour, so it is the thing it covered that we return to.  An
     * operation that asked for the restore list says so instead. */
    busy_back = busy_to_list ? S_LIST
               : (screen == S_CONFIRM) ? confirm_back
                                       : screen;
    busy_to_list = 0;
    screen = S_BUSY;
}

static void spawn(enum op op, const char *name, const char *arg)
{
    spawn2(op, name, arg, NULL);
}

static void busy_pump(void)
{
    if (busy_pipe < 0)
        return;

    char buf[512];
    ssize_t n;
    int got = 0;
    while ((n = read(busy_pipe, buf, sizeof(buf) - 1)) > 0) {
        buf[n] = 0;
        got = 1;
        char *p = buf;
        char *nl;
        while ((nl = strchr(p, '\n')) != NULL) {
            *nl = 0;
            /* One progress report is many "\rNN%" chunks with no newline
             * between them; only the last chunk of a line is worth keeping, and
             * logging the rest would push everything else out of the panel. */
            char *seg = p;
            char *cr = strrchr(seg, '\r');
            if (cr)
                seg = cr + 1;
            if (*seg) {
                snprintf(busy_accum, sizeof(busy_accum), "%s", seg);
                log_line("%s", seg);
            }
            p = nl + 1;
        }
        if (*p) {
            char *cr = strrchr(p, '\r');
            snprintf(busy_accum, sizeof(busy_accum), "%s", cr ? cr + 1 : p);
        }
    }

    if (n == 0) {
        close(busy_pipe);
        busy_pipe = -1;
        int status = 0;
        waitpid(busy_pid, &status, 0);
        int rc = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        log_line("%s: %s", busy_name, rc == 0 ? "finished" : "FAILED");
        busy_pid = -1;
        /* Reload the screen the operation came from, so a delete or a copy
         * that just finished is visible without a second tap. */
        screen = busy_back;
        if (busy_back == S_LIST) {
            open_list(list_mode);
        } else if (busy_back == S_FILES) {
            fm_refresh();
        } else if (busy_back == S_BACKUP) {
            screen = S_BACKUP;
            draw_backup();
        } else {
            screen = S_MENU;
            draw_menu();
        }
    } else if (got) {
        draw_busy();
    }
    busy_spin++;
}

/* ------------------------------------------------------------- backup picker */
static int part_y(int i) { return LIST_TOP + i * (BTN_H + BTN_GAP); }

/* "Backup" used to mean exactly boot, recovery and vendor whether or not that
 * was what you wanted: nvram, tee1, secro and the rest were unreachable, and
 * the only way to copy one was a shell.  This screen is the list of what the
 * device actually has, with the old three pre-ticked so the default behaviour
 * is unchanged and everything else is opt-in. */
static char backup_sub[64];
static char backup_note[96];

static void draw_backup(void)
{
    parts_ensure();
    fb_clear(&fb, C_BG);
    snprintf(backup_sub, sizeof(backup_sub), "backup: %d of %d partitions",
             parts_selected(), part_n);
    draw_header(backup_sub);

    fb_fill(&fb, 0, 66, 110, 44, C_PANEL2);
    fb_text(&fb, 14, 80, "<back", C_ACCENT);
    fb_fill(&fb, 118, 66, 74, 44, C_PANEL2);
    fb_text(&fb, 136, 80, "all", C_ACCENT);
    fb_fill(&fb, 200, 66, 74, 44, C_PANEL2);
    fb_text(&fb, 212, 80, "none", C_ACCENT);

    if (part_scroll > 0) {
        fb_fill(&fb, fb.w - 140, 66, 48, 44, C_PANEL2);
        fb_text(&fb, fb.w - 124, 80, "^", C_ACCENT);
    }
    if (part_scroll + ROWS < part_n) {
        fb_fill(&fb, fb.w - 84, 66, 48, 44, C_PANEL2);
        fb_text(&fb, fb.w - 68, 80, "v", C_ACCENT);
    }

    for (int i = 0; i < ROWS; i++) {
        int idx = part_scroll + i;
        if (idx >= part_n)
            break;
        int y = part_y(i);
        int sel = idx == part_cur;
        fb_fill(&fb, 20, y, fb.w - 40, BTN_H, sel ? C_SEL : C_PANEL2);
        fb_rect(&fb, 20, y, fb.w - 40, BTN_H, sel ? C_ACCENT : C_PANEL2, 2);
        fb_text(&fb, 40, y + 26, part_on[idx] ? "[x]" : "[ ]",
                part_on[idx] ? C_OK : C_DIM);
        fb_text(&fb, 92, y + 26, part_names[idx], C_TEXT);
    }

    if (part_n == 0) {
        fb_text(&fb, 40, part_y(0) + 14, "(no partitions)", C_DIM);
        fb_text(&fb, 40, part_y(0) + 44, "cannot read /dev/block/by-name", C_WARN);
    }

    int can = parts_selected() > 0;
    fb_fill(&fb, 20, LIST_ACT_Y, fb.w - 40, LIST_ACT_H, can ? C_PANEL2 : C_PANEL);
    fb_rect(&fb, 20, LIST_ACT_Y, fb.w - 40, LIST_ACT_H, can ? C_ACCENT : C_PANEL, 2);
    char lbl[48];
    snprintf(lbl, sizeof(lbl), "Start backup (%d)", parts_selected());
    fb_text(&fb, 40, LIST_ACT_Y + 24, lbl, can ? C_TEXT : C_DIM);

    if (backup_note[0])
        fb_text(&fb, 20, 648, backup_note, C_WARN);

    fb_present(&fb);
}

static void start_backup(void)
{
    if (parts_selected() == 0) {
        /* The button is drawn disabled, but a tap still has to explain itself
         * rather than look like a dead pixel. */
        snprintf(backup_note, sizeof(backup_note), "tick at least one partition");
        draw_backup();
        return;
    }
    backup_note[0] = 0;
    log_line("backup: %d partition(s) selected", parts_selected());
    /* End on the restore list, where the set that was just written is already
     * at the top.  That is the whole point of naming a set by its time. */
    list_mode = L_RESTORE;
    busy_to_list = 1;
    spawn(OP_BACKUP, "Backup", NULL);
}

/* ------------------------------------------------------------- file manager */
/* Rooted at "/", not at one storage tree.  Two things people actually do in a
 * recovery -- put a file where the flasher will find it, and get rid of the 3
 * GiB of last night's failed download -- and both of them lived outside the one
 * directory this browser used to show.
 *
 * Three concessions to how Android presents storage:
 *   - /sdcard is an empty stub in this ramdisk, so the entry carries a target of
 *     /data/media/0 (/storage/emulated/0 when the ROM has one) and opens that
 *     instead.  A bind mount would need /data up before the listing exists.
 *   - an external card is mounted here, on demand, at /mnt/sd and exposed as
 *     "SD".  mmcblk0 is internal and is never a candidate.
 *   - /proc and /sys are listed nowhere.  They are virtual, enormous, and
 *     reading them from a file manager tells nobody anything useful.
 *
 * Mutations run in a child through the same busy screen as flashing: copying a
 * 1.8 GiB system.bin must not freeze the touch loop, and a delete that cannot
 * be interrupted mid-way should say so through the progress panel rather than
 * through a frozen screen. */

#define FM_MAX 96
#define FM_ACT_Y1 496
#define FM_ACT_H 58
#define FM_ACT_GAP 8
#define FM_ACT_X 20
#define FM_ACT_W 104

typedef struct {
    char name[80];
    int dir;
    int rank;      /* fixed entries above the real ones, in the order drawn */
    long long size;
    long long mt;
    char target[192]; /* non-empty: open this path instead of dir/name */
} fm_ent_t;

static fm_ent_t fm[FM_MAX];
static int fm_count, fm_sel = -1, fm_scroll;
static char fm_path[192] = "/";
static char fm_note[160];

/* One clipboard entry, and what pressing Paste would do with it. */
static char fm_clip[192];
static int fm_clip_mode; /* 0 none, 1 copy, 2 move */

static char sd_root[96];
static int sd_on;

static void fm_say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(fm_note, sizeof(fm_note), fmt, ap);
    va_end(ap);
    log_line("%s", fm_note);
}

static const char *path_base(const char *p)
{
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

static void path_parent(const char *p, char *out, size_t n)
{
    char tmp[192];
    snprintf(tmp, sizeof(tmp), "%s", p);
    if (strcmp(tmp, "/") == 0) {
        snprintf(out, n, "/");
        return;
    }
    char *s = strrchr(tmp, '/');
    if (!s || s == tmp) {
        snprintf(out, n, "/");
        return;
    }
    *s = 0;
    snprintf(out, n, "%s", tmp);
}

static void fm_join(const char *dir, const char *name, char *out, size_t n)
{
    if (strcmp(dir, "/") == 0)
        snprintf(out, n, "/%s", name);
    else
        snprintf(out, n, "%s/%s", dir, name);
}

static int rm_rf(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0)
        return -1;
    if (!S_ISDIR(st.st_mode))
        return unlink(path) == 0 ? 0 : -1;

    DIR *d = opendir(path);
    if (!d)
        return -1;
    int rc = 0;
    struct dirent *e;
    char child[320];
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
        if (rm_rf(child) != 0)
            rc = -1;
    }
    closedir(d);
    if (rmdir(path) != 0)
        rc = -1;
    return rc;
}

static int copy_file(const char *src, const char *dst, const char *label)
{
    int in = open(src, O_RDONLY);
    if (in < 0) {
        printf("copy %s: open: %s\n", label, strerror(errno));
        return -1;
    }
    struct stat st;
    unsigned long long total = 0;
    if (fstat(in, &st) == 0 && S_ISREG(st.st_mode))
        total = (unsigned long long)st.st_size;

    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
        printf("copy %s: create: %s\n", label, strerror(errno));
        close(in);
        return -1;
    }

    static unsigned char buf[128 * 1024];
    unsigned long long done = 0;
    int rc = 0;
    for (;;) {
        ssize_t n = read(in, buf, sizeof(buf));
        if (n < 0) {
            rc = -1;
            break;
        }
        if (n == 0)
            break;
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w <= 0) {
                rc = -1;
                break;
            }
            off += w;
        }
        if (rc)
            break;
        done += (unsigned long long)n;
        if (total)
            printf("\r%s %llu%%", label, done * 100 / total);
        else
            printf("\r%s %llu MiB", label, done >> 20);
        fflush(stdout);
    }
    close(in);
    if (rc == 0 && fsync(out) != 0)
        rc = -1;
    close(out);
    if (rc != 0)
        unlink(dst);
    printf("\n%s: %s", label, rc == 0 ? "done" : "FAILED");
    return rc;
}

/* Files and whole trees.  `count` exists so the caller can say "0 items" when a
 * directory turns out to be empty instead of reporting a silent success. */
static int copy_any(const char *src, const char *dst, int *count)
{
    struct stat st;
    if (lstat(src, &st) != 0) {
        printf("copy: %s: %s\n", src, strerror(errno));
        return -1;
    }
    if (!S_ISDIR(st.st_mode)) {
        (*count)++;
        return copy_file(src, dst, path_base(dst));
    }
    if (mkdir(dst, 0755) != 0 && errno != EEXIST) {
        printf("copy: mkdir %s: %s\n", dst, strerror(errno));
        return -1;
    }
    DIR *d = opendir(src);
    if (!d) {
        printf("copy: open %s: %s\n", src, strerror(errno));
        return -1;
    }
    int rc = 0;
    struct dirent *e;
    char s2[384], d2[384];
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        snprintf(s2, sizeof(s2), "%s/%s", src, e->d_name);
        snprintf(d2, sizeof(d2), "%s/%s", dst, e->d_name);
        if (copy_any(s2, d2, count) != 0)
            rc = -1;
    }
    closedir(d);
    return rc;
}

/* ------------------------------------------------------------ external card */
static int sd_try_mount(const char *dev)
{
    static const char *types[] = {"vfat", "exfat", "ext4", "f2fs"};
    (void)mkdir("/mnt", 0755);
    (void)mkdir("/mnt/sd", 0755);

    for (unsigned i = 0; i < sizeof(types) / sizeof(types[0]); i++)
        if (mount(dev, "/mnt/sd", types[i], 0, NULL) == 0) {
            log_line("sd: %s mounted at /mnt/sd (%s, rw)", dev, types[i]);
            return 0;
        }
    /* A card whose superblock was not cleanly closed still has readable data;
     * read-only is a usable answer where "failed to mount" is not. */
    for (unsigned i = 0; i < sizeof(types) / sizeof(types[0]); i++)
        if (mount(dev, "/mnt/sd", types[i], MS_RDONLY, NULL) == 0) {
            log_line("sd: %s mounted at /mnt/sd (%s, ro)", dev, types[i]);
            return 0;
        }
    return -1;
}

/* Only mmcblk1..9 and sda.. are candidates: mmcblk0 is the internal eMMC and
 * mounting it here would expose the whole device as a "card". */
static int sd_probe(void)
{
    if (sd_on)
        return 0;

    char cand[8][64];
    int n = 0;
    DIR *d = opendir("/dev/block");
    if (!d) {
        log_line("sd: no /dev/block: %s", strerror(errno));
        return -1;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL && n < 8) {
        const char *nm = e->d_name;
        int ok = 0;
        if (strncmp(nm, "mmcblk", 6) == 0 && nm[6] >= '1' && nm[6] <= '9')
            ok = 1;
        if (nm[0] == 's' && nm[1] == 'd' && nm[2] >= 'a' && nm[2] <= 'z')
            ok = 1;
        if (!ok)
            continue;
        snprintf(cand[n++], sizeof(cand[0]), "%s", nm);
    }
    closedir(d);

    for (int i = 0; i < n; i++) {
        char dev[96];
        snprintf(dev, sizeof(dev), "/dev/block/%s", cand[i]);
        if (sd_try_mount(dev) == 0) {
            snprintf(sd_root, sizeof(sd_root), "/mnt/sd");
            sd_on = 1;
            return 0;
        }
        log_line("sd: %s did not mount as any known filesystem", dev);
    }
    if (n == 0)
        log_line("sd: no removable block device in /dev/block");
    return -1;
}

/* Android's idea of "sdcard" is user 0's shared storage.  Which of the two
 * paths exists depends on the ROM, and in a recovery /storage is usually only a
 * stub, so the /data/media/0 form is the one that resolves. */
static void sdcard_target(char *out, size_t n)
{
    if (access("/storage/emulated/0", F_OK) == 0)
        snprintf(out, n, "/storage/emulated/0");
    else
        snprintf(out, n, "/data/media/0");
}

/* --------------------------------------------------------------- the listing */
static void fm_add(const char *name, int dir, int rank, const char *target,
                   long long size, long long mt)
{
    if (fm_count >= FM_MAX)
        return;
    fm_ent_t *e = &fm[fm_count++];
    snprintf(e->name, sizeof(e->name), "%s", name);
    e->dir = dir;
    e->rank = rank;
    e->size = size;
    e->mt = mt;
    e->target[0] = 0;
    if (target)
        snprintf(e->target, sizeof(e->target), "%s", target);
}

static int fm_cmp(const void *pa, const void *pb)
{
    const fm_ent_t *a = pa, *b = pb;
    if (a->rank != b->rank)
        return a->rank - b->rank;
    if (a->dir != b->dir)
        return b->dir - a->dir;
    return strcasecmp(a->name, b->name);
}

static void fm_full(int idx, char *out, size_t n)
{
    if (idx < 0 || idx >= fm_count) {
        snprintf(out, n, "%s", fm_path);
        return;
    }
    if (fm[idx].target[0])
        snprintf(out, n, "%s", fm[idx].target[0] ? fm[idx].target : fm_path);
    else
        fm_join(fm_path, fm[idx].name, out, n);
}

static void fm_open(const char *path)
{
    /* Refresh passes fm_path itself, so `path` and `fm_path` are the same
     * buffer.  snprintf with overlapping source and destination is undefined,
     * and glibc zeroes the destination before copying -- which left fm_path
     * empty, and every operation after that read and wrote "".  Copy through a
     * local so the caller can keep passing whatever it has. */
    char next[192];
    snprintf(next, sizeof(next), "%s", (path && *path) ? path : "/");
    snprintf(fm_path, sizeof(fm_path), "%s", next);
    fm_count = 0;
    fm_sel = -1;
    fm_scroll = 0;
    fm_note[0] = 0;

    /* Both of these are idempotent and cheap: the card probe returns at once
     * once it has succeeded, and /data is only mounted the first time. */
    if (strcmp(fm_path, "/") == 0 || strncmp(fm_path, "/data", 5) == 0)
        ensure_data();
    sd_probe();

    int at_root = strcmp(fm_path, "/") == 0;
    if (at_root) {
        char sc[192];
        sdcard_target(sc, sizeof(sc));
        /* rank starts above every real entry so the fixed rows cannot be
         * pushed down the list by a directory whose name sorts earlier. */
        fm_add("..", 1, 0, "/", 0, 0);
        fm_add("dev", 1, 1, "/dev", 0, 0);
        fm_add("data", 1, 2, "/data", 0, 0);
        fm_add("sdcard", 1, 3, sc, 0, 0);
        if (sd_on)
            fm_add("SD", 1, 4, sd_root, 0, 0);
    }

    DIR *d = opendir(fm_path);
    if (!d) {
        fm_say("cannot open %s: %s", fm_path, strerror(errno));
        return;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL && fm_count < FM_MAX) {
        if (e->d_name[0] == '.')
            continue;
        if (at_root) {
            if (strcmp(e->d_name, "proc") == 0 || strcmp(e->d_name, "sys") == 0 ||
                strcmp(e->d_name, "dev") == 0 || strcmp(e->d_name, "data") == 0 ||
                strcmp(e->d_name, "sdcard") == 0)
                continue;
        }
        char full[400];
        fm_join(fm_path, e->d_name, full, sizeof(full));
        struct stat st;
        if (stat(full, &st) != 0)
            continue;
        fm_add(e->d_name, S_ISDIR(st.st_mode), 8, NULL, (long long)st.st_size,
               (long long)st.st_mtime);
    }
    closedir(d);
    qsort(fm, (size_t)fm_count, sizeof(fm[0]), fm_cmp);
    log_line("browse %s: %d entries", fm_path, fm_count);
}

/* Re-read the directory that is already open.  Kept as its own function because
 * the busy handler calls it after a copy or a delete finishes, and it must not
 * depend on a path that the operation itself may have removed. */
static void fm_refresh(void)
{
    char keep[192];
    snprintf(keep, sizeof(keep), "%s", fm_path);
    fm_open(keep);
    draw_files();
}

static void draw_files(void)
{
    /* Ten actions in three rows.  Edit and Rename are here because a file
     * manager that can copy a file but not rename it sends the user to a
     * terminal for the one operation a rename is. */
    static const char *const acts[10] = {"Open", "Edit", "Rename", "Delete",
                                         "Copy", "Move", "Paste",  "Refresh",
                                         "New f", "New d"};

    fb_clear(&fb, C_BG);
    draw_header(fm_path);

    fb_fill(&fb, 0, 66, 110, 44, C_PANEL2);
    fb_text(&fb, 14, 80, "<back", C_ACCENT);
    fb_fill(&fb, 118, 66, 76, 44, C_PANEL2);
    fb_text(&fb, 130, 80, "<up", C_ACCENT);

    if (fm_scroll > 0) {
        fb_fill(&fb, fb.w - 140, 66, 48, 44, C_PANEL2);
        fb_text(&fb, fb.w - 124, 80, "^", C_ACCENT);
    }
    if (fm_scroll + ROWS < fm_count) {
        fb_fill(&fb, fb.w - 84, 66, 48, 44, C_PANEL2);
        fb_text(&fb, fb.w - 68, 80, "v", C_ACCENT);
    }

    for (int i = 0; i < ROWS; i++) {
        int idx = fm_scroll + i;
        int y = list_y(i);
        if (idx >= fm_count)
            break;
        int sel = idx == fm_sel;
        fb_fill(&fb, 20, y, fb.w - 40, BTN_H, sel ? C_SEL : C_PANEL2);
        fb_rect(&fb, 20, y, fb.w - 40, BTN_H, sel ? C_ACCENT : C_PANEL2, 2);

        char label[56];
        snprintf(label, sizeof(label), "%.44s%s", fm[idx].name,
                 fm[idx].dir ? "/" : "");
        fb_text(&fb, 40, y + 14, label, fm[idx].dir ? C_ACCENT : C_TEXT);

        char sub[96];
        if (fm[idx].target[0])
            snprintf(sub, sizeof(sub), "-> %.60s", fm[idx].target);
        else if (fm[idx].dir)
            snprintf(sub, sizeof(sub), "directory");
        else
            fmt_when(fm[idx].mt, fm[idx].size, sub, sizeof(sub));
        fb_text(&fb, 40, y + 44, sub, C_DIM);
    }
    if (fm_count == 0)
        fb_text(&fb, 40, list_y(0) + 14, "(empty)", C_DIM);

    int picked = fm_sel >= 0 && fm_sel < fm_count;
    int real = picked && !fm[fm_sel].target[0];
    int reg = real && !fm[fm_sel].dir;

    int can[10];
    can[0] = picked;
    can[1] = reg;
    can[2] = real;
    can[3] = real;
    can[4] = can[5] = real;
    can[6] = fm_clip_mode != 0;
    can[7] = 1;
    can[8] = can[9] = 1;

    for (int i = 0; i < 10; i++) {
        int x = FM_ACT_X + (i % 4) * (FM_ACT_W + FM_ACT_GAP);
        int y = FM_ACT_Y1 + (i / 4) * (FM_ACT_H + FM_ACT_GAP);
        fb_fill(&fb, x, y, FM_ACT_W, FM_ACT_H, can[i] ? C_PANEL2 : C_PANEL);
        fb_rect(&fb, x, y, FM_ACT_W, FM_ACT_H, can[i] ? C_ACCENT : C_PANEL, 2);
        fb_text(&fb, x + 14, y + 12, acts[i], can[i] ? C_TEXT : C_DIM);
        if (i == 6 && fm_clip_mode)
            fb_text(&fb, x + 14, y + 34,
                    fm_clip_mode == 1 ? "clip: copy" : "clip: move", C_DIM);
    }

    if (fm_note[0])
        fb_text(&fb, 20, 700, fm_note, C_WARN);
    fb_present(&fb);
}

/* Actions that operate on the selected row.  Kept apart from on_tap so the tap
 * handler stays a coordinate map and the decisions are readable in one place. */
static void fm_open_selected(void)
{
    if (fm_sel < 0 || fm_sel >= fm_count) {
        fm_say("select a row first");
        draw_files();
        return;
    }
    char full[400];
    fm_full(fm_sel, full, sizeof(full));
    if (fm[fm_sel].dir) {
        fm_open(full);
        draw_files();
        return;
    }

    /* The name no longer has to be the partition: the next screen asks which
     * partition this file goes to, which is the only reading that survives a
     * backup called 20261128-174300/recovery.img. */
    snprintf(flash_src, sizeof(flash_src), "%s", full);
    open_partlist();
}

static void fm_delete_selected(void)
{
    if (fm_sel < 0 || fm_sel >= fm_count) {
        fm_say("select a row first");
        draw_files();
        return;
    }
    char full[400];
    fm_full(fm_sel, full, sizeof(full));
    if (strcmp(full, "/") == 0) {
        fm_say("that is the root directory");
        draw_files();
        return;
    }
    snprintf(confirm_src, sizeof(confirm_src), "%s", full);
    confirm_op = CF_FM_DEL;
    confirm_back = S_FILES;
    snprintf(confirm_sub, sizeof(confirm_sub), "Delete this?");
    snprintf(confirm_file, sizeof(confirm_file), "%.60s", fm[fm_sel].name);
    snprintf(confirm_warn1, sizeof(confirm_warn1),
             fm[fm_sel].dir ? "The whole directory goes, file by file."
                            : "The file is unlinked immediately.");
    snprintf(confirm_warn2, sizeof(confirm_warn2), "There is no undo.");
    confirm_choice = 1;
    screen = S_CONFIRM;
    draw_confirm();
}

static void fm_paste(void)
{
    if (!fm_clip_mode) {
        fm_say("nothing on the clipboard: use Copy or Move first");
        draw_files();
        return;
    }
    char dest[400];
    fm_join(fm_path, path_base(fm_clip), dest, sizeof(dest));
    if (strcmp(dest, fm_clip) == 0) {
        fm_say("source and destination are the same path");
        draw_files();
        return;
    }
    /* Copying a directory into its own subtree would recurse until the card is
     * full, and the copy loop would be creating the entries it is walking. */
    size_t cl = strlen(fm_clip);
    struct stat cs;
    if (strcmp(fm_clip, "/") == 0 ||
        (stat(fm_clip, &cs) == 0 && S_ISDIR(cs.st_mode) &&
         strncmp(fm_path, fm_clip, cl) == 0 && fm_path[cl] == '/')) {
        fm_say("cannot paste a directory into itself");
        draw_files();
        return;
    }
    struct stat st;
    if (stat(dest, &st) == 0) {
        fm_say("%s already exists in this directory", path_base(fm_clip));
        draw_files();
        return;
    }
    spawn2(fm_clip_mode == 1 ? OP_FM_COPY : OP_FM_MOVE,
           fm_clip_mode == 1 ? "Copy" : "Move", fm_clip, dest);
}

static void fm_edit_selected(void)
{
    if (fm_sel < 0 || fm_sel >= fm_count) {
        fm_say("select a row first");
        draw_files();
        return;
    }
    if (fm[fm_sel].dir) {
        fm_say("%s is a directory", fm[fm_sel].name);
        draw_files();
        return;
    }
    if (fm[fm_sel].target[0]) {
        fm_say("%s is a shortcut, not a file here", fm[fm_sel].name);
        draw_files();
        return;
    }
    char full[400];
    fm_full(fm_sel, full, sizeof(full));
    edit_open(full);
}

static void fm_rename_selected(void)
{
    if (fm_sel < 0 || fm_sel >= fm_count) {
        fm_say("select a row first");
        draw_files();
        return;
    }
    if (fm[fm_sel].target[0]) {
        fm_say("%s is a shortcut; rename what it points at", fm[fm_sel].name);
        draw_files();
        return;
    }
    char full[400];
    fm_full(fm_sel, full, sizeof(full));
    snprintf(prompt_src, sizeof(prompt_src), "%s", full);
    snprintf(prompt_title, sizeof(prompt_title), "rename %.50s", fm[fm_sel].name);
    snprintf(prompt_sub, sizeof(prompt_sub), "a new name, no slashes");
    prompt_kind = 4;
    snprintf(prompt_buf, sizeof(prompt_buf), "%s", fm[fm_sel].name);
    prompt_len = (int)strlen(prompt_buf);
    screen = S_PROMPT;
    draw_prompt();
}

static void fm_act(int i)
{
    switch (i) {
    case 0:
        fm_open_selected();
        return;
    case 1:
        fm_edit_selected();
        return;
    case 2:
        fm_rename_selected();
        return;
    case 3:
        fm_delete_selected();
        return;
    case 4:
    case 5: {
        if (fm_sel < 0 || fm_sel >= fm_count) {
            fm_say("select a row first");
            draw_files();
            return;
        }
        fm_full(fm_sel, fm_clip, sizeof(fm_clip));
        fm_clip_mode = i == 4 ? 1 : 2;
        fm_say("%s %s - browse to a directory, then Paste",
               i == 4 ? "will copy" : "will move", fm[fm_sel].name);
        draw_files();
        return;
    }
    case 6:
        fm_paste();
        return;
    case 7:
        fm_open(fm_path);
        draw_files();
        return;
    case 8:
        snprintf(prompt_title, sizeof(prompt_title), "new file in %s", fm_path);
        snprintf(prompt_sub, sizeof(prompt_sub), "a name, no slashes");
        prompt_kind = 1;
        prompt_len = 0;
        prompt_buf[0] = 0;
        screen = S_PROMPT;
        draw_prompt();
        return;
    case 9:
        snprintf(prompt_title, sizeof(prompt_title), "new directory in %s", fm_path);
        snprintf(prompt_sub, sizeof(prompt_sub), "a name, no slashes");
        prompt_kind = 2;
        prompt_len = 0;
        prompt_buf[0] = 0;
        screen = S_PROMPT;
        draw_prompt();
        return;
    default:
        return;
    }
}

/* --------------------------------------------------------------- api glue */
static void dump_frame(const char *path);

static const char *screen_name(void)
{
    switch (screen) {
    case S_MENU: return "menu";
    case S_LIST: return "list";
    case S_CONFIRM: return "confirm";
    case S_BUSY: return "busy";
    case S_TERM: return "term";
    case S_PROMPT: return "prompt";
    case S_FILES: return "files";
    case S_BACKUP: return "backup";
    case S_EDIT: return "edit";
    case S_REBOOT: return "reboot";
    }
    return "?";
}

static void api_info(char *out, size_t n)
{
    char d[96];
    api_escape(d, sizeof(d), data_state);
    snprintf(out, n,
             "{\"version\":\"%s\",\"author\":\"%s\",\"data\":\"%s\","
             "\"screen\":\"%s\",\"pages\":%d,\"battery\":%d}",
             U1VER, AUTHOR, d, screen_name(), fb.pages, battery_pct(NULL));
}

static int api_ls(const char *path, char *out, size_t n, char *err, size_t en)
{
    DIR *d = opendir(path);
    if (!d) {
        snprintf(err, en, "%s", strerror(errno));
        return -1;
    }
    char ep[192];
    api_escape(ep, sizeof(ep), path);

    size_t u = 0;
    if (!api_add(out, n, &u, "{\"path\":\"%s\",\"entries\":[", ep)) {
        closedir(d);
        return -1;
    }

    int first = 1, count = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && count < 200) {
        if (strcmp(e->d_name, ".") == 0)
            continue;
        char full[400];
        snprintf(full, sizeof(full), "%s%s%s", path,
                 strcmp(path, "/") == 0 ? "" : "/", e->d_name);
        struct stat st;
        if (stat(full, &st) != 0)
            continue;
        int isdir = S_ISDIR(st.st_mode);
        char nm[128];
        api_escape(nm, sizeof(nm), e->d_name);
        char part[64];
        if (isdir || part_from_name(e->d_name, part, sizeof(part)) != 0)
            part[0] = 0;
        if (!api_add(out, n, &u,
                     "%s{\"name\":\"%s\",\"dir\":%s,\"size\":%lld,\"flash\":\"%s\"}",
                     first ? "" : ",", nm, isdir ? "true" : "false",
                     (long long)st.st_size, part))
            break;
        first = 0;
        count++;
    }
    closedir(d);
    api_add(out, n, &u, "],\"count\":%d}", count);
    return 0;
}

static int api_stat(const char *path, char *out, size_t n, char *err, size_t en)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        snprintf(err, en, "%s", strerror(errno));
        return -1;
    }
    char ep[192];
    api_escape(ep, sizeof(ep), path);

    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    char part[64];
    if (S_ISDIR(st.st_mode) || part_from_name(base, part, sizeof(part)) != 0)
        part[0] = 0;
    snprintf(out, n, "{\"path\":\"%s\",\"dir\":%s,\"size\":%lld,\"flash\":\"%s\"}",
             ep, S_ISDIR(st.st_mode) ? "true" : "false", (long long)st.st_size, part);
    return 0;
}

static int api_snapshot(char *out, size_t n, char *err, size_t en)
{
    dump_frame(API_SHOT);
    struct stat st;
    if (stat(API_SHOT, &st) != 0) {
        snprintf(err, en, "%s", strerror(errno));
        return -1;
    }
    snprintf(out, n, "{\"path\":\"%s\",\"bytes\":%lld,\"w\":%d,\"h\":%d}",
             API_SHOT, (long long)st.st_size, fb.w, fb.h);
    return 0;
}

static int api_backup(char *err, size_t en)
{
    ensure_data();
    if (!data_writable()) {
        snprintf(err, en, "/data is not writable (%s)", data_state);
        return -1;
    }
    parts_ensure();
    if (parts_selected() == 0) {
        snprintf(err, en, "no partition selected");
        return -1;
    }
    log_line("api: backup");
    if (backup_all() != 0) {
        snprintf(err, en, "at least one partition failed, see log");
        return -1;
    }
    return 0;
}

static int api_flash(const char *path, char *err, size_t en)
{
    char dev[128], part[64];
    if (dev_for_file(path, dev, sizeof(dev), part, sizeof(part)) != 0) {
        snprintf(err, en, "%s does not name a writable partition", path);
        return -1;
    }
    unsigned long long cap = 0;
    int dfd = open(dev, O_RDONLY);
    if (dfd >= 0) {
        if (ioctl(dfd, BLKGETSIZE64, &cap) != 0)
            cap = 0;
        close(dfd);
    }
    log_line("api: flash %s -> %s", path, dev);
    if (copy_image(path, dev, part, cap) != 0) {
        snprintf(err, en, "write to %s failed", dev);
        return -1;
    }
    return 0;
}

static void api_reboot(void)
{
    log_line("api: reboot into android");
    sync();
    reboot(RB_AUTOBOOT);
}

static void api_log(char *out, size_t n)
{
    size_t u = 0;
    api_add(out, n, &u, "{\"lines\":[");
    int shown = log_count < 24 ? log_count : 24;
    for (int i = 0; i < shown; i++) {
        int idx = (log_head - shown + i + LOG_LINES) % LOG_LINES;
        char e[200];
        api_escape(e, sizeof(e), logbuf[idx]);
        api_add(out, n, &u, "%s\"%s\"", i ? "," : "", e);
    }
    api_add(out, n, &u, "]}");
}

/* A tap from the host, queued for the main loop.  It is handled there and not
 * on the socket's thread because every UI action assumes it owns the screen:
 * serving a `tap` in the middle of a repaint would draw a half-built frame. */
static int pend_x = -1, pend_y;

static int api_tap(int x, int y, char *out, size_t n, char *err, size_t en)
{
    if (x < 0 || x >= fb.w || y < 0 || y >= fb.h) {
        snprintf(err, en, "(%d,%d) is outside %dx%d", x, y, fb.w, fb.h);
        return -1;
    }
    pend_x = x;
    pend_y = y;
    snprintf(out, n, "{\"queued\":true,\"x\":%d,\"y\":%d}", x, y);
    return 0;
}

static const api_host_t api_host = {
    api_info, api_ls, api_stat, api_snapshot,
    api_backup, api_flash, api_tap, api_input, api_enter, api_bs,
    api_reboot, api_log,
};

/* -------------------------------------------------------------------- input */
static int hit(int x, int y, int bx, int by, int bw, int bh)
{
    return x >= bx && x < bx + bw && y >= by && y < by + bh;
}

struct lrow {
    char name[128];
    long long mt;
    long long size;
    int count;
    int is_set;
};

/* Newest first: two runs are told apart by when they were taken, and the
 * directory name is that timestamp, so the name doubles as the tie-break. */
static int lrow_set_desc(const void *pa, const void *pb)
{
    const struct lrow *a = pa, *b = pb;
    if (a->mt != b->mt)
        return a->mt > b->mt ? -1 : 1;
    return -strcasecmp(a->name, b->name);
}

static int lrow_name_asc(const void *pa, const void *pb)
{
    return strcasecmp(((const struct lrow *)pa)->name,
                      ((const struct lrow *)pb)->name);
}

/* Total size and partition count of one backup set.  Reading the directory beats
 * keeping a manifest: a manifest can disagree with what is actually there, and
 * then the restore screen offers a file that does not exist. */
static int set_stats(const char *dir, int *count, long long *bytes)
{
    DIR *d = opendir(dir);
    if (!d)
        return -1;
    int n = 0;
    long long total = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        size_t len = strlen(e->d_name);
        if (e->d_name[0] == '.' || len < 5 ||
            strcasecmp(e->d_name + len - 4, ".img") != 0)
            continue;
        char full[320];
        snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(full, &st) == 0 && S_ISREG(st.st_mode)) {
            n++;
            total += (long long)st.st_size;
        }
    }
    closedir(d);
    *count = n;
    *bytes = total;
    return 0;
}

/* The restore screen: one row per backup run, newest first. */
static void open_restore_sets(void)
{
    list_mode = L_RESTORE;
    list_back_to_sets = 0;
    snprintf(list_dir, sizeof(list_dir), "/data/backup");
    list_count = 0;
    list_sel = -1;
    list_scroll = 0;
    list_note[0] = 0;

    ensure_data();
    if (!data_mounted) {
        snprintf(list_note, sizeof(list_note),
                 "/data is not mounted, so %s cannot exist", list_dir);
        log_line("%s: /data is not mounted", list_dir);
        screen = S_LIST;
        draw_list();
        return;
    }

    DIR *d = opendir(list_dir);
    if (!d) {
        /* A first boot has no /data/backup yet; that is not an error, it is
         * the "run Backup first" case the empty screen already explains. */
        if (errno != ENOENT) {
            snprintf(list_note, sizeof(list_note), "cannot open %s: %s", list_dir,
                     strerror(errno));
            log_line("%s: %s", list_dir, strerror(errno));
        }
        screen = S_LIST;
        draw_list();
        return;
    }

    static struct lrow rows[32];
    int n = 0, stale = 0, loose = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && n < 32) {
        if (e->d_name[0] == '.')
            continue;
        char full[320];
        snprintf(full, sizeof(full), "%s/%s", list_dir, e->d_name);
        struct stat st;
        if (stat(full, &st) != 0)
            continue;

        if (S_ISDIR(st.st_mode)) {
            int cnt = 0;
            long long bytes = 0;
            if (set_stats(full, &cnt, &bytes) != 0)
                continue;
            if (cnt == 0) {
                /* Left behind by a failed run.  Listing it offers a restore
                 * that can only fail, so it is counted and skipped. */
                stale++;
                continue;
            }
            rows[n].count = cnt;
            rows[n].size = bytes;
            rows[n].is_set = 1;
        } else if (S_ISREG(st.st_mode)) {
            /* A backup taken before sets existed: one .img per partition, flat
             * in /data/backup.  It is still restorable, so it is listed here
             * instead of being orphaned by an update. */
            size_t len = strlen(e->d_name);
            if (len < 5 || strcasecmp(e->d_name + len - 4, ".img") != 0)
                continue;
            char dst[96];
            if (part_path(e->d_name, list_dir, dst, sizeof(dst)) != 0)
                continue;
            rows[n].count = 1;
            rows[n].size = (long long)st.st_size;
            rows[n].is_set = 0;
            loose++;
        } else {
            continue;
        }

        snprintf(rows[n].name, sizeof(rows[n].name), "%s", e->d_name);
        rows[n].mt = (long long)st.st_mtime;
        n++;
    }
    closedir(d);

    qsort(rows, (size_t)n, sizeof(rows[0]), lrow_set_desc);

    for (int i = 0; i < n; i++) {
        if (rows[i].is_set)
            stamp_text(rows[i].name, list_files[i], sizeof(list_files[0]));
        else
            snprintf(list_files[i], sizeof(list_files[0]), "%s", rows[i].name);
        snprintf(list_entry[i], sizeof(list_entry[0]), "%s", rows[i].name);
        list_mtime[i] = rows[i].mt;
        list_size[i] = rows[i].size;
        list_items[i] = rows[i].count;
        list_is_set[i] = rows[i].is_set;
    }
    list_count = n;

    if (stale && n == 0)
        snprintf(list_note, sizeof(list_note),
                 "%d empty backup folder%s ignored", stale, stale == 1 ? "" : "s");

    log_line("backups: %d row%s (%d set%s, %d flat), newest first", n,
             n == 1 ? "" : "s", n - loose, (n - loose) == 1 ? "" : "s", loose);
    screen = S_LIST;
    draw_list();
}

/* One set opened: the images it actually holds. */
static void open_set(const char *dir)
{
    list_mode = L_ONE;
    list_back_to_sets = 1;
    snprintf(list_dir, sizeof(list_dir), "%s", dir);
    list_count = 0;
    list_sel = -1;
    list_scroll = 0;
    list_note[0] = 0;

    DIR *d = opendir(list_dir);
    if (!d) {
        if (errno == ENOENT) {
            open_restore_sets();
            return;
        }
        snprintf(list_note, sizeof(list_note), "cannot open %s: %s", list_dir,
                 strerror(errno));
        log_line("%s: %s", list_dir, strerror(errno));
        screen = S_LIST;
        draw_list();
        return;
    }

    static struct lrow rows[32];
    int n = 0, skipped = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && n < 32) {
        if (e->d_name[0] == '.')
            continue;
        size_t len = strlen(e->d_name);
        if (len < 5 || strcasecmp(e->d_name + len - 4, ".img") != 0)
            continue;
        /* Only a file that could actually be written.  Showing every .img and
         * refusing on the confirm screen is the same dead end as a button that
         * does nothing, one tap later. */
        char dst[96];
        if (part_path(e->d_name, list_dir, dst, sizeof(dst)) != 0) {
            skipped++;
            continue;
        }
        char full[320];
        snprintf(full, sizeof(full), "%s/%s", list_dir, e->d_name);
        struct stat st;
        long long mt = 0, sz = 0;
        if (stat(full, &st) == 0) {
            mt = (long long)st.st_mtime;
            sz = (long long)st.st_size;
        }
        snprintf(rows[n].name, sizeof(rows[n].name), "%s", e->d_name);
        rows[n].mt = mt;
        rows[n].size = sz;
        rows[n].count = 1;
        n++;
    }
    closedir(d);

    qsort(rows, (size_t)n, sizeof(rows[0]), lrow_name_asc);

    for (int i = 0; i < n; i++) {
        snprintf(list_files[i], sizeof(list_files[0]), "%s", rows[i].name);
        snprintf(list_entry[i], sizeof(list_entry[0]), "%s", rows[i].name);
        list_mtime[i] = rows[i].mt;
        list_size[i] = rows[i].size;
        list_items[i] = 1;
        list_is_set[i] = 0;
    }
    list_count = n;

    if (n == 0 && skipped == 0) {
        /* Everything in the set was just deleted.  An empty folder is not
         * worth a row on the screen above, so drop it and go back up.  When
         * something was skipped instead, the folder has images this build
         * cannot write -- that is worth showing, with the reason. */
        rmdir(list_dir);
        open_restore_sets();
        return;
    }
    if (skipped)
        snprintf(list_note, sizeof(list_note),
                 "%d image%s ignored: the name must match a writable partition",
                 skipped, skipped == 1 ? "" : "s");

    log_line("set %s: %d image%s", list_dir, n, n == 1 ? "" : "s");
    screen = S_LIST;
    draw_list();
}

/* The flash screen: everything adb pushed into /data/local/tmp. */
static void open_flash(void)
{
    list_mode = L_FLASH;
    list_back_to_sets = 0;
    snprintf(list_dir, sizeof(list_dir), "%s", "/data/local/tmp");
    list_count = 0;
    list_sel = -1;
    list_scroll = 0;
    list_note[0] = 0;

    /* Both lists live under /data: the backup directory and /data/local/tmp
     * (which is where adb push lands).  Restore used to be the only one that
     * mounted /data, so Flash on a fresh boot found no /data/local/tmp and the
     * tap did nothing at all.  Same mount, both entries. */
    ensure_data();

    if (!data_mounted) {
        snprintf(list_note, sizeof(list_note),
                 "/data is not mounted, so %s cannot exist", list_dir);
        log_line("%s: /data is not mounted", list_dir);
        screen = S_LIST;
        draw_list();
        return;
    }

    /* Android creates this on first boot; a recovery that has just mounted
     * /data from an empty image has not.  Creating it is what makes the hint
     * "adb push into /data/local/tmp" actionable. */
    if (mkdir(list_dir, 0771) != 0 && errno != EEXIST)
        log_line("%s: mkdir: %s", list_dir, strerror(errno));

    DIR *d = opendir(list_dir);
    if (!d) {
        snprintf(list_note, sizeof(list_note), "cannot open %s: %s", list_dir,
                 strerror(errno));
        log_line("%s: %s", list_dir, strerror(errno));
        screen = S_LIST;
        draw_list();
        return;
    }
    struct dirent *e;
    static struct lrow rows[32];
    int n = 0, skipped = 0;
    while ((e = readdir(d)) != NULL && n < 32) {
        if (e->d_name[0] == '.')
            continue;
        size_t len = strlen(e->d_name);
        if (len < 5 || strcasecmp(e->d_name + len - 4, ".img") != 0)
            continue;
        char dst[96];
        if (part_path(e->d_name, list_dir, dst, sizeof(dst)) != 0) {
            skipped++;
            continue;
        }
        char full[320];
        snprintf(full, sizeof(full), "%s/%s", list_dir, e->d_name);
        struct stat st;
        long long mt = 0, sz = 0;
        if (stat(full, &st) == 0) {
            mt = (long long)st.st_mtime;
            sz = (long long)st.st_size;
        }
        snprintf(rows[n].name, sizeof(rows[n].name), "%s", e->d_name);
        rows[n].mt = mt;
        rows[n].size = sz;
        rows[n].count = 1;
        n++;
    }
    closedir(d);

    qsort(rows, (size_t)n, sizeof(rows[0]), lrow_name_asc);

    for (int i = 0; i < n; i++) {
        snprintf(list_files[i], sizeof(list_files[0]), "%s", rows[i].name);
        snprintf(list_entry[i], sizeof(list_entry[0]), "%s", rows[i].name);
        list_mtime[i] = rows[i].mt;
        list_size[i] = rows[i].size;
        list_items[i] = 1;
        list_is_set[i] = 0;
    }
    list_count = n;

    if (skipped && list_count == 0)
        snprintf(list_note, sizeof(list_note),
                 "%d .img ignored: the name must be a partition (boot.img, recovery.img)",
                 skipped);

    log_line("list %s: %d image%s, ordered by name", list_dir, n, n == 1 ? "" : "s");
    screen = S_LIST;
    draw_list();
}

/* The destination picker.  Same rows as every other list, filled from
 * /dev/block/by-name rather than from a directory, because the thing being
 * chosen is a partition and the name it carries is what gets written. */
static void open_partlist(void)
{
    parts_ensure();

    list_mode = L_PART;
    list_back_to_sets = 0;
    snprintf(list_dir, sizeof(list_dir), "flash -> pick a partition");
    list_count = 0;
    list_sel = -1;
    list_scroll = 0;
    list_note[0] = 0;

    for (int i = 0; i < part_n && i < 32; i++) {
        snprintf(list_files[i], sizeof(list_files[i]), "%s", part_names[i]);
        snprintf(list_entry[i], sizeof(list_entry[i]), "%s", part_names[i]);
        char full[200];
        snprintf(full, sizeof(full), "/dev/block/by-name/%s", part_names[i]);
        struct stat st;
        if (stat(full, &st) == 0)
            list_size[i] = (long long)st.st_size;
        else
            list_size[i] = 0;
        list_mtime[i] = 0;
        list_items[i] = 1;
        list_is_set[i] = 0;
    }
    list_count = part_n;

    if (list_count == 0)
        snprintf(list_note, sizeof(list_note), "no writable partitions found");
    log_line("flash %s: %d partitions to choose from", flash_src, list_count);
    screen = S_LIST;
    draw_list();
}

static void open_list(enum list_mode mode)
{
    if (mode == L_RESTORE)
        open_restore_sets();
    else if (mode == L_ONE)
        open_set(list_dir);
    else
        open_flash();
}

/* The two buttons under the list act on the selected row, not on the row that
 * was just tapped: on a screen with no undo, that difference is the whole
 * safety margin. */
static void list_primary(void)
{
    if (list_sel < 0 || list_sel >= list_count) {
        snprintf(list_note, sizeof(list_note), "tap a row first");
        draw_list();
        return;
    }
    /* On the set level "act on this row" means open it -- restoring a whole
     * backup in one tap is not a thing this tool does, and the row is a folder
     * rather than an image.  A flat .img left by an older build is still a
     * file, so it goes straight to the restore confirm like any image. */
    if (list_mode == L_PART) {
        confirm_op = CF_FLASH;
        confirm_back = S_LIST;
        snprintf(confirm_src, sizeof(confirm_src), "%s", flash_src);
        snprintf(confirm_part, sizeof(confirm_part), "%s", list_entry[list_sel]);
        log_line("flash plan: %s -> %s", flash_src, confirm_part);
        snprintf(confirm_sub, sizeof(confirm_sub), "Flash to %s?",
                 list_entry[list_sel]);
        snprintf(confirm_file, sizeof(confirm_file), "%.60s", flash_src);
        snprintf(confirm_warn1, sizeof(confirm_warn1),
                 "The whole partition is overwritten.");
        snprintf(confirm_warn2, sizeof(confirm_warn2), "There is no undo.");
        confirm_choice = 1;
        screen = S_CONFIRM;
        draw_confirm();
        return;
    }
    if (list_mode == L_RESTORE && list_is_set[list_sel]) {
        char path[320];
        snprintf(path, sizeof(path), "%s/%s", list_dir, list_entry[list_sel]);
        open_set(path);
        return;
    }
    snprintf(confirm_src, sizeof(confirm_src), "%s/%s", list_dir, list_entry[list_sel]);
    confirm_part[0] = 0;
    if (list_mode == L_FLASH)
        (void)part_from_name(list_entry[list_sel], confirm_part,
                             sizeof(confirm_part));
    confirm_op = list_mode == L_FLASH ? CF_FLASH : CF_RESTORE;
    confirm_back = S_LIST;
    snprintf(confirm_sub, sizeof(confirm_sub), "%s",
             list_mode == L_FLASH ? "Flash this image?" : "Restore this image?");
    snprintf(confirm_file, sizeof(confirm_file), "%.60s", list_files[list_sel]);
    snprintf(confirm_warn1, sizeof(confirm_warn1), "This writes raw bytes to flash.");
    snprintf(confirm_warn2, sizeof(confirm_warn2), "There is no undo.");
    confirm_choice = 1;
    screen = S_CONFIRM;
    draw_confirm();
}

static void list_delete(void)
{
    if (list_sel < 0 || list_sel >= list_count) {
        snprintf(list_note, sizeof(list_note), "tap a row first");
        draw_list();
        return;
    }
    snprintf(confirm_src, sizeof(confirm_src), "%s/%s", list_dir, list_entry[list_sel]);
    confirm_op = CF_FM_DEL;
    confirm_back = S_LIST;
    /* On the set level the row is a folder, and "delete this backup" means the
     * whole folder -- which is the only reading of the button that is useful.
     * rm_rf already walks a directory, so the child needs no new op. */
    int whole = list_mode == L_RESTORE && list_is_set[list_sel];
    snprintf(confirm_sub, sizeof(confirm_sub), "%s",
             whole ? "Delete this whole backup?" : "Delete this image?");
    snprintf(confirm_file, sizeof(confirm_file), "%.60s", list_files[list_sel]);
    snprintf(confirm_warn1, sizeof(confirm_warn1),
             whole ? "Every partition in this backup is removed."
                   : "The file is unlinked immediately.");
    snprintf(confirm_warn2, sizeof(confirm_warn2), "There is no undo.");
    confirm_choice = 1;
    screen = S_CONFIRM;
    draw_confirm();
}

static void back_from_confirm(void)
{
    if (confirm_back == S_FILES) {
        screen = S_FILES;
        draw_files();
    } else if (confirm_back == S_LIST) {
        screen = S_LIST;
        draw_list();
    } else {
        screen = S_MENU;
        draw_menu();
    }
}

static void on_tap(int x, int y)
{
    if (screen == S_MENU) {
        for (int i = 0; i < MENU_N; i++) {
            if (!hit(x, y, 20, menu_y(i), fb.w - 40, BTN_H))
                continue;
            switch (i) {
            case 0:
                backup_note[0] = 0;
                parts_ensure();
                screen = S_BACKUP;
                draw_backup();
                break;
            case 1:
                open_list(L_RESTORE);
                break;
            case 2:
                ensure_data();
                fm_open(data_mounted ? "/data/local/tmp" : "/");
                fm_say("pick the .img to flash");
                screen = S_FILES;
                draw_files();
                break;
            case 3:
                fm_open("/");
                screen = S_FILES;
                draw_files();
                break;
            case 4:
                prompt_kind = 3; /* a shell line, not a file name */
                snprintf(prompt_title, sizeof(prompt_title), "shell");
                snprintf(prompt_sub, sizeof(prompt_sub), "cwd %s", term_cwd);
                prompt_len = 0;
                prompt_buf[0] = 0;
                screen = S_TERM;
                draw_term();
                break;
            case 5:
                confirm_op = CF_WIPE;
                confirm_src[0] = 0;
                confirm_back = S_MENU;
                snprintf(confirm_sub, sizeof(confirm_sub), "Wipe /data?");
                snprintf(confirm_file, sizeof(confirm_file), "userdata");
                confirm_choice = 1;
                screen = S_CONFIRM;
                draw_confirm();
                break;
            case 6:
                screen = S_REBOOT;
                draw_reboot();
                break;
            }
            return;
        }
        return;
    }

    if (screen == S_BACKUP) {
        if (hit(x, y, 0, 66, 110, 44)) {
            screen = S_MENU;
            draw_menu();
            return;
        }
        if (hit(x, y, 118, 66, 74, 44)) {
            for (int i = 0; i < part_n; i++)
                part_on[i] = 1;
            backup_note[0] = 0;
            draw_backup();
            return;
        }
        if (hit(x, y, 200, 66, 74, 44)) {
            for (int i = 0; i < part_n; i++)
                part_on[i] = 0;
            backup_note[0] = 0;
            draw_backup();
            return;
        }
        if (part_scroll > 0 && hit(x, y, fb.w - 140, 66, 48, 44)) {
            part_scroll--;
            draw_backup();
            return;
        }
        if (part_scroll + ROWS < part_n && hit(x, y, fb.w - 84, 66, 48, 44)) {
            part_scroll++;
            draw_backup();
            return;
        }
        if (hit(x, y, 20, LIST_ACT_Y, fb.w - 40, LIST_ACT_H)) {
            start_backup();
            return;
        }
        for (int i = 0; i < ROWS; i++) {
            int idx = part_scroll + i;
            if (idx >= part_n)
                break;
            if (!hit(x, y, 20, part_y(i), fb.w - 40, BTN_H))
                continue;
            /* A tick is its own action, not a selection to be confirmed: the
             * row already shows what is going to happen. */
            part_on[idx] = !part_on[idx];
            part_cur = idx;
            backup_note[0] = 0;
            draw_backup();
            return;
        }
        return;
    }

    if (screen == S_FILES) {
        if (hit(x, y, 0, 66, 110, 44)) {
            screen = S_MENU;
            draw_menu();
            return;
        }
        if (hit(x, y, 118, 66, 76, 44)) {
            char parent[192];
            path_parent(fm_path, parent, sizeof(parent));
            fm_open(parent);
            draw_files();
            return;
        }
        if (fm_scroll > 0 && hit(x, y, fb.w - 140, 66, 48, 44)) {
            fm_scroll--;
            draw_files();
            return;
        }
        if (fm_scroll + ROWS < fm_count && hit(x, y, fb.w - 84, 66, 48, 44)) {
            fm_scroll++;
            draw_files();
            return;
        }
        for (int i = 0; i < 10; i++) {
            int bx = FM_ACT_X + (i % 4) * (FM_ACT_W + FM_ACT_GAP);
            int by = FM_ACT_Y1 + (i / 4) * (FM_ACT_H + FM_ACT_GAP);
            if (hit(x, y, bx, by, FM_ACT_W, FM_ACT_H)) {
                fm_act(i);
                return;
            }
        }
        for (int i = 0; i < ROWS; i++) {
            int idx = fm_scroll + i;
            if (idx >= fm_count)
                break;
            if (!hit(x, y, 20, list_y(i), fb.w - 40, BTN_H))
                continue;
            if (fm_sel != idx) {
                fm_sel = idx;
                fm_say("selected %s - Open, or tap it again", fm[idx].name);
                draw_files();
                return;
            }
            fm_open_selected();
            return;
        }
        return;
    }

    if (screen == S_LIST) {
        if (hit(x, y, 0, 66, 110, 44)) {
            if (list_mode == L_PART) {
                screen = S_FILES;
                draw_files();
            } else if (list_back_to_sets)
                open_restore_sets();
            else {
                screen = S_MENU;
                draw_menu();
            }
            return;
        }
        if (list_scroll > 0 && hit(x, y, fb.w - 140, 66, 48, 44)) {
            list_scroll--;
            draw_list();
            return;
        }
        if (list_scroll + ROWS < list_count && hit(x, y, fb.w - 84, 66, 48, 44)) {
            list_scroll++;
            draw_list();
            return;
        }
        if (hit(x, y, LIST_ACT_X1, LIST_ACT_Y, LIST_ACT_W, LIST_ACT_H)) {
            list_primary();
            return;
        }
        if (hit(x, y, LIST_ACT_X2, LIST_ACT_Y, LIST_ACT_W, LIST_ACT_H)) {
            list_delete();
            return;
        }
        for (int i = 0; i < ROWS; i++) {
            int idx = list_scroll + i;
            if (idx >= list_count)
                break;
            if (!hit(x, y, 20, list_y(i), fb.w - 40, BTN_H))
                continue;
            list_sel = idx;
            draw_list();
            return;
        }
        return;
    }

    if (screen == S_TERM) {
        int kb_top = fb.h - kbd_height();
        if (hit(x, y, 0, 66, 110, 44)) {
            screen = S_MENU;
            draw_menu();
            return;
        }
        if (y >= kb_top) {
            kbd_shell_key(kbd_tap(x, y, kb_top, kb_shift, kb_page));
            return;
        }
        return;
    }

    if (screen == S_PROMPT) {
        int kb_top = fb.h - kbd_height();
        if (hit(x, y, 20, 330, fb.w - 40, BTN_H)) {
            prompt_commit();
            return;
        }
        if (hit(x, y, 20, 330 + BTN_H + BTN_GAP, fb.w - 40, BTN_H)) {
            screen = S_FILES;
            fm_say("cancelled");
            draw_files();
            return;
        }
        if (y >= kb_top) {
            kbd_apply(kbd_tap(x, y, kb_top, kb_shift, kb_page));
            return;
        }
        return;
    }

    if (screen == S_EDIT) {
        int kb_top = fb.h - kbd_height();
        if (hit(x, y, 12, 66, 100, 36)) {
            screen = S_FILES;
            if (ed_dirty)
                fm_say("closed with unsaved changes");
            fm_refresh();
            return;
        }
        for (int i = 0; i < 4; i++)
            if (hit(x, y, 20 + i * 112, 110, 104, 30)) {
                edit_tool(i);
                return;
            }
        for (int i = 0; i < 4; i++)
            if (hit(x, y, 20 + i * 112, 146, 104, 30)) {
                edit_move(i);
                return;
            }
        if (y >= kb_top) {
            edit_key(kbd_tap(x, y, kb_top, kb_shift, kb_page));
            return;
        }
        if (y >= ED_TOP && y < ED_TOP + ED_ROWS * 16) {
            int li = ed_top + (y - ED_TOP) / 16;
            if (li >= 0 && li < ed_n) {
                ed_cy = li;
                ed_cx = (int)strlen(ed_line[li]);
                draw_edit();
            }
            return;
        }
        return;
    }

    if (screen == S_REBOOT) {
        if (hit(x, y, 12, 66, 100, 36)) {
            screen = S_MENU;
            draw_menu();
            return;
        }
        for (int i = 0; i < 5; i++) {
            int by = 130 + i * (BTN_H + BTN_GAP);
            if (hit(x, y, 20, by, fb.w - 40, BTN_H)) {
                rb_go(i);
                return;
            }
        }
        return;
    }

    if (screen == S_CONFIRM) {
        for (int i = 0; i < 2; i++) {
            int by = 270 + i * (BTN_H + BTN_GAP);
            if (!hit(x, y, 20, by, fb.w - 40, BTN_H))
                continue;
            confirm_choice = i;
            if (i == 1) {
                back_from_confirm();
                return;
            }
            switch (confirm_op) {
            case CF_WIPE: spawn(OP_WIPE, "Wipe", NULL); break;
            case CF_RESTORE: spawn(OP_RESTORE, "Restore", confirm_src); break;
            case CF_FLASH:
                spawn2(OP_FLASH, "Flash", confirm_src, confirm_part);
                break;
            case CF_FM_DEL: spawn(OP_FM_DEL, "Delete", confirm_src); break;
            }
            return;
        }
    }
}

/* The driver's own view of the panel, logged once.  `virtual_size` is where the
 * three pages come from and `pan` says whether the scanout can be steered at
 * all; without those two facts the difference between "the driver ignored the
 * pageflip" and "we never asked" is invisible. */
static void dump_fb_sysfs(void)
{
    static const char *const attrs[] = {
        "virtual_size", "stride", "bpp", "blank", "pan", "mode",
        "rotate", "name", "double_buffering",
    };
    for (size_t i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++) {
        char path[128], buf[128];
        snprintf(path, sizeof(path), "/sys/class/graphics/fb0/%s", attrs[i]);
        if (read_line(path, buf, sizeof(buf)) >= 0)
            log_line("sysfs fb0/%s = %s", attrs[i], buf);
        else
            log_line("sysfs fb0/%s absent", attrs[i]);
    }
}

/* A recovery whose screen is unreadable has no other way to say what it drew.
 *
 * It reads the page the scanout is pointed at, not the back buffer: the back
 * buffer is the intention, and the two differ exactly when the display path is
 * what is broken.  `fb0/pan` is logged alongside it so the dump can be tied to
 * the offset the driver reports rather than to our bookkeeping.
 */
static void dump_frame(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return;
    (void)chmod(path, 0644);

    size_t pitch = (size_t)fb.w * 4;
    size_t page_len = (size_t)fb.h * (size_t)fb.stride;
    const uint8_t *src = fb.map + page_len * (size_t)fb.cur_page;
    size_t total = 0;
    for (int y = 0; y < fb.h; y++) {
        ssize_t w = write(fd, src + (size_t)y * (size_t)fb.stride, pitch);
        if (w != (ssize_t)pitch)
            break;
        total += (size_t)w;
    }
    close(fd);

    char pan[64] = "?";
    (void)read_line("/sys/class/graphics/fb0/pan", pan, sizeof(pan));
    log_line("frame %s page %d fb0/pan=%s (%zu bytes, %dx%d)", path,
             fb.cur_page, pan, total, fb.w, fb.h);
}


/* --------------------------------------------------------- the shell itself */
/* A terminal with no keyboard and no /system/bin/sh.  The line arrives from the
 * API, and the commands are builtins rather than a shell: `ls` is opendir, `cp`
 * is read/write, `mount` is mount(2).  That is enough to do the three things a
 * recovery shell is actually opened for -- look, move a file into place, and
 * remount /data read-write -- without shipping a shell binary this ramdisk does
 * not have. */

#define TERM_LINES 96
#define TERM_COLS  58
static char term_lines[TERM_LINES][TERM_COLS];
static int term_head, term_used;

static void term_push(const char *line)
{
    snprintf(term_lines[term_head], TERM_COLS, "%s", line);
    term_head = (term_head + 1) % TERM_LINES;
    if (term_used < TERM_LINES)
        term_used++;
}

/* Wrap instead of truncating: the useful half of a strerror message is often on
 * the second line, and a terminal that hides it cannot be used to debug. */
static void term_put(const char *s)
{
    size_t len = strlen(s);
    if (len == 0) {
        term_push("");
        return;
    }
    while (len > 0) {
        size_t take = len > TERM_COLS - 1 ? TERM_COLS - 1 : len;
        char chunk[TERM_COLS];
        memcpy(chunk, s, take);
        chunk[take] = 0;
        term_push(chunk);
        s += take;
        len -= take;
    }
}

static void term_fmt(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    term_put(line);
}

static void term_abs(const char *arg, char *out, size_t n)
{
    if (arg[0] == '/')
        snprintf(out, n, "%s", arg);
    else if (strcmp(term_cwd, "/") == 0)
        snprintf(out, n, "/%s", arg);
    else
        snprintf(out, n, "%s/%s", term_cwd, arg);
}

static int file_copy(const char *src, const char *dst)
{
    int in = open(src, O_RDONLY);
    if (in < 0)
        return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
        close(in);
        return -1;
    }
    char buf[65536];
    int rc = 0;
    ssize_t r;
    while ((r = read(in, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < r) {
            ssize_t w = write(out, buf + off, (size_t)(r - off));
            if (w <= 0) {
                rc = -1;
                break;
            }
            off += w;
        }
        if (rc)
            break;
    }
    close(in);
    close(out);
    return rc;
}

/* A destination that is a directory takes the source's base name, the way cp
 * does; anything else is the file name. */
static void dst_join(const char *dst, const char *src, char *out, size_t n)
{
    struct stat st;
    if (stat(dst, &st) == 0 && S_ISDIR(st.st_mode))
        snprintf(out, n, "%s/%s", dst, path_base(src));
    else
        snprintf(out, n, "%s", dst);
}

static void term_ls(const char *arg)
{
    char path[200];
    if (arg && arg[0])
        term_abs(arg, path, sizeof(path));
    else
        snprintf(path, sizeof(path), "%s", term_cwd);

    DIR *d = opendir(path);
    if (!d) {
        term_fmt("ls: %s: %s", path, strerror(errno));
        return;
    }
    term_fmt("ls %s", path);
    struct dirent *e;
    int shown = 0;
    while ((e = readdir(d)) != NULL && shown < 200) {
        if (strcmp(e->d_name, ".") == 0)
            continue;
        char full[400];
        snprintf(full, sizeof(full), "%s/%s", path, e->d_name);
        struct stat st;
        if (lstat(full, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode))
            term_fmt("  d %s/", e->d_name);
        else if (S_ISLNK(st.st_mode))
            term_fmt("  l %s", e->d_name);
        else
            term_fmt("  f %-26s %lld", e->d_name, (long long)st.st_size);
        shown++;
    }
    closedir(d);
    if (shown == 0)
        term_put("  (empty)");
}

static void term_cat(const char *arg)
{
    char path[200];
    term_abs(arg, path, sizeof(path));
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        term_fmt("cat: %s: %s", path, strerror(errno));
        return;
    }
    char buf[512];
    ssize_t r;
    int lines = 0;
    while ((r = read(fd, buf, sizeof(buf) - 1)) > 0 && lines < 30) {
        buf[r] = 0;
        char *save = NULL;
        char *l = strtok_r(buf, "\n", &save);
        while (l && lines < 30) {
            term_put(l);
            lines++;
            l = strtok_r(NULL, "\n", &save);
        }
    }
    close(fd);
    if (lines >= 30)
        term_put("  ... truncated at 30 lines");
}

static void term_rm(const char *arg, int recursive)
{
    char path[200];
    term_abs(arg, path, sizeof(path));
    if (strcmp(path, "/") == 0 || strcmp(path, "/data") == 0) {
        term_fmt("rm: refusing %s", path);
        return;
    }
    struct stat st;
    if (lstat(path, &st) != 0) {
        term_fmt("rm: %s: %s", path, strerror(errno));
        return;
    }
    int rc;
    if (S_ISDIR(st.st_mode)) {
        rc = recursive ? rm_rf(path) : rmdir(path);
    } else {
        rc = unlink(path);
    }
    term_fmt("rm %s%s: %s", recursive ? "-r " : "", path,
             rc == 0 ? "ok" : strerror(errno));
}

static void term_run(const char *line)
{
    char work[256];
    snprintf(work, sizeof(work), "%s", line);

    char *argv[8];
    int argc = 0;
    char *save = NULL;
    for (char *t = strtok_r(work, " ", &save); t && argc < 8;
         t = strtok_r(NULL, " ", &save))
        argv[argc++] = t;
    if (argc == 0)
        return;

    const char *c = argv[0];

    if (strcmp(c, "help") == 0 || strcmp(c, "?") == 0) {
        term_put("builtins:");
        term_put("  ls [dir]   cat f      cd d      pwd");
        term_put("  mkdir d    touch f    rm [-r] p");
        term_put("  cp s d     mv s d     mounts    free");
        term_put("  log        sync       id        uname");
        term_put("  clear      reboot     back");
        term_put("text arrives with: input <text>, then enter");
        return;
    }
    if (strcmp(c, "pwd") == 0) {
        term_put(term_cwd);
        return;
    }
    if (strcmp(c, "cd") == 0) {
        char path[200];
        if (argc < 2)
            snprintf(path, sizeof(path), "/");
        else
            term_abs(argv[1], path, sizeof(path));
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
            term_fmt("cd: %s: not a directory", path);
            return;
        }
        snprintf(term_cwd, sizeof(term_cwd), "%s", path);
        return;
    }
    if (strcmp(c, "ls") == 0) {
        term_ls(argc > 1 ? argv[1] : NULL);
        return;
    }
    if (strcmp(c, "cat") == 0) {
        if (argc < 2) {
            term_put("cat: need a file");
            return;
        }
        term_cat(argv[1]);
        return;
    }
    if (strcmp(c, "echo") == 0) {
        char out[200] = "";
        for (int i = 1; i < argc; i++) {
            if (i > 1)
                strncat(out, " ", sizeof(out) - strlen(out) - 2);
            strncat(out, argv[i], sizeof(out) - strlen(out) - 2);
        }
        term_put(out);
        return;
    }
    if (strcmp(c, "touch") == 0) {
        char path[200];
        if (argc < 2) {
            term_put("touch: need a file");
            return;
        }
        term_abs(argv[1], path, sizeof(path));
        int fd = open(path, O_WRONLY | O_CREAT, 0644);
        if (fd < 0)
            term_fmt("touch: %s: %s", path, strerror(errno));
        else {
            close(fd);
            term_fmt("touch %s: ok", path);
        }
        return;
    }
    if (strcmp(c, "mkdir") == 0) {
        char path[200];
        if (argc < 2) {
            term_put("mkdir: need a directory");
            return;
        }
        term_abs(argv[1], path, sizeof(path));
        if (mkdir(path, 0755) != 0)
            term_fmt("mkdir: %s: %s", path, strerror(errno));
        else
            term_fmt("mkdir %s: ok", path);
        return;
    }
    if (strcmp(c, "rm") == 0) {
        int rec = 0, i = 1;
        if (argc > 1 && strcmp(argv[1], "-r") == 0) {
            rec = 1;
            i = 2;
        }
        if (i >= argc) {
            term_put("rm: need a path");
            return;
        }
        term_rm(argv[i], rec);
        return;
    }
    if (strcmp(c, "cp") == 0 || strcmp(c, "mv") == 0) {
        if (argc < 3) {
            term_fmt("%s: need source and destination", c);
            return;
        }
        char src[200], dst[200], real[260];
        term_abs(argv[1], src, sizeof(src));
        term_abs(argv[2], dst, sizeof(dst));
        dst_join(dst, src, real, sizeof(real));
        if (strcmp(c, "mv") == 0 && rename(src, real) == 0) {
            term_fmt("mv %s -> %s: ok", src, real);
            return;
        }
        if (file_copy(src, real) != 0) {
            term_fmt("%s: %s: %s", c, src, strerror(errno));
            return;
        }
        term_fmt("%s %s -> %s: ok", c, src, real);
        if (strcmp(c, "mv") == 0)
            unlink(src);
        return;
    }
    if (strcmp(c, "mounts") == 0) {
        int fd = open("/proc/mounts", O_RDONLY);
        if (fd < 0) {
            term_fmt("mounts: %s", strerror(errno));
            return;
        }
        char buf[2048];
        ssize_t r = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (r <= 0) {
            term_put("mounts: empty");
            return;
        }
        buf[r] = 0;
        char *save2 = NULL;
        int shown = 0;
        for (char *l = strtok_r(buf, "\n", &save2); l && shown < 40;
             l = strtok_r(NULL, "\n", &save2)) {
            term_put(l);
            shown++;
        }
        return;
    }
    if (strcmp(c, "free") == 0) {
        int fd = open("/proc/meminfo", O_RDONLY);
        if (fd < 0) {
            term_fmt("free: %s", strerror(errno));
            return;
        }
        char buf[400];
        ssize_t r = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (r <= 0) {
            term_put("free: empty");
            return;
        }
        buf[r] = 0;
        char *save3 = NULL;
        int shown = 0;
        for (char *l = strtok_r(buf, "\n", &save3); l && shown < 3;
             l = strtok_r(NULL, "\n", &save3)) {
            term_put(l);
            shown++;
        }
        return;
    }
    if (strcmp(c, "log") == 0) {
        int shown = term_used < 10 ? term_used : 10;
        (void)shown;
        int n = log_head < 10 ? log_head : 10;
        for (int i = 0; i < n; i++) {
            int idx = (log_head - n + i + LOG_LINES) % LOG_LINES;
            term_put(logbuf[idx]);
        }
        return;
    }
    if (strcmp(c, "sync") == 0) {
        sync();
        term_put("sync: ok");
        return;
    }
    if (strcmp(c, "id") == 0) {
        term_fmt("uid=%d gid=%d", (int)getuid(), (int)getgid());
        return;
    }
    if (strcmp(c, "uname") == 0) {
        struct utsname u;
        if (uname(&u) == 0)
            term_fmt("%s %s %s", u.sysname, u.release, u.machine);
        else
            term_fmt("uname: %s", strerror(errno));
        return;
    }
    if (strcmp(c, "clear") == 0) {
        term_head = 0;
        term_used = 0;
        return;
    }
    if (strcmp(c, "reboot") == 0) {
        term_put("rebooting");
        draw_term();
        sync();
        reboot(RB_AUTOBOOT);
        return;
    }
    if (strcmp(c, "back") == 0 || strcmp(c, "exit") == 0) {
        screen = S_MENU;
        draw_menu();
        return;
    }
    term_fmt("no such command: %s (try help)", c);
}


/* ------------------------------------------------------------- a real shell */
/* The builtins below exist so the panel still says something useful when there
 * is no shell to run.  What makes the terminal a terminal is /system/bin/sh in a
 * child process with pipes for stdin and stdout: one long-lived process, so `cd`
 * persists, `a | b` is a pipeline, and globbing and redirection are the shell's
 * job rather than a table in here. */
static pid_t sh_pid = -1;
static int sh_in = -1, sh_out = -1;
static char sh_path[96];

static int have_shell(void)
{
    return sh_pid > 0 && sh_in >= 0 && sh_out >= 0;
}

/* /system is not mounted by this recovery: it is not needed to boot one, and the
 * stock ramdisk only mounts it for `recoveryonly` entries.  It is needed to find
 * `sh`, so it is mounted read-only, and only when the first command runs.
 *
 * The first version of this looked only in /dev/block/by-name, which is built
 * from the fstab: the recovery fstab lists system as `recoveryonly`, so the
 * directory has no `system` entry on this device and the whole thing silently
 * found nothing.  The partition does exist; nothing names it.  So it is found by
 * content instead -- mount read-only, look for a shell, unmount and move on.
 * That logic lives in sysroot.c and is unit-tested on the host; what stays here
 * is the syscall side. */
/* A by-name entry is a symlink into /dev/block, and on this device the target
 * was never created: ueventd makes nodes for the partitions the fstab names, and
 * the recovery fstab names system only as `recoveryonly`.  So the mount fails
 * with ENOENT and the partition looks absent while the kernel knows exactly
 * where it is.  /sys/class/block/<name>/dev has the numbers; mknod makes the
 * path the kernel already believes in. */
static int sr_prepare_node(const char *dev, void *ctx)
{
    (void)ctx;
    struct stat st;
    if (stat(dev, &st) == 0)
        return 0;

    const char *base = strrchr(dev, '/');
    base = base ? base + 1 : dev;
    char sysfs[SR_PATH_MAX + 32], buf[64];
    snprintf(sysfs, sizeof(sysfs), "/sys/class/block/%.100s/dev", base);
    int fd = open(sysfs, O_RDONLY);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    buf[n] = 0;

    unsigned maj, min;
    if (sr_parse_devid(buf, &maj, &min) != 0)
        return -1;

    char dir[SR_PATH_MAX];
    snprintf(dir, sizeof(dir), "%.190s", dev);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = 0;
        mkdir(dir, 0755);
    }
    if (mknod(dev, S_IFBLK | 0600, makedev(maj, min)) != 0 && errno != EEXIST)
        return -1;
    log_line("sysroot: made %s (%u:%u) from sysfs", dev, maj, min);
    return 0;
}

static int sr_do_mount(const char *dev, const char *mnt, void *ctx)
{
    (void)ctx;
    if (mount(dev, mnt, "ext4", MS_RDONLY, NULL) == 0)
        return 0;
    int first = errno;
    /* A ported ROM may have pushed a f2fs image into the system slot.  Trying the
     * second type costs a failed mount, and only when the first one failed. */
    if (mount(dev, mnt, "f2fs", MS_RDONLY, NULL) == 0)
        return 0;
    errno = first;
    return -1;
}

static int sr_do_umount(const char *mnt, void *ctx)
{
    (void)ctx;
    return umount2(mnt, MNT_DETACH);
}

static int sr_probe_system(const char *mnt, void *ctx)
{
    (void)ctx;
    char p[SR_PATH_MAX + 16];
    snprintf(p, sizeof(p), "%s/bin/sh", mnt);
    if (access(p, X_OK) == 0)
        return 1;
    /* A system image without a shell is not useful here, but build.prop proves
     * the partition is the right one, which is worth a line in the log. */
    snprintf(p, sizeof(p), "%s/build.prop", mnt);
    return access(p, F_OK) == 0;
}

static int system_tried;

static void ensure_system(void)
{
    if (access("/system/bin/sh", X_OK) == 0)
        return;
    mkdir("/system", 0755);
    if (system_tried)
        return; /* one attempt per boot: a failed scan is not going to start working */
    system_tried = 1;

    static const struct sr_dir dirs[] = {
        {"/dev/block/by-name", sr_want_system},
        {"/dev/block/platform/mtk-msdc.0/11230000.msdc0/by-name", sr_want_system},
        {"/dev/block/platform/bootdevice/by-name", sr_want_system},
        {"/dev/block", sr_want_block},
    };
    char cands[64][SR_PATH_MAX];
    size_t n = sr_candidates(dirs, sizeof(dirs) / sizeof(dirs[0]), cands, 64);
    log_line("shell: %zu candidate partition(s) for /system", n);

    struct sr_ops ops = {sr_prepare_node, sr_do_mount, sr_do_umount, sr_probe_system, NULL};
    char chosen[SR_PATH_MAX];
    if (sr_mount_first(cands, n, "/system", &ops, chosen, sizeof(chosen), log_line) == 0) {
        log_line("shell: /system from %s", chosen);
        return;
    }
    log_line("shell: /system not found; terminal falls back to builtins");
}


/* A pty, because a shell that cannot see a terminal turns its own line editing
 * off and stops echoing: typing would then be invisible until enter.  The pipes
 * below stay as the fallback for a kernel with no devpts. */
static int pty_master(int *slave_out)
{
    if (access("/dev/ptmx", F_OK) != 0) {
        mkdir("/dev/pts", 0755);
        (void)mount("devpts", "/dev/pts", "devpts", 0, "mode=0620");
        if (mknod("/dev/ptmx", S_IFCHR | 0666, makedev(5, 2)) != 0 && errno != EEXIST)
            log_line("shell: mknod ptmx: %s", strerror(errno));
    }
    int m = open("/dev/ptmx", O_RDWR | O_NOCTTY);
    if (m < 0)
        return -1;
    if (grantpt(m) != 0 || unlockpt(m) != 0) {
        close(m);
        return -1;
    }
    const char *name = ptsname(m);
    if (!name) {
        close(m);
        return -1;
    }
    int s = open(name, O_RDWR | O_NOCTTY);
    if (s < 0) {
        close(m);
        return -1;
    }
    *slave_out = s;
    return m;
}

static int shell_spawn(void)
{
    if (have_shell())
        return 0;

    ensure_system();

    static const char *const cands[] = {"/system/bin/sh", "/system/xbin/sh",
                                        "/sbin/sh", "/vendor/bin/sh"};
    sh_path[0] = 0;
    for (size_t i = 0; i < sizeof(cands) / sizeof(cands[0]); i++) {
        if (access(cands[i], X_OK) == 0) {
            snprintf(sh_path, sizeof(sh_path), "%s", cands[i]);
            break;
        }
    }
    if (!sh_path[0]) {
        log_line("shell: no sh found, builtins only");
        return -1;
    }

    int pin[2], pout[2];
    int slave = -1;
    int master = pty_master(&slave);
    int use_pty = master >= 0;

    if (!use_pty && (pipe(pin) != 0 || pipe(pout) != 0)) {
        log_line("shell: pipe: %s", strerror(errno));
        return -1;
    }

    pid_t p = fork();
    if (p < 0) {
        log_line("shell: fork: %s", strerror(errno));
        return -1;
    }
    if (p == 0) {
        setsid();
        /* The child inherits this.  PATH is the point of mounting /system at
         * all: without it `ls` is not found even though it is sitting in
         * /system/bin, and the shell reads as broken instead of empty-handed.
         * TERM is what makes the shell do line editing through the pty. */
        setenv("PATH", "/system/bin:/system/xbin:/vendor/bin:/sbin:/bin", 1);
        setenv("TERM", "vt100", 1);
        setenv("HOME", "/data", 1);
        setenv("PS1", "$ ", 1);
        if (use_pty) {            (void)ioctl(slave, TIOCSCTTY, 0);
            dup2(slave, 0);
            dup2(slave, 1);
            dup2(slave, 2);
            close(slave);
            close(master);
            execl(sh_path, "sh", "-i", (char *)NULL);
        } else {
            dup2(pin[0], 0);
            dup2(pout[1], 1);
            dup2(pout[1], 2);
            close(pin[0]);
            close(pin[1]);
            close(pout[0]);
            close(pout[1]);
            execl(sh_path, "sh", "-s", (char *)NULL);
        }
        _exit(127);
    }

    if (use_pty) {
        close(slave);
        sh_in = sh_out = master;
        log_line("shell: pty master fd %d", master);
    } else {
        close(pin[0]);
        close(pout[1]);
        sh_in = pin[1];
        sh_out = pout[0];
        log_line("shell: pipes (no devpts)");
    }
    (void)fcntl(sh_out, F_SETFL, O_NONBLOCK);
    sh_pid = p;
    log_line("shell: %s running as pid %d", sh_path, (int)p);
    return 0;
}

/* Every keystroke goes to the shell as it is typed, so the shell's own echo and
 * line editing are what the user sees.  Nothing is buffered here. */
static void shell_write_raw(const char *s, size_t n)
{
    if (!have_shell() || sh_in < 0)
        return;
    (void)!write(sh_in, s, n);
}

static void shell_send(const char *line)
{
    if (!have_shell())
        return;
    char buf[PROMPT_MAX + 4];
    int n = snprintf(buf, sizeof(buf), "%s\n", line);
    if (n > 0)
        (void)!write(sh_in, buf, (size_t)n);
}

/* Drawn by the main loop, not by the writer: the child writes whenever it likes,
 * and a repaint from inside a read would race the screen. */
static void shell_poll(void)
{
    if (sh_out < 0)
        return;

    static char acc[512];
    static size_t used;
    char buf[512];
    int got = 0;

    for (;;) {
        ssize_t r = read(sh_out, buf, sizeof(buf));
        if (r <= 0)
            break;
        got = 1;
        for (ssize_t i = 0; i < r; i++) {
            unsigned char c = (unsigned char)buf[i];
            if (c == '\r')
                continue;
            if (c == '\n') {
                acc[used] = 0;
                term_put(acc);
                used = 0;
                continue;
            }
            if (c == 0x1b) { /* ANSI: drop the whole sequence, the panel has no colours */
                while (i + 1 < r && !((unsigned char)buf[i + 1] >= 0x40 &&
                                      (unsigned char)buf[i + 1] <= 0x7e))
                    i++;
                if (i + 1 < r)
                    i++;
                continue;
            }
            if (c == 0x08) { /* backspace: erase the last drawn character */
                if (used > 0)
                    used--;
                continue;
            }
            if (c == 0x08) { /* backspace: erase the last drawn character */
                if (used > 0)
                    used--;
                continue;
            }
            if (c < 0x20 && c != '\t')
                continue;
            if (used + 1 < sizeof(acc))
                acc[used++] = (char)c;
        }
        if (r < (ssize_t)sizeof(buf))
            break;
    }

    if (used) {
        acc[used] = 0;
        term_put(acc);
        used = 0;
    }
    if (got && screen == S_TERM)
        draw_term();
}


/* ------------------------------------------------------------------ editor
 * A text editor sized to the hardware that is actually here.  The on-screen
 * keyboard has no arrow keys, so the cursor moves by buttons and the characters
 * come from the same keyboard the shell uses.  The buffer is fixed and the file
 * is read whole; a file over ED_BYTES is refused rather than truncated, because
 * "saved" over half a config file is worse than "too big".
 */

static void ed_say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(ed_note, sizeof(ed_note), fmt, ap);
    va_end(ap);
    log_line("%s", ed_note);
}

static void edit_open(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        fm_say("cannot edit %s: %s", path, strerror(errno));
        draw_files();
        return;
    }
    if ((long long)st.st_size > ED_BYTES) {
        fm_say("%s is %lld KiB - too big to edit here", path,
               (long long)st.st_size >> 10);
        draw_files();
        return;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fm_say("open %s: %s", path, strerror(errno));
        draw_files();
        return;
    }
    static char buf[ED_BYTES];
    ssize_t got = read(fd, buf, sizeof(buf));
    close(fd);
    if (got < 0) {
        fm_say("read %s: %s", path, strerror(errno));
        draw_files();
        return;
    }
    /* A NUL byte means this is not text.  Drawing it would be a lie about the
     * file, and saving it back would corrupt it. */
    for (ssize_t i = 0; i < got; i++) {
        if (buf[i] == 0) {
            fm_say("%s looks binary", path);
            draw_files();
            return;
        }
    }

    ed_n = 0;
    ed_top = 0;
    ed_cy = 0;
    ed_cx = 0;
    ed_dirty = 0;
    int start = 0;
    for (ssize_t i = 0; i <= got; i++) {
        if (i < got && buf[i] != '\n')
            continue;
        if (ed_n < ED_LINES) {
            ssize_t len = i - start;
            while (len > 0 && (buf[start + len - 1] == '\r'))
                len--;
            /* A line wider than the editor cannot be shown, but truncating it
             * here would not be a display decision: edit_save() writes these
             * buffers back, so a truncated line would be saved truncated.  A
             * refusal is the only outcome that cannot lose data. */
            if (len > ED_COLS - 1) {
                fm_say("%s line %d is %ld columns; the editor fits %d",
                       path_base(path), ed_n + 1, (long)len, ED_COLS - 1);
                draw_files();
                return;
            }
            memcpy(ed_line[ed_n], buf + start, (size_t)len);
            ed_line[ed_n][len] = 0;
            ed_n++;
        }
        start = (int)i + 1;
    }
    /* A file ending in a newline split into a trailing empty line; that line is
     * a real line only if the file has content after the last newline. */
    if (ed_n > 1 && ed_line[ed_n - 1][0] == 0 && got > 0 && buf[got - 1] == '\n')
        ed_n--;

    snprintf(ed_path, sizeof(ed_path), "%s", path);
    ed_say("editing %s: %d lines", path_base(path), ed_n);
    screen = S_EDIT;
    draw_edit();
}

static int ed_can_edit(void)
{
    if (data_mounted && strncmp(ed_path, "/data", 5) == 0 && !data_writable())
        return 0;
    return 1;
}

static void edit_save(void)
{
    if (!ed_can_edit()) {
        ed_say("save: /data is read-only, nothing written");
        draw_edit();
        return;
    }
    int fd = open(ed_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        ed_say("save: %s: %s", strerror(errno), ed_path);
        draw_edit();
        return;
    }
    long long total = 0;
    for (int i = 0; i < ed_n; i++) {
        size_t len = strlen(ed_line[i]);
        if (len && write(fd, ed_line[i], len) != (ssize_t)len) {
            close(fd);
            ed_say("save: short write");
            draw_edit();
            return;
        }
        if (write(fd, "\n", 1) != 1) {
            close(fd);
            ed_say("save: short write");
            draw_edit();
            return;
        }
        total += (long long)len + 1;
    }
    close(fd);
    ed_dirty = 0;
    ed_say("saved %s (%d lines, %lld bytes)", path_base(ed_path), ed_n, total);
    log_line("edit: wrote %s (%d lines, %lld bytes)", ed_path, ed_n, total);
    draw_edit();
}

static void edit_insert_line(void)
{
    if (ed_n >= ED_LINES) {
        ed_say("no room for another line");
        draw_edit();
        return;
    }
    memmove(ed_line[ed_cy + 1], ed_line[ed_cy],
            (size_t)(ed_n - ed_cy) * sizeof(ed_line[0]));
    ed_line[ed_cy + 1][0] = 0;
    ed_n++;
    ed_cy++;
    ed_cx = 0;
    ed_dirty = 1;
    draw_edit();
}

static void edit_delete_line(void)
{
    if (ed_n <= 1) {
        ed_line[0][0] = 0;
        ed_cy = ed_cx = 0;
        ed_dirty = 1;
        draw_edit();
        return;
    }
    memmove(ed_line[ed_cy], ed_line[ed_cy + 1],
            (size_t)(ed_n - ed_cy - 1) * sizeof(ed_line[0]));
    ed_n--;
    if (ed_cy >= ed_n)
        ed_cy = ed_n - 1;
    ed_cx = 0;
    ed_dirty = 1;
    draw_edit();
}

static void edit_tool(int i)
{
    switch (i) {
    case 0: edit_save(); return;
    case 1:
        screen = S_FILES;
        if (ed_dirty)
            fm_say("closed with unsaved changes");
        else
            fm_say("%s unchanged", path_base(ed_path));
        fm_refresh();
        return;
    case 2: edit_insert_line(); return;
    case 3: edit_delete_line(); return;
    default: return;
    }
}

static void edit_move(int i)
{
    int len = (int)strlen(ed_line[ed_cy]);
    switch (i) {
    case 0:
        if (ed_cx > 0)
            ed_cx--;
        else if (ed_cy > 0) {
            ed_cy--;
            ed_cx = (int)strlen(ed_line[ed_cy]);
        }
        break;
    case 1:
        if (ed_cx < len)
            ed_cx++;
        else if (ed_cy + 1 < ed_n) {
            ed_cy++;
            ed_cx = 0;
        }
        break;
    case 2:
        if (ed_cy > 0) {
            ed_cy--;
            len = (int)strlen(ed_line[ed_cy]);
            if (ed_cx > len)
                ed_cx = len;
        }
        break;
    case 3:
        if (ed_cy + 1 < ed_n) {
            ed_cy++;
            len = (int)strlen(ed_line[ed_cy]);
            if (ed_cx > len)
                ed_cx = len;
        }
        break;
    default:
        break;
    }
    draw_edit();
}

static void edit_key(int code)
{
    if (code == 0)
        return;
    if (code == K_SHIFT) {
        kb_shift = !kb_shift;
        draw_edit();
        return;
    }
    if (code == K_PAGE) {
        kb_page = (kb_page + 1) % 3;
        kb_shift = 0;
        draw_edit();
        return;
    }

    char *ln = ed_line[ed_cy];
    int len = (int)strlen(ln);
    if (ed_cx > len)
        ed_cx = len;

    if (code == K_BS) {
        if (ed_cx > 0) {
            memmove(ln + ed_cx - 1, ln + ed_cx, (size_t)(len - ed_cx) + 1);
            ed_cx--;
            ed_dirty = 1;
        }
    } else if (code == K_ENTER) {
        if (ed_n >= ED_LINES) {
            ed_say("no room for another line");
            draw_edit();
            return;
        }
        memmove(ed_line[ed_cy + 1], ed_line[ed_cy],
                (size_t)(ed_n - ed_cy) * sizeof(ed_line[0]));
        ed_n++;
        snprintf(ed_line[ed_cy + 1], ED_COLS, "%s", ln + ed_cx);
        ln[ed_cx] = 0;
        ed_cy++;
        ed_cx = 0;
        ed_dirty = 1;
    } else if (code >= 32 && code < 127) {
        if (len < ED_COLS - 1) {
            memmove(ln + ed_cx + 1, ln + ed_cx, (size_t)(len - ed_cx) + 1);
            ln[ed_cx] = (char)code;
            ed_cx++;
            ed_dirty = 1;
        }
    }
    draw_edit();
}

static void draw_edit(void)
{
    fb_clear(&fb, C_BG);
    char sub[160];
    snprintf(sub, sizeof(sub), "%s%s", path_base(ed_path), ed_dirty ? " *" : "");
    draw_header(sub);

    fb_fill(&fb, 12, 66, 100, 36, C_PANEL2);
    fb_text(&fb, 24, 76, "<back", C_ACCENT);

    static const char *const t1[4] = {"Save", "Close", "Ins line", "Del line"};
    static const char *const t2[4] = {"<", ">", "^", "v"};
    for (int i = 0; i < 4; i++) {
        int x = 20 + i * 112;
        fb_fill(&fb, x, 110, 104, 30, i == 0 && ed_dirty ? C_SEL : C_PANEL2);
        fb_rect(&fb, x, 110, 104, 30, C_ACCENT, 1);
        fb_text(&fb, x + 12, 118, t1[i], C_TEXT);
    }
    for (int i = 0; i < 4; i++) {
        int x = 20 + i * 112;
        fb_fill(&fb, x, 146, 104, 30, C_PANEL2);
        fb_rect(&fb, x, 146, 104, 30, C_PANEL2, 1);
        fb_text(&fb, x + 46, 154, t2[i], C_ACCENT);
    }

    if (ed_cy < ed_top)
        ed_top = ed_cy;
    if (ed_cy >= ed_top + ED_ROWS)
        ed_top = ed_cy - ED_ROWS + 1;

    for (int i = 0; i < ED_ROWS; i++) {
        int li = ed_top + i;
        if (li >= ed_n)
            break;
        int y = ED_TOP + i * 16;
        if (li == ed_cy)
            fb_fill(&fb, 0, y - 2, fb.w, 18, C_SEL);
        char num[16];
        snprintf(num, sizeof(num), "%3d", li + 1);
        fb_text(&fb, 4, y, num, C_DIM);
        fb_text(&fb, 40, y, ed_line[li], C_TEXT);
    }
    if (ed_n == 0)
        fb_text(&fb, 40, ED_TOP, "(empty)", C_DIM);

    /* The caret is a bar under the character cell, because a filled block over
     * a glyph at this size hides the glyph. */
    {
        int y = ED_TOP + (ed_cy - ed_top) * 16;
        int cx = 40 + ed_cx * 8;
        if (cx < fb.w - 8)
            fb_fill(&fb, cx, y + 14, 8, 2, C_ACCENT);
    }

    fb_text(&fb, 12, 584, ed_note, C_DIM);
    kbd_draw(&fb, fb.h - kbd_height(), kb_shift, kb_page);
    fb_present(&fb);
}

/* ------------------------------------------------------------------ reboot
 * reboot(2) carries a string in RESTART2, which is the interface Android's own
 * `reboot bootloader` uses; LK on this SoC understands "recovery" and
 * "bootloader".  "download" is what the MTK BROM/flash tool expects.  Each one
 * is logged before the syscall, so a mode that does nothing still leaves a trace
 * of what was asked for.
 */
#define RB_MAGIC1 0xfee1dead
#define RB_MAGIC2 672274793
#define RB_RESTART2 0xA1B2C3D4

static const char *const rb_label[5] = {"System (Android)", "Recovery",
                                        "Bootloader (fastboot)",
                                        "Download mode (BROM)", "Power off"};
static const char *const rb_hint[5] = {"boot the installed ROM",
                                       "back into this recovery",
                                       "fastboot, then `fastboot devices`",
                                       "for SP Flash Tool / mtkclient",
                                       "shut the device down"};

static void rb_named(const char *target)
{
    log_line("reboot: %s", target);
    sync();
    (void)syscall(SYS_reboot, RB_MAGIC1, RB_MAGIC2, RB_RESTART2, target);
    /* Falling through means the kernel refused the string.  Say so: a button
     * that silently does nothing is indistinguishable from a dead panel. */
    int e = errno;
    log_line("reboot %s refused: %s", target, strerror(e));
    fb_clear(&fb, C_BG);
    fb_text_center(&fb, fb.h / 2 - 16, "reboot refused", C_ERR);
    fb_text_center(&fb, fb.h / 2 + 12, strerror(e), C_DIM);
    fb_present(&fb);
}

static void rb_go(int which)
{
    switch (which) {
    case 0:
        log_line("reboot: system");
        sync();
        reboot(RB_AUTOBOOT);
        break;
    case 1: rb_named("recovery"); break;
    case 2: rb_named("bootloader"); break;
    case 3: rb_named("download"); break;
    case 4:
        log_line("reboot: poweroff");
        sync();
        reboot(RB_POWER_OFF);
        break;
    default:
        break;
    }
}

static void draw_reboot(void)
{
    fb_clear(&fb, C_BG);
    draw_header("reboot");

    fb_fill(&fb, 12, 66, 100, 36, C_PANEL2);
    fb_text(&fb, 24, 76, "<back", C_ACCENT);

    for (int i = 0; i < 5; i++) {
        int y = 130 + i * (BTN_H + BTN_GAP);
        fb_fill(&fb, 20, y, fb.w - 40, BTN_H, C_PANEL2);
        fb_rect(&fb, 20, y, fb.w - 40, BTN_H, i == 4 ? C_ERR : C_ACCENT, 2);
        fb_text(&fb, 40, y + 12, rb_label[i], C_TEXT);
        fb_text(&fb, 40, y + 40, rb_hint[i], C_DIM);
    }
    fb_present(&fb);
}

static void draw_term(void)
{
    fb_clear(&fb, C_BG);
    char sub[120];
    snprintf(sub, sizeof(sub), "%s: %s", have_shell() ? sh_path : "builtin",
             have_shell() ? term_cwd : "no sh");
    draw_header(sub);

    fb_fill(&fb, 0, 66, 110, 44, C_PANEL2);
    fb_text(&fb, 14, 80, "<back", C_ACCENT);

    int kb_top = fb.h - kbd_height();
    int line_y = kb_top - 24;
    int rows = (line_y - 122 - 6) / 16;
    if (rows < 0)
        rows = 0;
    if (rows > TERM_LINES)
        rows = TERM_LINES;
    int start = term_used > rows ? term_used - rows : 0;
    for (int i = 0; i < rows && start + i < term_used; i++) {
        int idx = (term_head - term_used + start + i + TERM_LINES) % TERM_LINES;
        fb_text(&fb, 12, 122 + i * 16, term_lines[idx], C_TEXT);
    }

    /* The input line.  With a shell, sh echoes the bytes itself, so a second
     * copy here would be two cursors disagreeing.  Without one, this used to say
     * "builtins" and draw nothing, which made typing look broken: the buffer was
     * filling up invisibly.  The tail is shown rather than the head so the
     * caret is always on screen. */
    fb_fill(&fb, 0, line_y, fb.w, 24, C_PANEL);
    if (have_shell()) {
        fb_text(&fb, 12, line_y + 4, "typing goes straight to sh", C_DIM);
    } else {
        int maxc = (fb.w - 48) / 8;
        const char *show = prompt_buf;
        if (prompt_len > maxc - 3)
            show = prompt_buf + (prompt_len - (maxc - 3));
        char edit[PROMPT_MAX + 8];
        snprintf(edit, sizeof(edit), "> %s_", show);
        fb_text(&fb, 12, line_y + 4, edit, C_ACCENT);
    }

    kbd_draw(&fb, kb_top, kb_shift, kb_page);
    fb_present(&fb);
}

static void draw_prompt(void)
{
    fb_clear(&fb, C_BG);
    draw_header("new entry");
    fb_fill(&fb, 20, 100, fb.w - 40, 170, C_PANEL);
    fb_text(&fb, 36, 116, prompt_title, C_TEXT);
    fb_text(&fb, 36, 142, prompt_sub, C_DIM);

    fb_fill(&fb, 36, 176, fb.w - 72, 52, C_PANEL2);
    fb_rect(&fb, 36, 176, fb.w - 72, 52, C_ACCENT, 2);
    char line[PROMPT_MAX + 4];
    snprintf(line, sizeof(line), "%s_", prompt_buf);
    fb_text(&fb, 50, 194, line, C_ACCENT);

    fb_text(&fb, 20, 300, "the name arrives from the API: input, then enter", C_DIM);

    static const char *const lbl[2] = {"Create", "Cancel"};
    const char *const go = prompt_kind == 4 ? "Rename" : lbl[0];
    for (int i = 0; i < 2; i++) {
        int y = 330 + i * (BTN_H + BTN_GAP);
        fb_fill(&fb, 20, y, fb.w - 40, BTN_H, i == 0 ? C_PANEL2 : C_PANEL);
        fb_rect(&fb, 20, y, fb.w - 40, BTN_H, i == 0 ? C_ACCENT : C_PANEL2, 2);
        fb_text(&fb, 40, y + 24, i == 0 ? go : lbl[1], C_TEXT);
    }

    kbd_draw(&fb, fb.h - kbd_height(), kb_shift, kb_page);
    fb_present(&fb);
}

/* Two screens, one buffer, one commit path: a shell line and a new file name
 * differ only in what happens to the string once it is complete. */
static void prompt_commit(void)
{
    if (prompt_kind == 3) {
        char echo[PROMPT_MAX + 8];
        snprintf(echo, sizeof(echo), "> %s", prompt_buf);
        term_put(echo);
        log_line("shell: %s", prompt_buf);
        if (shell_spawn() == 0)
            shell_send(prompt_buf);
        else
            term_run(prompt_buf);
        prompt_len = 0;
        prompt_buf[0] = 0;
        if (screen == S_TERM)
            draw_term();
        return;
    }

    if (prompt_kind == 4) {
        if (prompt_len == 0 || strchr(prompt_buf, '/') != NULL) {
            snprintf(prompt_sub, sizeof(prompt_sub),
                     prompt_len ? "a name cannot contain /" : "the name is empty");
            draw_prompt();
            return;
        }
        char dir[256], dest[400];
        path_parent(prompt_src, dir, sizeof(dir));
        fm_join(dir, prompt_buf, dest, sizeof(dest));
        if (strcmp(dest, prompt_src) == 0) {
            snprintf(prompt_sub, sizeof(prompt_sub), "that is already the name");
            draw_prompt();
            return;
        }
        struct stat st;
        if (lstat(dest, &st) == 0) {
            snprintf(prompt_sub, sizeof(prompt_sub), "%s already exists",
                     prompt_buf);
            draw_prompt();
            return;
        }
        log_line("rename %s -> %s", prompt_src, dest);
        spawn2(OP_FM_MOVE, "Rename", prompt_src, dest);
        return;
    }

    if (prompt_len == 0) {
        snprintf(prompt_sub, sizeof(prompt_sub), "the name is empty");
        draw_prompt();
        return;
    }
    if (strchr(prompt_buf, '/') != NULL) {
        snprintf(prompt_sub, sizeof(prompt_sub), "a name cannot contain /");
        draw_prompt();
        return;
    }

    char full[400];
    fm_join(fm_path, prompt_buf, full, sizeof(full));

    int rc;
    if (prompt_kind == 1) {
        /* O_EXCL: a typo must not truncate the file it accidentally names. */
        int fd = open(full, O_WRONLY | O_CREAT | O_EXCL, 0644);
        rc = fd < 0 ? -1 : 0;
        if (fd >= 0)
            close(fd);
    } else {
        rc = mkdir(full, 0755);
    }

    int e = errno;
    log_line("create %s %s: %s", prompt_kind == 1 ? "file" : "dir", full,
             rc == 0 ? "ok" : strerror(e));
    screen = S_FILES;
    fm_refresh();
    if (rc == 0)
        fm_say("created %s", full);
    else
        fm_say("cannot create %s: %s", full, strerror(e));
    draw_files();
}



/* The terminal path: keys become bytes for the shell, not characters in a local
 * buffer.  That is what makes it interactive rather than a line editor. */
static void kbd_shell_key(int code)
{
    if (code == 0)
        return;

    if (code == K_SHIFT) {
        kb_shift = !kb_shift;
        draw_term();
        return;
    }
    if (code == K_PAGE) {
        kb_page = (kb_page + 1) % 3;
        kb_shift = 0;
        draw_term();
        return;
    }
    if (!have_shell()) {
        kbd_apply(code);
        return;
    }

    char b[4];
    if (code == K_ENTER) {
        shell_write_raw("\r", 1);
    } else if (code == K_BS) {
        b[0] = 0x7f;
        shell_write_raw(b, 1);
    } else {
        b[0] = (char)code;
        shell_write_raw(b, 1);
    }
}

/* One code from the keyboard, applied to whichever field is open.  Shift is a
 * latch rather than a modifier held with another finger: on a 480px panel, a
 * held modifier costs a second hand that is holding the phone. */
static void kbd_redraw(void)
{
    if (screen == S_TERM)
        draw_term();
    else if (screen == S_PROMPT)
        draw_prompt();
}

static void kbd_apply(int code)
{
    if (code == 0)
        return;
    if (code == K_SHIFT) {
        kb_shift = !kb_shift;
        kbd_redraw();
        return;
    }
    if (code == K_PAGE) {
        kb_page = (kb_page + 1) % 3;
        kb_shift = 0;
        kbd_redraw();
        return;
    }
    if (code == K_BS) {
        if (prompt_len > 0)
            prompt_buf[--prompt_len] = 0;
        kbd_redraw();
        return;
    }
    if (code == K_ENTER) {
        kb_shift = 0;
        prompt_commit();
        return;
    }
    if (prompt_len < PROMPT_MAX) {
        prompt_buf[prompt_len++] = (char)code;
        prompt_buf[prompt_len] = 0;
    }
    /* The echo is a drawing, and a drawing is not evidence.  One line per key
     * makes "I typed this and saw it" decidable from the log alone. */
    log_line("term input: > %s", prompt_buf);
    kbd_redraw();
}

/* ---------------------------------------------------------- API text entry */
static int api_input(const char *text, char *out, size_t n, char *err, size_t en)
{
    if (screen != S_TERM && screen != S_PROMPT) {
        snprintf(err, en, "no field is open (screen is %s)", screen_name());
        return -1;
    }
    size_t len = strlen(text);
    for (size_t i = 0; i < len && prompt_len < PROMPT_MAX; i++) {
        unsigned char ch = (unsigned char)text[i];
        if (ch < 0x20 || ch > 0x7e)
            continue;
        prompt_buf[prompt_len++] = (char)ch;
    }
    prompt_buf[prompt_len] = 0;
    if (screen == S_TERM)
        draw_term();
    else
        draw_prompt();

    char esc[PROMPT_MAX * 2];
    api_escape(esc, sizeof(esc), prompt_buf);
    snprintf(out, n, "{\"buffer\":\"%s\",\"len\":%d,\"screen\":\"%s\"}", esc,
             prompt_len, screen_name());
    return 0;
}

static int api_bs(char *out, size_t n, char *err, size_t en)
{
    if (screen != S_TERM && screen != S_PROMPT) {
        snprintf(err, en, "no field is open");
        return -1;
    }
    if (prompt_len > 0)
        prompt_buf[--prompt_len] = 0;
    if (screen == S_TERM)
        draw_term();
    else
        draw_prompt();
    char esc[PROMPT_MAX * 2];
    api_escape(esc, sizeof(esc), prompt_buf);
    snprintf(out, n, "{\"buffer\":\"%s\",\"len\":%d}", esc, prompt_len);
    return 0;
}

static int api_enter(char *out, size_t n, char *err, size_t en)
{
    if (screen != S_TERM && screen != S_PROMPT) {
        snprintf(err, en, "no field is open");
        return -1;
    }
    prompt_commit();
    snprintf(out, n, "{\"committed\":true,\"screen\":\"%s\"}", screen_name());
    return 0;
}

/* --------------------------------------------------------------------- main */
/* One tap, wherever it came from: the panel or a queued API request.  Both have
 * to log it and both have to leave a frame behind, because "the screen after the
 * tap" is the only evidence that survives a reboot. */
static void do_tap(int x, int y)
{
    log_line("tap %d,%d", x, y);
    on_tap(x, y);
    /* The screen the tap produced, from the scanned page: a photograph of the
     * panel proves nothing about which pixels the driver chose to show. */
    dump_frame("/u1rec-frame.raw");
}

int main(int argc, char **argv)
{
    kmsgfd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);

    /* Root of the ramdisk, not /tmp, and opened before anything else: adbd here
     * authenticates as `shell` and /tmp is 0700 root, so a log in /tmp is
     * written but cannot be pulled -- which reads exactly like "the recovery
     * never wrote a log".  A file in the rootfs is 0755-traversable, the same
     * reason /default.prop is readable.
     *
     * It also has to be open before the framebuffer is touched: whether the
     * driver lets the scanout page is decided on the first present, and that
     * line was previously going only to kmsg, where a device with no shell
     * cannot read it back. */
    logfds[0] = open("/u1rec.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (logfds[0] >= 0)
        (void)chmod("/u1rec.log", 0644);
    if (logfds[0] < 0)
        log_line("log /u1rec.log: %s", strerror(errno));

    log_line("u1recovery " U1VER " - by " AUTHOR);
    log_line("author " AUTHOR "; this is a custom build, not TWRP");

    int rc = fb_open(&fb, "/dev/graphics/fb0");
    if (rc < 0) {
        log_line("/dev/graphics/fb0: %s", strerror(-rc));
        rc = fb_open(&fb, "/dev/fb0");
    }
    if (rc < 0) {
        log_line("no usable framebuffer: %s", strerror(-rc));
        return 1;
    }

    /* `probe` reports what the UI would find without drawing anything, so it is
     * safe to run on a booted system where surfaceflinger owns the panel. */
    if (argc > 1 && strcmp(argv[1], "probe") == 0) {
        printf("fb      %dx%d %dbpp stride %d yvirt %d\n", fb.w, fb.h, fb.bpp,
               fb.stride, fb.h + fb.yoffset_max);
        if (touch_open(&touch) == 0)
            printf("touch   %s  x 0..%d  y 0..%d\n", touch.path, touch.maxx, touch.maxy);
        else
            printf("touch   none\n");
        return 0;
    }
    fb_set_log(fb_log_bridge);
    log_line("framebuffer %dx%d %dbpp stride %d pages %d", fb.w, fb.h, fb.bpp,
             fb.stride, fb.pages);
    log_line("fb bits r%u@%u g%u@%u b%u@%u a%u@%u (%s)", fb.rbits, fb.rshift,
             fb.gbits, fb.gshift, fb.bbits, fb.bshift, fb.abits, fb.ashift,
             fb.layout_known ? "driver reported" : "empty, assuming ARGB8888");
    dump_fb_sysfs();

    /* An unlit panel looks exactly like a drawing bug, so turn it up. */
    {
        int bl = open("/sys/class/leds/lcd-backlight/brightness", O_WRONLY);
        if (bl >= 0) {
            (void)!write(bl, "255", 3);
            close(bl);
            log_line("backlight 255");
        } else {
            log_line("backlight: %s", strerror(errno));
        }
    }

    /* One flat frame before any UI. If the panel turns blue and then never
     * shows the menu, drawing works and the bug is in the menu; if it stays
     * black, the display path or the panel is the problem. The colour is
     * deliberately not the UI background so the two states cannot be confused
     * in a photo of the screen. */
    fb_fill(&fb, 0, 0, fb.w, fb.h, 0x2B6CB0);
    fb_text_center(&fb, fb.h / 2, "u1 recovery", 0xFFFFFF);
    fb_text_center(&fb, fb.h / 2 + 28, "by " AUTHOR, 0xD7E6FF);
    fb_present(&fb);
    log_line("test frame written");
    usleep(400000);

    if (touch_open(&touch) == 0)
        log_line("touch %s 0..%d x 0..%d", touch.path, touch.maxx, touch.maxy);
    else
        log_line("touch: none found");

    /* Mounting /data is the step most likely to fail, and its errno is the one
     * thing worth having when it does, so it runs once the log can hold it. */
    ensure_data();

    /* The log deliberately stays in the ramdisk.  /data is mounted read-only,
     * and remounting it writable at startup to append a log would be exactly
     * the risk this build avoids; the pull over adb is the delivery path. */
    if (!data_mounted)
        log_line("/data unavailable: restore and flash list nothing");

    /* What the two lists will show, recorded before any tap.  "Restore is
     * empty" is then a line in this file rather than an inference from a
     * photograph of the panel. */
    {
        static const char *dirs[] = {"/data/backup", "/data/local/tmp"};
        for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
            DIR *d = opendir(dirs[i]);
            int err = errno;
            int n = 0, usable = 0;
            struct dirent *e;
            while (d && (e = readdir(d)) != NULL) {
                if (e->d_name[0] == '.')
                    continue;
                size_t l = strlen(e->d_name);
                if (l < 5 || strcasecmp(e->d_name + l - 4, ".img") != 0)
                    continue;
                n++;
                char dst[96];
                if (part_path(e->d_name, dirs[i], dst, sizeof(dst)) == 0)
                    usable++;
            }
            if (d)
                closedir(d);
            if (d)
                log_line("list %s: %d image%s, %d usable", dirs[i], n,
                         n == 1 ? "" : "s", usable);
            else
                log_line("list %s: %s", dirs[i], strerror(err));
        }
    }

    /* The header is the only place these appear, so record the values it is
     * about to show: "the clock says 09:12" is decidable from a log, "the clock
     * looks wrong" is not. */
    {
        char c[20];
        fmt_clock(c, sizeof(c));
        int chg = 0;
        int pct = battery_pct(&chg);
        log_line("clock %s (utc%+d min), battery %d%% %s", c, tz_minutes(), pct,
                 chg ? "charging" : "not charging");
        if (pct < 0)
            log_line("battery: no supply in /sys/class/power_supply reported a capacity");
    }

    screen = S_MENU;
    draw_menu();
    dump_frame("/u1rec-frame.raw");

    api_set_host(&api_host);

    /* Mounted before the first frame, because a recovery that cannot be reached
     * over `adb shell` is a recovery you debug with a camera. */
    ensure_system();
    log_line("system %s: %s",
             access("/system/bin/sh", X_OK) == 0 ? "mounted" : "absent",
             access("/system/bin/sh", X_OK) == 0 ? "/system/bin/sh" : "no sh");

    int arc = api_init();
    if (arc == 0)
        log_line("api on 127.0.0.1:%d; host: adb forward tcp:%d tcp:%d",
                 API_PORT, API_PORT, API_PORT);
    else
        log_line("api bind 127.0.0.1:%d failed: %s", API_PORT, strerror(-arc));

    /* One repaint per minute, not per second: the loop used to compare whole
     * seconds, so it flipped a frame every second and, with a stale back
     * buffer, cycled the previous screens through the panel.  The counter below
     * covers the other half -- a boot with no usable RTC never sees the minute
     * change, and the battery reading still deserves to be refreshed. */
    char last_clock[20] = "";
    int idle_ticks = 0;
    for (;;) {
        char now[20];
        fmt_clock(now, sizeof(now));
        if (strcmp(now, last_clock) != 0) {
            snprintf(last_clock, sizeof(last_clock), "%s", now);
            repaint();
        } else if (++idle_ticks >= 120) {
            idle_ticks = 0;
            repaint();
        }

        int x, y;
        int ev = touch.fd >= 0 ? touch_poll(&touch, fb.w, fb.h, &x, &y) : 0;
        if (ev > 0)
            do_tap(x, y);
        /* Read-only verbs are served even while an operation runs, which is what
         * makes `snapshot` useful mid-backup; mutations answer BUSY instead. */
        shell_poll();
        if (api_poll(screen == S_BUSY) && screen != S_BUSY)
            repaint();
        if (pend_x >= 0) {
            int px = pend_x, py = pend_y;
            pend_x = -1;
            if (screen != S_BUSY)
                do_tap(px, py);
        }
        if (screen == S_BUSY)
            busy_pump();
        usleep(16000);
    }
    return 0;
}

