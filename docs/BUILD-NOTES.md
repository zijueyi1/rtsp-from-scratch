# Build notes

Everything here runs on the host. There is no cross toolchain, no vendor SDK,
and nothing that needs a device attached.

## 1. Toolchain actually used

| Tool | Version observed | Notes |
|---|---|---|
| CMake | 4.4.5 | presets require ≥ 3.20, so any CMake from 2021 on works |
| Ninja | 1.13.2 | the presets pin the Ninja generator |
| C compiler | Apple clang 21.0.0 (clang-2100.4.1.1), target arm64-apple-darwin27.0.0 | builds cleanly under both Debug and Release presets |
| ffmpeg / ffprobe / ffplay | homebrew build | needed for sample generation and playback checks |

Typical embedded RTSP stacks target a proprietary SoC cross-toolchain
distributed behind a vendor account and a licence agreement. That toolchain is
not present on this machine and this tree does not want it: nothing here links
against a vendor media API, so the build is plain host C11.

## 2. Build

```sh
cmake --preset debug      # -O0 -g3, asserts on
cmake --build --preset debug

cmake --preset release    # -O2 -DNDEBUG
cmake --build --preset release

cmake --preset asan       # -O1 -g, AddressSanitizer + UBSan on all targets
cmake --build --preset asan
```

Presets write into `build/<preset>/`, which `.gitignore` excludes. All presets
turn on `CMAKE_EXPORT_COMPILE_COMMANDS` so an editor or `clang-tidy` can find the
exact flags. Both `debug` and `release` also build `test_unit_asan` with
`-fsanitize=address,undefined` alongside the normal targets.

Warning flags are applied through a single `INTERFACE` library named
`rtsp_warnings`: `-Wall -Wextra -Wpedantic -Wshadow -Wpointer-arith -Wcast-qual
-Wstrict-prototypes -Wmissing-prototypes -Wold-style-definition`. They are not
`-Werror` on purpose — a warning that only fails the build on the maintainer's
machine is worse than a visible warning — but the build is expected to stay at
zero warnings.

## 3. Running

```sh
./build/debug/rtspd --port 8554 --source samples/clip_720p.h264
```

Port 554 needs root on macOS, so demos use 8554. The server prints one line per
state change and one per request, in the format

```
[<epoch-ms>] <level> <module> <key>=<value> ...
```

`level` is one of `E`, `W`, `I`, `D`; `module` is one of `rtsp`, `rtp`, `media`,
`net`, `main`. Anything else is a bug in the logger.

## 3.1 A warning that cost an afternoon: the static library goes stale

Adding a source file to a CMake target does **not** reliably update an existing
static library on an incremental build. An earlier observed symptom on this tree,
when `CMakeLists.txt` listed 16 `rtspcore` sources (later split to 18):

- `SETUP` answered `461 Unsupported Transport` for every client, while
- the transport parser tested correctly in isolation, and
- `nm build/release/librtspcore.a | grep -c pump` returned `0`, and
- `ar t build/release/librtspcore.a` listed only 13 `.o` members instead of 16:
  `src/rtp/fu_a.c`, `src/rtp/packet.c` and `src/rtp/pump.c` were missing.

The source was correct; the archive predated it. `rm -rf build && cmake --preset
release` rebuilt all members cleanly and the symptom vanished.

The lesson is narrow and worth remembering: **after adding a source file to a
target, clean the build tree before trusting any result.** The failure mode is
particularly bad because the code under suspicion is usually the code that was just
written, so the natural conclusion - "my new parser is broken" - is wrong, and the
misleading conclusion - "there is a protocol bug" - can reach a review before the
build is questioned.

A cheap check before debugging anything that "used to work":

```sh
ar t build/release/librtspcore.a | grep -c '\.o$'   # must match the 18 sources in CMakeLists.txt
nm build/release/librtspcore.a | grep -c pump
```

## 4. Verifying playback by hand

With the server running:

```sh
ffprobe -v trace -rtsp_transport udp rtsp://127.0.0.1:8554/live 2>&1 | head -40
ffplay -rtsp_transport udp rtsp://127.0.0.1:8554/live
```

`ffprobe` alone proves the control plane: it sends OPTIONS, DESCRIBE, SETUP and
PLAY and reports the stream parameters it found in the SDP. If the SDP claims a
resolution the actual stream does not have, ffprobe prints the SDP value and
ffplay shows a garbled picture — which is why the parameter sets are computed
from the stream rather than hard coded.

## 4.1 A stream to describe in two seconds

The sample generator produces ten second clips, which is wasteful when all that is
wanted is a stream with parameter sets in it. A two second baseline clip is one
command:

```sh
ffmpeg -f lavfi -i testsrc=size=320x240:rate=30 -t 2 -pix_fmt yuv420p \
       -c:v libx264 -profile:v baseline -level 3.1 \
       -bsf:v h264_mp4toannexb -f h264 /tmp/t.h264
```

`-pix_fmt yuv420p` is not optional on a current ffmpeg. `testsrc` defaults to a
4:4:4 pixel format, and libx264 refuses a baseline profile with 4:4:4 chroma:
`baseline profile doesn't support 4:4:4`. The failure names the profile rather than
the pixel format, which sends you looking in the wrong place.

`build/release/probe_sps` on such a file should report profile 66, level 31,
320x240 and 30 fps. If the size is right but the profile is not, the SPS was read
from the wrong offset; if the size is 0, the parameter set capture failed and the
description will be refused with 500 rather than served wrong.

## 5. Sample streams

`samples/` holds H.264 elementary streams generated locally:

```sh
tools/gen_samples.sh
```

The script drives `ffmpeg`'s `testsrc2` and `hstack` filters to produce a
synthetic clip, then encodes with `libx264` at fixed GOP settings so the stream
has a predictable IDR cadence. Nothing in `samples/` comes from external binary
footage; the files are reproducible from the script alone.

## 6. Milestones

Each subsystem compiles cleanly and is verified from the bottom up:

| Milestone | What it covers | What it proved |
|---|---|---|
| Build skeleton & wire guards | `CMakeLists.txt`, `src/main.c`, `src/rtp/packet.c` | `debug` and `release` presets compile with 0 warnings; `rtspd` prints its version and parses CLI flags |
| RTSP transport & sessions | `src/rtsp/` | `OPTIONS`, `DESCRIBE`, `SETUP`, `PLAY`, `PAUSE`, `TEARDOWN` obey RFC 2326, validate `Session`, reject `client_port=0` (`461`), and survive `PAUSE`/`PLAY` races and shutdown |
| Parameter sets & SDP | `src/media/sps.c`, `param_sets.c`, `src/rtsp/sdp.c` | `probe_sps` and `DESCRIBE` report matching `profile-level-id` (`4D401F`) and `sprop-parameter-sets` (`346`-byte SDP for `clip_720p.h264`) |
| FU-A & monotonic pump | `src/rtp/`, `src/media/source_file.c` | `probe_aus`, `dump_rtp.py`, `rtsp_client.py`, `test_resume.py`, and `ffplay` deliver lossless frames paced at stream fps, with independent cursors per client |

## 6.1 Automated behavioral suite (CTest and ASAN)

Run the full suite without launching `rtspd` manually:

```sh
ctest --test-dir build/release --output-on-failure
ctest --test-dir build/debug --output-on-failure
ctest --test-dir build/asan --output-on-failure
```

Each Python end-to-end test in `tests/test_rtsp.py` picks a free loopback TCP
port, starts `rtspd` against `samples/clip_720p.h264`, and terminates the child
process inside a `finally` block:

| CTest case | Target / driver | What it enforces |
|---|---|---|
| `unit_tests` | `tests/test_unit.c` | Annex-B / `first_mb_in_slice`, SPS parsing, transport edge cases, FU-A marker invariant, method dispatch, pump pause/start race, and `rtsp_server_free()` under active connections |
| `unit_tests_asan` | `tests/test_unit.c` (`-fsanitize=address,undefined`) | Runs the full C unit and active-shutdown suite under AddressSanitizer + UBSan inside `debug` and `release` builds |
| `rtsp_smoke` | `tests/test_rtsp.py --case smoke` | Full 6-method lifecycle, SDP values, `406`/`454`/`461` (`client_port=0` and `RTP/AVP/TCP`), and re-`SETUP` port switch |
| `rtsp_resume` | `tools/test_resume.py` | `PAUSE` -> `PLAY` live `seq` and `rtptime` continuity in `RTP-Info` and wire packets |
| `rtsp_marker` | `tests/test_rtsp.py --case marker` | Groups packets by RTP timestamp and asserts every access unit has exactly one `marker=1` on its final packet |
| `rtsp_pause_play_race` | `tests/test_rtsp.py --case pause_play_race` | 10 pipelined `PAUSE` + immediate `PLAY` cycles without sleep, asserting `RTP-Info` arrives within 3 s |
| `rtsp_dual_clients` | `tests/test_rtsp.py --case dual_clients` | Two concurrent clients over a barrier for 3 s, asserting `<5%` frame-count delta, distinct SSRCs, and identical per-AU sequences |
| `rtsp_long_playback` | `tests/test_rtsp.py --case long_playback` | Passive 63 s RTP stream with zero RTSP keepalives, asserting delivery continues past 60 s and `TEARDOWN` returns `200 OK` (`TIMEOUT 120`) |

## 6.2 Verifying that fragmentation is lossless

The claim "the packetizer is correct" is only worth making if it is checked
outside the decoder. `tools/dump_rtp.py` binds a UDP port, decodes each RTP
header, reassembles FU-A runs back into Annex-B, and writes the result:

```sh
python3 tools/dump_rtp.py --port 40100 --count 700 --out /tmp/reassembled.h264 &
./build/debug/rtspd --port 8554 --source samples/clip_720p.h264 &
# point a SETUP at port 40100, then PLAY
```

The result is compared with the source by NAL unit rather than by byte offset,
because the reassembler always emits four byte start codes while an encoder may
use three wherever it likes. Comparing raw bytes reports a difference at the
first three byte code and says nothing about whether the payload survived.

## 7. Scope boundaries

- No RTCP: a client cannot request a keyframe, so recovery after loss waits for
  the next IDR.
- No interleaved RTP over TCP: `Transport: RTP/AVP/TCP` is parsed and rejected
  with 461 rather than silently ignored.
- No authentication and no seeking; both are listed in `docs/PROTOCOL.md` §7
  with the reason they are out of scope.
