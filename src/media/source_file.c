/**
 * @file source_file.c
 * @brief An H.264 elementary stream read from a file.
 *
 * Two jobs. First, find the parameter sets before any frame is requested, so the
 * description can be built before the first client connects. Second, group the
 * NAL units into access units, because the RTP timestamp is per access unit and
 * the marker bit means "last packet of this access unit". Getting that grouping
 * wrong is how a stream ends up with one marker per slice and a decoder that
 * presents every slice as a separate frame.
 *
 * The grouping rule, in the absence of container metadata: an access unit ends
 * when a slice NAL is followed by a non-slice NAL, or by another slice. With the
 * encoder settings this project generates - no B frames, one slice per picture,
 * parameter sets repeated per IDR - that reduces to one slice per access unit,
 * which is also the only rule that can be applied safely without parsing slice
 * headers for `first_mb_in_slice`.
 */
#include "media/source.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rtsp/log.h"

static const char kModule[] = "media";

/** Shared immutable H.264 stream buffer and parsed parameter sets. */
typedef struct {
    atomic_uint refcount;
    uint8_t *data;
    size_t len;
    param_sets_t params;
} file_buffer_t;

/** Per-cursor playback position into a shared @c file_buffer_t. */
typedef struct {
    file_buffer_t *buf;
    size_t offset;     /* byte offset of the next access unit */
    unsigned au_count; /* access units emitted since the last rewind */
} file_state_t;

/** Everything a source instance needs, allocated per cursor. */
typedef struct {
    media_source_t iface;
    file_state_t file;
} file_source_t;

/** Read a whole file into a heap buffer; returns NULL and logs on failure. */
static uint8_t *read_file(const char *path, size_t *out_len)
{
    FILE *fp;
    long size;
    uint8_t *buffer;

    fp = fopen(path, "rb");
    if (fp == NULL) {
        LOGE(kModule, "event=open_failed path=%s", path);
        return NULL;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    size = ftell(fp);
    if (size <= 0) {
        LOGE(kModule, "event=empty_file path=%s", path);
        fclose(fp);
        return NULL;
    }
    rewind(fp);

    buffer = malloc((size_t)size);
    if (buffer == NULL) {
        fclose(fp);
        return NULL;
    }
    if (fread(buffer, 1, (size_t)size, fp) != (size_t)size) {
        LOGE(kModule, "event=short_read path=%s", path);
        free(buffer);
        fclose(fp);
        return NULL;
    }
    fclose(fp);
    *out_len = (size_t)size;
    return buffer;
}

/**
 * Decide whether @p nal continues the current access unit.
 *
 * The rule for an elementary stream with no container signalling, and the reason
 * it is not simply "one NAL per unit":
 *
 * - Before a slice has been seen, any NAL continues the unit. SPS, PPS and SEI
 *   are the header of the picture that follows, so they belong to that picture's
 *   access unit, not to the one before it.
 * - Once the unit has a slice, a non-slice NAL opens a new unit: it is the header
 *   of the next picture.
 * - A slice with `first_mb_in_slice != 0` continues the current picture. This is
 *   the case the naive rule gets wrong - an encoder that splits a frame into
 *   eleven slices emits eleven NAL units, and treating each as a frame gives one
 *   timestamp per slice and a marker bit on every one.
 * - A slice with `first_mb_in_slice == 0` opens a new picture.
 */
static bool continues_unit(bool in_unit, bool have_slice, const nal_unit_t *nal)
{
    unsigned type = nal_type_of(nal->data[0]);
    unsigned first_mb = 0;

    if (!in_unit) {
        return true;
    }
    if (!nal_is_slice(type)) {
        return !have_slice;
    }
    if (!have_slice) {
        /* The first slice of the picture this unit is being built for. */
        return true;
    }
    if (!nal_first_mb_in_slice(nal, &first_mb)) {
        /*
         * An unreadable slice header closes the unit: two pictures merged under
         * one timestamp is a worse failure than one picture split, because the
         * merged case never gets a marker and the client stalls waiting for a
         * frame end that cannot come.
         */
        return false;
    }
    return first_mb != 0;
}

static bool file_next_access_unit(media_source_t *src, media_access_unit_t *out)
{
    file_source_t *self = (file_source_t *)src;
    file_state_t *file;
    const uint8_t *data;
    size_t len;
    annexb_iter_t it;
    nal_unit_t nal;
    const uint8_t *unit_start = NULL;
    size_t unit_end = 0;
    bool in_unit = false;
    bool have_slice = false;
    bool keyframe = false;

    if (self == NULL || out == NULL) {
        return false;
    }
    file = &self->file;
    if (file->buf == NULL || file->buf->data == NULL) {
        return false;
    }
    data = file->buf->data;
    len = file->buf->len;

    if (file->offset >= len) {
        return false;
    }

    annexb_iter_init(&it, data + file->offset, len - file->offset);
    while (annexb_iter_next(&it, &nal)) {
        if (!continues_unit(in_unit, have_slice, &nal)) {
            break;
        }
        if (unit_start == NULL) {
            unit_start = nal.start;
        }
        /*
         * A keyframe is an access unit that contains an IDR slice, not a NAL whose
         * type is 5. With eleven slices per picture the first ten would otherwise
         * mark a unit as key while the eleventh is still outstanding.
         */
        if (nal_is_idr(nal_type_of(nal.data[0]))) {
            keyframe = true;
        }
        if (nal_is_slice(nal_type_of(nal.data[0]))) {
            have_slice = true;
        }
        in_unit = true;
        unit_end = (size_t)(nal.data - data) + nal.len;
    }

    if (unit_start == NULL || unit_end <= (size_t)(unit_start - data)) {
        file->offset = len;
        return false;
    }

    out->data = unit_start;
    out->len = unit_end - (size_t)(unit_start - data);
    out->keyframe = keyframe;
    out->timestamp = 0; /* assigned by the caller from the frame counter */
    file->offset = (size_t)(unit_start - data) + out->len;
    file->au_count += 1;
    return true;
}

static bool file_rewind(media_source_t *src)
{
    file_source_t *self = (file_source_t *)src;

    if (self == NULL || self->file.buf == NULL ||
        self->file.buf->data == NULL || self->file.buf->len == 0) {
        return false;
    }
    self->file.offset = 0;
    self->file.au_count = 0;
    return true;
}

static media_source_t *file_clone(media_source_t *src);

static void file_close(media_source_t *src)
{
    file_source_t *self = (file_source_t *)src;
    file_buffer_t *buf;

    if (self == NULL) {
        return;
    }
    buf = self->file.buf;
    free(self);
    if (buf != NULL &&
        atomic_fetch_sub_explicit(&buf->refcount, 1u, memory_order_acq_rel) == 1u) {
        free(buf->data);
        free(buf);
    }
}

static media_source_t *file_clone(media_source_t *src)
{
    file_source_t *self = (file_source_t *)src;
    file_source_t *copy;

    if (self == NULL || self->file.buf == NULL) {
        return NULL;
    }
    copy = calloc(1, sizeof(*copy));
    if (copy == NULL) {
        return NULL;
    }
    atomic_fetch_add_explicit(&self->file.buf->refcount, 1u, memory_order_relaxed);
    copy->file.buf = self->file.buf;
    copy->file.offset = 0;
    copy->file.au_count = 0;

    copy->iface.state = &copy->file;
    copy->iface.param_sets = &self->file.buf->params;
    copy->iface.fps = src->fps;
    copy->iface.next_access_unit = file_next_access_unit;
    copy->iface.rewind = file_rewind;
    copy->iface.clone = file_clone;
    copy->iface.close = file_close;
    return &copy->iface;
}

/** Capture the parameter sets by scanning the head of the stream. */
static bool capture_params(file_buffer_t *buf)
{
    annexb_iter_t it;
    nal_unit_t nal;
    unsigned scanned = 0;

    param_sets_init(&buf->params);
    annexb_iter_init(&it, buf->data, buf->len);
    while (annexb_iter_next(&it, &nal)) {
        (void)param_sets_offer(&buf->params, nal.data, nal.len);
        if (buf->params.complete) {
            return true;
        }
        /*
         * Encoders repeat the parameter sets before every IDR, so a scan that
         * has not found a pair within the first few hundred units will not find
         * one later either.
         */
        scanned += 1;
        if (scanned > 512) {
            break;
        }
    }
    return buf->params.complete;
}

void media_source_set_fps(media_source_t *src, unsigned fps)
{
    if (src == NULL || fps == 0) {
        return;
    }
    /*
     * Bounded to the range the timestamp arithmetic stays exact in: 90000 divided
     * by 241 would round to 373 ticks and drift, and 90000 divided by 0 is not a
     * question worth answering.
     */
    if (fps > 240) {
        LOGE(kModule, "event=fps_out_of_range fps=%u", fps);
        return;
    }
    src->fps = fps;
    LOGI(kModule, "event=fps_override fps=%u", fps);
}

media_source_t *media_source_open_file(const char *path)
{
    file_buffer_t *buf;
    file_source_t *self;

    if (path == NULL) {
        return NULL;
    }
    buf = calloc(1, sizeof(*buf));
    if (buf == NULL) {
        return NULL;
    }
    buf->data = read_file(path, &buf->len);
    if (buf->data == NULL) {
        free(buf);
        return NULL;
    }
    if (!capture_params(buf)) {
        LOGE(kModule, "event=no_parameter_sets path=%s", path);
        free(buf->data);
        free(buf);
        return NULL;
    }
    atomic_init(&buf->refcount, 1u);

    self = calloc(1, sizeof(*self));
    if (self == NULL) {
        free(buf->data);
        free(buf);
        return NULL;
    }
    self->file.buf = buf;

    self->iface.state = &self->file;
    self->iface.param_sets = &buf->params;
    self->iface.fps = buf->params.info.fps > 0 ? buf->params.info.fps : 30;
    self->iface.next_access_unit = file_next_access_unit;
    self->iface.rewind = file_rewind;
    self->iface.clone = file_clone;
    self->iface.close = file_close;

    LOGI(kModule, "event=source_open path=%s bytes=%zu size=%ux%u fps=%u",
         path, buf->len, buf->params.info.width,
         buf->params.info.height, self->iface.fps);
    return &self->iface;
}
