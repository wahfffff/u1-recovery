/* Host tests for the sparse-image header parser.
 *
 * The real images that matter are on the device, but the parse is pure and the
 * failure modes are the ones worth pinning: a header that claims a smaller
 * block size than the data uses, a chunk whose size disagrees with its block
 * count, an unknown chunk type.  Each of those, if accepted, produces a
 * partition full of sparse headers instead of an ext4 filesystem -- which
 * fails at boot with nothing pointing back here.
 *
 * Build and run:  sh tests/run_tests.sh
 */
#include "../src/sparse.h"

#include <stdio.h>
#include <string.h>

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

/* A 28-byte header with the fields the parser inspects. */
static void make_header(unsigned char *h, unsigned int blk_sz,
                        unsigned int total_blks, unsigned int total_chunks)
{
    memset(h, 0, SPARSE_HEADER_BYTES);
    put_le32(h, 0xED26FF3A);
    put_le16(h + 4, 1);          /* major */
    put_le16(h + 6, 0);          /* minor */
    put_le16(h + 8, 28);         /* file header size */
    put_le16(h + 10, 12);        /* chunk header size */
    put_le32(h + 12, blk_sz);
    put_le32(h + 16, total_blks);
    put_le32(h + 20, total_chunks);
}

static void make_chunk(unsigned char *c, unsigned int type,
                       unsigned int blk_count, unsigned int total_sz)
{
    memset(c, 0, SPARSE_CHUNK_BYTES);
    put_le16(c, type);
    put_le16(c + 2, 0);
    put_le32(c + 4, blk_count);
    put_le32(c + 8, total_sz);
}

int main(void)
{
    unsigned char h[SPARSE_HEADER_BYTES];
    unsigned char c[SPARSE_CHUNK_BYTES];
    struct sparse_header sh;
    struct sparse_chunk sc;
    char err[128];

    printf("sparse header\n");

    make_header(h, 4096, 441432, 21);
    ok(sparse_is(h, 4) == 1, "magic is recognised", NULL);

    err[0] = 0;
    ok(sparse_parse_header(h, sizeof h, &sh, err, sizeof err) == 0,
       "a normal header parses", err);
    ok(sh.blk_sz == 4096, "block size is kept", NULL);
    ok(sh.total_blks == 441432, "block count is kept", NULL);
    ok(sh.total_chunks == 21, "chunk count is kept", NULL);
    ok(sh.raw_size == 441432ULL * 4096ULL,
       "raw size is blocks times block size", NULL);
    ok(sh.file_hdr_sz == 28, "file header size is kept", NULL);
    ok(sh.chunk_hdr_sz == 12, "chunk header size is kept", NULL);

    /* The magic is what decides whether to convert at all, so three bytes is
     * not enough to say yes. */
    ok(sparse_is(h, 3) == 0, "three bytes cannot claim to be sparse", NULL);
    ok(sparse_is(h, 4) == 1, "four bytes can", NULL);

    printf("sparse header rejections\n");

    {
        unsigned char bad[SPARSE_HEADER_BYTES];
        memcpy(bad, h, sizeof bad);
        bad[0] = 0x00;
        err[0] = 0;
        ok(sparse_parse_header(bad, sizeof bad, &sh, err, sizeof err) != 0,
           "wrong magic is refused", err);
    }
    {
        err[0] = 0;
        ok(sparse_parse_header(h, 20, &sh, err, sizeof err) != 0,
           "a truncated header is refused", err);
    }
    {
        unsigned char v2[SPARSE_HEADER_BYTES];
        memcpy(v2, h, sizeof v2);
        put_le16(v2 + 4, 2);
        err[0] = 0;
        ok(sparse_parse_header(v2, sizeof v2, &sh, err, sizeof err) != 0,
           "a future major version is refused, not guessed", err);
    }
    {
        unsigned char z[SPARSE_HEADER_BYTES];
        make_header(z, 0, 10, 1);
        err[0] = 0;
        ok(sparse_parse_header(z, sizeof z, &sh, err, sizeof err) != 0,
           "a zero block size is refused", err);
    }
    {
        unsigned char n[SPARSE_HEADER_BYTES];
        make_header(n, 3000, 10, 1);   /* not a power of two */
        err[0] = 0;
        ok(sparse_parse_header(n, sizeof n, &sh, err, sizeof err) != 0,
           "a block size that is not a power of two is refused", err);
    }
    {
        unsigned char e[SPARSE_HEADER_BYTES];
        make_header(e, 4096, 0, 1);
        err[0] = 0;
        ok(sparse_parse_header(e, sizeof e, &sh, err, sizeof err) != 0,
           "an image with no blocks is refused", err);
    }
    {
        unsigned char e[SPARSE_HEADER_BYTES];
        make_header(e, 4096, 10, 0);
        err[0] = 0;
        ok(sparse_parse_header(e, sizeof e, &sh, err, sizeof err) != 0,
           "an image with no chunks is refused", err);
    }
    {
        unsigned char small[SPARSE_HEADER_BYTES];
        make_header(small, 4096, 10, 1);
        put_le16(small + 8, 16);   /* file header shorter than 28 */
        err[0] = 0;
        ok(sparse_parse_header(small, sizeof small, &sh, err, sizeof err) != 0,
           "a header that cannot hold its own fields is refused", err);
    }
    {
        unsigned char small[SPARSE_HEADER_BYTES];
        make_header(small, 4096, 10, 1);
        put_le16(small + 10, 8);
        err[0] = 0;
        ok(sparse_parse_header(small, sizeof small, &sh, err, sizeof err) != 0,
           "a chunk header that cannot hold its own fields is refused", err);
    }

    printf("sparse chunks\n");

    make_header(h, 4096, 441432, 21);

    make_chunk(c, SPARSE_RAW, 2, 12 + 2 * 4096);
    err[0] = 0;
    ok(sparse_parse_chunk(c, sizeof c, 4096, &sc, err, sizeof err) == 0,
       "a raw chunk parses", err);
    ok(sc.type == SPARSE_RAW, "raw type survives", NULL);
    ok(sc.blk_count == 2, "raw block count survives", NULL);
    ok(sc.payload_sz == 2 * 4096, "raw payload size is derived", NULL);

    make_chunk(c, SPARSE_FILL, 100, 12 + 4);
    err[0] = 0;
    ok(sparse_parse_chunk(c, sizeof c, 4096, &sc, err, sizeof err) == 0,
       "a fill chunk parses", err);
    ok(sc.payload_sz == 4, "fill payload is four bytes", NULL);

    make_chunk(c, SPARSE_DONT_CARE, 106, 12);
    err[0] = 0;
    ok(sparse_parse_chunk(c, sizeof c, 4096, &sc, err, sizeof err) == 0,
       "a don't-care chunk parses", err);
    ok(sc.payload_sz == 0, "don't-care has no payload", NULL);

    make_chunk(c, SPARSE_CRC32, 1, 12 + 4);
    err[0] = 0;
    ok(sparse_parse_chunk(c, sizeof c, 4096, &sc, err, sizeof err) == 0,
       "a crc chunk parses", err);

    /* Every writer emits crc chunks with chunk_sz 0; refusing those would
     * reject real images. */
    make_chunk(c, SPARSE_CRC32, 0, 12 + 4);
    err[0] = 0;
    ok(sparse_parse_chunk(c, sizeof c, 4096, &sc, err, sizeof err) == 0,
       "a crc chunk covering no blocks is still valid", err);

    printf("sparse chunk rejections\n");

    /* A raw chunk that claims two blocks but carries one block of payload is
     * the single most dangerous case: the writer would consume the next chunk
     * header as data and every block after it would be shifted. */
    make_chunk(c, SPARSE_RAW, 2, 12 + 4096);
    err[0] = 0;
    ok(sparse_parse_chunk(c, sizeof c, 4096, &sc, err, sizeof err) != 0,
       "a raw chunk whose size disagrees with its blocks is refused", err);

    make_chunk(c, SPARSE_RAW, 1, 12);
    err[0] = 0;
    ok(sparse_parse_chunk(c, sizeof c, 4096, &sc, err, sizeof err) != 0,
       "a raw chunk with no payload is refused", err);

    make_chunk(c, SPARSE_FILL, 10, 12 + 3);
    err[0] = 0;
    ok(sparse_parse_chunk(c, sizeof c, 4096, &sc, err, sizeof err) != 0,
       "a fill chunk without four bytes is refused", err);

    make_chunk(c, SPARSE_DONT_CARE, 10, 12 + 8);
    err[0] = 0;
    ok(sparse_parse_chunk(c, sizeof c, 4096, &sc, err, sizeof err) != 0,
       "a don't-care chunk with a payload is refused", err);

    make_chunk(c, 0x1234, 1, 12 + 4096);
    err[0] = 0;
    ok(sparse_parse_chunk(c, sizeof c, 4096, &sc, err, sizeof err) != 0,
       "an unknown chunk type is refused", err);

    make_chunk(c, SPARSE_RAW, 1, 12 + 8);
    err[0] = 0;
    ok(sparse_parse_chunk(c, sizeof c, 4096, &sc, err, sizeof err) != 0,
       "a chunk total size below its header is refused", err);

    make_chunk(c, SPARSE_RAW, 0, 12);
    err[0] = 0;
    ok(sparse_parse_chunk(c, sizeof c, 4096, &sc, err, sizeof err) != 0,
       "a chunk covering no blocks is refused", err);

    err[0] = 0;
    ok(sparse_parse_chunk(c, 8, 4096, &sc, err, sizeof err) != 0,
       "a truncated chunk header is refused", err);

    /* Real headers from the arm64 vanilla image, byte for byte: 4096-byte
     * blocks, 441432 blocks, 21 chunks, first chunk raw over 32770 blocks. */
    {
        static const unsigned char real_file_hdr[28] = {
            0x3A, 0xFF, 0x26, 0xED, 0x01, 0x00, 0x00, 0x00,
            0x1C, 0x00, 0x0C, 0x00, 0x00, 0x10, 0x00, 0x00,
            /* total_blks 441432 = 0x06BC58, little endian */
            0x58, 0xBC, 0x06, 0x00,
            /* total_chunks 21 */
            0x15, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00
        };
        err[0] = 0;
        ok(sparse_parse_header(real_file_hdr, sizeof real_file_hdr, &sh,
                               err, sizeof err) == 0,
           "the header of the real arm64 image parses", err);
        ok(sh.raw_size == 1808105472ULL,
           "the real image is 1808105472 bytes raw", NULL);

        static const unsigned char real_chunk0[12] = {
            0xC1, 0xCA, 0x00, 0x00,
            /* chunk blocks 32770 = 0x008002 */
            0x02, 0x80, 0x00, 0x00,
            /* total size 134225932 = 0x0800010C */
            0x0C, 0x20, 0x00, 0x08
        };
        err[0] = 0;
        ok(sparse_parse_chunk(real_chunk0, sizeof real_chunk0, 4096, &sc,
                              err, sizeof err) == 0,
           "the real image's first chunk parses", err);
        ok(sc.blk_count == 32770, "its block count is 32770", NULL);
    }

    printf("\n  %d checks, %d failure(s)\n", checks, failures);
    return failures ? 1 : 0;
}
