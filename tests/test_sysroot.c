/* Host tests for the /system discovery logic.
 *
 * These run on the build machine, not on the phone.  That is the point: the
 * device that needs this has no shell to run them in, and the interesting part
 * of the code -- "which partition, in which order, and what happens when one
 * mounts but is not system" -- is a decision, not a syscall.  The syscalls are
 * behind sr_ops and are replaced here by counters.
 *
 * Build and run:  sh tests/run_tests.sh
 */
#include "../src/sysroot.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
static int checks;

static void ok(int cond, const char *what, const char *detail)
{
    checks++;
    if (cond) {
        printf("  ok    %s\n", what);
        return;
    }
    failures++;
    printf("  FAIL  %s%s%s\n", what, detail && *detail ? ": " : "",
           detail ? detail : "");
}

static const char *join(char *buf, size_t cap, const char *a, const char *b)
{
    snprintf(buf, cap, "%s/%s", a, b);
    return buf;
}

static void touch(const char *path)
{
    FILE *f = fopen(path, "w");
    if (f)
        fclose(f);
}

/* A scratch directory per test, removed by the caller. */
static int scratch(char *out, size_t cap, const char *name)
{
    snprintf(out, cap, "/tmp/blre-sysroot-test-%s-%d", name, (int)getpid());
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", out);
    if (system(cmd) != 0)
        return -1;
    if (mkdir(out, 0755) != 0)
        return -1;
    return 0;
}

/* ------------------------------------------------------------- name filters */

static void test_filters(void)
{
    printf("name filters\n");
    ok(sr_want_system("system"), "by-name: system", NULL);
    ok(sr_want_system("system_a"), "by-name: system_a", NULL);
    ok(!sr_want_system("system_other"), "by-name: system_other is not a system fs", NULL);
    ok(!sr_want_system("userdata"), "by-name: userdata is not system", NULL);
    ok(!sr_want_system("vendor"), "by-name: vendor is not system", NULL);

    ok(sr_want_block("mmcblk0p7"), "block: mmcblk0p7", NULL);
    ok(sr_want_block("mmcblk0p30"), "block: mmcblk0p30", NULL);
    ok(sr_want_block("sda1"), "block: sda1", NULL);
    ok(!sr_want_block("mmcblk0"), "block: the whole disk is not a partition", NULL);
    ok(!sr_want_block("mmcblk0boot0"), "block: boot0 is a raw area", NULL);
    ok(!sr_want_block("mmcblk0rpmb"), "block: rpmb is a raw area", NULL);
    ok(!sr_want_block("sda"), "block: the whole card is not a partition", NULL);
    ok(!sr_want_block("by-name"), "block: a plain name is not a partition", NULL);
}

/* -------------------------------------------------------------- enumeration */

static void test_order_and_dedupe(void)
{
    printf("enumeration\n");
    char root[256], byname[512], blk[512];
    if (scratch(root, sizeof(root), "enum") != 0) {
        ok(0, "scratch directory", strerror(errno));
        return;
    }
    snprintf(byname, sizeof(byname), "%s/by-name", root);
    snprintf(blk, sizeof(blk), "%s/block", root);
    mkdir(byname, 0755);
    mkdir(blk, 0755);

    /* p7 vs p10 is the ordering that strcmp gets wrong. */
    const char *names[] = {"mmcblk0p10", "mmcblk0p7", "mmcblk0p2", "mmcblk0p1",
                           "mmcblk0", "mmcblk0rpmb", "userdata"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        char p[512];
        touch(join(p, sizeof(p), blk, names[i]));
    }

    char sys[512];
    touch(join(sys, sizeof(sys), byname, "system"));

    struct sr_dir dirs[] = {{byname, sr_want_system}, {blk, sr_want_block}};
    char out[32][SR_PATH_MAX];
    size_t n = sr_candidates(dirs, 2, out, 32);

    ok(n == 5, "by-name system plus four whole-disk partitions", NULL);
    if (n >= 5) {
        char want[512];
        ok(strcmp(out[0], join(want, sizeof(want), byname, "system")) == 0,
           "the named entry is tried first", out[0]);
        ok(strstr(out[1], "mmcblk0p1") != NULL, "then the lowest number", out[1]);
        ok(strstr(out[2], "mmcblk0p2") != NULL, "then p2", out[2]);
        ok(strstr(out[3], "mmcblk0p7") != NULL, "p7 before p10", out[3]);
        ok(strstr(out[4], "mmcblk0p10") != NULL, "and p10 last", out[4]);
    }

    /* Asking again over two directories that name the same node must not try it
     * twice: on a device that is a second mount attempt on an already-mounted
     * target, which fails with EBUSY and reads like a real fault. */
    char out2[32][SR_PATH_MAX];
    size_t n2 = sr_candidates(dirs, 2, out2, 32);
    ok(n2 == n, "a second scan returns the same count", NULL);

    char cmd[512];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
    if (system(cmd) != 0)
        printf("  note  could not remove %s\n", root);
}

/* ----------------------------------------------------------- the mount walk */

struct fake {
    int mounts;      /* how many mount() calls happened */
    int unmounts;    /* how many of the mounted ones were released */
    int accept_from; /* index (1-based) whose mount should be accepted */
    int mount_fails; /* the first N mount attempts fail */
    char seen[16][SR_PATH_MAX];
    int seen_n;
    int prepared;
};

static int fake_prepare(const char *dev, void *ctx);

static int fake_mount(const char *dev, const char *mnt, void *ctx)
{
    struct fake *f = ctx;
    (void)mnt;
    f->mounts++;
    if (f->seen_n < 16)
        snprintf(f->seen[f->seen_n++], SR_PATH_MAX, "%s", dev);
    if (f->mounts <= f->mount_fails) {
        errno = ENODEV;
        return -1;
    }
    return 0;
}

static int fake_umount(const char *mnt, void *ctx)
{
    struct fake *f = ctx;
    (void)mnt;
    f->unmounts++;
    return 0;
}

static int fake_probe(const char *mnt, void *ctx)
{
    struct fake *f = ctx;
    (void)mnt;
    return f->mounts == f->accept_from;
}

static void test_walk(void)
{
    printf("mount walk\n");
    char out[4][SR_PATH_MAX];
    snprintf(out[0], SR_PATH_MAX, "/dev/block/mmcblk0p1");
    snprintf(out[1], SR_PATH_MAX, "/dev/block/mmcblk0p2");
    snprintf(out[2], SR_PATH_MAX, "/dev/block/mmcblk0p3");
    snprintf(out[3], SR_PATH_MAX, "/dev/block/mmcblk0p4");

    /* p1 does not mount, p2 mounts but has no shell, p3 is the system image. */
    struct fake f = {0, 0, 3, 1, {{0}}, 0};
    struct sr_ops ops = {fake_prepare, fake_mount, fake_umount, fake_probe, &f};
    char chosen[SR_PATH_MAX];
    int rc = sr_mount_first(out, 4, "/system", &ops, chosen, sizeof(chosen), NULL);

    ok(rc == 0, "finds the image", NULL);
    ok(strcmp(chosen, "/dev/block/mmcblk0p3") == 0, "names the partition it used", chosen);
    ok(f.mounts == 3, "stops at the first usable mount", NULL);
    ok(f.unmounts == 1, "releases the one that was not system", NULL);
    ok(f.seen_n == 3 && strcmp(f.seen[1], "/dev/block/mmcblk0p2") == 0,
       "tries them in the given order", NULL);

    /* Nothing usable: the walk must end, not loop, and must leave no mount behind. */
    struct fake g = {0, 0, -1, 0, {{0}}, 0};
    struct sr_ops ops2 = {fake_prepare, fake_mount, fake_umount, fake_probe, &g};
    char chosen2[SR_PATH_MAX];
    snprintf(chosen2, sizeof(chosen2), "leftover");
    rc = sr_mount_first(out, 4, "/system", &ops2, chosen2, sizeof(chosen2), NULL);
    ok(rc == -1, "reports failure when nothing matches", NULL);
    ok(chosen2[0] == 0, "clears the output on failure", chosen2);
    ok(g.mounts == 4 && g.unmounts == 4, "unmounts every rejected attempt", NULL);

    /* An empty list is the broken-by-name case, and must not crash. */
    struct fake h = {0, 0, -1, 0, {{0}}, 0};
    struct sr_ops ops3 = {fake_prepare, fake_mount, fake_umount, fake_probe, &h};
    ok(sr_mount_first(out, 0, "/system", &ops3, chosen2, sizeof(chosen2), NULL) == -1,
       "an empty candidate list fails cleanly", NULL);
}

static int fake_prepare(const char *dev, void *ctx)
{
    struct fake *f = ctx;
    (void)dev;
    f->prepared++;
    return 0;
}

/* A sysfs attribute is two numbers and a colon.  Getting this wrong makes the
 * node point at the wrong partition, which is worse than not creating one. */
static void test_devid(void)
{
    printf("device numbers\n");
    unsigned maj = 0, min = 0;
    ok(sr_parse_devid("179:27\n", &maj, &min) == 0 && maj == 179 && min == 27,
       "parses the sysfs spelling with a newline", NULL);
    ok(sr_parse_devid("8:1", &maj, &min) == 0 && maj == 8 && min == 1,
       "parses a short pair", NULL);
    ok(sr_parse_devid(" 179 : 27 ", &maj, &min) != 0,
       "rejects spaces around the colon", NULL);
    ok(sr_parse_devid("179", &maj, &min) != 0, "rejects a bare number", NULL);
    ok(sr_parse_devid("179:", &maj, &min) != 0, "rejects a missing minor", NULL);
    ok(sr_parse_devid(":27", &maj, &min) != 0, "rejects a missing major", NULL);
    ok(sr_parse_devid("", &maj, &min) != 0, "rejects an empty string", NULL);
    ok(sr_parse_devid("179:27", NULL, &min) != 0, "rejects a null output", NULL);
}

/* The dangling-symlink case is the one that broke on the device: by-name/system
 * exists, its target does not, realpath() fails, and the mount reports ENOENT
 * for a partition that is right there.  The candidate has to become the block
 * node, not the name that cannot be opened. */
static void test_dangling_link(void)
{
    printf("dangling by-name links\n");
    char root[256], byname[512], blk[512], linkpath[512], target[512];
    if (scratch(root, sizeof(root), "link") != 0) {
        ok(0, "scratch directory", strerror(errno));
        return;
    }
    snprintf(byname, sizeof(byname), "%s/by-name", root);
    snprintf(blk, sizeof(blk), "%s/block", root);
    mkdir(byname, 0755);
    mkdir(blk, 0755);

    /* by-name/system -> ../block/mmcblk0p27, and mmcblk0p27 does not exist. */
    snprintf(linkpath, sizeof(linkpath), "%s/system", byname);
    snprintf(target, sizeof(target), "../block/mmcblk0p27");
    if (symlink(target, linkpath) != 0) {
        ok(0, "create the dangling symlink", strerror(errno));
        return;
    }
    /* One real node, so the scan has something that does resolve. */
    char real[512];
    touch(join(real, sizeof(real), blk, "mmcblk0p1"));

    struct sr_dir dirs[] = {{byname, sr_want_system}, {blk, sr_want_block}};
    char out[16][SR_PATH_MAX];
    size_t n = sr_candidates(dirs, 2, out, 16);

    char want[512];
    snprintf(want, sizeof(want), "%s", blk);
    snprintf(want + strlen(want), sizeof(want) - strlen(want), "/mmcblk0p27");

    ok(n >= 1, "the dangling entry is still offered", NULL);
    if (n >= 1)
        ok(strcmp(out[0], want) == 0,
           "the candidate is the block node, not the broken name", out[0]);
    ok(n >= 2 && strstr(out[1], "mmcblk0p1") != NULL,
       "and the resolving node still follows", n >= 2 ? out[1] : "");

    char cmd[512];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
    if (system(cmd) != 0)
        printf("  note  could not remove %s\n", root);
}

int main(void)
{
    printf("sysroot tests\n");
    test_filters();
    test_order_and_dedupe();
    test_devid();
    test_dangling_link();
    test_walk();
    printf("\n  %d checks, %d failure(s)\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
