/* Android sparse image header parsing.  See sparse.h for why this exists. */
#include "sparse.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void set_err(char *err, size_t n, const char *msg)
{
    if (err && n)
        snprintf(err, n, "%s", msg);
}

int sparse_is(const unsigned char *head, size_t n)
{
    if (!head || n < 4)
        return 0;
    return sparse_le32(head) == SPARSE_MAGIC;
}

int sparse_parse_header(const unsigned char *hdr, size_t n,
                        struct sparse_header *out, char *err, size_t errn)
{
    if (!hdr || n < SPARSE_HEADER_BYTES) {
        set_err(err, errn, "sparse header is truncated");
        return -1;
    }
    if (sparse_le32(hdr) != SPARSE_MAGIC) {
        set_err(err, errn, "not a sparse image");
        return -1;
    }

    unsigned int major = (unsigned int)hdr[4] | ((unsigned int)hdr[5] << 8);
    unsigned int minor = (unsigned int)hdr[6] | ((unsigned int)hdr[7] << 8);
    unsigned int file_hdr_sz = (unsigned int)hdr[8] | ((unsigned int)hdr[9] << 8);
    unsigned int chunk_hdr_sz = (unsigned int)hdr[10] | ((unsigned int)hdr[11] << 8);
    unsigned int blk_sz = sparse_le32(hdr + 12);
    unsigned int total_blks = sparse_le32(hdr + 16);
    unsigned int total_chunks = sparse_le32(hdr + 20);

    /* Version 1 is the only one that exists in the wild; a future major
     * version could change the chunk layout, so refusing beats guessing. */
    if (major != 1) {
        set_err(err, errn, "unsupported sparse major version");
        return -1;
    }
    (void)minor;

    if (file_hdr_sz < SPARSE_HEADER_BYTES) {
        set_err(err, errn, "file header smaller than the fields it must hold");
        return -1;
    }
    if (chunk_hdr_sz < SPARSE_CHUNK_BYTES) {
        set_err(err, errn, "chunk header smaller than the fields it must hold");
        return -1;
    }
    /* The block size is what every offset is multiplied by.  A zero or a
     * non-power-of-two here would make the write land on the wrong sectors. */
    if (blk_sz == 0 || (blk_sz & (blk_sz - 1)) != 0) {
        set_err(err, errn, "block size is not a power of two");
        return -1;
    }
    if (total_blks == 0 || total_chunks == 0) {
        set_err(err, errn, "image declares no blocks or no chunks");
        return -1;
    }

    out->file_hdr_sz = file_hdr_sz;
    out->chunk_hdr_sz = chunk_hdr_sz;
    out->blk_sz = blk_sz;
    out->total_blks = total_blks;
    out->total_chunks = total_chunks;
    out->raw_size = (unsigned long long)total_blks * (unsigned long long)blk_sz;
    return 0;
}

int sparse_parse_chunk(const unsigned char *hdr, size_t n,
                       unsigned int expected_blk_sz,
                       struct sparse_chunk *out, char *err, size_t errn)
{
    if (!hdr || n < SPARSE_CHUNK_BYTES) {
        set_err(err, errn, "chunk header is truncated");
        return -1;
    }

    unsigned int type = (unsigned int)hdr[0] | ((unsigned int)hdr[1] << 8);
    unsigned int blk_count = sparse_le32(hdr + 4);
    unsigned int total_sz = sparse_le32(hdr + 8);

    if (total_sz < SPARSE_CHUNK_BYTES) {
        set_err(err, errn, "chunk total size is smaller than its header");
        return -1;
    }
    (void)expected_blk_sz; /* the caller checks the product against the file */

    /* A CRC32 chunk describes no blocks -- its chunk_sz is 0 in every writer
     * that emits one -- so the "must cover at least one block" rule belongs to
     * the data-bearing types only. */
    if (type != SPARSE_CRC32 && blk_count == 0) {
        set_err(err, errn, "chunk covers no blocks");
        return -1;
    }

    switch (type) {
    case SPARSE_RAW:
        /* Raw payload is exactly one block per declared block. */
        if (total_sz - SPARSE_CHUNK_BYTES !=
            (unsigned int)((unsigned long long)blk_count * expected_blk_sz)) {
            set_err(err, errn, "raw chunk size does not match its block count");
            return -1;
        }
        break;
    case SPARSE_FILL:
        /* 4-byte pattern expanded across the blocks. */
        if (total_sz - SPARSE_CHUNK_BYTES != 4) {
            set_err(err, errn, "fill chunk does not carry exactly four bytes");
            return -1;
        }
        break;
    case SPARSE_DONT_CARE:
        if (total_sz != SPARSE_CHUNK_BYTES) {
            set_err(err, errn, "don't-care chunk carries a payload");
            return -1;
        }
        break;
    case SPARSE_CRC32:
        if (total_sz != SPARSE_CHUNK_BYTES + 4) {
            set_err(err, errn, "crc chunk does not carry exactly four bytes");
            return -1;
        }
        break;
    default:
        set_err(err, errn, "unknown chunk type");
        return -1;
    }

    out->type = type;
    out->blk_count = blk_count;
    out->total_sz = total_sz;
    out->payload_sz = total_sz - SPARSE_CHUNK_BYTES;
    return 0;
}

/* ------------------------------------------------------------------ expand */

static int read_all(int fd, void *buf, size_t n)
{
    unsigned char *p = buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, p + got, n - got);
        if (r <= 0)
            return -1;
        got += (size_t)r;
    }
    return 0;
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

static int push(int fd, const unsigned char *buf, unsigned long long n)
{
    while (n) {
        size_t want = n > (1u << 20) ? (size_t)(1u << 20) : (size_t)n;
        if (write_all(fd, buf, want) != 0)
            return -1;
        n -= want;
    }
    return 0;
}

int sparse_expand(int in, int out, const struct sparse_header *sh,
                  char *err, size_t errn,
                  sparse_progress progress, void *ctx)
{
    static unsigned char buf[1024 * 128];
    static unsigned char zero[1024 * 32];
    unsigned long long done = 0;

    if (!sh || sh->raw_size == 0) {
        set_err(err, errn, "nothing to expand");
        return -1;
    }

    for (unsigned int i = 0; i < sh->total_chunks; i++) {
        unsigned char ch[SPARSE_CHUNK_BYTES];
        struct sparse_chunk c;
        char cre[128];

        if (read_all(in, ch, sizeof ch) != 0) {
            set_err(err, errn, "chunk header is missing (truncated image)");
            return -1;
        }
        if (sparse_parse_chunk(ch, sizeof ch, sh->blk_sz, &c, cre, sizeof cre) != 0) {
            set_err(err, errn, cre);
            return -1;
        }

        unsigned long long bytes =
            (unsigned long long)c.blk_count * (unsigned long long)sh->blk_sz;

        /* Every chunk writes exactly blk_count blocks; a stream that would
         * overrun the declared image is as broken as one that falls short. */
        if (done + bytes > sh->raw_size) {
            set_err(err, errn, "chunk stream would exceed the declared size");
            return -1;
        }

        switch (c.type) {
        case SPARSE_RAW: {
            unsigned long long left = bytes;
            while (left) {
                size_t want = sizeof buf;
                if ((unsigned long long)want > left)
                    want = (size_t)left;
                if (read_all(in, buf, want) != 0) {
                    set_err(err, errn, "raw chunk ran out of payload");
                    return -1;
                }
                if (write_all(out, buf, want) != 0) {
                    set_err(err, errn, "write failed");
                    return -1;
                }
                left -= want;
            }
            break;
        }
        case SPARSE_FILL: {
            unsigned char pat[4];
            if (read_all(in, pat, sizeof pat) != 0) {
                set_err(err, errn, "fill chunk has no pattern");
                return -1;
            }
            for (size_t k = 0; k < sizeof buf; k++)
                buf[k] = pat[k & 3];
            if (push(out, buf, bytes) != 0) {
                set_err(err, errn, "write failed");
                return -1;
            }
            break;
        }
        case SPARSE_DONT_CARE: {
            /* Unreferenced blocks.  Zeroing rather than seeking keeps the
             * written byte count equal to raw_size, which is what the final
             * check compares -- and it means a partition never keeps fragments
             * of whatever was there before. */
            if (push(out, zero, bytes) != 0) {
                set_err(err, errn, "write failed");
                return -1;
            }
            break;
        }
        case SPARSE_CRC32: {
            unsigned char crc[4];
            if (read_all(in, crc, sizeof crc) != 0) {
                set_err(err, errn, "crc chunk has no checksum");
                return -1;
            }
            /* Not verified: the write has already happened, and refusing now
             * would only add a failure after the damage. */
            break;
        }
        default:
            set_err(err, errn, "unknown chunk type");
            return -1;
        }

        done += bytes;
        if (progress)
            progress(done, sh->raw_size, ctx);
    }

    if (done != sh->raw_size) {
        set_err(err, errn, "image ends before its declared size (truncated?)");
        return -1;
    }
    return 0;
}
