#include "api.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static const api_host_t *host;

void api_set_host(const api_host_t *h)
{
    host = h;
}

/* ------------------------------------------------------------------- text */

size_t api_escape(char *dst, size_t n, const char *src)
{
    size_t i = 0;
    if (!n)
        return 0;
    for (; src && *src; src++) {
        unsigned char c = (unsigned char)*src;
        if (c < 0x20 || c == 0x7f)
            c = ' ';
        if (c == '"' || c == '\\') {
            if (i + 2 >= n)
                break;
            dst[i++] = '\\';
        } else if (i + 1 >= n) {
            break;
        }
        dst[i++] = (char)c;
    }
    dst[i] = 0;
    return i;
}

int api_add(char *out, size_t n, size_t *used, const char *fmt, ...)
{
    if (*used + 1 >= n)
        return 0;
    va_list ap;
    va_start(ap, fmt);
    int w = vsnprintf(out + *used, n - *used, fmt, ap);
    va_end(ap);
    if (w < 0)
        return 0;
    if ((size_t)w >= n - *used) {
        *used = n - 1;
        return 0;
    }
    *used += (size_t)w;
    return 1;
}

/* ------------------------------------------------------------ request parse */

/* The request is one flat object written by a tool, not by an adversary, so a
 * scan for the quoted key is enough.  The key keeps its quotes, which is what
 * stops `"path":"/x/confirm"` from being read as the confirm flag. */
static const char *after_key(const char *j, const char *key)
{
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(j, pat);
    if (!p)
        return NULL;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        p++;
    if (*p != ':')
        return NULL;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        p++;
    return p;
}

static int json_str(const char *j, const char *key, char *out, size_t n)
{
    const char *p = after_key(j, key);
    if (!p || *p != '"')
        return 0;
    p++;
    size_t i = 0;
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\' && *p) {
            char e = *p++;
            c = (e == 'n' || e == 't') ? ' ' : e;
        }
        if (i + 1 < n)
            out[i++] = c;
    }
    if (i < n)
        out[i] = 0;
    else
        out[n - 1] = 0;
    return 1;
}

static int json_num(const char *j, const char *key, long *v)
{
    const char *p = after_key(j, key);
    if (!p)
        return 0;
    char *end = NULL;
    long x = strtol(p, &end, 10);
    if (end == p)
        return 0;
    *v = x;
    return 1;
}

static int json_true(const char *j, const char *key)
{
    const char *p = after_key(j, key);
    return p && strncmp(p, "true", 4) == 0;
}

/* ------------------------------------------------------------ reply writing */

static int client_fd = -1;

static void write_out(const char *body)
{
    if (client_fd < 0)
        return;
    size_t len = strlen(body), off = 0;
    while (off < len) {
        ssize_t w = write(client_fd, body + off, len - off);
        if (w <= 0)
            break;
        off += (size_t)w;
    }
}

static void respond(const char *id, int ok, const char *payload)
{
    static char body[16384];
    char eid[96];
    api_escape(eid, sizeof(eid), id ? id : "0");
    snprintf(body, sizeof(body), "{\"v\":1,\"id\":\"%s\",\"ok\":%s,\"%s\":%s}\n",
             eid, ok ? "true" : "false", ok ? "data" : "error", payload);
    write_out(body);
}

static void fail(const char *id, const char *code, const char *msg)
{
    char esc[192], payload[320];
    api_escape(esc, sizeof(esc), msg);
    snprintf(payload, sizeof(payload), "{\"code\":\"%s\",\"msg\":\"%s\"}", code, esc);
    respond(id, 0, payload);
}

/* ---------------------------------------------------------------- dispatch */

static void serve(const char *req, int busy)
{
    char id[64] = "0", cmd[24];
    static char payload[12288];

    json_str(req, "id", id, sizeof(id));

    long v = 0;
    if (!json_num(req, "v", &v) || v != 1) {
        fail(id, "UNSUPPORTED_VERSION", "only v:1 is accepted");
        return;
    }
    if (!json_str(req, "cmd", cmd, sizeof(cmd))) {
        fail(id, "BAD_JSON", "no cmd");
        return;
    }

    char err[160] = "";

    if (strcmp(cmd, "info") == 0) {
        host->info(payload, sizeof(payload));
        respond(id, 1, payload);
        return;
    }
    if (strcmp(cmd, "log") == 0) {
        host->log(payload, sizeof(payload));
        respond(id, 1, payload);
        return;
    }
    if (strcmp(cmd, "snapshot") == 0) {
        if (host->snapshot(payload, sizeof(payload), err, sizeof(err)) != 0)
            fail(id, "INTERNAL", err);
        else
            respond(id, 1, payload);
        return;
    }

    char path[192];
    if (strcmp(cmd, "ls") == 0 || strcmp(cmd, "stat") == 0) {
        if (!json_str(req, "path", path, sizeof(path))) {
            fail(id, "INVALID_PARAMS", "path is required");
            return;
        }
        int rc = (cmd[1] == 's')
                     ? host->ls(path, payload, sizeof(payload), err, sizeof(err))
                     : host->stat(path, payload, sizeof(payload), err, sizeof(err));
        if (rc != 0)
            fail(id, "NOENT", err);
        else
            respond(id, 1, payload);
        return;
    }

    /* Everything past this point changes the device. */
    if (!json_true(req, "confirm")) {
        fail(id, "DENIED", "this changes the device; add \"confirm\":true");
        return;
    }
    if (busy) {
        fail(id, "BUSY", "an operation is already running");
        return;
    }

    if (strcmp(cmd, "backup") == 0) {
        if (host->backup(err, sizeof(err)) != 0)
            fail(id, "INTERNAL", err);
        else
            respond(id, 1, "{\"backup\":\"/data/backup\"}");
        return;
    }
    if (strcmp(cmd, "flash") == 0) {
        if (!json_str(req, "path", path, sizeof(path))) {
            fail(id, "INVALID_PARAMS", "path is required");
            return;
        }
        if (host->flash(path, err, sizeof(err)) != 0)
            fail(id, "INTERNAL", err);
        else
            respond(id, 1, "{\"flashed\":true}");
        return;
    }
    if (strcmp(cmd, "tap") == 0) {
        long x = 0, y = 0;
        if (!json_num(req, "x", &x) || !json_num(req, "y", &y)) {
            fail(id, "INVALID_PARAMS", "x and y are required");
            return;
        }
        if (host->tap((int)x, (int)y, payload, sizeof(payload), err, sizeof(err)) != 0)
            fail(id, "INTERNAL", err);
        else
            respond(id, 1, payload);
        return;
    }
    if (strcmp(cmd, "input") == 0) {
        if (!json_str(req, "text", path, sizeof(path))) {
            fail(id, "INVALID_PARAMS", "text is required");
            return;
        }
        if (host->input(path, payload, sizeof(payload), err, sizeof(err)) != 0)
            fail(id, "INTERNAL", err);
        else
            respond(id, 1, payload);
        return;
    }
    if (strcmp(cmd, "bs") == 0) {
        if (host->key(payload, sizeof(payload), err, sizeof(err)) != 0)
            fail(id, "INTERNAL", err);
        else
            respond(id, 1, payload);
        return;
    }
    if (strcmp(cmd, "enter") == 0) {
        if (host->enter(payload, sizeof(payload), err, sizeof(err)) != 0)
            fail(id, "INTERNAL", err);
        else
            respond(id, 1, payload);
        return;
    }
    if (strcmp(cmd, "reboot") == 0) {
        respond(id, 1, "{\"rebooting\":true}");
        host->reboot();
        return;
    }

    fail(id, "UNKNOWN_COMMAND", cmd);
}

/* -------------------------------------------------------------------- entry */

static int listen_fd = -1;

int api_init(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -errno;

    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(API_PORT);
    /* Loopback only: an unauthenticated control port must not be reachable
     * from the network, only through an adb forward the user set up. */
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    if (listen(fd, 8) != 0) {
        int e = errno;
        close(fd);
        return -e;
    }

    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0)
        fcntl(fd, F_SETFL, fl | O_NONBLOCK);

    listen_fd = fd;
    return 0;
}

int api_poll(int busy)
{
    if (listen_fd < 0)
        return 0;

    int fd = accept(listen_fd, NULL, NULL);
    if (fd < 0)
        return 0;

    /* A client that connects and then says nothing must not stall the UI, so
     * the read has a deadline.  Two seconds is far longer than a local write of
     * one short line takes and short enough to be invisible on screen. */
    struct timeval tv = {2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    char req[4096];
    size_t used = 0;
    while (used + 1 < sizeof(req)) {
        ssize_t n = read(fd, req + used, sizeof(req) - 1 - used);
        if (n <= 0)
            break;
        used += (size_t)n;
        if (memchr(req, '\n', used))
            break;
    }
    req[used] = 0;

    client_fd = fd;
    if (used)
        serve(req, busy);
    else
        write_out("{\"v\":1,\"id\":\"0\",\"ok\":false,\"error\":"
                  "{\"code\":\"BAD_JSON\",\"msg\":\"empty request\"}}\n");
    client_fd = -1;
    close(fd);
    return 1;
}
