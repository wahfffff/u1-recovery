/* sysroot.c - see sysroot.h for why the partition is found by content. */
#include "sysroot.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SR_MAX_NAMES 256

/* The trailing number in a name, or -1.  `p7` sorts before `p10`, which strcmp
 * gets backwards, and on a 30-partition device that is not cosmetic: the shell
 * would be found on partition 10 only after 7..9 had been tried and rejected,
 * and the order is the only thing that keeps the log readable. */
static long tail_number(const char *s)
{
    size_t n = strlen(s);
    size_t i = n;
    while (i > 0 && s[i - 1] >= '0' && s[i - 1] <= '9')
        i--;
    if (i == n)
        return -1;
    if (strlen(s + i) > 9)
        return -1;
    return strtol(s + i, NULL, 10);
}

static int cmp_names(const void *pa, const void *pb)
{
    const char *a = *(const char *const *)pa;
    const char *b = *(const char *const *)pb;
    long na = tail_number(a), nb = tail_number(b);
    if (na >= 0 && nb >= 0 && na != nb)
        return na < nb ? -1 : 1;
    return strcmp(a, b);
}

/* strlcpy by hand: a silent truncation in a path is worse than a warning. */
static void copy_trunc(char *out, size_t cap, const char *in)
{
    size_t n = strlen(in);
    if (n >= cap)
        n = cap - 1;
    memcpy(out, in, n);
    out[n] = '\0';
}

int sr_want_system(const char *name)
{
    /* `system`, and the A/B spellings.  Not `system_other`, which is not a
     * mountable filesystem here. */
    if (strncmp(name, "system", 6) != 0)
        return 0;
    if (strcmp(name, "system_other") == 0)
        return 0;
    return 1;
}

int sr_want_block(const char *name)
{
    /* Whole-disk partitions only: mmcblk0p7 / sda1.  The `boot0` and `rpmb`
     * siblings are raw areas, not filesystems, and mounting them only produces
     * two more lines of EINVAL. */
    const char *p = name;
    if (strncmp(p, "mmcblk", 6) == 0) {
        p += 6;
        while (*p >= '0' && *p <= '9')
            p++;
        if (*p == 'r')
            return 0; /* rpmb */
        if (*p != 'p')
            return 0;
        p++;
    } else if (strncmp(p, "sd", 2) == 0) {
        p += 2;
        if (*p < 'a' || *p > 'z')
            return 0;
        p++;
    } else {
        return 0;
    }
    return *p >= '0' && *p <= '9';
}

/* Lexical `..` resolution, in place.  A component list rather than a stack of
 * string slices: this is the code that decides which block node gets opened, and
 * an off-by-one here creates a node in the wrong directory. */
static void collapse(char *p, size_t cap)
{
    char *parts[64];
    int n = 0;
    int absolute = p[0] == '/';

    for (char *tok = strtok(p, "/"); tok; tok = strtok(NULL, "/")) {
        if (strcmp(tok, ".") == 0)
            continue;
        if (strcmp(tok, "..") == 0) {
            if (n > 0 && strcmp(parts[n - 1], "..") != 0)
                n--;
            else if (!absolute && n < 64)
                parts[n++] = tok;
            continue;
        }
        if (n < 64)
            parts[n++] = tok;
    }

    char out[4096];
    size_t used = 0;
    if (absolute && used < sizeof(out))
        out[used++] = '/';
    for (int i = 0; i < n; i++) {
        size_t len = strlen(parts[i]);
        if (used + len + 2 >= sizeof(out))
            break;
        memcpy(out + used, parts[i], len);
        used += len;
        if (i + 1 < n)
            out[used++] = '/';
    }
    out[used] = '\0';
    copy_trunc(p, cap, out);
}

/* One canonical spelling per device, so a by-name symlink and the node it points
 * at are one candidate.
 *
 * The dangling case is the interesting one: this device's
 * /dev/block/by-name/system is a symlink whose target was never created by
 * ueventd, so realpath() fails and opening the name gives ENOENT.  The link
 * itself still says which partition it means, so it is followed by hand and the
 * candidate becomes the block node path -- which `prepare` can then create. */
static void canonical(const char *in, char *out, size_t cap)
{
    char resolved[4096];
    if (realpath(in, resolved) != NULL) {
        copy_trunc(out, cap, resolved);
        return;
    }

    char link[4096];
    ssize_t n = readlink(in, link, sizeof(link) - 1);
    if (n <= 0) {
        copy_trunc(out, cap, in);
        return;
    }
    link[n] = '\0';

    if (link[0] == '/') {
        collapse(link, sizeof(link));
        copy_trunc(out, cap, link);
        return;
    }

    /* Relative target: resolve against the link's own directory. */
    char joined[4096];
    const char *slash = strrchr(in, '/');
    if (slash) {
        size_t dirlen = (size_t)(slash - in);
        if (dirlen + 1 + (size_t)n + 1 >= sizeof(joined)) {
            copy_trunc(out, cap, in);
            return;
        }
        memcpy(joined, in, dirlen);
        joined[dirlen] = '/';
        memcpy(joined + dirlen + 1, link, (size_t)n + 1);
    } else {
        copy_trunc(joined, sizeof(joined), link);
    }
    collapse(joined, sizeof(joined));
    copy_trunc(out, cap, joined);
}

static int already_have(char out[][SR_PATH_MAX], size_t n, const char *path)
{
    for (size_t i = 0; i < n; i++)
        if (strcmp(out[i], path) == 0)
            return 1;
    return 0;
}

size_t sr_candidates(const struct sr_dir *dirs, size_t ndirs,
                     char out[][SR_PATH_MAX], size_t max)
{
    size_t count = 0;
    const char *names[SR_MAX_NAMES];
    char pool[SR_MAX_NAMES][256];
    size_t pool_used = 0;

    for (size_t d = 0; d < ndirs && count < max; d++) {
        DIR *dp = opendir(dirs[d].path);
        if (!dp)
            continue; /* a missing directory is normal here, not an error */

        size_t n = 0;
        struct dirent *e;
        while ((e = readdir(dp)) != NULL && n < SR_MAX_NAMES) {
            if (e->d_name[0] == '.')
                continue;
            if (dirs[d].want && !dirs[d].want(e->d_name))
                continue;
            if (pool_used >= SR_MAX_NAMES)
                break;
            copy_trunc(pool[pool_used], sizeof(pool[0]), e->d_name);
            names[n++] = pool[pool_used++];
        }
        closedir(dp);

        qsort(names, n, sizeof(names[0]), cmp_names);

        for (size_t i = 0; i < n && count < max; i++) {
            char path[SR_PATH_MAX], canon[SR_PATH_MAX];
            snprintf(path, sizeof(path), "%s/%.120s", dirs[d].path, names[i]);
            canonical(path, canon, sizeof(canon));
            if (already_have(out, count, canon))
                continue;
            copy_trunc(out[count], SR_PATH_MAX, canon);
            count++;
        }
    }
    return count;
}

int sr_parse_devid(const char *text, unsigned *major_out, unsigned *minor_out)
{
    if (!text || !major_out || !minor_out)
        return -1;
    while (*text == ' ' || *text == '\t' || *text == '\n')
        text++;
    char *end = NULL;
    unsigned long maj = strtoul(text, &end, 10);
    if (end == text || *end != ':')
        return -1;
    const char *minor_text = end + 1;
    unsigned long min = strtoul(minor_text, &end, 10);
    if (end == minor_text)
        return -1;
    if (maj > 0xfff || min > 0xfffff)
        return -1;
    *major_out = (unsigned)maj;
    *minor_out = (unsigned)min;
    return 0;
}

int sr_mount_first(char out[][SR_PATH_MAX], size_t n, const char *mnt,
                   const struct sr_ops *ops, char *chosen, size_t cap,
                   void (*log)(const char *fmt, ...))
{
    if (chosen && cap)
        chosen[0] = 0;
    if (!ops || !ops->mount_ro || !ops->probe)
        return -1;

    for (size_t i = 0; i < n; i++) {
        if (ops->prepare) {
            /* Creating the node may fail (no sysfs entry, read-only /dev); that
             * is not fatal, because the node may simply already exist under a
             * different name.  The mount below is the real test. */
            if (ops->prepare(out[i], ops->ctx) != 0 && log)
                log("sysroot: %s: no device node and could not make one", out[i]);
        }

        errno = 0;
        int rc = ops->mount_ro(out[i], mnt, ops->ctx);
        int err = errno;
        if (rc != 0) {
            if (log)
                log("sysroot: %s: %s", out[i], strerror(err ? err : EIO));
            continue;
        }
        int is_it = ops->probe(mnt, ops->ctx);
        if (is_it) {
            if (chosen && cap)
                copy_trunc(chosen, cap, out[i]);
            if (log)
                log("sysroot: %s is the system image", out[i]);
            return 0;
        }
        /* Mounted, but not what we are looking for.  Unmounting is what keeps
         * the next attempt from seeing EBUSY, and what makes trying all thirty
         * partitions harmless. */
        if (ops->umount)
            (void)ops->umount(mnt, ops->ctx);
        if (log)
            log("sysroot: %s mounted, but has no shell", out[i]);
    }

    if (log)
        log("sysroot: no system image among %zu candidate(s)", n);
    return -1;
}
