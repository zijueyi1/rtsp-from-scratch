#ifndef RTSP_BASE64_H
#define RTSP_BASE64_H

#include <stddef.h>
#include <stdint.h>

/**
 * @file base64.h
 * @brief Standard base64 with padding, as used by SDP fmtp attributes.
 *
 * RFC 6184 defines `sprop-parameter-sets` as the base64 encoding of the NAL
 * unit bytes, without any of the alternatives (base64url, no padding) that the
 * web world uses. RFC 2326 SDP carries that verbatim, so the plain alphabet
 * with `=` padding is what a decoder expects.
 */

/** Size of the buffer needed to encode @p src_len bytes, padding included. */
#define BASE64_ENCODED_SIZE(src_len) ((((src_len) + 2) / 3) * 4)

/**
 * Encode @p src_len bytes into @p dst as a NUL terminated string.
 *
 * @param dst      destination buffer
 * @param dst_size capacity of @p dst, must exceed BASE64_ENCODED_SIZE(src_len)
 * @param src      bytes to encode
 * @param src_len  how many bytes
 * @return the number of characters written excluding the terminator, or 0 when
 *         the buffer is too small
 */
size_t base64_encode(char *dst, size_t dst_size, const uint8_t *src, size_t src_len);

#endif /* RTSP_BASE64_H */
