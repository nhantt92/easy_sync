#ifndef EASY_SYNC_TEST_CRC_REF_H
#define EASY_SYNC_TEST_CRC_REF_H
/* CRC-32/ISO-HDLC bit by bit, as its definition says: the reference for the table
 * in src/wire.c. */
#include <stddef.h>
#include <stdint.h>
static inline uint32_t crc_ref(const void *data, size_t length)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;
    while (length--) {
        crc ^= *p++;
        for (unsigned bit = 0; bit < 8u; ++bit)
            crc = (crc & 1u) ? (crc >> 1) ^ 0xEDB88320u : crc >> 1;
    }
    return ~crc;
}
#endif
