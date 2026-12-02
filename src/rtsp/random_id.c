/**
 * @file random_id.c
 * @brief Random identifiers backed by the platform entropy source.
 */
#include "rtsp/random_id.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/**
 * Read @p len bytes of entropy.
 *
 * arc4random_buf would be shorter but it is a BSD extension; reading from the
 * kernel device keeps the file portable across the hosts this is expected to
 * build on.
 */
static bool fill_random(uint8_t *dst, size_t len)
{
    size_t got = 0;
    int fd = open("/dev/urandom", O_RDONLY);

    if (fd < 0) {
        return false;
    }
    while (got < len) {
        ssize_t n = read(fd, dst + got, len - got);

        if (n <= 0) {
            close(fd);
            return false;
        }
        got += (size_t)n;
    }
    close(fd);
    return true;
}

bool random_id_hex(char *dst, size_t dst_size, size_t bytes)
{
    static const char kHex[] = "0123456789abcdef";
    uint8_t raw[32];
    size_t i;

    if (dst == NULL || bytes == 0 || bytes > sizeof(raw)) {
        return false;
    }
    if (dst_size < bytes * 2 + 1) {
        return false;
    }
    if (!fill_random(raw, bytes)) {
        return false;
    }
    for (i = 0; i < bytes; ++i) {
        dst[i * 2] = kHex[(raw[i] >> 4) & 0x0Fu];
        dst[i * 2 + 1] = kHex[raw[i] & 0x0Fu];
    }
    dst[bytes * 2] = '\0';
    return true;
}

uint32_t random_u32(void)
{
    uint8_t raw[4] = { 0, 0, 0, 0 };
    uint32_t value;

    if (!fill_random(raw, sizeof(raw))) {
        /* A zero SSRC is legal, just unhelpful; better than failing a SETUP. */
        return 0;
    }
    value = ((uint32_t)raw[0] << 24) | ((uint32_t)raw[1] << 16) |
            ((uint32_t)raw[2] << 8) | (uint32_t)raw[3];
    return value;
}
