/*
 * helix_test.c - Unit tests for the HelixDrive emulator (helix.c / helix.h)
 *
 * CS 537 Fall 2026, Project 5
 *
 * These tests check that the emulator behaves the way helix.h and
 * HelixDrive.pdf say it does. Run them to see the device in action, and read
 * them for examples of how to call each function and check its errors.
 *
 * Build and run (inside the course container):
 *
 *     gcc -Wall -Wextra -g -o helix_test helix_test.c helix.c
 *     ./helix_test            # run every test
 *     ./helix_test -v         # also print each test's name as it runs
 *     ./helix_test faults     # run only tests whose names contain "faults"
 *
 * It prints one line per failed check and a summary, and exits with status 0
 * only if every test passed. Image files are created under /tmp and removed
 * afterwards.
 *
 * A note on two tests: test_space_amplification and test_magic_only_at_block_starts
 * look at the image file directly (its size, and its raw bytes) to check things
 * the API deliberately hides. That is fine for testing the emulator. Your file
 * system must NOT do it: it may touch the strand only through the helix_* calls.
 */
#define _POSIX_C_SOURCE 200809L

#include "helix.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>


/* ------------------------------------------------------------------------
 * A tiny test framework
 *
 * CHECK(cond) records a failure, with the file and line, if cond is false,
 * and keeps going so one run reports every problem. REQUIRE(cond) is the same
 * but returns from the test at once; use it when the rest of the test would
 * make no sense (for example, if helix_open() failed).
 * ------------------------------------------------------------------------ */

static int checks_failed;     /* failed checks in the current test */
static int verbose;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            printf("    FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            checks_failed++;                                               \
        }                                                                  \
    } while (0)

#define REQUIRE(cond)                                                      \
    do {                                                                   \
        if (!(cond)) {                                                     \
            printf("    FAILED %s:%d: %s (stopping this test)\n",          \
                   __FILE__, __LINE__, #cond);                             \
            checks_failed++;                                               \
            return;                                                        \
        }                                                                  \
    } while (0)


/* ------------------------------------------------------------------------
 * Helpers
 * ------------------------------------------------------------------------ */

/*
 * Test data comes from our own random number generator, not rand(), because
 * the emulator uses rand() for its own choices (see helix.h, LIMITATIONS).
 * Calling rand() here would change which writes fail and spoil HELIX_SEED.
 */
static uint64_t test_rng = 88172645463325252ULL;

static uint32_t next_random(void)
{
    test_rng ^= test_rng << 13;
    test_rng ^= test_rng >> 7;
    test_rng ^= test_rng << 17;
    return (uint32_t)(test_rng >> 32);
}

/* Fill buf with n bytes that depend only on seed, so they can be re-created later. */
static void fill_pattern(unsigned char *buf, size_t n, uint32_t seed)
{
    uint64_t x = seed * 2654435761u + 1;
    for (size_t i = 0; i < n; i++) {
        x = x * 6364136223846793005ULL + 1442695040888963407ULL;
        buf[i] = (unsigned char)(x >> 56);
    }
}

/* A fresh image path under /tmp. The file does not exist yet. */
static void make_image_path(char *path, size_t size, const char *name)
{
    snprintf(path, size, "/tmp/helix_test_%d_%s.img", (int)getpid(), name);
    unlink(path);
}

/*
 * Set the emulator's environment variables. helix_open() reads them, so call
 * this BEFORE helix_open(). Pass NULL to unset one (back to the default).
 */
static void set_device_env(const char *fault_rate, const char *seed)
{
    if (fault_rate) setenv("HELIX_FAULT_RATE", fault_rate, 1);
    else            unsetenv("HELIX_FAULT_RATE");
    if (seed) setenv("HELIX_SEED", seed, 1);
    else      unsetenv("HELIX_SEED");
}

/*
 * Write one block, retrying on write faults (errno EIO), the way your file
 * system should. Returns the block's offset, or -1 for any other error.
 * If faults is not NULL, adds the number of faults seen to *faults.
 */
static ssize_t write_with_retry(helix_t *dev, const void *buf, size_t count, int *faults)
{
    for (;;) {
        ssize_t off = helix_write(dev, buf, count);
        if (off >= 0)
            return off;
        if (errno != EIO)
            return -1;          /* not a fault: retrying will not help */
        if (faults)
            (*faults)++;
    }
}

/* Read the block at off and check that it holds exactly expect[0..n). */
static int block_matches(helix_t *dev, ssize_t off, const unsigned char *expect, size_t n)
{
    static unsigned char buf[HELIX_MAX_BLOCK_SIZE];
    ssize_t got = helix_read(dev, buf, (uint64_t)off, sizeof buf);
    return got == (ssize_t)n && memcmp(buf, expect, n) == 0;
}

/* Size of a file in bytes, or -1. (Only for the tests that inspect the image.) */
static long file_size(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? (long)st.st_size : -1;
}


/* ------------------------------------------------------------------------
 * Opening devices
 * ------------------------------------------------------------------------ */

/* A new image is an empty device: there is no last block yet. */
static void test_open_creates_empty_device(void)
{
    char path[128];
    make_image_path(path, sizeof path, "empty");
    set_device_env("0", NULL);

    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);
    CHECK(access(path, F_OK) == 0);                /* the image file now exists */

    errno = 0;
    CHECK(helix_get_last_block_offset(dev) == -1);
    CHECK(errno == ENOENT);

    helix_close(dev);

    /* Reopening the still-empty image gives an empty device again. */
    dev = helix_open(path);
    REQUIRE(dev != NULL);
    CHECK(helix_get_last_block_offset(dev) == -1);
    helix_close(dev);
    unlink(path);
}

/* helix_open() returns NULL when the image cannot be created. */
static void test_open_bad_path_fails(void)
{
    set_device_env("0", NULL);
    CHECK(helix_open("/tmp/no_such_directory_for_helix_test/x.img") == NULL);
}


/* ------------------------------------------------------------------------
 * Writing and reading blocks
 * ------------------------------------------------------------------------ */

/* The basic cycle: write a block, read it back, ask its size. */
static void test_write_then_read(void)
{
    char path[128];
    make_image_path(path, sizeof path, "basic");
    set_device_env("0", NULL);
    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);

    const char msg[] = "hello, strand";
    ssize_t off = helix_write(dev, msg, sizeof msg);
    CHECK(off == 0);                               /* first block starts the strand */
    CHECK(helix_get_block_size(dev, (uint64_t)off) == (ssize_t)sizeof msg);
    CHECK(helix_get_last_block_offset(dev) == off);

    char buf[100];
    memset(buf, 'x', sizeof buf);
    CHECK(helix_read(dev, buf, (uint64_t)off, sizeof buf) == (ssize_t)sizeof msg);
    CHECK(memcmp(buf, msg, sizeof msg) == 0);
    CHECK(buf[sizeof msg] == 'x');                 /* nothing written past the block */

    helix_close(dev);
    unlink(path);
}

/* A buffer exactly the size of the block is big enough. */
static void test_read_exact_size_buffer(void)
{
    char path[128];
    make_image_path(path, sizeof path, "exact");
    set_device_env("0", NULL);
    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);

    unsigned char data[777], buf[777];
    fill_pattern(data, sizeof data, 1);
    ssize_t off = helix_write(dev, data, sizeof data);
    REQUIRE(off >= 0);

    CHECK(helix_read(dev, buf, (uint64_t)off, sizeof buf) == (ssize_t)sizeof data);
    CHECK(memcmp(buf, data, sizeof data) == 0);

    helix_close(dev);
    unlink(path);
}

/* The smallest (1 byte) and largest (64 KB) blocks both work. */
static void test_min_and_max_block_sizes(void)
{
    char path[128];
    make_image_path(path, sizeof path, "minmax");
    set_device_env("0", NULL);
    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);

    unsigned char one = 0x42;
    ssize_t a = helix_write(dev, &one, 1);
    REQUIRE(a >= 0);
    CHECK(helix_get_block_size(dev, (uint64_t)a) == 1);
    CHECK(block_matches(dev, a, &one, 1));

    static unsigned char big[HELIX_MAX_BLOCK_SIZE];
    fill_pattern(big, sizeof big, 2);
    ssize_t b = helix_write(dev, big, sizeof big);
    REQUIRE(b >= 0);
    CHECK(helix_get_block_size(dev, (uint64_t)b) == HELIX_MAX_BLOCK_SIZE);
    CHECK(block_matches(dev, b, big, sizeof big));

    helix_close(dev);
    unlink(path);
}

/* Blocks of 0 bytes or more than 64 KB are refused with EINVAL, and store nothing. */
static void test_bad_block_sizes_rejected(void)
{
    char path[128];
    make_image_path(path, sizeof path, "badsize");
    set_device_env("0", NULL);
    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);

    static unsigned char big[HELIX_MAX_BLOCK_SIZE + 1];

    errno = 0;
    CHECK(helix_write(dev, big, 0) == -1);
    CHECK(errno == EINVAL);

    errno = 0;
    CHECK(helix_write(dev, big, HELIX_MAX_BLOCK_SIZE + 1) == -1);
    CHECK(errno == EINVAL);

    CHECK(helix_get_last_block_offset(dev) == -1);  /* still no blocks */

    helix_close(dev);
    unlink(path);
}

/* A buffer smaller than the block gets ERANGE, and is left untouched. */
static void test_read_buffer_too_small(void)
{
    char path[128];
    make_image_path(path, sizeof path, "small");
    set_device_env("0", NULL);
    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);

    unsigned char data[100];
    fill_pattern(data, sizeof data, 3);
    ssize_t off = helix_write(dev, data, sizeof data);
    REQUIRE(off >= 0);

    unsigned char buf[99];
    memset(buf, 0x77, sizeof buf);
    errno = 0;
    CHECK(helix_read(dev, buf, (uint64_t)off, sizeof buf) == -1);
    CHECK(errno == ERANGE);

    int untouched = 1;
    for (size_t i = 0; i < sizeof buf; i++)
        if (buf[i] != 0x77)
            untouched = 0;
    CHECK(untouched);

    helix_close(dev);
    unlink(path);
}

/* Only the start of a block is a block address; everything else is EINVAL. */
static void test_non_block_offsets_rejected(void)
{
    char path[128];
    make_image_path(path, sizeof path, "nonblock");
    set_device_env("0", NULL);
    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);

    unsigned char data[500], buf[HELIX_MAX_BLOCK_SIZE];
    fill_pattern(data, sizeof data, 4);
    ssize_t a = helix_write(dev, data, sizeof data);
    ssize_t b = helix_write(dev, data, sizeof data);
    REQUIRE(a >= 0 && b > a);

    /* Every offset strictly between two block starts: inside the first block. */
    int all_rejected = 1;
    for (ssize_t off = a + 1; off < b; off++) {
        errno = 0;
        if (helix_get_block_size(dev, (uint64_t)off) != -1 || errno != EINVAL)
            all_rejected = 0;
    }
    CHECK(all_rejected);

    errno = 0;
    CHECK(helix_read(dev, buf, (uint64_t)a + 5, sizeof buf) == -1);
    CHECK(errno == EINVAL);

    /* Far past the end of the strand. */
    errno = 0;
    CHECK(helix_read(dev, buf, (uint64_t)1 << 40, sizeof buf) == -1);
    CHECK(errno == EINVAL);
    CHECK(helix_get_block_size(dev, (uint64_t)1 << 40) == -1);

    helix_close(dev);
    unlink(path);
}

/* Block addresses only grow, and blocks take more room than their data. */
static void test_offsets_increase_and_expand(void)
{
    char path[128];
    make_image_path(path, sizeof path, "offsets");
    set_device_env("0", NULL);
    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);

    unsigned char data[1000];
    ssize_t prev = -1;
    size_t prev_len = 0;
    int ordered = 1, expanded = 1;
    for (int i = 0; i < 200; i++) {
        size_t n = 1 + next_random() % sizeof data;
        fill_pattern(data, n, 100 + i);
        ssize_t off = helix_write(dev, data, n);
        REQUIRE(off >= 0);
        if (prev >= 0) {
            if (off <= prev) ordered = 0;
            if ((size_t)(off - prev) <= prev_len) expanded = 0;  /* gap must exceed the data */
        }
        prev = off;
        prev_len = n;
    }
    CHECK(ordered);
    CHECK(expanded);

    helix_close(dev);
    unlink(path);
}

/* The last block offset always names the most recent successful write. */
static void test_last_block_tracks_writes(void)
{
    char path[128];
    make_image_path(path, sizeof path, "last");
    set_device_env("0", NULL);
    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);

    unsigned char data[64];
    int ok = 1;
    for (int i = 0; i < 50; i++) {
        fill_pattern(data, sizeof data, 200 + i);
        ssize_t off = helix_write(dev, data, sizeof data);
        if (off < 0 || helix_get_last_block_offset(dev) != off)
            ok = 0;
    }
    CHECK(ok);

    helix_close(dev);
    unlink(path);
}


/* ------------------------------------------------------------------------
 * Linking blocks: helix_get_prev_block_offset()
 * ------------------------------------------------------------------------ */

/* The first block has no previous block: ENOENT. */
static void test_first_block_has_no_prev(void)
{
    char path[128];
    make_image_path(path, sizeof path, "firstprev");
    set_device_env("0", NULL);
    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);

    ssize_t first = helix_write(dev, "first", 5);
    REQUIRE(first >= 0);
    errno = 0;
    CHECK(helix_get_prev_block_offset(dev, (uint64_t)first) == -1);
    CHECK(errno == ENOENT);

    /* Still true after more blocks are written. */
    ssize_t second = helix_write(dev, "second", 6);
    REQUIRE(second >= 0);
    CHECK(helix_get_prev_block_offset(dev, (uint64_t)second) == first);
    errno = 0;
    CHECK(helix_get_prev_block_offset(dev, (uint64_t)first) == -1);
    CHECK(errno == ENOENT);

    helix_close(dev);
    unlink(path);
}

/* Each block's previous block is the one written just before it. */
static void test_prev_links_each_block(void)
{
    char path[128];
    make_image_path(path, sizeof path, "prevlinks");
    set_device_env("0", NULL);
    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);

    enum { N = 100 };
    ssize_t offs[N];
    unsigned char data[2000];
    for (int i = 0; i < N; i++) {
        size_t n = 1 + next_random() % sizeof data;
        fill_pattern(data, n, 700 + i);
        offs[i] = helix_write(dev, data, n);
        REQUIRE(offs[i] >= 0);
    }

    int linked = 1;
    for (int i = 1; i < N; i++)
        if (helix_get_prev_block_offset(dev, (uint64_t)offs[i]) != offs[i - 1])
            linked = 0;
    CHECK(linked);

    helix_close(dev);
    unlink(path);
}

/* Offsets that are not blocks are rejected with EINVAL. */
static void test_prev_of_non_block_rejected(void)
{
    char path[128];
    make_image_path(path, sizeof path, "prevbad");
    set_device_env("0", NULL);
    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);

    ssize_t a = helix_write(dev, "aaaa", 4);
    ssize_t b = helix_write(dev, "bbbb", 4);
    REQUIRE(a >= 0 && b > a);

    errno = 0;
    CHECK(helix_get_prev_block_offset(dev, (uint64_t)b + 1) == -1);
    CHECK(errno == EINVAL);
    errno = 0;
    CHECK(helix_get_prev_block_offset(dev, (uint64_t)1 << 40) == -1);
    CHECK(errno == EINVAL);

    helix_close(dev);
    unlink(path);
}

/*
 * Walking back from the last block visits every block, newest first, and
 * ends with ENOENT at the first block. This is the loop from helix.h.
 */
static void test_walk_back_from_last(void)
{
    char path[128];
    make_image_path(path, sizeof path, "walk");
    set_device_env("0", NULL);
    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);

    enum { N = 300 };
    ssize_t offs[N];
    unsigned char data[500];
    for (int i = 0; i < N; i++) {
        fill_pattern(data, sizeof data, 800 + i);
        offs[i] = helix_write(dev, data, sizeof data);
        REQUIRE(offs[i] >= 0);
    }

    int visited = 0, in_order = 1, contents_ok = 1;
    ssize_t off = helix_get_last_block_offset(dev);
    while (off >= 0) {
        int expect = N - 1 - visited;               /* newest first */
        if (visited >= N || off != offs[expect]) {
            in_order = 0;
            break;
        }
        fill_pattern(data, sizeof data, 800 + expect);
        if (!block_matches(dev, off, data, sizeof data))
            contents_ok = 0;
        visited++;
        off = helix_get_prev_block_offset(dev, (uint64_t)off);
    }
    int walk_errno = errno;
    CHECK(in_order);
    CHECK(contents_ok);
    CHECK(visited == N);
    CHECK(walk_errno == ENOENT);                    /* stopped at the first block */

    helix_close(dev);
    unlink(path);
}

/* Failed writes are not blocks: the chain links only successful writes. */
static void test_prev_skips_failed_writes(void)
{
    char path[128];
    make_image_path(path, sizeof path, "prevfaults");
    set_device_env("0.4", "21");
    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);

    enum { N = 200 };
    ssize_t offs[N];
    unsigned char data[3000];
    int faults = 0;
    for (int i = 0; i < N; i++) {
        fill_pattern(data, sizeof data, 900 + i);
        offs[i] = write_with_retry(dev, data, sizeof data, &faults);
        REQUIRE(offs[i] >= 0);
    }
    CHECK(faults > 0);                              /* there were failures to skip */

    int linked = 1;
    for (int i = 1; i < N; i++)
        if (helix_get_prev_block_offset(dev, (uint64_t)offs[i]) != offs[i - 1])
            linked = 0;
    CHECK(linked);

    helix_close(dev);
    unlink(path);
}

/* The chain survives reopening, and new blocks link to the old last block. */
static void test_prev_survives_reopen(void)
{
    char path[128];
    make_image_path(path, sizeof path, "prevreopen");
    set_device_env("0", NULL);
    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);

    ssize_t a = helix_write(dev, "one", 3);
    ssize_t b = helix_write(dev, "two", 3);
    REQUIRE(a >= 0 && b > a);
    helix_close(dev);

    /* Failed writes at the end of the strand must not break the chain either. */
    set_device_env("1", "22");
    dev = helix_open(path);
    REQUIRE(dev != NULL);
    for (int i = 0; i < 10; i++)
        CHECK(helix_write(dev, "lost", 4) == -1);
    helix_close(dev);

    set_device_env("0", NULL);
    dev = helix_open(path);
    REQUIRE(dev != NULL);
    CHECK(helix_get_prev_block_offset(dev, (uint64_t)b) == a);
    ssize_t c = helix_write(dev, "three", 5);
    REQUIRE(c > b);
    CHECK(helix_get_prev_block_offset(dev, (uint64_t)c) == b);
    helix_close(dev);
    unlink(path);
}


/* ------------------------------------------------------------------------
 * Escaping: data that looks like the device's own framing
 * ------------------------------------------------------------------------ */

/* Every byte value, including 0xA5 (magic) and 0xDB (escape), round-trips. */
static void test_all_byte_values(void)
{
    char path[128];
    make_image_path(path, sizeof path, "bytes");
    set_device_env("0", NULL);
    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);

    unsigned char data[256 * 4];
    for (size_t i = 0; i < sizeof data; i++)
        data[i] = (unsigned char)i;
    ssize_t off = helix_write(dev, data, sizeof data);
    REQUIRE(off >= 0);
    CHECK(block_matches(dev, off, data, sizeof data));

    /* Blocks made only of the special bytes, and only of escape sequences. */
    unsigned char a5[300], db[300], seq[300];
    memset(a5, 0xA5, sizeof a5);
    memset(db, 0xDB, sizeof db);
    for (size_t i = 0; i < sizeof seq; i++)
        seq[i] = (i % 2 == 0) ? 0xDB : (unsigned char)(1 + (i / 2) % 2);  /* DB 01 DB 02 ... */

    ssize_t o1 = helix_write(dev, a5, sizeof a5);
    ssize_t o2 = helix_write(dev, db, sizeof db);
    ssize_t o3 = helix_write(dev, seq, sizeof seq);
    REQUIRE(o1 >= 0 && o2 >= 0 && o3 >= 0);
    CHECK(block_matches(dev, o1, a5, sizeof a5));
    CHECK(block_matches(dev, o2, db, sizeof db));
    CHECK(block_matches(dev, o3, seq, sizeof seq));

    helix_close(dev);
    unlink(path);
}

/* Data containing the magic number itself is stored and read back intact. */
static void test_data_containing_magic(void)
{
    char path[128];
    make_image_path(path, sizeof path, "magic");
    set_device_env("0", NULL);
    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);

    const unsigned char magic[4] = { 0xA5, 'H', 'L', 'X' };
    unsigned char data[4 * 100];
    for (size_t i = 0; i < sizeof data; i += 4)
        memcpy(data + i, magic, 4);

    ssize_t off = helix_write(dev, data, sizeof data);
    REQUIRE(off >= 0);
    CHECK(block_matches(dev, off, data, sizeof data));
    CHECK(helix_get_last_block_offset(dev) == off);

    helix_close(dev);
    unlink(path);
}

/*
 * The magic number's first byte, 0xA5, appears in the image ONLY where a
 * block (or a failed write) begins. (Inspects the raw image: see the note at
 * the top of this file.)
 */
static void test_magic_only_at_block_starts(void)
{
    char path[128];
    make_image_path(path, sizeof path, "invariant");
    set_device_env("0.2", "7");
    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);

    enum { N = 300 };
    static unsigned char data[4096];
    int blocks = 0, faults = 0;
    for (int i = 0; i < N; i++) {
        size_t n = 1 + next_random() % sizeof data;
        for (size_t j = 0; j < n; j++)                 /* lots of 0xA5 and 0xDB */
            data[j] = (j % 3 == 0) ? 0xA5 : (j % 3 == 1) ? 0xDB : (unsigned char)next_random();
        REQUIRE(write_with_retry(dev, data, n, &faults) >= 0);
        blocks++;
    }
    helix_close(dev);

    /* Scan the raw image for 0xA5 bytes. */
    FILE *f = fopen(path, "rb");
    REQUIRE(f != NULL);
    long size = file_size(path);
    unsigned char *img = malloc((size_t)size);
    REQUIRE(fread(img, 1, (size_t)size, f) == (size_t)size);
    fclose(f);

    dev = helix_open(path);
    REQUIRE(dev != NULL);
    int a5_count = 0, valid_blocks = 0;
    for (long i = 0; i < size; i++) {
        if (img[i] != 0xA5)
            continue;
        a5_count++;
        if (helix_get_block_size(dev, (uint64_t)i) > 0)
            valid_blocks++;
    }
    /* Each 0xA5 starts a good block or a failed write (some failed writes store 0 bytes). */
    CHECK(valid_blocks == blocks);
    CHECK(a5_count >= blocks);
    CHECK(a5_count <= blocks + faults);

    free(img);
    helix_close(dev);
    unlink(path);
}


/*
 * A block whose stored bytes were damaged fails its CRC check and is no
 * longer a block. The emulator's reads never damage anything, so this test
 * plays the part of worn-out media by changing one byte inside the image.
 * (Modifies the raw image: see the note at the top of this file.)
 */
static void test_damaged_block_rejected(void)
{
    char path[128];
    make_image_path(path, sizeof path, "damaged");
    set_device_env("0", NULL);
    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);

    /* Two blocks. The second one's data is a recognizable run of 'Z's. */
    unsigned char first[100], second[200];
    fill_pattern(first, sizeof first, 8);
    memset(second, 'Z', sizeof second);
    ssize_t a = helix_write(dev, first, sizeof first);
    ssize_t b = helix_write(dev, second, sizeof second);
    REQUIRE(a >= 0 && b > a);
    helix_close(dev);

    /* Change one 'Z' in the middle of the second block's data. */
    FILE *f = fopen(path, "r+b");
    REQUIRE(f != NULL);
    unsigned char window[64];
    REQUIRE(fseek(f, (long)b + 100, SEEK_SET) == 0);          /* well inside the data */
    REQUIRE(fread(window, 1, sizeof window, f) == sizeof window);
    REQUIRE(window[0] == 'Z');
    REQUIRE(fseek(f, (long)b + 100, SEEK_SET) == 0);
    fputc('Y', f);
    fclose(f);

    dev = helix_open(path);
    REQUIRE(dev != NULL);
    errno = 0;
    CHECK(helix_get_block_size(dev, (uint64_t)b) == -1);       /* CRC no longer matches */
    CHECK(errno == EINVAL);
    CHECK(block_matches(dev, a, first, sizeof first));       /* the first block is fine */
    CHECK(helix_get_last_block_offset(dev) == a);            /* damaged block isn't "last" */
    helix_close(dev);
    unlink(path);
}


/*
 * The CRC covers the previous-block offset too: a damaged PREV field makes the
 * block invalid instead of silently pointing somewhere wrong.
 * (Modifies the raw image: see the note at the top of this file.)
 */
static void test_damaged_prev_rejected(void)
{
    char path[128];
    make_image_path(path, sizeof path, "damagedprev");
    set_device_env("0", NULL);
    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);

    /*
     * The first block is at offset 0, so the second block's PREV field is 0,
     * stored as eight 0x00 bytes right after MAGIC (4 bytes) and LENGTH (4
     * bytes, here 100 = 64 00 00 00, which need no escaping).
     */
    unsigned char data[100];
    fill_pattern(data, sizeof data, 10);
    ssize_t a = helix_write(dev, data, sizeof data);
    ssize_t b = helix_write(dev, data, sizeof data);
    REQUIRE(a == 0 && b > a);
    REQUIRE(helix_get_prev_block_offset(dev, (uint64_t)b) == 0);
    helix_close(dev);

    FILE *f = fopen(path, "r+b");
    REQUIRE(f != NULL);
    REQUIRE(fseek(f, (long)b + 8, SEEK_SET) == 0);     /* first byte of PREV */
    REQUIRE(fgetc(f) == 0x00);
    REQUIRE(fseek(f, (long)b + 8, SEEK_SET) == 0);
    fputc(0x01, f);                                     /* PREV would now say 1 */
    fclose(f);

    dev = helix_open(path);
    REQUIRE(dev != NULL);
    errno = 0;
    CHECK(helix_get_prev_block_offset(dev, (uint64_t)b) == -1);
    CHECK(errno == EINVAL);                             /* not a block any more */
    CHECK(helix_get_last_block_offset(dev) == a);
    helix_close(dev);
    unlink(path);
}


/* ------------------------------------------------------------------------
 * Persistence
 * ------------------------------------------------------------------------ */

/* Blocks, and the last block offset, survive closing and reopening. */
static void test_blocks_survive_reopen(void)
{
    char path[128];
    make_image_path(path, sizeof path, "reopen");
    set_device_env("0", NULL);
    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);

    enum { N = 100 };
    ssize_t offs[N];
    size_t lens[N];
    static unsigned char data[8192];
    for (int i = 0; i < N; i++) {
        lens[i] = 1 + next_random() % sizeof data;
        fill_pattern(data, lens[i], 300 + i);
        offs[i] = helix_write(dev, data, lens[i]);
        REQUIRE(offs[i] >= 0);
    }
    helix_close(dev);

    dev = helix_open(path);
    REQUIRE(dev != NULL);
    CHECK(helix_get_last_block_offset(dev) == offs[N - 1]);
    int all_match = 1;
    for (int i = 0; i < N; i++) {
        fill_pattern(data, lens[i], 300 + i);
        if (!block_matches(dev, offs[i], data, lens[i]))
            all_match = 0;
    }
    CHECK(all_match);

    /* New blocks go after the old ones. */
    ssize_t more = helix_write(dev, "more", 4);
    CHECK(more > offs[N - 1]);
    helix_close(dev);
    unlink(path);
}

/*
 * A process that dies without calling helix_close() (like kill -9) loses
 * nothing that helix_write() already returned. Simulated with fork() + _exit().
 */
static void test_blocks_survive_crash(void)
{
    char path[128];
    make_image_path(path, sizeof path, "crash");
    set_device_env("0", NULL);

    pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {                                /* child: write, then "crash" */
        helix_t *dev = helix_open(path);
        unsigned char data[1000];
        for (int i = 0; i < 20; i++) {
            fill_pattern(data, sizeof data, 400 + i);
            helix_write(dev, data, sizeof data);
        }
        _exit(0);                                  /* no helix_close() */
    }
    int status;
    waitpid(pid, &status, 0);

    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);
    ssize_t last = helix_get_last_block_offset(dev);
    CHECK(last >= 0);
    unsigned char data[1000];
    fill_pattern(data, sizeof data, 400 + 19);     /* the child's last block */
    CHECK(block_matches(dev, last, data, sizeof data));
    helix_close(dev);
    unlink(path);
}


/* ------------------------------------------------------------------------
 * Write faults
 * ------------------------------------------------------------------------ */

/* With every write failing: EIO each time, and nothing changes that you can see. */
static void test_faults_store_nothing(void)
{
    char path[128];
    make_image_path(path, sizeof path, "allfail");

    /* First a few good blocks... */
    set_device_env("0", NULL);
    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);
    unsigned char good[500];
    fill_pattern(good, sizeof good, 5);
    ssize_t off = helix_write(dev, good, sizeof good);
    REQUIRE(off >= 0);
    helix_close(dev);

    /* ...then a device on which every write fails. */
    set_device_env("1", "11");
    dev = helix_open(path);
    REQUIRE(dev != NULL);
    unsigned char data[3000];
    fill_pattern(data, sizeof data, 6);
    int all_eio = 1;
    for (int i = 0; i < 50; i++) {
        errno = 0;
        if (helix_write(dev, data, sizeof data) != -1 || errno != EIO)
            all_eio = 0;
    }
    CHECK(all_eio);
    CHECK(helix_get_last_block_offset(dev) == off);   /* no new block appeared */
    CHECK(block_matches(dev, off, good, sizeof good)); /* the old one is fine */
    helix_close(dev);

    /* Reopening must skip past all the failed writes to find the last real block. */
    set_device_env("0", NULL);
    dev = helix_open(path);
    REQUIRE(dev != NULL);
    CHECK(helix_get_last_block_offset(dev) == off);

    /* And the next good block lands after the failed writes. */
    ssize_t next = helix_write(dev, data, sizeof data);
    CHECK(next > off);
    CHECK(block_matches(dev, next, data, sizeof data));
    helix_close(dev);
    unlink(path);
}

/* Failed writes still use up strand space. (Looks at the image size.) */
static void test_faults_use_space(void)
{
    char path[128];
    make_image_path(path, sizeof path, "faultspace");
    set_device_env("1", "12");
    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);

    unsigned char data[4000];
    fill_pattern(data, sizeof data, 7);
    for (int i = 0; i < 20; i++)
        CHECK(helix_write(dev, data, sizeof data) == -1);
    helix_close(dev);

    CHECK(file_size(path) > 0);          /* space used, yet... */
    set_device_env("0", NULL);
    dev = helix_open(path);
    REQUIRE(dev != NULL);
    CHECK(helix_get_last_block_offset(dev) == -1);   /* ...still no blocks */
    helix_close(dev);
    unlink(path);
}

/* At a high fault rate, retrying until success stores every block correctly. */
static void test_retry_under_faults(void)
{
    char path[128];
    make_image_path(path, sizeof path, "retry");
    set_device_env("0.3", "13");
    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);

    enum { N = 500 };
    ssize_t offs[N];
    size_t lens[N];
    static unsigned char data[16384];
    int faults = 0;
    for (int i = 0; i < N; i++) {
        lens[i] = 1 + next_random() % sizeof data;
        fill_pattern(data, lens[i], 500 + i);
        offs[i] = write_with_retry(dev, data, lens[i], &faults);
        REQUIRE(offs[i] >= 0);
        CHECK(helix_get_last_block_offset(dev) == offs[i]);
    }
    /* About 30% of attempts should have failed: N * 0.3 / 0.7 = about 214 faults. */
    CHECK(faults > 120 && faults < 320);
    if (verbose)
        printf("    (%d faults while writing %d blocks)\n", faults, N);

    int all_match = 1;
    for (int i = 0; i < N; i++) {
        fill_pattern(data, lens[i], 500 + i);
        if (!block_matches(dev, offs[i], data, lens[i]))
            all_match = 0;
    }
    CHECK(all_match);
    helix_close(dev);
    unlink(path);
}

/* With no HELIX_FAULT_RATE set, roughly 1 write in 100 fails. */
static void test_default_fault_rate(void)
{
    char path[128];
    make_image_path(path, sizeof path, "default");
    set_device_env(NULL, "14");
    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);

    unsigned char data[16];
    fill_pattern(data, sizeof data, 9);
    int faults = 0;
    for (int i = 0; i < 5000; i++)
        REQUIRE(write_with_retry(dev, data, sizeof data, &faults) >= 0);
    /* Expect about 50; allow plenty of room for chance. */
    CHECK(faults >= 20 && faults <= 90);
    if (verbose)
        printf("    (%d faults in about 5000 writes)\n", faults);

    helix_close(dev);
    unlink(path);
}


/* ------------------------------------------------------------------------
 * HELIX_SEED and space use
 * ------------------------------------------------------------------------ */

/* Run the same writes with the same seed twice: identical results. */
static void run_seeded(const char *path, ssize_t *offs, int n, int *faults)
{
    set_device_env("0.2", "12345");
    helix_t *dev = helix_open(path);
    unsigned char data[2000];
    for (int i = 0; i < n; i++) {
        fill_pattern(data, sizeof data, 600 + i);
        offs[i] = write_with_retry(dev, data, sizeof data, faults);
    }
    helix_close(dev);
}

static void test_seed_repeats_run(void)
{
    char p1[128], p2[128];
    make_image_path(p1, sizeof p1, "seed1");
    make_image_path(p2, sizeof p2, "seed2");

    enum { N = 100 };
    ssize_t o1[N], o2[N];
    int f1 = 0, f2 = 0;
    run_seeded(p1, o1, N, &f1);
    run_seeded(p2, o2, N, &f2);

    CHECK(f1 == f2);
    CHECK(memcmp(o1, o2, sizeof o1) == 0);
    CHECK(file_size(p1) == file_size(p2));

    unlink(p1);
    unlink(p2);
}

/* A block of random data takes about 2.56x its size. (Looks at the image size.) */
static void test_space_amplification(void)
{
    char path[128];
    make_image_path(path, sizeof path, "space");
    set_device_env("0", NULL);
    helix_t *dev = helix_open(path);
    REQUIRE(dev != NULL);

    static unsigned char data[HELIX_MAX_BLOCK_SIZE];
    long total = 0;
    for (int i = 0; i < 100; i++) {
        size_t n = 1000 + next_random() % (HELIX_MAX_BLOCK_SIZE - 1000);
        for (size_t j = 0; j < n; j++)
            data[j] = (unsigned char)next_random();
        REQUIRE(helix_write(dev, data, n) >= 0);
        total += (long)n;
    }
    helix_close(dev);

    double ratio = (double)file_size(path) / (double)total;
    if (verbose)
        printf("    (image is %.2fx the data written)\n", ratio);
    CHECK(ratio > 2.4 && ratio < 2.8);
    unlink(path);
}


/* ------------------------------------------------------------------------
 * Running the tests
 * ------------------------------------------------------------------------ */

struct test {
    const char *name;
    void (*fn)(void);
};

#define TEST(f) { #f, f }

static const struct test tests[] = {
    TEST(test_open_creates_empty_device),
    TEST(test_open_bad_path_fails),
    TEST(test_write_then_read),
    TEST(test_read_exact_size_buffer),
    TEST(test_min_and_max_block_sizes),
    TEST(test_bad_block_sizes_rejected),
    TEST(test_read_buffer_too_small),
    TEST(test_non_block_offsets_rejected),
    TEST(test_offsets_increase_and_expand),
    TEST(test_last_block_tracks_writes),
    TEST(test_first_block_has_no_prev),
    TEST(test_prev_links_each_block),
    TEST(test_prev_of_non_block_rejected),
    TEST(test_walk_back_from_last),
    TEST(test_prev_skips_failed_writes),
    TEST(test_prev_survives_reopen),
    TEST(test_all_byte_values),
    TEST(test_data_containing_magic),
    TEST(test_magic_only_at_block_starts),
    TEST(test_damaged_block_rejected),
    TEST(test_damaged_prev_rejected),
    TEST(test_blocks_survive_reopen),
    TEST(test_blocks_survive_crash),
    TEST(test_faults_store_nothing),
    TEST(test_faults_use_space),
    TEST(test_retry_under_faults),
    TEST(test_default_fault_rate),
    TEST(test_seed_repeats_run),
    TEST(test_space_amplification),
};

int main(int argc, char *argv[])
{
    const char *filter = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-v") == 0)
            verbose = 1;
        else
            filter = argv[i];
    }

    int run = 0, failed = 0;
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        if (filter && strstr(tests[i].name, filter) == NULL)
            continue;
        if (verbose)
            printf("%s\n", tests[i].name);
        fflush(stdout);                 /* before a test that fork()s */

        checks_failed = 0;
        tests[i].fn();
        run++;
        if (checks_failed > 0) {
            printf("FAIL %s\n", tests[i].name);
            failed++;
        }
    }

    printf("%d of %d tests passed\n", run - failed, run);
    return failed == 0 ? 0 : 1;
}
