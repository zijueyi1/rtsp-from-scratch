/**
 * @file request.c
 * @brief RTSP request line and header parsing.
 *
 * The parser is a single forward pass over the buffer with no allocations and
 * no state carried between calls. Each entry point either produces a complete
 * request or reports exactly where it stopped, which lets the caller decide
 * between "read more" and "reject".
 */
#include "rtsp/request.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/** Longest request head (start line plus headers) accepted, in bytes. */
#define RTSP_HEAD_MAX 8192

/** Copy at most dst_size-1 bytes and terminate. Returns false on overflow. */
static bool copy_bounded(char *dst, size_t dst_size, const char *src, size_t src_len)
{
    if (src_len >= dst_size) {
        return false;
    }
    memcpy(dst, src, src_len);
    dst[src_len] = '\0';
    return true;
}

/** Lower case a copy of @p src into @p dst; header names compare this way. */
static void lower_copy(char *dst, size_t dst_size, const char *src, size_t src_len)
{
    size_t i;

    for (i = 0; i < src_len && i + 1 < dst_size; ++i) {
        dst[i] = (char)tolower((unsigned char)src[i]);
    }
    dst[i] = '\0';
}

/** Find the end of the line starting at @p start; returns NULL if unterminated. */
static const char *find_line_end(const char *start, const char *limit, size_t *line_len)
{
    const char *p = start;

    while (p < limit) {
        if (*p == '\n') {
            *line_len = (size_t)(p - start);
            /* Tolerate a bare LF, but strip a CR when present. */
            if (*line_len > 0 && p[-1] == '\r') {
                *line_len -= 1;
            }
            return p + 1;
        }
        ++p;
    }
    return NULL;
}

/** Split the start line into method, URI and version. */
static rtsp_parse_status_t parse_start_line(const char *line, size_t len,
                                            rtsp_request_t *out)
{
    const char *sp1;
    const char *sp2;
    static const char version[] = "RTSP/1.0";

    sp1 = memchr(line, ' ', len);
    if (sp1 == NULL) {
        return RTSP_PARSE_BAD_START;
    }
    sp2 = memchr(sp1 + 1, ' ', len - (size_t)(sp1 + 1 - line));
    if (sp2 == NULL) {
        return RTSP_PARSE_BAD_START;
    }

    if (!copy_bounded(out->method, sizeof(out->method), line, (size_t)(sp1 - line))) {
        return RTSP_PARSE_TOO_LARGE;
    }
    if (!copy_bounded(out->uri, sizeof(out->uri), sp1 + 1, (size_t)(sp2 - sp1 - 1))) {
        return RTSP_PARSE_TOO_LARGE;
    }

    /*
     * Only RTSP/1.0 is accepted. RTSP/2.0 changed the request grammar
     * (it uses a pseudo header set and different response framing), so
     * answering a 2.0 client with a 1.0 shaped reply would be worse than
     * refusing it.
     */
    {
        size_t vlen = len - (size_t)(sp2 + 1 - line);

        if (vlen != sizeof(version) - 1 || memcmp(sp2 + 1, version, vlen) != 0) {
            return RTSP_PARSE_BAD_START;
        }
    }

    /* A method with no letters is never valid; catches a bare "RTSP/1.0". */
    if (out->method[0] == '\0') {
        return RTSP_PARSE_BAD_START;
    }
    return RTSP_PARSE_OK;
}

/** Parse one "Name: value" header line into @p out. */
static rtsp_parse_status_t parse_header_line(const char *line, size_t len,
                                              rtsp_request_t *out)
{
    const char *colon;
    size_t name_len;
    size_t value_start;
    size_t value_len;
    rtsp_header_t *slot;

    colon = memchr(line, ':', len);
    if (colon == NULL || colon == line) {
        return RTSP_PARSE_BAD_HEADER;
    }
    if (out->header_count >= RTSP_HEADERS_MAX) {
        return RTSP_PARSE_TOO_LARGE;
    }

    name_len = (size_t)(colon - line);
    /* RFC 2326 allows whitespace between the colon and the value. */
    value_start = (size_t)(colon + 1 - line);
    while (value_start < len && (line[value_start] == ' ' || line[value_start] == '\t')) {
        ++value_start;
    }
    value_len = len - value_start;

    slot = &out->headers[out->header_count];
    lower_copy(slot->name, sizeof(slot->name), line, name_len);
    if (!copy_bounded(slot->value, sizeof(slot->value), line + value_start, value_len)) {
        return RTSP_PARSE_TOO_LARGE;
    }
    out->header_count += 1;

    if (strcmp(slot->name, "cseq") == 0) {
        if (!copy_bounded(out->cseq, sizeof(out->cseq), slot->value, strlen(slot->value))) {
            return RTSP_PARSE_TOO_LARGE;
        }
    }
    return RTSP_PARSE_OK;
}

rtsp_parse_status_t rtsp_request_parse(const char *buf, size_t len,
                                       rtsp_request_t *out, size_t *consumed)
{
    const char *cursor = buf;
    const char *limit = buf + len;
    size_t line_len = 0;
    const char *next;
    rtsp_parse_status_t status;
    long content_length = 0;

    if (out == NULL || consumed == NULL) {
        return RTSP_PARSE_BAD_START;
    }
    *consumed = 0;
    memset(out, 0, sizeof(*out));

    /* Start line. */
    next = find_line_end(cursor, limit, &line_len);
    if (next == NULL) {
        return len > RTSP_HEAD_MAX ? RTSP_PARSE_TOO_LARGE : RTSP_PARSE_INCOMPLETE;
    }
    /*
     * An empty leading line is legal: RFC 2326 lets a client separate pipelined
     * requests with CRLF, and some clients send one after a previous body.
     */
    while (line_len == 0) {
        cursor = next;
        if (cursor >= limit) {
            return RTSP_PARSE_INCOMPLETE;
        }
        next = find_line_end(cursor, limit, &line_len);
        if (next == NULL) {
            return RTSP_PARSE_INCOMPLETE;
        }
    }

    status = parse_start_line(cursor, line_len, out);
    if (status != RTSP_PARSE_OK) {
        return status;
    }
    cursor = next;

    /* Headers until an empty line. */
    for (;;) {
        if (cursor >= limit) {
            return (size_t)(cursor - buf) > RTSP_HEAD_MAX ? RTSP_PARSE_TOO_LARGE
                                                          : RTSP_PARSE_INCOMPLETE;
        }
        next = find_line_end(cursor, limit, &line_len);
        if (next == NULL) {
            return (size_t)(limit - buf) > RTSP_HEAD_MAX ? RTSP_PARSE_TOO_LARGE
                                                         : RTSP_PARSE_INCOMPLETE;
        }
        if (line_len == 0) {
            cursor = next;
            break;
        }
        status = parse_header_line(cursor, line_len, out);
        if (status != RTSP_PARSE_OK) {
            return status;
        }
        cursor = next;
    }

    /*
     * Body. Content-Length decides; a request without it has no body even if
     * bytes follow, because the next request may start immediately.
     */
    {
        const char *cl = rtsp_request_header(out, "content-length");

        if (cl != NULL) {
            char *end = NULL;

            content_length = strtol(cl, &end, 10);
            if (end == cl || content_length < 0) {
                return RTSP_PARSE_BAD_HEADER;
            }
        }
    }
    if (content_length > 0) {
        size_t need = (size_t)content_length;

        if ((size_t)(limit - cursor) < need) {
            return RTSP_PARSE_INCOMPLETE;
        }
        out->body = cursor;
        out->body_len = need;
        cursor += need;
    }

    *consumed = (size_t)(cursor - buf);
    return RTSP_PARSE_OK;
}

const char *rtsp_request_header(const rtsp_request_t *req, const char *name)
{
    char wanted[64];
    int i;

    if (req == NULL || name == NULL) {
        return NULL;
    }
    lower_copy(wanted, sizeof(wanted), name, strlen(name));

    for (i = 0; i < req->header_count; ++i) {
        if (strcmp(req->headers[i].name, wanted) == 0) {
            return req->headers[i].value;
        }
    }
    return NULL;
}
