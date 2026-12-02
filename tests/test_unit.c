/**
 * @file test_unit.c
 * @brief Unit and lifecycle tests for media parsing, RTP framing, and server shutdown.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "media/annexb.h"
#include "media/param_sets.h"
#include "media/source.h"
#include "media/sps.h"
#include "rtp/fu_a.h"
#include "rtp/packet.h"
#include "rtp/pump.h"
#include "rtsp/log.h"
#include "rtsp/methods.h"
#include "rtsp/request.h"
#include "rtsp/sdp.h"
#include "rtsp/server.h"
#include "rtsp/session.h"
#include "rtsp/transport.h"

static int g_checks = 0;
static int g_failures = 0;

static void check_fail(const char *file, int line, const char *expr,
                       const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

static void check_fail(const char *file, int line, const char *expr,
                       const char *fmt, ...)
{
    va_list ap;

    g_failures += 1;
    fprintf(stderr, "FAIL %s:%d (%s): ", file, line, expr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

#define CHECK(cond, ...)                                                     \
    do {                                                                     \
        g_checks += 1;                                                       \
        if (!(cond)) {                                                       \
            check_fail(__FILE__, __LINE__, #cond, __VA_ARGS__);              \
            return false;                                                    \
        }                                                                    \
    } while (0)

/* Valid 720p@30 Main-profile SPS and PPS (from H.264 encoder output). */
static const uint8_t kSampleSps[] = {
    0x67, 0x4D, 0x40, 0x1F, 0xDA, 0x01, 0x40, 0x16,
    0xEC, 0x04, 0x40, 0x00, 0x00, 0x03, 0x00, 0x40,
    0x00, 0x00, 0x0F, 0x23, 0xC6, 0x0C, 0xA8
};
static const uint8_t kSamplePps[] = {
    0x68, 0xEF, 0x3C, 0x80
};

static int64_t monotonic_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

static bool test_annexb_iter(void)
{
    /* Leading junk, 4-byte start code, extra trailing zero, empty unit, 3-byte code. */
    static const uint8_t stream[] = {
        0xAA, 0xBB,
        0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xC0, 0x1E, 0x00,
        0x00, 0x00, 0x00, 0x01,
        0x00, 0x00, 0x01, 0x68, 0xCE, 0x3C, 0x80, 0x00, 0x00
    };
    annexb_iter_t it;
    nal_unit_t nal;

    annexb_iter_init(&it, stream, sizeof(stream));
    CHECK(annexb_iter_next(&it, &nal), "expected first NAL unit");
    CHECK(nal.len == 4, "expected nal1 len 4, got %zu", nal.len);
    CHECK(nal.data[0] == 0x67 && nal.data[3] == 0x1E, "unexpected nal1 bytes");
    CHECK(nal.start == stream + 2, "expected 4-byte start code pointer");

    CHECK(annexb_iter_next(&it, &nal), "expected second NAL unit");
    CHECK(nal.len == 4, "expected nal2 len 4, got %zu", nal.len);
    CHECK(nal.data[0] == 0x68 && nal.data[3] == 0x80, "unexpected nal2 bytes");
    CHECK(nal.start == stream + 15, "expected 3-byte start code pointer");

    CHECK(!annexb_iter_next(&it, &nal), "expected end of stream");

    /* NULL / empty / short / no-start-code buffers must terminate cleanly. */
    annexb_iter_init(&it, NULL, 0);
    CHECK(!annexb_iter_next(&it, &nal), "NULL buffer must yield no NALs");

    {
        static const uint8_t no_code[] = { 0x00, 0x00, 0x02, 0x67, 0x00 };
        annexb_iter_init(&it, no_code, sizeof(no_code));
        CHECK(!annexb_iter_next(&it, &nal), "buffer without start code must yield no NALs");
    }
    return true;
}

static bool test_annexb_first_mb(void)
{
    unsigned mb = 999;

    /* Slice starting at macroblock 0 (Exp-Golomb bit 1 -> 0x80). */
    {
        const uint8_t bytes[] = { 0x41, 0x80 };
        nal_unit_t nal = { bytes, sizeof(bytes), bytes };

        CHECK(nal_first_mb_in_slice(&nal, &mb), "expected slice header parse success");
        CHECK(mb == 0, "expected first_mb 0, got %u", mb);
    }

    /* Slice starting at macroblock 5 (Exp-Golomb 00110 -> 0x30). */
    {
        const uint8_t bytes[] = { 0x65, 0x30 };
        nal_unit_t nal = { bytes, sizeof(bytes), bytes };

        CHECK(nal_first_mb_in_slice(&nal, &mb), "expected IDR slice parse success");
        CHECK(mb == 5, "expected first_mb 5, got %u", mb);
    }

    /* Emulation prevention 0x03 inside slice header RBSP must be stripped. */
    {
        /* Payload 00 00 [03] 01 -> 23 leading zeros, followed by 23 suffix bits (all 0). */
        const uint8_t bytes[] = {
            0x41, 0x00, 0x00, 0x03, 0x01, 0x00, 0x00, 0x03, 0x00, 0x00
        };
        nal_unit_t nal = { bytes, sizeof(bytes), bytes };

        CHECK(nal_first_mb_in_slice(&nal, &mb), "expected EPB-stripped slice parse");
        CHECK(mb == ((1u << 23) - 1u), "expected mb=%u, got %u",
              (1u << 23) - 1u, mb);
    }

    /* Non-slice, short, NULL, and overlong Exp-Golomb (>31 zeros) must fail safely. */
    {
        const uint8_t sps_nal[] = { 0x67, 0x80 };
        const uint8_t short_slice[] = { 0x41 };
        const uint8_t bad_ue[] = { 0x41, 0x00, 0x00, 0x00, 0x00, 0x80 };
        nal_unit_t nal;

        nal.data = sps_nal;
        nal.len = sizeof(sps_nal);
        nal.start = sps_nal;
        CHECK(!nal_first_mb_in_slice(&nal, &mb), "non-slice NAL must return false");

        nal.data = short_slice;
        nal.len = sizeof(short_slice);
        nal.start = short_slice;
        CHECK(!nal_first_mb_in_slice(&nal, &mb), "1-byte slice NAL must return false");

        nal.data = bad_ue;
        nal.len = sizeof(bad_ue);
        nal.start = bad_ue;
        CHECK(!nal_first_mb_in_slice(&nal, &mb), "32 leading zeros must be rejected");
        CHECK(!nal_first_mb_in_slice(NULL, &mb), "NULL nal must return false");
    }
    return true;
}

static bool test_sps_parse(void)
{
    sps_info_t info;
    size_t len;

    CHECK(sps_parse(kSampleSps, sizeof(kSampleSps), &info), "sample SPS should parse");
    CHECK(info.profile_idc == 77, "expected profile 77, got %u", info.profile_idc);
    CHECK(info.level_idc == 31, "expected level 31, got %u", info.level_idc);
    CHECK(info.width == 1280 && info.height == 720,
          "expected 1280x720, got %ux%u", info.width, info.height);
    CHECK(info.fps == 30, "expected 30 fps, got %u", info.fps);
    CHECK(sps_profile_level_id(&info) == 0x4D401Fu,
          "expected 4D401F, got %06X", (unsigned)sps_profile_level_id(&info));

    /* Truncated prefixes must fail cleanly without partially writing output. */
    for (len = 0; len < 10; ++len) {
        CHECK(!sps_parse(kSampleSps, len, &info),
              "truncated SPS len=%zu must fail", len);
    }

    /* Non-SPS NAL type must fail. */
    CHECK(!sps_parse(kSamplePps, sizeof(kSamplePps), &info),
          "PPS passed to sps_parse must fail");

    /* High profile (100) with crop offsets (320x240 from 320x256 with crop_bottom=8). */
    {
        /*
         * profile_idc=100 (High), constraint=0, level=31, seq_id=0 (1),
         * chroma_format_idc=1 (010), bit_depth_luma_minus8=0 (1),
         * bit_depth_chroma_minus8=0 (1), qpprime=0, seq_scaling_matrix=0,
         * log2_max_frame_num_minus4=0 (1), poc_type=0 (1),
         * log2_max_poc_lsb_minus4=0 (1), max_num_ref_frames=1 (010),
         * gaps=0, pic_width_in_mbs_minus1=19 (000010100),
         * pic_height_in_map_units_minus1=15 (000010000),
         * frame_mbs_only=1, direct_8x8=1, frame_cropping=1,
         * crop_left=0 (1), crop_right=0 (1), crop_top=0 (1),
         * crop_bottom=8 (0001001), vui=0.
         *
         * Bits after level_idc:
         * 1 010 1 1 0 0 1 1 1 010 0 000010100 000010000 1 1 1 1 1 1 0001001 0
         * Grouped into bytes:
         * 10101100 (AC) 11101000 (E8) 00010100 (14) 00001000 (08)
         * 01111110 (7E) 00100100 (24)
         */
        static const uint8_t high_sps[] = {
            0x67, 100, 0x00, 31, 0xAC, 0xE8, 0x14, 0x08, 0x7E, 0x24
        };
        sps_info_t high;

        CHECK(sps_parse(high_sps, sizeof(high_sps), &high),
              "high-profile cropped SPS should parse");
        CHECK(high.profile_idc == 100, "expected high profile 100, got %u", high.profile_idc);
        CHECK(high.width == 320 && high.height == 240,
              "expected 320x240, got %ux%u", high.width, high.height);
    }

    CHECK(!sps_parse(NULL, 10, &info), "NULL data must fail");
    CHECK(!sps_parse(kSampleSps, sizeof(kSampleSps), NULL), "NULL out must fail");
    CHECK(sps_profile_level_id(NULL) == 0, "NULL profile_level_id must return 0");
    return true;
}

static bool test_transport_parse(void)
{
    transport_spec_t spec;

    CHECK(transport_parse("RTP/AVP;unicast;client_port=54320-54321", &spec),
          "standard UDP transport must parse");
    CHECK(spec.mode == TRANSPORT_UDP && spec.unicast && !spec.multicast,
          "unexpected UDP mode/flags");
    CHECK(spec.has_client_ports &&
          spec.client_rtp_port == 54320 && spec.client_rtcp_port == 54321,
          "unexpected client ports %u-%u",
          (unsigned)spec.client_rtp_port, (unsigned)spec.client_rtcp_port);

    CHECK(transport_parse("  rtp/avp/udp ; unicast ; client_port=50000 ", &spec),
          "case-insensitive single-port transport must parse");
    CHECK(spec.has_client_ports &&
          spec.client_rtp_port == 50000 && spec.client_rtcp_port == 50001,
          "single port must derive rtcp=port+1");

    CHECK(transport_parse("RTP/AVP;client_port=65535", &spec),
          "port 65535 must parse without overflow");
    CHECK(spec.has_client_ports &&
          spec.client_rtp_port == 65535 && spec.client_rtcp_port == 65535,
          "port 65535 clamp failed");

    CHECK(transport_parse("RTP/AVP/TCP;unicast;interleaved=0-1", &spec),
          "interleaved TCP profile must parse for explicit 461 rejection");
    CHECK(spec.mode == TRANSPORT_TCP_INTERLEAVED && spec.has_interleaved &&
          spec.rtp_channel == 0 && spec.rtcp_channel == 1,
          "unexpected TCP interleaved fields");

    /* Zero and malformed client ports must never populate has_client_ports. */
    {
        static const char *const bad_ports[] = {
            "RTP/AVP;unicast;client_port=0",
            "RTP/AVP;unicast;client_port=0-1",
            "RTP/AVP;unicast;client_port=5000-0",
            "RTP/AVP;unicast;client_port=65536-65537",
            "RTP/AVP;unicast;client_port=5000abc",
            "RTP/AVP;unicast;client_port=5000-5001xyz",
            "RTP/AVP;unicast;client_port="
        };
        size_t i;

        for (i = 0; i < sizeof(bad_ports) / sizeof(bad_ports[0]); ++i) {
            CHECK(transport_parse(bad_ports[i], &spec),
                  "known profile should parse for %s", bad_ports[i]);
            CHECK(!spec.has_client_ports,
                  "invalid client_port must be rejected: %s", bad_ports[i]);
        }
    }

    CHECK(!transport_parse("FOO/BAR;client_port=5000-5001", &spec),
          "unknown profile must return false");
    CHECK(spec.mode == TRANSPORT_UNSUPPORTED, "unknown profile mode mismatch");
    CHECK(!transport_parse(NULL, &spec), "NULL transport value must fail");
    CHECK(!transport_parse("RTP/AVP", NULL), "NULL out pointer must fail");
    return true;
}

typedef struct {
    uint8_t packets[16][RTP_HEADER_SIZE + RTP_PAYLOAD_MAX + FU_A_OVERHEAD];
    size_t lens[16];
    size_t count;
} capture_ctx_t;

static bool capture_emit(void *ctx, const uint8_t *packet, size_t len)
{
    capture_ctx_t *cap = (capture_ctx_t *)ctx;

    if (cap->count >= 16 || len > sizeof(cap->packets[0])) {
        return false;
    }
    memcpy(cap->packets[cap->count], packet, len);
    cap->lens[cap->count] = len;
    cap->count += 1;
    return true;
}

static bool test_rtp_and_fu_a(void)
{
    CHECK(!fu_a_marker_for(false, false), "marker(F,F) must be false");
    CHECK(!fu_a_marker_for(true, false), "marker(T,F) must be false");
    CHECK(!fu_a_marker_for(false, true), "marker(F,T) must be false");
    CHECK(fu_a_marker_for(true, true), "marker(T,T) must be true");

    CHECK(rtp_timestamp_step(30) == 3000, "step(30) mismatch");
    CHECK(rtp_timestamp_step(25) == 3600, "step(25) mismatch");
    CHECK(rtp_timestamp_step(60) == 1500, "step(60) mismatch");
    CHECK(rtp_timestamp_step(0) == 0, "step(0) mismatch");

    /* Exact wire header serialisation check. */
    {
        uint8_t hdr[RTP_HEADER_SIZE];
        rtp_header_fields_t fields = {
            .payload_type = RTP_PAYLOAD_TYPE_H264,
            .marker = true,
            .sequence = 0x1234u,
            .timestamp = 0x89ABCDEFu,
            .ssrc = 0xCAFEBABEu
        };
        static const uint8_t expected[RTP_HEADER_SIZE] = {
            0x80, 0xE0, 0x12, 0x34, 0x89, 0xAB, 0xCD, 0xEF, 0xCA, 0xFE, 0xBA, 0xBE
        };

        CHECK(rtp_header_write(hdr, &fields) == RTP_HEADER_SIZE, "header len mismatch");
        CHECK(memcmp(hdr, expected, RTP_HEADER_SIZE) == 0, "header bytes mismatch");
    }

    /* Single-NAL path and multi-fragment FU-A path with marker invariant. */
    {
        uint8_t small_nal_bytes[32];
        uint8_t big_nal_bytes[3200];
        uint8_t pkt_buf[RTP_HEADER_SIZE + RTP_PAYLOAD_MAX + FU_A_OVERHEAD];
        nal_unit_t small_nal = { small_nal_bytes, sizeof(small_nal_bytes), small_nal_bytes };
        nal_unit_t big_nal = { big_nal_bytes, sizeof(big_nal_bytes), big_nal_bytes };
        capture_ctx_t cap;
        uint16_t seq = 100;
        size_t i;
        uint8_t reassembled[3200];
        size_t reasm_len = 0;

        memset(small_nal_bytes, 0x42, sizeof(small_nal_bytes));
        small_nal_bytes[0] = 0x41;

        memset(&cap, 0, sizeof(cap));
        CHECK(fu_a_send_nal(&small_nal, false, &seq, 9000, 0x11223344u,
                            pkt_buf, sizeof(pkt_buf), capture_emit, &cap) == 1,
              "small NAL must emit 1 packet");
        CHECK(seq == 101, "seq must advance to 101");
        CHECK((cap.packets[0][1] & 0x80u) == 0, "non-last AU single NAL must not set marker");

        memset(&cap, 0, sizeof(cap));
        CHECK(fu_a_send_nal(&small_nal, true, &seq, 9000, 0x11223344u,
                            pkt_buf, sizeof(pkt_buf), capture_emit, &cap) == 1,
              "small last NAL must emit 1 packet");
        CHECK((cap.packets[0][1] & 0x80u) == 0x80u, "last AU single NAL must set marker");

        /* Big NAL: 3200 bytes -> 1 header byte folded + 3199 bytes -> 3 fragments. */
        big_nal_bytes[0] = 0x65; /* NRI=3, type=5 (IDR) */
        for (i = 1; i < sizeof(big_nal_bytes); ++i) {
            big_nal_bytes[i] = (uint8_t)(i & 0xFFu);
        }

        /* Case 1: last_of_au = false -> NO fragment may set marker. */
        memset(&cap, 0, sizeof(cap));
        CHECK(fu_a_send_nal(&big_nal, false, &seq, 12000, 0x11223344u,
                            pkt_buf, sizeof(pkt_buf), capture_emit, &cap) == 3,
              "3200-byte NAL must emit 3 FU-A fragments");
        for (i = 0; i < cap.count; ++i) {
            CHECK((cap.packets[i][1] & 0x80u) == 0,
                  "fragment %zu of non-last NAL must have marker=0", i);
        }

        /* Case 2: last_of_au = true -> ONLY final fragment sets marker; verify FU headers. */
        memset(&cap, 0, sizeof(cap));
        CHECK(fu_a_send_nal(&big_nal, true, &seq, 15000, 0x11223344u,
                            pkt_buf, sizeof(pkt_buf), capture_emit, &cap) == 3,
              "3200-byte final NAL must emit 3 FU-A fragments");
        reassembled[reasm_len++] =
            (uint8_t)((cap.packets[0][RTP_HEADER_SIZE] & 0xE0u) |
                      (cap.packets[0][RTP_HEADER_SIZE + 1] & 0x1Fu));
        for (i = 0; i < cap.count; ++i) {
            uint8_t indicator = cap.packets[i][RTP_HEADER_SIZE];
            uint8_t fu_hdr = cap.packets[i][RTP_HEADER_SIZE + 1];
            bool marker = (cap.packets[i][1] & 0x80u) != 0;
            bool expect_s = (i == 0);
            bool expect_e = (i == cap.count - 1);
            size_t frag_bytes = cap.lens[i] - (RTP_HEADER_SIZE + FU_A_OVERHEAD);

            CHECK(indicator == 0x7Cu, "FU indicator must preserve NRI=3 and type=28");
            CHECK(((fu_hdr & 0x80u) != 0) == expect_s, "FU S bit mismatch on frag %zu", i);
            CHECK(((fu_hdr & 0x40u) != 0) == expect_e, "FU E bit mismatch on frag %zu", i);
            CHECK((fu_hdr & 0x20u) == 0, "FU R bit must be 0");
            CHECK((fu_hdr & 0x1Fu) == 5u, "FU NAL type must be 5");
            CHECK(marker == expect_e, "marker mismatch on frag %zu", i);
            memcpy(reassembled + reasm_len,
                   cap.packets[i] + RTP_HEADER_SIZE + FU_A_OVERHEAD, frag_bytes);
            reasm_len += frag_bytes;
        }
        CHECK(reasm_len == sizeof(big_nal_bytes), "reassembled len mismatch");
        CHECK(memcmp(reassembled, big_nal_bytes, sizeof(big_nal_bytes)) == 0,
              "reassembled payload mismatch");
    }
    return true;
}

static bool test_methods_and_sdp(void)
{
    param_sets_t ps;
    method_context_t ctx;
    session_t session;
    rtsp_request_t req;
    size_t consumed = 0;
    char body[4096];
    char headers[1024];
    size_t body_len = 0;
    method_result_t res;

    param_sets_init(&ps);
    CHECK(!param_sets_offer(&ps, kSampleSps, sizeof(kSampleSps)),
          "SPS alone must not complete pair");
    CHECK(param_sets_offer(&ps, kSamplePps, sizeof(kSamplePps)),
          "SPS+PPS must complete pair");

    memset(&ctx, 0, sizeof(ctx));
    ctx.param_sets = &ps;
    ctx.server_name = "rtspd";
    ctx.sdp_session_id = 123456789ULL;
    ctx.sdp_session_version = 987654321ULL;
    session_reset(&session);

    {
        static const char describe_req[] =
            "DESCRIBE rtsp://127.0.0.1:8554/live RTSP/1.0\r\n"
            "CSeq: 1\r\n"
            "Accept: application/sdp\r\n\r\n";

        CHECK(rtsp_request_parse(describe_req, sizeof(describe_req) - 1, &req, &consumed) ==
              RTSP_PARSE_OK, "DESCRIBE parse failed");
        res = method_dispatch(&ctx, &req, &session,
                              body, sizeof(body), &body_len,
                              headers, sizeof(headers));
        CHECK(res.status == 200, "DESCRIBE expected 200, got %d", res.status);
        CHECK(body_len > 0 && strstr(body, "profile-level-id=4D401F") != NULL,
              "SDP missing profile-level-id=4D401F");
        CHECK(strstr(body, "sprop-parameter-sets=") != NULL,
              "SDP missing sprop-parameter-sets");
    }

    {
        static const char bad_accept[] =
            "DESCRIBE rtsp://127.0.0.1:8554/live RTSP/1.0\r\n"
            "CSeq: 2\r\n"
            "Accept: text/plain\r\n\r\n";

        CHECK(rtsp_request_parse(bad_accept, sizeof(bad_accept) - 1, &req, &consumed) ==
              RTSP_PARSE_OK, "bad Accept parse failed");
        res = method_dispatch(&ctx, &req, &session,
                              body, sizeof(body), &body_len,
                              headers, sizeof(headers));
        CHECK(res.status == 406, "bad Accept expected 406, got %d", res.status);
    }

    {
        static const char setup_zero[] =
            "SETUP rtsp://127.0.0.1:8554/live/trackID=0 RTSP/1.0\r\n"
            "CSeq: 3\r\n"
            "Transport: RTP/AVP;unicast;client_port=0-1\r\n\r\n";

        CHECK(rtsp_request_parse(setup_zero, sizeof(setup_zero) - 1, &req, &consumed) ==
              RTSP_PARSE_OK, "SETUP zero parse failed");
        res = method_dispatch(&ctx, &req, &session,
                              body, sizeof(body), &body_len,
                              headers, sizeof(headers));
        CHECK(res.status == 461, "client_port=0 expected 461, got %d", res.status);
    }

    {
        static const char setup_tcp[] =
            "SETUP rtsp://127.0.0.1:8554/live/trackID=0 RTSP/1.0\r\n"
            "CSeq: 4\r\n"
            "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n";

        CHECK(rtsp_request_parse(setup_tcp, sizeof(setup_tcp) - 1, &req, &consumed) ==
              RTSP_PARSE_OK, "SETUP TCP parse failed");
        res = method_dispatch(&ctx, &req, &session,
                              body, sizeof(body), &body_len,
                              headers, sizeof(headers));
        CHECK(res.status == 461, "RTP/AVP/TCP expected 461, got %d", res.status);
    }

    {
        static const char setup_ok[] =
            "SETUP rtsp://127.0.0.1:8554/live/trackID=0 RTSP/1.0\r\n"
            "CSeq: 5\r\n"
            "Transport: RTP/AVP;unicast;client_port=50100-50101\r\n\r\n";
        static const char bad_play[] =
            "PLAY rtsp://127.0.0.1:8554/live RTSP/1.0\r\n"
            "CSeq: 6\r\n"
            "Session: 0000000000000000\r\n\r\n";

        CHECK(rtsp_request_parse(setup_ok, sizeof(setup_ok) - 1, &req, &consumed) ==
              RTSP_PARSE_OK, "SETUP ok parse failed");
        res = method_dispatch(&ctx, &req, &session,
                              body, sizeof(body), &body_len,
                              headers, sizeof(headers));
        CHECK(res.status == 200 && session.active, "SETUP expected 200");

        CHECK(rtsp_request_parse(bad_play, sizeof(bad_play) - 1, &req, &consumed) ==
              RTSP_PARSE_OK, "PLAY bad session parse failed");
        res = method_dispatch(&ctx, &req, &session,
                              body, sizeof(body), &body_len,
                              headers, sizeof(headers));
        CHECK(res.status == 454, "stale Session expected 454, got %d", res.status);
    }
    return true;
}

static void *accept_runner(void *arg)
{
    rtsp_server_run((rtsp_server_t *)arg);
    return NULL;
}

static int connect_loopback_tcp(uint16_t port)
{
    struct sockaddr_in addr;
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    if (fd < 0) {
        return -1;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int bind_loopback_udp(uint16_t *out_port)
{
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    struct timeval tv;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);

    if (fd < 0) {
        return -1;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        getsockname(fd, (struct sockaddr *)&addr, &len) != 0) {
        close(fd);
        return -1;
    }
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    *out_port = ntohs(addr.sin_port);
    return fd;
}

static bool recv_http_head(int fd, char *buf, size_t buf_size)
{
    size_t used = 0;
    struct timeval tv;

    tv.tv_sec = 2;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    while (used + 1 < buf_size) {
        ssize_t n = recv(fd, buf + used, buf_size - 1 - used, 0);

        if (n <= 0) {
            return false;
        }
        used += (size_t)n;
        buf[used] = '\0';
        if (strstr(buf, "\r\n\r\n") != NULL) {
            return true;
        }
    }
    return false;
}

static media_source_t *open_fixture_source(const char *sample_path, char *tmp_path,
                                           size_t tmp_size, bool *used_real_sample)
{
    static const uint8_t sc[] = { 0x00, 0x00, 0x00, 0x01 };
    static const uint8_t idr[] = { 0x65, 0x88, 0x84, 0x21, 0xA0 };
    int fd;
    FILE *fp;
    media_source_t *src;

    tmp_path[0] = '\0';
    *used_real_sample = false;
    if (sample_path != NULL && sample_path[0] != '\0' && access(sample_path, R_OK) == 0) {
        *used_real_sample = true;
        return media_source_open_file(sample_path);
    }

    snprintf(tmp_path, tmp_size, "/tmp/rtsp_unit_XXXXXX");
    fd = mkstemp(tmp_path);
    if (fd < 0) {
        return NULL;
    }
    fp = fdopen(fd, "wb");
    if (fp == NULL) {
        close(fd);
        unlink(tmp_path);
        tmp_path[0] = '\0';
        return NULL;
    }
    fwrite(sc, 1, sizeof(sc), fp);
    fwrite(kSampleSps, 1, sizeof(kSampleSps), fp);
    fwrite(sc, 1, sizeof(sc), fp);
    fwrite(kSamplePps, 1, sizeof(kSamplePps), fp);
    fwrite(sc, 1, sizeof(sc), fp);
    fwrite(idr, 1, sizeof(idr), fp);
    fclose(fp);

    src = media_source_open_file(tmp_path);
    if (src == NULL) {
        unlink(tmp_path);
        tmp_path[0] = '\0';
    }
    return src;
}

static bool test_server_free_active_connections(const char *sample_path)
{
    char tmp_path[128];
    bool used_real_sample = false;
    media_source_t *src = open_fixture_source(sample_path, tmp_path, sizeof(tmp_path),
                                              &used_real_sample);
    int iter;

    CHECK(src != NULL, "failed to open fixture media source");

    /* Null safety checks. */
    rtsp_server_stop(NULL);
    rtsp_server_free(NULL);

    for (iter = 0; iter < 3; ++iter) {
        rtsp_server_config_t cfg;
        rtsp_server_t *srv;
        pthread_t accept_tid;
        uint16_t port;
        int idle_fd;
        int play_fd;
        int udp_fd;
        uint16_t udp_port = 0;
        char req[512];
        char resp[2048];
        uint8_t rtp_buf[2048];
        ssize_t rtp_n;
        int64_t t0;
        int64_t elapsed;

        memset(&cfg, 0, sizeof(cfg));
        cfg.port = 0;
        cfg.backlog = 8;
        cfg.realm = "rtspd";
        cfg.source = src;

        srv = rtsp_server_new(&cfg);
        CHECK(srv != NULL, "rtsp_server_new failed");
        CHECK(rtsp_server_listen(srv), "rtsp_server_listen failed");
        port = rtsp_server_port(srv);
        CHECK(port > 0, "ephemeral server port must be > 0");
        CHECK(pthread_create(&accept_tid, NULL, accept_runner, srv) == 0,
              "pthread_create accept thread failed");

        /* Client 1: connected and idle (never sends TEARDOWN). */
        idle_fd = connect_loopback_tcp(port);
        CHECK(idle_fd >= 0, "idle client connect failed");
        snprintf(req, sizeof(req),
                 "OPTIONS rtsp://127.0.0.1:%u/live RTSP/1.0\r\nCSeq: 1\r\n\r\n",
                 (unsigned)port);
        CHECK(send(idle_fd, req, strlen(req), 0) == (ssize_t)strlen(req),
              "idle client OPTIONS send failed");
        CHECK(recv_http_head(idle_fd, resp, sizeof(resp)),
              "idle client OPTIONS recv failed");
        CHECK(strstr(resp, "200 OK") != NULL, "idle client expected 200 OK");

        /* Client 2: actively streaming over RTP (also never sends TEARDOWN). */
        udp_fd = bind_loopback_udp(&udp_port);
        CHECK(udp_fd >= 0, "bind_loopback_udp failed");
        play_fd = connect_loopback_tcp(port);
        CHECK(play_fd >= 0, "play client connect failed");

        snprintf(req, sizeof(req),
                 "SETUP rtsp://127.0.0.1:%u/live/trackID=0 RTSP/1.0\r\n"
                 "CSeq: 1\r\n"
                 "Transport: RTP/AVP;unicast;client_port=%u-%u\r\n\r\n",
                 (unsigned)port, (unsigned)udp_port, (unsigned)(udp_port + 1u));
        CHECK(send(play_fd, req, strlen(req), 0) == (ssize_t)strlen(req),
              "SETUP send failed");
        CHECK(recv_http_head(play_fd, resp, sizeof(resp)), "SETUP recv failed");
        CHECK(strstr(resp, "200 OK") != NULL, "SETUP expected 200 OK");

        snprintf(req, sizeof(req),
                 "PLAY rtsp://127.0.0.1:%u/live RTSP/1.0\r\nCSeq: 2\r\n\r\n",
                 (unsigned)port);
        CHECK(send(play_fd, req, strlen(req), 0) == (ssize_t)strlen(req),
              "PLAY send failed");
        CHECK(recv_http_head(play_fd, resp, sizeof(resp)), "PLAY recv failed");
        CHECK(strstr(resp, "200 OK") != NULL, "PLAY expected 200 OK");

        rtp_n = recv(udp_fd, rtp_buf, sizeof(rtp_buf), 0);
        CHECK(rtp_n >= RTP_HEADER_SIZE, "expected live RTP packet before server stop");

        /*
         * Stop and free the server while both clients remain connected and one
         * pump is actively transmitting. A stalled shutdown hits the 3s timeout
         * and leaks the server struct instead of draining cleanly.
         */
        t0 = monotonic_ms();
        rtsp_server_stop(srv);
        pthread_join(accept_tid, NULL);
        rtsp_server_free(srv);
        elapsed = monotonic_ms() - t0;

        close(idle_fd);
        close(play_fd);
        close(udp_fd);

        CHECK(elapsed < 2000,
              "server free took %lld ms (expected < 2000 ms)", (long long)elapsed);
    }

    /*
     * Stress test with 8 simultaneous streaming connections torn down together
     * so rtsp_server_free() must actually wait for active connection threads
     * while their pumps are releasing.
     */
    {
        enum { kBurstConns = 8 };
        rtsp_server_config_t cfg;
        rtsp_server_t *srv;
        pthread_t accept_tid;
        uint16_t port;
        int tcp_fds[kBurstConns];
        int udp_fds[kBurstConns];
        int i;
        int64_t t0;
        int64_t elapsed;

        memset(&cfg, 0, sizeof(cfg));
        cfg.port = 0;
        cfg.backlog = 16;
        cfg.realm = "rtspd";
        cfg.source = src;

        srv = rtsp_server_new(&cfg);
        CHECK(srv != NULL, "burst server_new failed");
        CHECK(rtsp_server_listen(srv), "burst server_listen failed");
        port = rtsp_server_port(srv);
        CHECK(pthread_create(&accept_tid, NULL, accept_runner, srv) == 0,
              "burst pthread_create failed");

        for (i = 0; i < kBurstConns; ++i) {
            uint16_t uport = 0;
            char req[512];
            char resp[2048];
            uint8_t rtp_buf[2048];

            udp_fds[i] = bind_loopback_udp(&uport);
            CHECK(udp_fds[i] >= 0, "burst bind udp %d failed", i);
            tcp_fds[i] = connect_loopback_tcp(port);
            CHECK(tcp_fds[i] >= 0, "burst connect %d failed", i);

            snprintf(req, sizeof(req),
                     "SETUP rtsp://127.0.0.1:%u/live/trackID=0 RTSP/1.0\r\n"
                     "CSeq: 1\r\n"
                     "Transport: RTP/AVP;unicast;client_port=%u-%u\r\n\r\n",
                     (unsigned)port, (unsigned)uport, (unsigned)(uport + 1u));
            CHECK(send(tcp_fds[i], req, strlen(req), 0) == (ssize_t)strlen(req),
                  "burst SETUP send failed");
            CHECK(recv_http_head(tcp_fds[i], resp, sizeof(resp)),
                  "burst SETUP recv failed");

            snprintf(req, sizeof(req),
                     "PLAY rtsp://127.0.0.1:%u/live RTSP/1.0\r\nCSeq: 2\r\n\r\n",
                     (unsigned)port);
            CHECK(send(tcp_fds[i], req, strlen(req), 0) == (ssize_t)strlen(req),
                  "burst PLAY send failed");
            CHECK(recv_http_head(tcp_fds[i], resp, sizeof(resp)),
                  "burst PLAY recv failed");
            CHECK(recv(udp_fds[i], rtp_buf, sizeof(rtp_buf), 0) >= RTP_HEADER_SIZE,
                  "burst expected RTP on client %d", i);
        }

        t0 = monotonic_ms();
        rtsp_server_stop(srv);
        pthread_join(accept_tid, NULL);
        rtsp_server_free(srv);
        elapsed = monotonic_ms() - t0;

        /* Allow any stray unjoined thread to surface under ASAN before fd close. */
        usleep(250000);

        for (i = 0; i < kBurstConns; ++i) {
            close(tcp_fds[i]);
            close(udp_fds[i]);
        }
        CHECK(elapsed < 2000,
              "burst server free took %lld ms (expected < 2000 ms)", (long long)elapsed);
    }

    /*
     * Tight pump pause/start race without sleep: verifies rtp_pump_pause()
     * joins the prior thread before rtp_pump_start() re-arms running=true.
     */
    {
        uint16_t uport = 0;
        int udp_fd = bind_loopback_udp(&uport);
        media_source_t *clone = src->clone(src);
        rtp_pump_config_t pcfg;
        rtp_pump_t *pump;
        uint8_t rtp_buf[2048];
        int cycle;

        CHECK(udp_fd >= 0 && clone != NULL, "pump race setup failed");
        memset(&pcfg, 0, sizeof(pcfg));
        pcfg.source = clone;
        pcfg.peer_ip = "127.0.0.1";
        pcfg.peer_rtp_port = uport;
        pcfg.ssrc = 0x55667788u;
        pcfg.start_sequence = 1000;
        pcfg.start_timestamp = 0;
        pcfg.fps = 30;

        pump = rtp_pump_new(&pcfg);
        CHECK(pump != NULL, "rtp_pump_new failed");
        for (cycle = 0; cycle < 20; ++cycle) {
            CHECK(rtp_pump_start(pump), "rtp_pump_start cycle %d failed", cycle);
            CHECK(recv(udp_fd, rtp_buf, sizeof(rtp_buf), 0) >= RTP_HEADER_SIZE,
                  "expected RTP packet in pump cycle %d", cycle);
            rtp_pump_pause(pump);
        }
        rtp_pump_free(pump);
        clone->close(clone);
        close(udp_fd);
    }

    if (used_real_sample) {
        media_source_t *clone = src->clone(src);
        media_access_unit_t au;
        unsigned aus = 0;

        CHECK(clone != NULL, "source clone failed");
        while (clone->next_access_unit(clone, &au)) {
            aus += 1;
        }
        CHECK(aus == 300, "expected 300 access units in sample, got %u", aus);
        clone->close(clone);
    }

    src->close(src);
    if (tmp_path[0] != '\0') {
        unlink(tmp_path);
    }
    return true;
}

int main(int argc, char **argv)
{
    const char *sample_path = (argc >= 2) ? argv[1] : NULL;
    bool ok = true;

    /* Keep stdout concise in CTest logs while still exercising the logger. */
    log_set_level(LOG_WARN);

    ok &= test_annexb_iter();
    ok &= test_annexb_first_mb();
    ok &= test_sps_parse();
    ok &= test_transport_parse();
    ok &= test_rtp_and_fu_a();
    ok &= test_methods_and_sdp();
    ok &= test_server_free_active_connections(sample_path);

    if (!ok || g_failures > 0) {
        fprintf(stderr, "UNIT TEST FAILED: %d failure(s) out of %d checks\n",
                g_failures, g_checks);
        return 1;
    }

    printf("OK: all %d unit and lifecycle checks passed\n", g_checks);
    return 0;
}
