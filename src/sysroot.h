/* sysroot.h - find and mount the partition that holds /system.
 *
 * Why this is its own module
 * --------------------------
 * The recovery ramdisk does not mount /system; it does not need one to boot. But
 * `/system/bin/sh` is the shell the terminal runs, so the partition has to be
 * located at runtime -- and on this device every "obvious" path was wrong:
 *
 *   - /dev/block/by-name/system does not exist (the by-name directory is built
 *     from the fstab, and the recovery fstab lists system only as `recoveryonly`)
 *   - /dev/block/platform/bootdevice/by-name does not exist at all
 *   - the real node is a bare /dev/block/mmcblk0pN, and nothing says which N
 *
 * So the partition is *found by content*: mount read-only, look for a shell or a
 * build.prop, unmount and move on. Read-only is what makes trying every
 * partition safe, and it is the only thing tried here -- nothing in this file
 * writes to a partition.
 *
 * The two halves are separated so the decision can be tested without a device:
 * `sr_candidates` turns directories into an ordered list (pure), and
 * `sr_mount_first` walks that list through injected mount/umount/probe calls.
 * The test in tests/test_sysroot.c drives the second half with a fake mounter.
 */
#ifndef BLRE_SYSROOT_H
#define BLRE_SYSROOT_H

#include <stddef.h>

#define SR_PATH_MAX 192

/* Which names in a directory are worth trying. */
typedef int (*sr_want_fn)(const char *name);

struct sr_dir {
    const char *path;
    sr_want_fn want; /* NULL means "every name except . and .." */
};

/* Name filters for the two kinds of directory this device has. */
int sr_want_system(const char *name); /* by-name entries that start with system */
int sr_want_block(const char *name);  /* whole-disk partitions: mmcblk0p7, sda1 */

/* "179:27" -> 179, 27.  Pure, so parsing a sysfs attribute can be tested on a
 * machine that has no block devices. */
int sr_parse_devid(const char *text, unsigned *major_out, unsigned *minor_out);

/* Enumerate candidates, in the order they should be tried:
 *   1. the directories in the order given -- by-name first, because a name is
 *      better evidence than a size guess;
 *   2. inside a directory, by the trailing number (p7 before p10);
 *   3. duplicates removed, so a by-name symlink and its target are tried once.
 * Returns the number written, which is at most max. */
size_t sr_candidates(const struct sr_dir *dirs, size_t ndirs,
                     char out[][SR_PATH_MAX], size_t max);

/* Injected operations, so the walk can be tested without a kernel. */
struct sr_ops {
    /* Called before each mount attempt.  Optional: on a device whose by-name
     * symlink is dangling, the block node was never created, and a mount of a
     * path that does not exist reports ENOENT -- which reads exactly like "this
     * partition is not there" when the truth is "nobody made the node". */
    int (*prepare)(const char *dev, void *ctx);
    /* 0 on success. errno is expected to be set on failure. */
    int (*mount_ro)(const char *dev, const char *mnt, void *ctx);
    int (*umount)(const char *mnt, void *ctx);
    /* 1 when this mount is the system image. */
    int (*probe)(const char *mnt, void *ctx);
    void *ctx;
};

/* Try each candidate in order, keeping the first one that mounts and whose
 * content the probe accepts. On success writes the device path into chosen and
 * returns 0; on failure returns -1 and leaves chosen empty.
 *
 * `log` may be NULL. It receives one line per attempt, including the errno text,
 * because the interesting failure on a device is "mounted but not system" and
 * that is invisible without a line saying so. */
int sr_mount_first(char out[][SR_PATH_MAX], size_t n, const char *mnt,
                   const struct sr_ops *ops, char *chosen, size_t cap,
                   void (*log)(const char *fmt, ...));

#endif /* BLRE_SYSROOT_H */
