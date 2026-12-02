/**
 * @file base64.c
 * @brief Standard base64 encoding with padding.
 */
#include "util/base64.h"

/** The alphabet from RFC 4648 §4: upper, lower, digits, plus, slash. */
static const char kAlphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

size_t base64_encode(char *dst, size_t dst_size, const uint8_t *src, size_t src_len)
{
    size_t needed;
    size_t in = 0;
    size_t out = 0;

    if (dst == NULL || src == NULL) {
        return 0;
    }
    needed = BASE64_ENCODED_SIZE(src_len);
    if (dst_size < needed + 1) {
        return 0;
    }

    /*
     * Consume three bytes at a time, producing four characters. The tail is
     * handled after the loop because one or two leftover bytes need padding,
     * and padding is what makes the output acceptable to a strict decoder.
     */
    while (in + 3 <= src_len) {
        uint32_t group = ((uint32_t)src[in] << 16) |
                         ((uint32_t)src[in + 1] << 8) |
                         (uint32_t)src[in + 2];

        dst[out++] = kAlphabet[(group >> 18) & 0x3Fu];
        dst[out++] = kAlphabet[(group >> 12) & 0x3Fu];
        dst[out++] = kAlphabet[(group >> 6) & 0x3Fu];
        dst[out++] = kAlphabet[group & 0x3Fu];
        in += 3;
    }

    if (src_len - in == 1) {
        uint32_t group = (uint32_t)src[in] << 16;

        dst[out++] = kAlphabet[(group >> 18) & 0x3Fu];
        dst[out++] = kAlphabet[(group >> 12) & 0x3Fu];
        dst[out++] = '=';
        dst[out++] = '=';
    } else if (src_len - in == 2) {
        uint32_t group = ((uint32_t)src[in] << 16) | ((uint32_t)src[in + 1] << 8);

        dst[out++] = kAlphabet[(group >> 18) & 0x3Fu];
        dst[out++] = kAlphabet[(group >> 12) & 0x3Fu];
        dst[out++] = kAlphabet[(group >> 6) & 0x3Fu];
        dst[out++] = '=';
    }

    dst[out] = '\0';
    return out;
}
