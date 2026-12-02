#ifndef RTSP_REQUEST_H
#define RTSP_REQUEST_H

#include <stdbool.h>
#include <stddef.h>

/** Longest method name accepted, including the terminator. */
#define RTSP_METHOD_MAX 16
/** Longest URI accepted, including the terminator. */
#define RTSP_URI_MAX 512
/** Longest CSeq value accepted, including the terminator. */
#define RTSP_CSEQ_MAX 16
/** Maximum number of headers retained per request. */
#define RTSP_HEADERS_MAX 32
/** Longest single header value retained, including the terminator. */
#define RTSP_HEADER_VALUE_MAX 512

/** One parsed header field, stored with a normalised (lower case) name. */
typedef struct {
    char name[64];
    char value[RTSP_HEADER_VALUE_MAX];
} rtsp_header_t;

/**
 * A parsed RTSP request.
 *
 * The struct owns its data by value: no pointer into the receive buffer is kept,
 * so the buffer can be reused for the next read as soon as parsing returns.
 */
typedef struct {
    char method[RTSP_METHOD_MAX];
    char uri[RTSP_URI_MAX];
    char cseq[RTSP_CSEQ_MAX];
    int header_count;
    rtsp_header_t headers[RTSP_HEADERS_MAX];
    const char *body;   /* points into the caller's buffer, lifetime is the call */
    size_t body_len;
} rtsp_request_t;

/** Why a parse attempt failed, for the 400 response and the log line. */
typedef enum {
    RTSP_PARSE_OK = 0,
    RTSP_PARSE_INCOMPLETE,   /* more bytes needed; not an error */
    RTSP_PARSE_BAD_START,    /* request line malformed or version unsupported */
    RTSP_PARSE_BAD_HEADER,   /* header line malformed */
    RTSP_PARSE_TOO_LARGE     /* a field or the whole request exceeded a limit */
} rtsp_parse_status_t;

/**
 * Parse a request out of @p buf.
 *
 * @param buf        bytes received so far, not necessarily NUL terminated
 * @param len        number of valid bytes in @p buf
 * @param out        destination, fully overwritten on RTSP_PARSE_OK only
 * @param consumed   set to the number of bytes the request occupied, including
 *                   the terminating empty line and any body
 * @return a status; RTSP_PARSE_INCOMPLETE means "call again with more data"
 */
rtsp_parse_status_t rtsp_request_parse(const char *buf, size_t len,
                                       rtsp_request_t *out, size_t *consumed);

/**
 * Look a header up by case insensitive name.
 *
 * @return the value, or NULL when absent
 */
const char *rtsp_request_header(const rtsp_request_t *req, const char *name);

#endif /* RTSP_REQUEST_H */
