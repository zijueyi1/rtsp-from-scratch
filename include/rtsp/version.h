#ifndef RTSP_VERSION_H
#define RTSP_VERSION_H

/** Human readable project version, bumped by the build system. */
#define RTSPD_VERSION_STRING "0.1.0"

/**
 * Which slice of the protocol stack this binary currently implements.
 * Kept as a compile-time string so a running server can announce how far the
 * implementation has got without a separate --version flag parser.
 */
#define RTSPD_PROTOCOL_STAGE "rtp"

/** Default RTSP control port. 554 is the IANA registered port for RTSP. */
#define RTSPD_DEFAULT_PORT 554

/** Alternate high port used by the demos, since 554 needs privileges on macOS. */
#define RTSPD_DEMO_PORT 8554

#endif /* RTSP_VERSION_H */
