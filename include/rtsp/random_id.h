#ifndef RTSP_RANDOM_ID_H
#define RTSP_RANDOM_ID_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * @file random_id.h
 * @brief Hex identifiers from a system random source.
 */

/**
 * Fill @p dst with @p bytes random bytes rendered as hex, plus a terminator.
 *
 * @param dst       destination, must hold 2 * bytes + 1 characters
 * @param dst_size  capacity of @p dst
 * @param bytes     how many random bytes to draw
 * @return true on success
 */
bool random_id_hex(char *dst, size_t dst_size, size_t bytes);

/** Draw a 32 bit random value, used for the RTP synchronisation source. */
uint32_t random_u32(void);

#endif /* RTSP_RANDOM_ID_H */
