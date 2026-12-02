#ifndef RTSP_ANNEXB_H
#define RTSP_ANNEXB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * @file annexb.h
 * @brief Splitting an H.264 elementary stream into NAL units.
 *
 * An Annex-B stream is a sequence of NAL units, each preceded by a start code
 * that is either `00 00 01` or `00 00 00 01`. Nothing in the stream declares
 * its length, so finding a boundary means scanning for the next start code.
 *
 * The four byte form is only distinguishable from the three byte form by the
 * presence of the extra zero, and an encoder may switch between them. A scan
 * that only looks for the three byte pattern therefore produces a NAL whose
 * first byte is 0 whenever the longer form was used. This module normalises
 * that away: every unit it reports begins at the first byte after the full
 * start code, whatever its width.
 */

/** NAL unit types that matter to this project, from the H.264 specification. */
typedef enum {
    NAL_TYPE_NON_IDR_SLICE = 1,
    NAL_TYPE_PARTITION_A = 2,
    NAL_TYPE_IDR_SLICE = 5,
    NAL_TYPE_SEI = 6,
    NAL_TYPE_SPS = 7,
    NAL_TYPE_PPS = 8,
    NAL_TYPE_AUD = 9,
    NAL_TYPE_END_OF_SEQ = 10,
    NAL_TYPE_END_OF_STREAM = 11,
    NAL_TYPE_FILLER = 12
} nal_unit_type_t;

/** A view into a caller owned buffer. No copy is made. */
typedef struct {
    const uint8_t *data;  /**< first byte of the NAL header */
    size_t len;           /**< NAL length excluding the start code */
    const uint8_t *start; /**< first byte of the start code preceding @c data */
} nal_unit_t;

/** Advance one unit. */
typedef struct {
    const uint8_t *base;       /**< buffer start, the floor for a four byte match */
    const uint8_t *cursor;     /**< first byte after the previous start code */
    const uint8_t *unit_start; /**< first byte of the start code before @c cursor */
    const uint8_t *end;        /**< one past the last byte */
} annexb_iter_t;

/** Initialise an iterator over @p data[0..len). */
void annexb_iter_init(annexb_iter_t *it, const uint8_t *data, size_t len);

/**
 * Fetch the next NAL unit.
 *
 * @return true when @p out was filled, false at end of stream
 */
bool annexb_iter_next(annexb_iter_t *it, nal_unit_t *out);

/** Extract the five bit type field from a NAL header byte. */
static inline unsigned nal_type_of(uint8_t header_byte)
{
    return (unsigned)(header_byte & 0x1Fu);
}

/** Extract the two bit nal_ref_idc field from a NAL header byte. */
static inline unsigned nal_ref_idc_of(uint8_t header_byte)
{
    return (unsigned)((header_byte >> 5) & 0x03u);
}

/**
 * True when a NAL type carries slice data that belongs to a picture.
 *
 * Types 1 to 5 are slice or slice partition types; the rest are parameter sets,
 * delimiters and metadata that carry no picture.
 */
static inline bool nal_is_slice(unsigned type)
{
    return type >= NAL_TYPE_NON_IDR_SLICE && type <= NAL_TYPE_IDR_SLICE;
}

/** True for an instantaneous decoder refresh slice, the only seekable point. */
static inline bool nal_is_idr(unsigned type)
{
    return type == NAL_TYPE_IDR_SLICE;
}

/**
 * Read `first_mb_in_slice` from a slice NAL unit.
 *
 * This is the first field of every slice header, Exp-Golomb coded, and it is the
 * only field needed to tell whether a slice continues the current picture or
 * starts a new one: a picture's first slice always has it zero, and every
 * subsequent slice of the same picture starts at a later macroblock.
 *
 * Parsing it is what makes multi-slice pictures work. An encoder that splits a
 * frame into eleven slices emits eleven NAL units for one picture, and a
 * packetizer that treats each NAL as its own access unit stamps eleven different
 * timestamps on one frame and sets the marker bit eleven times. The client then
 * decodes the first slice as a complete frame and shows a picture that is nine
 * tenths missing.
 *
 * @param nal  the NAL unit, header byte included
 * @param out  set to the macroblock address
 * @return true when the field was read
 */
bool nal_first_mb_in_slice(const nal_unit_t *nal, unsigned *out);

#endif /* RTSP_ANNEXB_H */
