/*
 * helix.c - Emulator for the Acme Storage Company HelixDrive(TM) Model 1000
 *
 * CS 537 Fall 2026, Project 5
 *
 * Read helix.h first: it explains how the device behaves. This file shows how
 * the emulator produces that behavior. You are welcome to read it, but your
 * code must not depend on the details here (the block format, the growth
 * factor, how faults are made). The device's API is your only interface.
 *
 * THE STRAND
 * ----------
 * The emulator keeps the strand in an ordinary file, the "image". Strand offset
 * X is byte X of the image file. Appending to the strand means writing at the
 * end of the file.
 *
 * THE BLOCK FORMAT
 * ----------------
 * Every block on the strand looks like this:
 *
 *     MAGIC | LENGTH | PREV | CRC32 | DATA | ECC
 *
 *     MAGIC   4 bytes: A5 48 4C 58 (0xA5 then "HLX"). Marks the start of a block.
 *     LENGTH  4 bytes, little-endian: the number of DATA bytes (1..65536).
 *     PREV    8 bytes, little-endian: the offset of the block written just
 *             before this one, or NO_PREV (all ones) for the first block.
 *             Failed writes are not blocks, so PREV skips over them.
 *     CRC32   4 bytes, little-endian: CRC-32 (IEEE) of the LENGTH and PREV
 *             bytes followed by the DATA bytes.
 *     DATA    the caller's bytes.
 *     ECC     error-correction bytes, about 1.56 x the size of DATA. A real
 *             device would store erasure-coding parity here so it could repair
 *             damaged bases. The emulator stores placeholder (random) bytes,
 *             because its reads are always correct.
 *
 * ESCAPING
 * --------
 * The magic number must appear on the strand ONLY at the start of a block.
 * Since the magic number begins with the byte 0xA5, it is enough to make sure
 * 0xA5 never appears anywhere else. So everything after MAGIC (LENGTH, PREV,
 * CRC32, DATA, and ECC) is "escaped" as it is written:
 *
 *     0xA5  is stored as  0xDB 0x01
 *     0xDB  is stored as  0xDB 0x02     (0xDB is the escape byte itself)
 *     every other byte is stored as itself
 *
 * Reading undoes this. Escaping makes a block a little longer, by an amount
 * that depends on its contents: one more reason block offsets can't be
 * predicted.
 *
 * WRITE FAULTS
 * ------------
 * A failed write stores only the first part of a block: synthesis stops
 * somewhere before the end of DATA. What is left begins with MAGIC but is
 * incomplete, so the emulator never accepts it as a block:
 *   - if the strand ends inside it, there are not enough bytes to decode, and
 *   - otherwise the next block's 0xA5 appears where an escaped byte was
 *     expected, which cannot happen inside a complete block.
 * The bytes stay on the strand forever, which is why faults waste space.
 */

/* Ask for the POSIX calls (pread, pwrite, fsync) even when compiling with -std=c11. */
#define _POSIX_C_SOURCE 200809L

#include "helix.h"

#include <errno.h>      /* errno, EIO, EINVAL, ERANGE, ENOENT */
#include <fcntl.h>      /* open */
#include <stdlib.h>     /* malloc, free, rand, srand, getenv, atof, atoi */
#include <string.h>     /* memcmp, memcpy */
#include <time.h>       /* time */
#include <unistd.h>     /* pread, pwrite, lseek, fsync, close, getpid */

/* Probability that a write fails when HELIX_FAULT_RATE is not set: 1 in 100. */
#define DEFAULT_FAULT_RATE 0.01

/* The block format (see the comment at the top of this file). */
static const unsigned char MAGIC[4] = { 0xA5, 'H', 'L', 'X' };
#define MAGIC_LEN    4
#define HEADER_LEN   16         /* LENGTH + PREV + CRC32, before escaping */
#define CRC_OFFSET   12         /* where CRC32 sits in the header; it covers the bytes before it */
#define NO_PREV      UINT64_MAX /* PREV value of the first block on the strand */
#define ESC          0xDB       /* escape byte */
#define ESC_MAGIC    0x01       /* ESC ESC_MAGIC stands for 0xA5 */
#define ESC_ESC      0x02       /* ESC ESC_ESC   stands for 0xDB */

/*
 * ECC size: ECC_PERCENT percent of the data size, plus 0..MAX_JITTER more
 * bytes chosen at random. With the 156% here, a block takes about 2.56 x its
 * data size on the strand.
 */
#define ECC_PERCENT  156
#define MAX_JITTER   16

/*
 * The most bytes an escaped block can occupy on the strand, not counting ECC:
 * the magic number, then every header and data byte doubled by escaping.
 */
#define MAX_FRAME_LEN (MAGIC_LEN + 2 * (HEADER_LEN + HELIX_MAX_BLOCK_SIZE))

/* Everything the emulator needs to remember about an open device. */
struct helix {
    int fd;               /* the open image file */
    uint64_t length;      /* strand length = image file size */
    ssize_t last_block;   /* offset of the most recent block, or -1 if none */
    double fault_rate;    /* probability that a helix_write() fails */
};


/* ------------------------------------------------------------------------
 * CRC-32 (IEEE 802.3), the same checksum as Project 4's crc32.c.
 * A simple table-driven version; speed does not matter here.
 * ------------------------------------------------------------------------ */

static uint32_t crc_table[256];

static void crc_init(void)
{
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_table[i] = c;
    }
}

/* Continue a CRC over len more bytes. Start with crc = 0. */
static uint32_t crc32_update(uint32_t crc, const unsigned char *p, size_t len)
{
    crc = ~crc;
    while (len--)
        crc = crc_table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}


/* ------------------------------------------------------------------------
 * Small helpers
 * ------------------------------------------------------------------------ */

/* Return true with probability p (0 <= p <= 1). */
static int chance(double p)
{
    return (double)rand() / ((double)RAND_MAX + 1) < p;
}

/*
 * Store an n-byte value in p[0..n) in little-endian order (least significant
 * byte first), and read it back. Spelling out the byte order makes the image
 * file the same on every machine.
 */
static void put_le(unsigned char *p, uint64_t v, int n)
{
    for (int i = 0; i < n; i++)
        p[i] = (unsigned char)(v >> (8 * i));
}

static uint64_t get_le(const unsigned char *p, int n)
{
    uint64_t v = 0;
    for (int i = 0; i < n; i++)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}

/*
 * Append the escaped form of src[0..n) to out, starting at out[*pos], and
 * advance *pos. out must have room for 2 * n more bytes.
 */
static void escape_into(unsigned char *out, size_t *pos, const unsigned char *src, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (src[i] == MAGIC[0]) {
            out[(*pos)++] = ESC;
            out[(*pos)++] = ESC_MAGIC;
        } else if (src[i] == ESC) {
            out[(*pos)++] = ESC;
            out[(*pos)++] = ESC_ESC;
        } else {
            out[(*pos)++] = src[i];
        }
    }
}

/*
 * Undo escape_into(). Decode n bytes from in[*pos..in_len) into dst (or just
 * skip them if dst is NULL) and advance *pos.
 * Returns 0 on success, or -1 if the input runs out or is not validly escaped,
 * including a bare 0xA5, which means another block starts here.
 */
static int unescape_from(const unsigned char *in, size_t in_len, size_t *pos,
                         unsigned char *dst, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (*pos >= in_len || in[*pos] == MAGIC[0])
            return -1;
        unsigned char b = in[(*pos)++];
        if (b == ESC) {
            if (*pos >= in_len)
                return -1;
            unsigned char code = in[(*pos)++];
            if (code == ESC_MAGIC)
                b = MAGIC[0];
            else if (code == ESC_ESC)
                b = ESC;
            else
                return -1;
        }
        if (dst != NULL)
            dst[i] = b;
    }
    return 0;
}

/* Append n bytes to the end of the strand (the end of the image file). */
static void append_to_strand(helix_t *dev, const unsigned char *bytes, size_t n)
{
    ssize_t written = pwrite(dev->fd, bytes, n, (off_t)dev->length);
    (void)written;      /* the emulator assumes the disk under it works */
    dev->length += n;
}


/* ------------------------------------------------------------------------
 * Encoding and decoding blocks
 * ------------------------------------------------------------------------ */

/*
 * Build the complete on-strand form of a block holding data[0..count), whose
 * previous block is at offset prev (NO_PREV if none).
 * Returns a malloc'ed buffer; sets *total to its length and *frame_len to the
 * length of the part before ECC (MAGIC through DATA).
 */
static unsigned char *encode_block(const unsigned char *data, size_t count, uint64_t prev,
                                   size_t *total, size_t *frame_len)
{
    /* Header: LENGTH, PREV, then CRC32 of LENGTH + PREV + DATA. */
    unsigned char header[HEADER_LEN];
    put_le(header, count, 4);
    put_le(header + 4, prev, 8);
    uint32_t crc = crc32_update(0, header, CRC_OFFSET);
    crc = crc32_update(crc, data, count);
    put_le(header + CRC_OFFSET, crc, 4);

    /* ECC placeholder bytes. */
    size_t ecc_len = count * ECC_PERCENT / 100 + (size_t)(rand() % (MAX_JITTER + 1));
    unsigned char *ecc = malloc(ecc_len + 1);
    for (size_t i = 0; i < ecc_len; i++)
        ecc[i] = (unsigned char)rand();

    /* Worst case, escaping doubles every byte after MAGIC. */
    unsigned char *out = malloc(MAGIC_LEN + 2 * (HEADER_LEN + count + ecc_len));
    size_t pos = 0;
    memcpy(out, MAGIC, MAGIC_LEN);
    pos += MAGIC_LEN;
    escape_into(out, &pos, header, HEADER_LEN);
    escape_into(out, &pos, data, count);
    *frame_len = pos;
    escape_into(out, &pos, ecc, ecc_len);
    *total = pos;

    free(ecc);
    return out;
}

/*
 * Decode the block at strand offset `offset`. If buf is not NULL, copy its
 * data into buf (which holds bufsize bytes). If prev is not NULL, store the
 * block's PREV field in *prev.
 *
 * Returns the block's data length, or -1 with errno set:
 *   EINVAL if there is no complete, correct block at offset;
 *   ERANGE if the block is larger than bufsize.
 * Never reads the ECC: only MAGIC through DATA are needed.
 */
static ssize_t decode_block(helix_t *dev, uint64_t offset, unsigned char *buf, size_t bufsize,
                            uint64_t *prev)
{
    if (offset >= dev->length) {
        errno = EINVAL;
        return -1;
    }

    /* Read as much of the strand as the largest possible block could use. */
    size_t avail = dev->length - offset < MAX_FRAME_LEN
                       ? (size_t)(dev->length - offset) : MAX_FRAME_LEN;
    unsigned char *raw = malloc(avail);
    unsigned char *data = malloc(HELIX_MAX_BLOCK_SIZE);
    ssize_t result = -1;
    errno = EINVAL;

    if (pread(dev->fd, raw, avail, (off_t)offset) != (ssize_t)avail)
        goto done;

    /* MAGIC must be right here. */
    if (avail < MAGIC_LEN || memcmp(raw, MAGIC, MAGIC_LEN) != 0)
        goto done;
    size_t pos = MAGIC_LEN;

    /* LENGTH, PREV, and CRC32. */
    unsigned char header[HEADER_LEN];
    if (unescape_from(raw, avail, &pos, header, HEADER_LEN) < 0)
        goto done;
    uint32_t len = (uint32_t)get_le(header, 4);
    uint32_t stored_crc = (uint32_t)get_le(header + CRC_OFFSET, 4);
    if (len < 1 || len > HELIX_MAX_BLOCK_SIZE)
        goto done;

    /* DATA, checked against the CRC. */
    if (unescape_from(raw, avail, &pos, data, len) < 0)
        goto done;
    uint32_t crc = crc32_update(crc32_update(0, header, CRC_OFFSET), data, len);
    if (crc != stored_crc)
        goto done;

    /* A good block. Hand back what the caller asked for. */
    if (prev != NULL)
        *prev = get_le(header + 4, 8);
    if (buf != NULL) {
        if (len > bufsize) {
            errno = ERANGE;
            goto done;
        }
        memcpy(buf, data, len);
    }
    result = (ssize_t)len;

done:
    free(raw);
    free(data);
    return result;
}

/*
 * Find the most recent complete block on the strand, by looking backward from
 * the end for 0xA5 bytes. Each one is the start of a block or of a failed
 * write; the first one (from the end) that decodes is the last block.
 * Returns its offset, or -1 if the strand holds no blocks.
 */
static ssize_t find_last_block(helix_t *dev)
{
    enum { CHUNK = 65536 };
    unsigned char *chunk = malloc(CHUNK);
    uint64_t end = dev->length;
    ssize_t found = -1;

    while (end > 0 && found < 0) {
        uint64_t start = end > CHUNK ? end - CHUNK : 0;
        size_t n = (size_t)(end - start);
        if (pread(dev->fd, chunk, n, (off_t)start) != (ssize_t)n)
            break;
        for (size_t i = n; i-- > 0; ) {
            if (chunk[i] == MAGIC[0] && decode_block(dev, start + i, NULL, 0, NULL) >= 0) {
                found = (ssize_t)(start + i);
                break;
            }
        }
        end = start;
    }

    free(chunk);
    return found;
}


/* ------------------------------------------------------------------------
 * The device API (documented in helix.h)
 * ------------------------------------------------------------------------ */

helix_t *helix_open(const char *image_path)
{
    /* O_CREAT: a missing image becomes a new device with an empty strand. */
    int fd = open(image_path, O_RDWR | O_CREAT, 0644);
    if (fd < 0)
        return NULL;

    crc_init();

    helix_t *dev = malloc(sizeof *dev);
    dev->fd = fd;
    dev->length = (uint64_t)lseek(fd, 0, SEEK_END);   /* strand length = file size */

    const char *rate = getenv("HELIX_FAULT_RATE");
    dev->fault_rate = rate ? atof(rate) : DEFAULT_FAULT_RATE;

    /* A fixed seed repeats the same faults and sizes; otherwise pick a fresh one. */
    const char *seed = getenv("HELIX_SEED");
    srand(seed ? (unsigned)atoi(seed) : (unsigned)(time(NULL) ^ getpid()));

    dev->last_block = find_last_block(dev);
    return dev;
}

ssize_t helix_write(helix_t *dev, const void *buf, size_t count)
{
    if (count < 1 || count > HELIX_MAX_BLOCK_SIZE) {
        errno = EINVAL;
        return -1;
    }

    size_t total, frame_len;
    /* The new block points back at the current last block. */
    uint64_t prev = dev->last_block >= 0 ? (uint64_t)dev->last_block : NO_PREV;
    unsigned char *block = encode_block(buf, count, prev, &total, &frame_len);
    uint64_t start = dev->length;

    if (chance(dev->fault_rate)) {
        /*
         * Write fault: synthesis stops after k bytes, somewhere before the end
         * of DATA (k may be 0). The partial block stays on the strand but is
         * never a valid block (see WRITE FAULTS at the top of this file).
         */
        size_t k = (size_t)rand() % frame_len;
        append_to_strand(dev, block, k);
        free(block);
        errno = EIO;
        return -1;
    }

    append_to_strand(dev, block, total);
    free(block);
    dev->last_block = (ssize_t)start;
    return (ssize_t)start;
}

ssize_t helix_read(helix_t *dev, void *buf, uint64_t offset, size_t bufsize)
{
    return decode_block(dev, offset, buf, bufsize, NULL);
}

ssize_t helix_get_block_size(helix_t *dev, uint64_t offset)
{
    return decode_block(dev, offset, NULL, 0, NULL);
}

ssize_t helix_get_prev_block_offset(helix_t *dev, uint64_t offset)
{
    uint64_t prev;
    if (decode_block(dev, offset, NULL, 0, &prev) < 0)
        return -1;                      /* errno is EINVAL: not a block */
    if (prev == NO_PREV) {
        errno = ENOENT;                 /* the first block has no previous block */
        return -1;
    }
    return (ssize_t)prev;
}

ssize_t helix_get_last_block_offset(helix_t *dev)
{
    if (dev->last_block < 0)
        errno = ENOENT;
    return dev->last_block;
}

void helix_close(helix_t *dev)
{
    /* Make sure everything written so far reaches the disk. */
    fsync(dev->fd);
    close(dev->fd);
    free(dev);
}
