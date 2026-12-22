#include "crc32.h"

uint32_t crc32_begin(void)
{
    return 0xFFFFFFFFu;
}

uint32_t crc32_update(uint32_t crc, const uint8_t* data, size_t len)
{
    if (data == NULL)
    {
        return crc;
    }

    for (size_t i = 0; i < len; i++)
    {
        crc ^= (uint32_t)data[i];
        for (uint8_t bit = 0; bit < 8u; bit++)
        {
            if (crc & 1u)
            {
                crc = (crc >> 1) ^ 0xEDB88320u;
            }
            else
            {
                crc >>= 1;
            }
        }
    }
    return crc;
}

uint32_t crc32_final(uint32_t crc)
{
    return crc ^ 0xFFFFFFFFu;
}

uint32_t crc32_calc(const uint8_t* data, size_t len)
{
    return crc32_final(crc32_update(crc32_begin(), data, len));
}
