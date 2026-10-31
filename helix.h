/*
 * helix.h - Interface to the Acme Storage Company HelixDrive(TM) Model 1000
 *
 * CS 537 Fall 2026, Project 5
 *
 * This header declares the calls your file system uses to talk to the
 * HelixDrive, a (hypothetical) storage device that keeps data in a synthetic
 * DNA strand. The device is described in HelixDrive.pdf. Since none of us has
 * one, helix.c emulates it, keeping the strand in an ordinary file on disk
 * called the "image".
 *
 * Use helix.h and helix.c as-is: do not modify them. Your file system must
 * reach the strand only through these calls; never open the image file yourself.
 *
 *
 * HOW THE DEVICE BEHAVES
 * ======================
 *
 * 1. The device stores BLOCKS, and it only appends.
 *    Each helix_write() appends one block, holding 1 to HELIX_MAX_BLOCK_SIZE
 *    (64 KB) bytes of your data, to the end of the strand, and returns the
 *    block's offset. That offset is the block's permanent name: you use it to
 *    read the block back. Blocks can never be changed or erased. There is no
 *    "overwrite" and no "delete". This is the most important fact about the
 *    device, and it shapes your whole design.
 *
 * 2. Blocks are read whole.
 *    helix_read() returns an entire block, never part of one. Use
 *    helix_get_block_size() to learn how big a block is, or simply read into a
 *    buffer of HELIX_MAX_BLOCK_SIZE bytes.
 *
 * 3. Blocks take more space than the data in them.
 *    The device frames each block (a magic number, the length, the previous
 *    block's offset, a CRC32) and stores error-correction data after it, so a block takes roughly
 *    2.56 x the size of your data on the strand, and the exact amount varies.
 *    Block offsets are therefore far apart and unpredictable:
 *
 *        a = helix_write(dev, buf, 100);    // say a = 5000
 *        b = helix_write(dev, buf, 100);    // b is about 5260, not 5100
 *
 *    Never compute a block offset. Only use offsets the device gave you.
 *
 * 4. Writes sometimes fail.
 *    About 1 helix_write() in 100 fails and returns -1. The block was NOT
 *    stored: the device will never report it as a block, and you simply call
 *    helix_write() again. The failed attempt still used up some of the strand
 *    (the strand is permanent), so faults waste space but cannot hurt your
 *    data.
 *
 * 5. Blocks are linked newest to oldest.
 *    The device does not list its blocks, but it does remember their order.
 *    helix_get_last_block_offset() gives you the most recent block, and
 *    helix_get_prev_block_offset() takes you from any block to the one written
 *    just before it, until you reach the first block:
 *
 *        ssize_t off = helix_get_last_block_offset(dev);
 *        while (off >= 0) {
 *            ... read or examine the block at off ...
 *            off = helix_get_prev_block_offset(dev, (uint64_t)off);
 *        }
 *        // errno is ENOENT here: you just visited the first block
 *
 *    Failed writes are not blocks, so this walk never sees them.
 *
 *    This walk visits EVERY block ever written. It is meant for tools that
 *    check or repair a strand (like fsck) and for debugging, where taking a
 *    long time is fine. It is NOT a way to mount a file system: on a device
 *    holding a petabyte of history it would take hours. Mounting should start
 *    from helix_get_last_block_offset() and read only what it needs.
 *
 *
 * ENVIRONMENT VARIABLES
 * =====================
 *
 * helix_open() reads these when it starts:
 *
 *   HELIX_FAULT_RATE   Probability that a helix_write() fails, from 0 to 1.
 *                      Default 0.01 (1 in 100). HELIX_FAULT_RATE=0 turns faults
 *                      off, which helps while you debug other things, but your
 *                      file system must work with faults on. The TA tests with
 *                      faults on.
 *
 *   HELIX_SEED         An integer seed for the emulator's random choices (which
 *                      writes fail, how much space blocks take). Use the same
 *                      seed to repeat a run exactly. Without it, every run is
 *                      different.
 *
 * Example:  HELIX_FAULT_RATE=0.2 HELIX_SEED=42 ./helixfs disk.img mnt -f -s
 *
 *
 * ERRORS
 * ======
 *
 * Calls that fail return -1 and set errno:
 *   EIO     helix_write(): a write fault. Retry the write.
 *   EINVAL  helix_write(): count is 0 or larger than HELIX_MAX_BLOCK_SIZE.
 *           (Retrying will never help.)
 *           helix_read(), helix_get_block_size(): there is no block at that
 *           offset. Only offsets returned by helix_write() or
 *           helix_get_last_block_offset() name blocks.
 *   ERANGE  helix_read(): bufsize is smaller than the block.
 *           helix_get_prev_block_offset(): there is no block at that offset.
 *   ENOENT  helix_get_last_block_offset(): the strand holds no blocks yet.
 *           helix_get_prev_block_offset(): that block is the first block.
 *
 *
 * LIMITATIONS OF THE EMULATOR
 * ===========================
 *
 * - It is not thread-safe. Run FUSE single-threaded (the -s option), or
 *   protect every helix_* call with your own mutex.
 * - It uses the C library's rand(). If your code also calls rand() or
 *   srand(), HELIX_SEED will no longer reproduce a run exactly.
 * - It trusts its caller: passing a NULL device or buffer crashes it.
 */
#ifndef HELIX_H
#define HELIX_H

#include <stddef.h>     /* size_t */
#include <stdint.h>     /* uint64_t */
#include <sys/types.h>  /* ssize_t */

/* The most data one block can hold: 64 KB. */
#define HELIX_MAX_BLOCK_SIZE 65536

/*
 * An open device. The contents are private to helix.c; you only ever hold a
 * pointer to one.
 */
typedef struct helix helix_t;

/*
 * helix_open - connect to the device whose strand is stored in image_path.
 *
 * If the file does not exist, it is created, and you get a device with an
 * empty strand (no blocks). Otherwise you get back the strand exactly as it
 * was left.
 *
 * Returns a device handle, or NULL if the file cannot be opened or created.
 */
helix_t *helix_open(const char *image_path);

/*
 * helix_write - append a new block holding the count bytes at buf.
 *
 * count must be from 1 to HELIX_MAX_BLOCK_SIZE.
 *
 * Returns the offset of the new block, which names it from now on.
 * Returns -1 with errno EIO on a write fault: nothing was stored; call
 * helix_write() again. Returns -1 with errno EINVAL if count is out of range.
 */
ssize_t helix_write(helix_t *dev, const void *buf, size_t count);

/*
 * helix_read - read the whole block at offset into buf.
 *
 * bufsize is the size of buf; it must be at least the block's size
 * (HELIX_MAX_BLOCK_SIZE is always enough).
 *
 * Returns the number of bytes in the block (the count it was written with).
 * Returns -1 with errno EINVAL if there is no block at offset, or ERANGE if
 * buf is too small (nothing is copied).
 */
ssize_t helix_read(helix_t *dev, void *buf, uint64_t offset, size_t bufsize);

/*
 * helix_get_block_size - return the number of bytes of data in the block at
 * offset, or -1 with errno EINVAL if there is no block at offset.
 */
ssize_t helix_get_block_size(helix_t *dev, uint64_t offset);

/*
 * helix_get_last_block_offset - return the offset of the most recently
 * written block, or -1 with errno ENOENT if the strand holds no blocks.
 */
ssize_t helix_get_last_block_offset(helix_t *dev);

/*
 * helix_get_prev_block_offset - return the offset of the block that was
 * written just before the block at offset. (For checking and repair tools;
 * see item 5 above.)
 *
 * Returns -1 with errno ENOENT if the block at offset is the first block on
 * the strand, or with errno EINVAL if there is no block at offset.
 */
ssize_t helix_get_prev_block_offset(helix_t *dev, uint64_t offset);

/*
 * helix_close - flush the strand to the image file and release the device.
 *
 * dev must not be used after this call.
 */
void helix_close(helix_t *dev);

#endif /* HELIX_H */
