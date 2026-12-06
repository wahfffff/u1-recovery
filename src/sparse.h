/* Android sparse image parsing.
 *
 * phh's GSIs ship as sparse images, not raw ext4: the file starts with
 * 0xED26FF3A and is a sequence of chunks, each either raw data, a repeated
 * 4-byte fill, or "these blocks are unused".  Writing such a file to a
 * partition with dd puts the sparse headers on the partition instead of a
 * filesystem, and the device then fails to boot with no message that points
 * at the cause.
 *
 * This module parses the headers only; the caller does the writing.  It is a
 * separate translation unit with no syscalls so the host test can exercise
 * every malformed case without a device.
 */
#ifndef U1_SPARSE_H
#define U1_SPARSE_H

#include <stddef.h>

#define SPARSE_MAGIC        0xED26FF3Au
#define SPARSE_HEADER_BYTES 28
#define SPARSE_CHUNK_BYTES  12

/* Chunk types.  CRC32 chunks carry a checksum of everything written so far;
 * it is skipped rather than verified -- a wrong checksum is still a write we
 * cannot undo, so failing on it afterwards would only add a second failure. */
#define SPARSE_RAW        0xCAC1
#define SPARSE_FILL       0xCAC2
#define SPARSE_DONT_CARE  0xCAC3
#define SPARSE_CRC32      0xCAC4

struct sparse_header {
    unsigned int file_hdr_sz;      /* where the first chunk starts */
    unsigned int chunk_hdr_sz;     /* size of every chunk header */
    unsigned int blk_sz;
    unsigned int total_blks;
    unsigned int total_chunks;
    unsigned long long raw_size;   /* total_blks * blk_sz */
};

struct sparse_chunk {
    unsigned int type;
    unsigned int blk_count;
    unsigned int total_sz;         /* includes the 12-byte chunk header */
    unsigned int payload_sz;       /* total_sz - 12 */
};

/* Little-endian read of four bytes; endianness-independent by construction. */
static inline unsigned int sparse_le32(const unsigned char *p)
{
    return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
           ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

/* Twelve bytes start a sparse image? */
int sparse_is(const unsigned char *head, size_t n);

/* Parse the 28-byte file header.  Returns 0 on success, -1 with a message in
 * err when the image is sparse but unusable. */
int sparse_parse_header(const unsigned char *hdr, size_t n,
                        struct sparse_header *out, char *err, size_t errn);

/* Parse one 12-byte chunk header.  Returns 0 on success, -1 with a message in
 * err for an unknown type or an impossible size. */
int sparse_parse_chunk(const unsigned char *hdr, size_t n,
                       unsigned int expected_blk_sz,
                       struct sparse_chunk *out, char *err, size_t errn);

/* Progress callback; may be NULL.  Called once per chunk with the number of
 * bytes written so far and the raw size the header declares. */
typedef void (*sparse_progress)(unsigned long long done,
                                unsigned long long total, void *ctx);

/* Expand the chunk stream of an already-parsed image from in to out.
 *
 * The reader is positioned at the first chunk.  Nothing is buffered beyond a
 * fixed window, so memory use does not grow with the image.  Returns 0 when
 * exactly raw_size bytes were written, -1 with a message in err otherwise --
 * including the case where the chunk stream ends short or runs long, which is
 * how a truncated download is caught before the device is told to reboot. */
int sparse_expand(int in, int out, const struct sparse_header *sh,
                  char *err, size_t errn,
                  sparse_progress progress, void *ctx);

#endif /* U1_SPARSE_H */
