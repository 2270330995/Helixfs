/*
 * CRC-32 (IEEE 802.3), slicing-by-8: processes 8 bytes per step using eight
 * 256-entry lookup tables, about 5x faster than the byte-at-a-time version.
 * This file is provided to students; they use it as-is.
 *
 * Incremental interface: start with crc = 0 and feed the message in pieces;
 * the result is the same as computing it over the whole message at once.
 */
#include "crc32.h"
#include <string.h>

static uint32_t T[8][256];
static int tables_ready = 0;

static void make_tables(void)
{
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = (c & 1) ? (c >> 1) ^ 0xEDB88320u : (c >> 1);
        T[0][i] = c;
    }
    for (int k = 1; k < 8; k++)
        for (int i = 0; i < 256; i++)
            T[k][i] = (T[k - 1][i] >> 8) ^ T[0][T[k - 1][i] & 0xFF];
    tables_ready = 1;
}

uint32_t crc32_update(uint32_t crc, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    if (!tables_ready)
        make_tables();

    /* Undo the previous call's final XOR to continue the running register.
     * For crc == 0 this gives the standard initial value 0xFFFFFFFF. */
    crc ^= 0xFFFFFFFFu;

    while (len >= 8) {
        uint32_t lo, hi;
        memcpy(&lo, p, 4);      /* little-endian loads (x86, ARM) */
        memcpy(&hi, p + 4, 4);
        crc ^= lo;
        crc = T[7][crc & 0xFF] ^ T[6][(crc >> 8) & 0xFF] ^
              T[5][(crc >> 16) & 0xFF] ^ T[4][crc >> 24] ^
              T[3][hi & 0xFF] ^ T[2][(hi >> 8) & 0xFF] ^
              T[1][(hi >> 16) & 0xFF] ^ T[0][hi >> 24];
        p += 8;
        len -= 8;
    }
    while (len--)
        crc = T[0][(crc ^ *p++) & 0xFF] ^ (crc >> 8);

    return crc ^ 0xFFFFFFFFu;
}

int crc32_selftest(void)
{
    const char *v = "123456789";
    if (crc32_update(0, v, 9) != 0xCBF43926u)
        return -1;
    /* Same answer when fed in uneven pieces. */
    uint32_t c = 0;
    c = crc32_update(c, v, 3);
    c = crc32_update(c, v + 3, 0);
    c = crc32_update(c, v + 3, 6);
    return c == 0xCBF43926u ? 0 : -1;
}
