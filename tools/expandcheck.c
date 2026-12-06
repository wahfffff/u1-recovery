/* Walk a real sparse image the way the device will, without writing 1.7 GB.
 *
 * test_expand.c proves the writer emits the right bytes; this proves the
 * parser handles an image that was produced by someone else's tools -- 21
 * chunks, mixed raw and don't-care, 441432 blocks.  The first 8 KiB of output
 * is kept so the caller can check for the ext4 superblock, which is the thing
 * that decides whether the phone boots.
 *
 * Usage: expandcheck <image.img>
 *        prints: raw size, blocks written, and where the superblock magic is
 */
#include "../src/sparse.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define HEAD_KEEP 8192

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: expandcheck <image.img>\n");
        return 2;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) {
        perror(argv[1]);
        return 2;
    }

    unsigned char h[SPARSE_HEADER_BYTES];
    if (fread(h, 1, sizeof h, f) != sizeof h) {
        fprintf(stderr, "cannot read a header\n");
        return 2;
    }

    char err[160];
    if (!sparse_is(h, sizeof h)) {
        fprintf(stderr, "not a sparse image\n");
        return 2;
    }

    struct sparse_header sh;
    if (sparse_parse_header(h, sizeof h, &sh, err, sizeof err) != 0) {
        fprintf(stderr, "header: %s\n", err);
        return 2;
    }
    printf("declared raw size : %llu bytes (%.1f MiB)\n",
           sh.raw_size, sh.raw_size / 1048576.0);
    printf("block size        : %u\n", sh.blk_sz);
    printf("total blocks      : %u\n", sh.total_blks);
    printf("chunks            : %u\n", sh.total_chunks);

    if (sh.file_hdr_sz != SPARSE_HEADER_BYTES &&
        fseek(f, (long)sh.file_hdr_sz, SEEK_SET) != 0) {
        fprintf(stderr, "cannot seek past the file header\n");
        return 2;
    }

    static unsigned char buf[1024 * 128];
    static unsigned char head[HEAD_KEEP];
    unsigned long long done = 0;
    int kept = 0;
    unsigned int counts[4] = {0, 0, 0, 0};   /* raw, fill, dontcare, crc */

    for (unsigned int i = 0; i < sh.total_chunks; i++) {
        unsigned char ch[SPARSE_CHUNK_BYTES];
        struct sparse_chunk c;
        if (fread(ch, 1, sizeof ch, f) != sizeof ch) {
            fprintf(stderr, "chunk %u header missing (truncated)\n", i);
            return 1;
        }
        if (sparse_parse_chunk(ch, sizeof ch, sh.blk_sz, &c, err, sizeof err) != 0) {
            fprintf(stderr, "chunk %u: %s\n", i, err);
            return 1;
        }

        unsigned long long bytes =
            (unsigned long long)c.blk_count * (unsigned long long)sh.blk_sz;
        if (done + bytes > sh.raw_size) {
            fprintf(stderr, "chunk %u would overrun the declared size\n", i);
            return 1;
        }

        switch (c.type) {
        case SPARSE_RAW: {
            counts[0]++;
            unsigned long long left = bytes;
            while (left) {
                size_t want = sizeof buf;
                if ((unsigned long long)want > left)
                    want = (size_t)left;
                if (fread(buf, 1, want, f) != want) {
                    fprintf(stderr, "chunk %u payload truncated\n", i);
                    return 1;
                }
                if (kept < HEAD_KEEP) {
                    size_t n = HEAD_KEEP - (size_t)kept;
                    if (n > want)
                        n = want;
                    memcpy(head + kept, buf, n);
                    kept += (int)n;
                }
                left -= want;
            }
            break;
        }
        case SPARSE_FILL:
            counts[1]++;
            if (fread(buf, 1, 4, f) != 4) {
                fprintf(stderr, "chunk %u fill pattern truncated\n", i);
                return 1;
            }
            break;
        case SPARSE_DONT_CARE:
            counts[2]++;
            break;
        case SPARSE_CRC32:
            counts[3]++;
            if (fread(buf, 1, 4, f) != 4) {
                fprintf(stderr, "chunk %u crc truncated\n", i);
                return 1;
            }
            break;
        default:
            fprintf(stderr, "chunk %u unknown type\n", i);
            return 1;
        }
        done += bytes;
    }

    printf("walked            : %llu bytes (%.1f MiB)\n",
           done, done / 1048576.0);
    printf("chunks by type    : raw=%u fill=%u dont-care=%u crc=%u\n",
           counts[0], counts[1], counts[2], counts[3]);
    printf("short by          : %lld bytes\n", (long long)sh.raw_size - (long long)done);

    /* ext4 magic lives at byte 1080 inside the first block. */
    unsigned int magic = (unsigned int)head[0x438] | ((unsigned int)head[0x439] << 8);
    printf("first bytes       : %02x %02x %02x %02x\n",
           head[0], head[1], head[2], head[3]);
    printf("ext4 magic @0x438 : 0x%04X %s\n", magic,
           magic == 0xEF53 ? "(ext4 superblock - this will boot)" : "(NOT ext4)");

    if (magic == 0xEF53) {
        unsigned int log_bs = (unsigned int)head[0x418] |
                              ((unsigned int)head[0x419] << 8) |
                              ((unsigned int)head[0x41A] << 16) |
                              ((unsigned int)head[0x41B] << 24);
        unsigned int blocks = (unsigned int)head[0x404] |
                              ((unsigned int)head[0x405] << 8) |
                              ((unsigned int)head[0x406] << 16) |
                              ((unsigned int)head[0x407] << 24);
        unsigned int bsize = 1024u << log_bs;
        printf("ext4 block size   : %u\n", bsize);
        printf("ext4 fs blocks    : %u (= %.1f MiB)\n", blocks, blocks * (double)bsize / 1048576.0);
        printf("label             : %.16s\n", (const char *)(head + 0x478));
    }

    fclose(f);
    return magic == 0xEF53 ? 0 : 1;
}
