# rtsp-from-scratch

[![CI](https://github.com/zijueyi1/rtsp-from-scratch/actions/workflows/ci.yml/badge.svg)](https://github.com/zijueyi1/rtsp-from-scratch/actions/workflows/ci.yml)

A hand written RTSP control server and RTP packetizer for H.264, running in
plain user space on the host machine. No vendor SDK, no capture hardware, no
encoder: the media source is a file on disk.

```
  client (ffplay / ffmpeg / VLC)
        |  RTSP over TCP :8554      control: describe, set up, play
        v
  +-----------------+        +------------------+        +----------------+
  |  rtsp listener  |  --->  |  session table   |  --->  |  RTP pump      |
  |  per-conn thread|        |  per-client state|        |  FU-A slicing  |
  +-----------------+        +------------------+        +----------------+
                                                                 |
                                            H.264 over RTP/UDP   v
                                                        client media port
```

## Why this exists

The stack this replaces is a 3050 line single file that needs a proprietary
media API and a vendor toolchain, so it cannot be built or run on a desktop at
all. This tree keeps the part that actually matters — the protocol — and drops
everything that needs the silicon.

What this is: a from-scratch protocol implementation, not a port. The RTSP state
machine, the SDP and the packetizer were written against the wire format
(`docs/PROTOCOL.md`), not adapted from another tree. Each connection clones an
independent read cursor over a refcounted file buffer, polls its control socket
so active streams are not cut off by idle timeouts, scans access units in two
passes without a fixed per-frame NAL limit, and reads live pump counters under a
mutex when resuming after `PAUSE`.

The result is a server you can start on a laptop and watch in `ffplay`:

```sh
cmake --preset release && cmake --build --preset release
./build/release/rtspd --port 8554 --source samples/clip_720p.h264
ffplay -rtsp_transport udp rtsp://127.0.0.1:8554/live
```

Port **8554**, not 554. 554 is the IANA assigned RTSP port and needs root on
macOS, as it does on any Unix that keeps the privileged range below 1024. Running
the server as root to satisfy a default is worse than passing one flag, so 8554 is
the default here and 554 is what `--port 554` is for. Every command in this README
uses the flag form; there is no positional port argument.

Frame rate comes from the SPS timing block. `--fps <n>` overrides it, which is the
quickest way to see what the wrong value does to a client's timeline.

A decoded frame from `ffplay`, captured over the loopback interface:

![A frame decoded from the stream](docs/img/playback-720p.png)

The picture is clean because the parameter sets in the SDP match the ones in the
stream, and because every fragment survived reassembly. Grey blocks or a stretched
image at this point would mean the description and the media disagree.

## Design constraints

| Constraint | Value | Why |
|---|---|---|
| Source size per file | ≤ 400 lines | a single-file protocol stack is the failure mode being corrected (19 files in `src/`, 3 823 lines total, largest 372 lines) |
| Language | C11, host only | no cross toolchain is used anywhere in this tree; `_Static_assert` checks wire constants at compile time |
| Dependencies | libc + pthreads | the protocol is the deliverable, not a framework integration |
| Warnings | `-Wall -Wextra -Wpedantic` and friends, no suppression | zero warnings across both `debug` and `release` presets |
| Binary size | ≤ 2 MB | sanity bound (`build/release/rtspd` is 89 928 B; `librtspcore.a` is 64 400 B) |

## Layout

```
include/          public headers, one directory per subsystem
src/              implementation (19 files across rtsp, rtp, media, util)
  rtsp/           control plane: listener, parser, methods, sessions
  rtp/            data plane: FU-A fragmentation and the send pump
  media/          media source abstraction and Annex-B handling
docs/             protocol notes, build notes, and design Q&A
samples/          H.264 elementary streams generated locally with ffmpeg
tests/            C unit/ASAN lifecycle tests and end-to-end RTSP/RTP behavioral suite (CTest)
tools/            generator, probes, and verification scripts
```

## Status and measured checks

Playing end to end, with `debug`, `release`, and `asan` presets compiling with
zero warnings. The server answers all six RTSP methods, describes the stream
from the parsed parameter sets (346-byte SDP for `samples/clip_720p.h264`),
fragments H.264 into FU-A packets at 1400 bytes, rejects invalid `client_port=0`
and `RTP/AVP/TCP` transports with `461`, rebuilds the pump on a repeated
`SETUP`, paces frames against `CLOCK_MONOTONIC`, keeps active sessions alive
past the 60 s idle timeout, and tears down active connections cleanly in
`rtsp_server_free()`.

`docs/BUILD-NOTES.md` records how to build and run the automated test suite;
`docs/PROTOCOL.md` explains the protocol decisions; `docs/design-qa.md` documents
the design trade-offs.

```sh
cmake --preset release && cmake --build --preset release
ctest --test-dir build/release --output-on-failure
```

The CTest suite runs 8 cases in `debug` and `release` (including a standalone
AddressSanitizer + UBSan build of the C unit and lifecycle binary) and 7 cases
under the full-tree `asan` preset:

- `unit_tests` / `unit_tests_asan`: Annex-B scanning and `first_mb_in_slice`,
  bit-level SPS parsing, transport edge cases (`client_port=0` rejection), FU-A
  fragmentation and marker bit rules, SDP/method dispatch, tight pump
  `PAUSE`/`PLAY` cycling, and `rtsp_server_free()` under active idle and
  streaming connections;
- `rtsp_smoke`: `OPTIONS`/`DESCRIBE`/`SETUP`/`PLAY`/`TEARDOWN` lifecycle, `406`,
  `454`, `461` (`client_port=0`, `RTP/AVP/TCP`), and re-`SETUP` UDP port switching;
- `rtsp_resume`: `tools/test_resume.py` verifying live `seq` and `rtptime`
  continuity across `PAUSE` and `PLAY`;
- `rtsp_marker`: groups RTP packets by timestamp and asserts every access unit
  carries exactly one `marker=1` on its final packet;
- `rtsp_pause_play_race`: 10 pipelined `PAUSE` + immediate `PLAY` cycles without
  sleep, asserting new `RTP-Info` within 3 s;
- `rtsp_dual_clients`: two concurrent RTSP clients verifying independent cloned
  cursors (<5 % frame-count delta and identical per-AU byte/packet sequences);
- `rtsp_long_playback`: 63 s passive RTP reception with no RTSP keepalives,
  verifying continuous delivery past 60 s and a `200 OK` `TEARDOWN` (`TIMEOUT 120`).

Additional diagnostic commands and manual playback:

```sh
tools/gen_samples.sh                       # writes samples/*.h264
./build/release/rtspd --port 8554 --source samples/clip_720p.h264
ffplay -rtsp_transport udp rtsp://127.0.0.1:8554/live
build/release/probe_sps samples/clip_720p.h264   # 3321 NALs (3300 slices, 110 IDRs), 1280x720 @ 30 fps, 4D401F
build/release/probe_aus samples/clip_720p.h264   # 300 access units, 2 020 265 B (avg 6 734 B)
python3 tools/rtsp_client.py --seconds 3        # all six methods plus RTP counts (1065 packets, 90 markers, 270000 ticks)
python3 tools/test_resume.py                    # PAUSE then PLAY keeps live seq and rtptime (+183000 ticks)
```

## Licence

MIT, see `LICENSE`.
