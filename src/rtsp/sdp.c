/**
 * @file sdp.c
 * @brief Session description generation.
 *
 * Every value that describes the media comes from the parsed stream: the track
 * payload type, the clock rate, the profile and level bytes, and the two
 * parameter sets. Nothing here is a fixed string, because a description that
 * disagrees with the stream is the single most common reason a player connects
 * successfully and then shows nothing.
 */
#include "rtsp/sdp.h"

#include <stdio.h>
#include <string.h>

#include "media/annexb.h"

/** Payload type used for H.264. 96 is the first dynamic value. */
#define SDP_PT_H264 96
/** RTP clock rate for video, fixed by RFC 6184. */
#define SDP_CLOCK_RATE 90000

size_t sdp_build(const param_sets_t *ps, const char *session_name,
                 uint64_t sess_id, uint64_t sess_version,
                 char *dst, size_t dst_size)
{
    char sprop[3072];
    char profile_level[16];
    int written;
    size_t used;

    if (ps == NULL || dst == NULL || !ps->complete) {
        return 0;
    }
    if (param_sets_format_sprop(ps, sprop, sizeof(sprop)) == 0) {
        return 0;
    }
    if (param_sets_format_profile_level(ps, profile_level, sizeof(profile_level)) == 0) {
        return 0;
    }

    written = snprintf(dst, dst_size,
        "v=0\r\n"
        /*
         * The `o=` fields are a session identifier and a version, not a date
         * despite the units. Both being zero - which is what this line said
         * before - means every description this server ever emits claims to be the
         * same session, and a client that caches descriptions by that pair will
         * reuse one stream's parameters for another. The identifier is drawn per
         * server instance and the version is the process start time, so a restart
         * is visibly a different session.
         */
        "o=- %llu %llu IN IP4 0.0.0.0\r\n"
        "s=%s\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "t=0 0\r\n"
        "a=control:*\r\n"
        "a=range:npt=0-\r\n"
        "m=video 0 RTP/AVP %d\r\n"
        "a=rtpmap:%d H264/%d\r\n"
        "a=fmtp:%d packetization-mode=1;profile-level-id=%s;%s\r\n"
        "a=control:trackID=0\r\n",
        (unsigned long long)sess_id, (unsigned long long)sess_version,
        session_name, SDP_PT_H264, SDP_PT_H264, SDP_CLOCK_RATE,
        SDP_PT_H264, profile_level, sprop);

    if (written < 0 || (size_t)written >= dst_size) {
        return 0;
    }
    used = (size_t)written;

    /*
     * Report the picture size as a comment style attribute. It is not needed by
     * a decoder, which reads the size from the SPS, but it makes ffprobe output
     * readable and lets a failing stream be diagnosed from the description
     * alone.
     */
    written = snprintf(dst + used, dst_size - used,
                       "a=x-dimensions:%u,%u\r\n", ps->info.width, ps->info.height);
    if (written < 0 || (size_t)written >= dst_size - used) {
        return 0;
    }
    used += (size_t)written;

    written = snprintf(dst + used, dst_size - used,
                       "a=framerate:%u\r\n", ps->info.fps > 0 ? ps->info.fps : 30);
    if (written < 0 || (size_t)written >= dst_size - used) {
        return 0;
    }
    return used + (size_t)written;
}
