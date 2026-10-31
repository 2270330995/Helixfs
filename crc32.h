#ifndef CRC32_H
#define CRC32_H
#include <stddef.h>
#include <stdint.h>

/*
 * Standard CRC-32 (IEEE 802.3): reflected polynomial 0xEDB88320,
 * initial value 0xFFFFFFFF, final XOR 0xFFFFFFFF.
 *
 * Incremental (zlib-style) interface: start with crc = 0 and feed the
 * message in any number of pieces:
 *     uint32_t crc = 0;
 *     crc = crc32_update(crc, part1, len1);
 *     crc = crc32_update(crc, part2, len2);
 * The result equals crc32_update(0, whole, len1 + len2).
 */
uint32_t crc32_update(uint32_t crc, const void *buf, size_t len);

/* Returns 0 if the implementation passes its self-test. */
int crc32_selftest(void);

#endif
