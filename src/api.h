/* A host-facing control API for the recovery, over a loopback TCP socket.
 *
 * Why a socket and not a mailbox of files: this ramdisk has no /system/bin/sh,
 * so `adb shell` cannot run anything here, and `adb push` is refused by adbd --
 * it tries to fchown the new file to root and adbd runs as `shell` in recovery,
 * so every push dies with "remote fchown failed".  `adb pull` works (it only
 * reads), and `adb forward` works, so the transport is:
 *
 *     host ──adb forward tcp:7300──▶ adbd ──▶ 127.0.0.1:7300 (this program)
 *
 * The socket binds to loopback only.  That is not decoration: this sits in a
 * recovery image with no authentication, and the only thing that should be able
 * to reach it is an adb forward the user asked for.
 *
 * Wire format, one JSON object per line, one request per connection:
 *
 *   -> {"v":1,"id":"a1","cmd":"ls","path":"/data/local/tmp"}\n
 *   <- {"v":1,"id":"a1","ok":true,"data":{...}}\n
 *   <- {"v":1,"id":"a1","ok":false,"error":{"code":"NOENT","msg":"..."}}\n
 *
 * Commands:
 *   info                       version, author, /data state, current screen
 *   ls      path               directory entries, dirs and files
 *   stat    path               type, size, and which partition it would flash
 *   log                        the tail of the in-memory log
 *   snapshot                   dump the visible frame to API_SHOT, for `adb pull`
 *   backup  [confirm]          boot, recovery and vendor -> /data/backup
 *   flash   path, confirm      one .img to the partition its name matches
 *   tap     x, y, confirm      press a point on the UI, as the touch panel would
 *   input   text               append text to the open field (shell or a name)
 *   bs                         delete the last character of that field
 *   enter                      commit the field: run the line, or create
 *   reboot  confirm            back to Android
 *
 * Reads are served even while an operation is running; mutations answer BUSY,
 * because the flash writer is not reentrant.  Mutations also require an explicit
 * "confirm":true -- a scripted typo should be refused, not acted on.
 */
#ifndef BLRE_API_H
#define BLRE_API_H

#include <stddef.h>

/* Loopback port the recovery listens on.  The host reaches it with
 * `adb forward tcp:7300 tcp:7300`, so nothing has to be reachable off-device. */
#define API_PORT 7300

/* Where `snapshot` writes its raw frame.  A file, because the host collects it
 * with `adb pull`, which is the one adb verb that works here unmodified. */
#define API_SHOT "/u1rec-frame.raw"

/* Escape src into dst for use inside a JSON string.  Control characters become
 * spaces rather than \u escapes: every string here is a file name or a log
 * line, and a space is a better answer than a broken escape. */
size_t api_escape(char *dst, size_t n, const char *src);

/* Append formatted text to out, keeping *used in bounds.  Returns 0 when the
 * buffer is full, so a caller can stop building instead of truncating quietly. */
int api_add(char *out, size_t n, size_t *used, const char *fmt, ...);

/* The pieces of the program the API may touch.  Passing them in keeps api.c
 * free of UI state: a command cannot reach a static it does not own.  Each
 * callback builds its JSON into `out` and returns 0, or writes a message into
 * `err` and returns -1. */
typedef struct {
    void (*info)(char *out, size_t n);
    int  (*ls)(const char *path, char *out, size_t n, char *err, size_t en);
    int  (*stat)(const char *path, char *out, size_t n, char *err, size_t en);
    int  (*snapshot)(char *out, size_t n, char *err, size_t en);
    int  (*backup)(char *err, size_t en);
    int  (*flash)(const char *path, char *err, size_t en);
    int  (*tap)(int x, int y, char *out, size_t n, char *err, size_t en);
    int  (*input)(const char *text, char *out, size_t n, char *err, size_t en);
    int  (*enter)(char *out, size_t n, char *err, size_t en);
    int  (*key)(char *out, size_t n, char *err, size_t en);
    void (*reboot)(void);
    void (*log)(char *out, size_t n);
} api_host_t;

void api_set_host(const api_host_t *h);

/* Bind and listen on 127.0.0.1:API_PORT.  Returns 0 on success; the failure is
 * worth logging, because "the API is unreachable" then has a reason. */
int api_init(void);

/* Serve at most one pending connection; returns 1 if one was answered. */
int api_poll(int busy);

#endif
