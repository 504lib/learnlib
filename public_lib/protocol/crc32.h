/**
 * @file crc32.h
 * @brief CRC-32/ISO-HDLC (Ethernet/zlib) shared implementation.
 *
 * Parameters: poly 0x04C11DB7 (reflected 0xEDB88320), init 0xFFFFFFFF,
 * refin/refout true, xorout 0xFFFFFFFF.
 * Test vector: crc32_calc("123456789", 9) == 0xCBF43926.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

uint32_t crc32_begin(void);
uint32_t crc32_update(uint32_t crc, const uint8_t* data, size_t len);
uint32_t crc32_final(uint32_t crc);
uint32_t crc32_calc(const uint8_t* data, size_t len);

#ifdef __cplusplus
}
#endif
