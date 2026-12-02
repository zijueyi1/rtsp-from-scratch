#ifndef MEDIA_SOURCE_H
#define MEDIA_SOURCE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "media/annexb.h"
#include "media/param_sets.h"

/**
 * @file source.h
 * @brief The media source interface.
 *
 * The server needs three things from whatever produces pictures: the parameter
 * sets so it can describe the stream before any frame exists, one access unit at
 * a time so it can packetise, and the frame rate so it can advance the RTP clock.
 * A file source implements all three today; a capture source would implement the
 * same interface and nothing above it would change.
 */

/** A view of one access unit: a run of NAL units sharing a timestamp. */
typedef struct {
    const uint8_t *data; /**< Annex-B bytes, start codes included */
    size_t len;
    uint32_t timestamp;  /**< in 90 kHz units */
    bool keyframe;
} media_access_unit_t;

/** What a source must provide. */
typedef struct media_source media_source_t;

struct media_source {
    /** Opaque implementation state. */
    void *state;

    /** Parameter sets, valid after open. */
    const param_sets_t *param_sets;

    /** Frames per second, used to advance the RTP clock. */
    unsigned fps;

    /**
     * Fetch the next access unit.
     *
     * @return true when @p out was filled, false at end of stream or on error
     */
    bool (*next_access_unit)(media_source_t *src, media_access_unit_t *out);

    /** Rewind to the first access unit, used when a client joins again. */
    bool (*rewind)(media_source_t *src);

    /**
     * Create an independent cursor sharing the underlying immutable media data.
     *
     * Used so concurrent clients do not race on a single read offset.
     *
     * @return a new source owned by the caller (release with close), or NULL on error
     */
    media_source_t *(*clone)(media_source_t *src);

    /** Release everything. */
    void (*close)(media_source_t *src);
};

/**
 * Override the frame rate reported by the source.
 *
 * The rate normally comes from the VUI timing block in the SPS, which is the only
 * place the stream states it. A stream whose VUI is absent or wrong still has to
 * be served at some rate, and a demo wants to show the effect of the wrong one, so
 * the value stays overridable. The RTP timestamp step is derived from whatever
 * this reports, which is why the override exists at the level of the source rather
 * than at the packetizer.
 *
 * @param src  the source
 * @param fps  frames per second, 0 to keep the value from the stream
 */
void media_source_set_fps(media_source_t *src, unsigned fps);

/**
 * Open a file backed source on an H.264 elementary stream.
 *
 * The whole file is read into memory: the streams this is used with are a few
 * megabytes and seeking back to the first keyframe has to be instant.
 *
 * @param path  file to open
 * @return a source, or NULL with the reason logged
 */
media_source_t *media_source_open_file(const char *path);

#endif /* MEDIA_SOURCE_H */
