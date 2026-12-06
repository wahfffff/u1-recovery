/* Host test for the sparse expander.
 *
 * The unit tests in test_sparse.c prove the headers parse.  This one proves the
 * bytes come out right, which is the part that decides whether a phone boots:
 * a chunk stream whose blocks land one block early produces a partition that
 * looks written and is not a filesystem.
 *
 * The image is built here byte by byte and the output is compared back to an
 * independently constructed expectation, so a shared mistake between writer and
 * reader cannot make this pass.
 *
 * Build and run:  sh tests/run_tests.sh
 */
#include "../src/sparse.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

static void put_le32(unsigned char *p, unsigned int v)
{
    p[0] = (unsigned char)(v & 0xFF);
    p[1] = (unsigned char)((v >> 8) & 0xFF);
    p[2] = (unsigned char)((v >> 16) & 0xFF);
    p[3] = (unsigned char)((v >> 24) & 0xFF);
}

static void put_le16(unsigned char *p, unsigned int v)
{
    p[0] = (unsigned char)(v & 0xFF);
    p[1] = (unsigned char)((v >> 8) & 0xFF);
}

static void header(unsigned char *h, unsigned int blk, unsigned int blocks,
                   unsigned int chunks)
{
    memset(h, 0, SPARSE_HEADER_BYTES);
    put_le32(h, 0xED26FF3A);
    put_le16(h + 4, 1);
    put_le16(h + 6, 0);
    put_le16(h + 8, 28);
    put_le16(h + 10, 12);
    put_le32(h + 12, blk);
    put_le32(h + 16, blocks);
    put_le32(h + 20, chunks);
    put_le32(h + 24, 0);
}

static void chunk(unsigned char *c, unsigned int type, unsigned int blocks,
                  unsigned int total_sz)
{
    memset(c, 0, SPARSE_CHUNK_BYTES);
    put_le16(c, type);
    put_le32(c + 4, blocks);
    put_le32(c + 8, total_sz);
}

/* A file that holds data, then a fill, then skipped blocks, then a crc. */
struct image {
    unsigned char *bytes;
    size_t len;
};

#define BLK 4096u
#define RAW_BLOCKS 3u
#define FILL_BLOCKS 2u
#define SKIP_BLOCKS 2u
#define TOTAL_BLOCKS (RAW_BLOCKS + FILL_BLOCKS + SKIP_BLOCKS)

/* The four bytes a fill chunk repeats.  Spelled as an array because a
 * string literal here would depend on how the escapes survive the editor. */
static const unsigned char FILL_PAT[4] = {0x11, 0x22, 0x33, 0x44};

static struct image build(void)
{
    /* 28 + (12 + 3*4096) + (12 + 4) + 12 + (12 + 4) */
    size_t cap = SPARSE_HEADER_BYTES + SPARSE_CHUNK_BYTES + RAW_BLOCKS * BLK
               + SPARSE_CHUNK_BYTES + 4
               + SPARSE_CHUNK_BYTES
               + SPARSE_CHUNK_BYTES + 4;
    unsigned char *b = calloc(1, cap);
    size_t o = 0;

    header(b, BLK, TOTAL_BLOCKS, 4);
    o += SPARSE_HEADER_BYTES;

    chunk(b + o, SPARSE_RAW, RAW_BLOCKS, 12 + RAW_BLOCKS * BLK);
    o += SPARSE_CHUNK_BYTES;
    for (unsigned i = 0; i < RAW_BLOCKS * BLK; i++)
        b[o + i] = (unsigned char)('a' + (i % 26));
    o += RAW_BLOCKS * BLK;

    chunk(b + o, SPARSE_FILL, FILL_BLOCKS, 12 + 4);
    o += SPARSE_CHUNK_BYTES;
    b[o + 0] = 0x11; b[o + 1] = 0x22; b[o + 2] = 0x33; b[o + 3] = 0x44;
    o += 4;

    chunk(b + o, SPARSE_DONT_CARE, SKIP_BLOCKS, 12);
    o += SPARSE_CHUNK_BYTES;

    chunk(b + o, SPARSE_CRC32, 0, 12 + 4);
    o += SPARSE_CHUNK_BYTES;
    o += 4;

    struct image img = {b, o};
    return img;
}

/* What the output must be, written out independently of the expander. */
static unsigned char *expect(size_t *lenp)
{
    size_t len = (size_t)TOTAL_BLOCKS * BLK;
    unsigned char *e = calloc(1, len);
    for (unsigned i = 0; i < RAW_BLOCKS * BLK; i++)
        e[i] = (unsigned char)('a' + (i % 26));
    for (unsigned i = 0; i < FILL_BLOCKS * BLK; i++)
        e[RAW_BLOCKS * BLK + i] = FILL_PAT[i & 3];
    /* SKIP_BLOCKS stay zero, which is what calloc gave us. */
    *lenp = len;
    return e;
}

int main(void)
{
    struct image img = build();
    size_t want_len = 0;
    unsigned char *want = expect(&want_len);

    printf("expand a well-formed image\n");

    char tmp[] = "/tmp/blre-sparse-XXXXXX";
    int fd = mkstemp(tmp);
    if (fd < 0) {
        printf("  FAIL  mkstemp: %s\n", strerror(errno));
        return 1;
    }

    struct sparse_header sh;
    char err[160];
    err[0] = 0;
    ok(sparse_parse_header(img.bytes, SPARSE_HEADER_BYTES, &sh, err, sizeof err) == 0,
       "the header parses", err);
    ok(sh.raw_size == want_len, "raw size is the expected length", NULL);

    int pipe_in[2];
    if (pipe(pipe_in) != 0) {
        printf("  FAIL  pipe: %s\n", strerror(errno));
        return 1;
    }
    if (write(pipe_in[1], img.bytes, img.len) != (ssize_t)img.len) {
        printf("  FAIL  write to pipe\n");
        return 1;
    }
    close(pipe_in[1]);

    /* The file header has to be consumed before the chunk stream begins; the
     * expander expects to be positioned there. */
    unsigned char skip[SPARSE_HEADER_BYTES];
    ok(read(pipe_in[0], skip, sizeof skip) == (ssize_t)sizeof skip,
       "the header can be consumed first", NULL);

    err[0] = 0;
    int rc = sparse_expand(pipe_in[0], fd, &sh, err, sizeof err, NULL, NULL);
    ok(rc == 0, "the image expands", err);

    off_t got_len = lseek(fd, 0, SEEK_END);
    ok(got_len == (off_t)want_len, "output length equals raw size", NULL);

    unsigned char *got = malloc(want_len ? want_len : 1);
    lseek(fd, 0, SEEK_SET);
    ssize_t rd = read(fd, got, want_len);
    ok(rd == (ssize_t)want_len, "output can be read back", NULL);

    if (rd == (ssize_t)want_len) {
        size_t first = 0;
        while (first < want_len && got[first] == want[first])
            first++;
        ok(first == want_len, "every byte matches the independent expectation",
           NULL);
        if (first != want_len) {
            printf("        first difference at byte %zu\n", first);
        }
    }

    /* The three regions, checked by name so a failure says which kind of chunk
     * went wrong instead of only "bytes differ". */
    ok(memcmp(got, want, RAW_BLOCKS * BLK) == 0, "raw blocks are exact", NULL);
    ok(memcmp(got + RAW_BLOCKS * BLK, want + RAW_BLOCKS * BLK,
              FILL_BLOCKS * BLK) == 0, "fill blocks repeat the pattern", NULL);
    {
        int all_zero = 1;
        for (size_t i = 0; i < SKIP_BLOCKS * BLK; i++) {
            if (got[(RAW_BLOCKS + FILL_BLOCKS) * BLK + i] != 0) {
                all_zero = 0;
                break;
            }
        }
        ok(all_zero, "don't-care blocks are zeroed", NULL);
    }
    /* A CRC chunk must not consume output. */
    ok(got_len == (off_t)((size_t)TOTAL_BLOCKS * BLK),
       "the crc chunk adds no output", NULL);

    close(fd);
    unlink(tmp);

    printf("expand rejections\n");

    /* A stream that stops early: the check that turns a truncated download
     * into a message instead of a half-written system partition. */
    {
        char t2[] = "/tmp/blre-sparse-XXXXXX";
        int fd2 = mkstemp(t2);
        struct sparse_header truncated = sh;
        truncated.raw_size = sh.raw_size + BLK;   /* declares one block more */

        int p2[2];
        pipe(p2);
        write(p2[1], img.bytes + SPARSE_HEADER_BYTES,
              img.len - SPARSE_HEADER_BYTES);
        close(p2[1]);

        err[0] = 0;
        ok(sparse_expand(p2[0], fd2, &truncated, err, sizeof err, NULL, NULL) != 0,
           "a stream that ends short is refused", err);
        close(p2[0]);
        close(fd2);
        unlink(t2);
    }

    /* A chunk header that is not there at all. */
    {
        char t3[] = "/tmp/blre-sparse-XXXXXX";
        int fd3 = mkstemp(t3);
        int p3[2];
        pipe(p3);
        close(p3[1]);   /* no chunk bytes at all */

        err[0] = 0;
        ok(sparse_expand(p3[0], fd3, &sh, err, sizeof err, NULL, NULL) != 0,
           "a missing chunk header is refused", err);
        close(p3[0]);
        close(fd3);
        unlink(t3);
    }

    free(img.bytes);
    free(want);
    free(got);

    printf("\n  %d checks, %d failure(s)\n", checks, failures);
    return failures ? 1 : 0;
}
