#include <stddef.h>
#include <stdint.h>

extern uint32_t crc32_armv8(uint32_t crc, const uint8_t *buf, size_t len);
extern uint32_t adler32_neon(uint32_t adler, const uint8_t *buf, size_t len);

unsigned long switch_crc32_z(unsigned long crc, const unsigned char *buf, size_t len)
{
    if (!buf)
        return 0;
    return crc32_armv8((uint32_t)crc, buf, len);
}

unsigned long switch_crc32(unsigned long crc, const unsigned char *buf, unsigned int len)
{
    if (!buf)
        return 0;
    return crc32_armv8((uint32_t)crc, buf, (size_t)len);
}

unsigned long switch_adler32_z(unsigned long adler, const unsigned char *buf, size_t len)
{
    if (!buf)
        return 1;
    return adler32_neon((uint32_t)adler, buf, len);
}

unsigned long switch_adler32(unsigned long adler, const unsigned char *buf, unsigned int len)
{
    if (!buf)
        return 1;
    return adler32_neon((uint32_t)adler, buf, (size_t)len);
}
