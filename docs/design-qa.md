# Design Q&A

Questions a reader of a protocol stack asks first, answered against
`docs/PROTOCOL.md`. Each answer names what the choice bought and what it cost;
where the cost is a known limitation rather than a trade, it says so. Every
number below was either measured on `samples/clip_720p.h264` or read directly out
of the source files being described.

---

## Q1. Why is the server an instance instead of a global table, and why do handlers not touch the socket?

**Question.** Simple C RTSP servers often start with a static array of clients.
Structuring this server around `rtsp_server_t` plus socket-free handlers is more
code. What does it buy?

**Decision.** Two separations, made together because they are the same decision
seen from two ends: no mutable file-scope state in the server, and no `send()` in a
method handler.

**Why.**

1. **A global array turns the slot index into the session identifier.** When a
   server keeps `static client_t g_clients[MAX]` and hands out `1 + slot` as the
   session id, a client that reconnects lands in someone else's session as soon as
   that slot is reused. `src/rtsp/server.c:5-11` keeps all server state inside
   `rtsp_server_t`, and `src/rtsp/session.c:21-42` draws eight bytes from
   `/dev/urandom` (`src/rtsp/random_id.c:19-38`) instead.
2. **Passing the context explicitly is what makes two servers possible.** The
   context is built once and never mutated (`src/rtsp/server.c:73-89`), and
   handlers receive `const method_context_t *` rather than reaching a global
   (`include/rtsp/methods.h:36-41`). With a global, "describe this stream" is not a
   function of anything the caller passed, which is also why the SDP could not be
   tested without a running server.
3. **Response framing in one place is the only way six methods stay consistent.**
   `dispatch()` in `src/rtsp/connection.c:99-250` adds status line, `CSeq`,
   `Server`, `Date` and `Content-Length`; the handlers only fill a status, a header
   block and an optional body. `Content-Length` on DESCRIBE is the case that
   matters: a response without it is legal and clients truncate the SDP
   (`docs/PROTOCOL.md:38-42`), so exactly one function has to be responsible for it.

**What it cost.**

- **The handler interface cannot stream.** A fixed `char body[8192]` in `dispatch()`
  (`src/rtsp/connection.c:101`) bounds every response body. The SDP for the sample
  is 346 bytes, so nothing is lost today; a future `sdp_build` failure is reported
  as 500 with no partial output (`src/rtsp/sdp.c:67-69`), which is the right
  failure but is invisible from the client's side.
- **No handler can see the peer.** Anything that needs the remote address — a
  Digest nonce keyed by client, per-peer rate limiting — has to be plumbed into
  `method_context_t` first. Today only `connection.c` logs `peer=`.
- **The concurrency model is one thread per connection**, capped at 16
  (`src/rtsp/server_internal.h:25`). `src/rtsp/server.c:14-19` names the trade: a
  silent client holds a thread, bounded by the cap and a 60-second idle timeout
  (`server_internal.h:29`). The idle check runs in a 200 ms `poll()` loop
  (`connection.c:283-307`) and resets whenever an RTP pump is running, so active
  playbacks longer than 60 seconds are not disconnected even if the client sends no
  RTSP keepalives. On shutdown, `rtsp_server_stop()` (`server.c:298-321`) calls
  `shutdown(..., SHUT_RDWR)` on every tracked client socket (`client_fds`) so
  `rtsp_server_free()` (`server.c:323-361`) can drain threads within 3 seconds
  (leaking the server struct rather than risking use-after-free if a thread still
  refuses to exit). That is a clean fit for a demo and the wrong model for 200
  clients.

**One-line answer.** "A global client array makes the session id an array index and
blocks multiple servers in one process, while moving the socket out of the handlers
lets the SDP path be tested with no client at all; the price is a fixed 8 KB body
buffer and a thread per connection."

---

## Q2. Why is the payload budget 1400 bytes when the path MTU allows 1460?

**Question.** Four bytes of every datagram are given away for no reason on a clean
LAN. Why not `1500 - 20 - 8 - 12 - 2 = 1458`?

**Decision.** `RTP_PAYLOAD_MAX` is 1400 (`include/rtp/packet.h:38`). The derivation
of the 1458 ceiling and the 58-byte margin is written next to the constant
(`packet.h:27-37`).

**Why.**

1. **The margin covers three encapsulations at once.** PPPoE costs 8 bytes, a VLAN
   tag 4, and a tunnel can cost 20 or more (`docs/PROTOCOL.md:279-282`). A datagram
   that needs IP fragmentation loses the entire frame when one fragment is lost, so
   the margin buys loss behaviour, not bandwidth.
2. **It matches what deployed senders use**, which keeps a capture comparable to
   standard RTP senders. For a project whose proof is "reassemble and compare with
   the source", a packet size nobody else uses changes what the comparison looks
   like.
3. **The cost is quantifiable and small.** 1460/1400 = 1.043: the choice produces
   4.3 % more datagrams than the theoretical maximum, and 58 B per packet go unused
   on a clean LAN. At the sample's size that difference is tens of packets per
   second — irrelevant next to a fragment loss.

**What it cost, and the hole in it.** 1400 assumes a 1500-byte path MTU, and nothing
in the tree discovers the real one: there is no `IP_MTU_DISCOVER`, no `MSG_DONTROUTE`
probe, no MTU parameter in `rtp_pump_config_t` (`include/rtp/pump.h`). Over IPv4 —
the only family this server speaks, `AF_INET` in `src/rtp/pump.c:30-39` and
`src/rtsp/server.c:113-133` — the assumption holds on ethernet and is wrong on a
9000-byte path only in the wasteful direction. The direction that would hurt, an MTU
below 1440 (a 1280-byte IPv6 path, some VPNs), is unreachable precisely because the
tree is IPv4-only: 1400 + 12 + 8 + 20 = 1440 fits 1500 with 60 bytes to spare. The
constant is therefore safe *because* of a limitation, and that is worth knowing
before anyone adds IPv6.

**One-line answer.** "1400 leaves 58 bytes for PPPoE, a VLAN tag and a tunnel at
once, because a fragmented datagram turns one lost fragment into a lost frame; it
costs 4.3 % more packets and it is a fixed assumption, not a discovered MTU."

---

## Q3. Why is the timestamp step computed from the frame rate instead of being the literal 3600?

**Question.** Nobody disputes the arithmetic. Why is this called out as a hard
finding rather than a constant?

**Decision.** `rtp_timestamp_step(fps)` computes `90000 / fps` rounded to nearest
(`include/rtp/fu_a.h:82-88`); the pump stores the result once
(`src/rtp/pump.c:61-62`) and advances by it, never by a literal
(`src/rtp/pump_thread.c:239-248`). `docs/PROTOCOL.md:302-313` records why.

**Why.**

1. **A wrong step is invisible in a player and visible in a timeline.** With
   `90000 / 25` in the sender and a 30 fps stream, the client's clock advances at
   1.2× real time: a thirty-second clip ends at twenty-five seconds and a client
   that trusts the timestamps for pacing drains its buffer. Playback "works", which
   is why the defect easily survives casual playback checks.
2. **The frame rate is a property of the stream, not of the sender.** It comes from
   the VUI timing block: `time_scale / (2 * num_units_in_tick)`, guarded to 1–240
   (`src/media/sps.c:185-210`). The pump falls back to the source's rate and then to
   30 (`src/rtp/pump.c:61`), so a stream with no VUI still paces.
3. **Rounding matters at the edges.** `(90000 + fps/2) / fps` is exact at 25, 30 and
   60 and stays within one tick at 29.97; truncation would drift by a tick per frame
   and a tick per frame is 1.1 % of a 30 fps period.

**Evidence that the live path uses it.** `tools/test_resume.py` printed `rtptime`
0 on the first PLAY and 183000 on the resumed one. 183000 / 3000 = 61 exactly, so
the step in the running server is 3000 — the 30 fps value — and not 3600.

**What it cost.**

- **Whole frames per second only.** `--fps` accepts 1–240 integers
  (`src/main.c:89-96`), so a 29.97 stream is served as 30 or 29 and drifts by up to
  0.1 %; the only way to get the right value today is a stream whose VUI is
  correct. Fractional rates are a real omission, not a decision.
- **The step assumes a constant frame rate.** There is no per-access-unit duration
  and no `dts`; a variable-rate stream is served as if every frame were 1/fps long
  (`src/rtp/pump_thread.c:244`). For a fixed-GOP synthetic source that is exact; for
  a camera that drops frames it is not.

**One-line answer.** "The clock is fixed at 90 kHz but the frame rate is not, so the
step is computed — writing 3600 for a 30 fps stream makes the client's timeline run
at 1.2× real time, which plays without error and ends early; the price is that only
whole frame rates are representable."

---

## Q4. Why write the RTP header byte by byte instead of casting a packed struct onto the buffer?

**Question.** A 12-byte header is the textbook case for a packed struct. The code
does it field by field instead.

**Decision.** `rtp_header_write()` serialises eight assignments
(`src/rtp/packet.c:14-44`); the header comment in `include/rtp/packet.h:8-16`
states the reason, and `src/rtp/packet.c:9-12` guards `RTP_HEADER_SIZE == 12` and
`RTP_VERSION == 2` with `_Static_assert` as documented in `CMakeLists.txt:9-11`.

**Why.**

1. **Layout and byte order would become the compiler's decision.** A packed struct
   written straight into the send buffer encodes `sequence` and `timestamp` in host
   order and its member offsets depend on alignment rules. Both are silent on the
   machine that built it and wrong on the wire. Writing the bytes removes the
   question instead of documenting it.
2. **The header has fields this server never sets.** Padding, extension and CSRC
   count are zero here (`src/rtp/packet.c:20-25`), and a struct would invite a
   caller to set them without the matching code that follows (a CSRC list, an
   extension block). `tools/dump_rtp.py:34-40` parses both, so a future change is
   testable, but nothing produces them today.
3. **Twelve assignments are cheaper to audit than one cast.** With no `-Werror`
   (`CMakeLists.txt:36-43`), a cast that hides an alignment problem compiles
   cleanly; there is no warning to catch it.

**What it cost, stated plainly.** The header is serialised into a buffer and then
copied again by `emit_packet()` (`src/rtp/fu_a.c:32`), so each datagram pays one
`memcpy` of at most 1414 bytes that a scatter-gather `sendmsg` with two `iovec`s
would avoid. That is a real inefficiency, taken deliberately: one buffer makes the
`emit` callback signature a single pointer and length, which is what let
`tools/dump_rtp.py` and the pump use the same interface.

**One-line answer.** "A packed struct would make byte order and member offsets the
compiler's decision on a buffer that goes on the wire; explicit byte writes plus
`_Static_assert` wire checks avoid that ambiguity at the cost of one extra copy per
datagram."

---

## Q5. Why does the packetizer need the caller to say which NAL is last, instead of working it out itself?

**Question.** `fu_a_send_nal()` takes `last_of_au` as a parameter
(`include/rtp/fu_a.h:59-62`). A packetizer that needs help is a packetizer that can
be called wrong.

**Decision.** The marker bit is computed from two inputs the packetizer has:
`fu_a_marker_for(is_last_fragment, last_of_au)` → `both`
(`include/rtp/fu_a.h:70-73`). Whether a NAL ends its access unit is supplied by
`send_access_unit()` in `src/rtp/pump_thread.c:149-193`, which scans the unit's
NAL boundaries first and then walks them in order.

**Why.**

1. **"Last NAL of the frame" is not in the stream.** H.264 encodes no such flag; the
   boundary is a property of the picture, and the layer that parsed the picture is
   the only one that knows it (`docs/PROTOCOL.md:250-261`). A packetizer guessing
   from NAL type would set the marker on every IDR slice — with eleven slices per
   picture (`samples/clip_720p.h264` has 3300 slice NALs across 300 frames, as
   handled in `src/media/source_file.c:102-106`), that is eleven markers where one
   belongs, and a conforming client hands each slice to the decoder as a frame.
2. **Counting NALs before emitting avoids both guessing and a fixed array cap.**
   `send_access_unit()` performs a two-pass `annexb_iter` walk over the access unit
   (`src/rtp/pump_thread.c:160-190`): the first pass counts all NALs in the unit and
   the second pass sets `last = (nal_idx + 1 == count)` without allocating or
   truncating multi-slice frames.
3. **Making the dependency explicit keeps the grouping boundary verifiable.** Because
   the packetizer refuses to guess, its correctness rests on the access-unit
   assembler, which has its own inspection tool in `tools/probe_aus.c`. Had the
   packetizer inferred the boundary, a wrong grouping would have produced plausible
   packets and a stream that decodes one eleventh of each picture.

**What it cost.**

- **The API is not standalone.** Every caller must have grouped already; there is no
  single-NAL convenience entry point, and a future recorder or RTP-over-TCP sender
  has to reuse the access-unit iterator rather than the packetizer alone.
- **Two linear scans per access unit.** Counting NALs before emitting walks the
  access unit's Annex-B bytes twice (`src/rtp/pump_thread.c:164-190`) instead of
  buffering pointers in a fixed stack array, trading a small extra pass over
  in-memory slice bytes for zero dynamic allocation and no per-frame NAL limit.

**One-line answer.** "The marker bit belongs to the access unit, and only the layer
that grouped the NALs knows where the unit ends; the price is an API that must be
called with that knowledge and a two-pass scan over each access unit."

---

## Q6. Why is `sprop-parameter-sets` computed from the stream rather than written as a literal, and how are the buffers sized?

**Question.** The value is two base64 strings. Why is a whole bit-level SPS parser
behind it?

**Decision.** Both encodings are produced from the bytes the encoder emitted:
`param_sets_offer()` copies the SPS/PPS and parses the SPS
(`src/media/param_sets.c:39-74`), `param_sets_format_sprop()` base64-encodes the
NAL bytes with the start code stripped (`param_sets.c:76-124`), and
`src/rtsp/sdp.c:35-40` refuses to build a description at all if either fails.

**Why.**

1. **A literal is a description the decoder cannot use.** An SDP with only `v=0`,
   `s=`, `m=`, `a=control` and `a=rtpmap` omits `fmtp` entirely, and filling that
   gap with invented bytes is worse than leaving it empty because the client trusts
   the description and fails on the first frame with no reason given
   (`src/media/param_sets.c:5-9`).
2. **The start code must be stripped, and that is the whole subtlety.**
   `sprop-parameter-sets` carries the NAL bytes, not the Annex-B framing
   (`docs/PROTOCOL.md:171-178`); base64 of `00 00 00 01 67 ...` decodes to a NAL
   whose first byte is zero, and a decoder reads that as `forbidden_zero_bit=0,
   nal_ref_idc=0, type=0`, i.e. nothing.
3. **`profile-level-id` is three bytes of the same NAL.** `sps_profile_level_id()`
   packs `profile_idc`, the constraint flags and `level_idc`
   (`src/media/sps.c:363-371`), so the two `fmtp` fields cannot disagree with each
   other or with the media.

**Measured, on `samples/clip_720p.h264`.** 3321 NAL units, of which 3300 are slices
and 110 are IDR slices — generated with `repeat-headers=1` in
`tools/gen_samples.sh:35`. The SPS is 23 bytes → 32 base64 characters; the PPS is 4
bytes → 8 characters; `sprop-parameter-sets=` plus both is 62 characters.
`profile-level-id` is `4D401F`, i.e. Main profile at level 3.1, matching the encoder
flags in the same script. The whole SDP for that stream is 346 bytes against a
`body[8192]` in `dispatch()`.

**What it cost, including one real inconsistency.**

- **Two constants that should be married are not.** `PARAM_SET_MAX` is 1024 per set
  (`include/media/param_sets.h:11`), so the largest legal `sprop` is roughly
  `18 + 2 * 1368 = 2754` characters — and `src/rtsp/sdp.c:27` sizes its local
  buffer at 3072 to hold exactly that. But `include/rtsp/sdp.h:15` advertises
  `SDP_RECOMMENDED_SIZE 2048`, which is too small for a legal maximum: a caller who
  trusts the header and allocates 2048 gets `sdp_build() == 0` and a 500 for a
  stream the format allows. Today the only caller passes 8192
  (`src/rtsp/connection.c:101`), so the bug cannot fire; the constant is still wrong
  and nothing static-checks the three sizes against each other.
- **A parser to maintain.** 371 lines in `src/media/sps.c`, including the
  emulation-prevention strip and the high-profile scaling-list skip, in exchange for
  a value that only has to be right once per stream.

**One-line answer.** "The client configures its decoder from those bytes before any
media arrives, so a placeholder produces a stream that fails with no diagnostic;
the price is a bit-level SPS parser and a buffer-size chain whose advertised minimum
is smaller than its own maximum."

---

## Q7. Why does a resumed PLAY read the counters off the pump, and what else in RTP-Info is fragile?

**Question.** The first PLAY reports `seq` and `rtptime` from the session. Why does
the second one have to ask the pump?

**Decision.** Before dispatching any PLAY, `dispatch()` snapshots the pump's live
sequence and timestamp into the session via `rtp_pump_position()`
(`src/rtsp/connection.c:123-125`), so `handle_play()` reports what the next packet
will actually be (`src/rtsp/methods.c:248-251`).

**Why.**

1. **The session's copy describes the first packet ever sent.** The pump advances
   `pump->seq` and `pump->timestamp` on its own thread (`src/rtp/fu_a.c:70,115`,
   `src/rtp/pump_thread.c:244-248`); nothing writes them back continuously. A
   resumed PLAY that echoed the SETUP-time values would tell the client to expect
   packet 1000 when 1061 has already gone, and the client discards everything until
   the numbers catch up — a stall that looks exactly like loss
   (`tools/test_resume.py:5-15`).
2. **The resume check directly asserts live progression.** `tools/test_resume.py`
   observed `rtptime` 0 on the first PLAY and 183000 on the resumed one (61 frames
   ahead at 30 fps), asserting `ts2 > ts1`, `seq2 != seq1`, and
   `(first2 - seq2) mod 65536 <= 8` — because a player cannot tell the difference
   between "the server lied about the start" and "the network lost the start".
3. **Pump creation and start happen before writing the PLAY reply.**
   `dispatch()` creates and starts the pump first (`src/rtsp/connection.c:141-196`)
   so an invalid peer, clone error, or thread-start failure returns `500 Internal
   Server Error` rather than a false `200 OK` followed by silence.

**What it cost, and what is still fragile.**

- **RTP-Info echoes the request URI verbatim.** `src/rtsp/methods.c:249` formats
  `url=%s/trackID=0` with `req->uri`, so a client that sends PLAY to the track URL
  rather than the base gets `url=.../trackID=0/trackID=0`. `ffplay` sends the base
  URL and the test scripts do too, so it never fires in the checks this tree runs.
  The right fix is to report the base URI from the session, and it is not done.
- **Starting the pump before writing 200 OK can race on loopback.** Because the pump
  thread starts just before `send_all()` writes the PLAY reply
  (`connection.c:185-244`), the first UDP datagram can occasionally reach the
  client slightly ahead of the TCP `PLAY` response in exchange for never replying
  200 OK when pump setup fails.
- **Buffered datagrams outlive PAUSE on the wire.** `rtp_pump_pause()`
  (`src/rtp/pump.c:198-221`) clears `running`, wakes the condition variable, and
  joins the pump thread before the `PAUSE` reply is sent, so the server emits no
  further packets after answering `PAUSE`. Even so, packets already written to the
  kernel UDP socket just before pause are still sitting in the client's receive
  buffer, which is why `tools/test_resume.py:150-154` drains its socket before
  measuring the resumed stream.

**One-line answer.** "The session remembers what the first PLAY announced; only the
pump knows what the next packet is, so a resumed PLAY has to snapshot the live
counters under `pump->lock` — and `test_resume.py` exists because a player cannot
tell a stale `RTP-Info` from packet loss."

---

## Q8. What is deliberately not implemented, and what does each omission cost?

**Question.** No RTCP, no RTP over TCP, no authentication, no seeking, no
`server_port`. Which of those are decisions and which are gaps?

**Decision.** All five are decisions, recorded with their reasons in
`docs/PROTOCOL.md:284-301`, and two of them are refusals with a status code rather
than silent degradations.

**Why each one.**

| Omitted | Behaviour today | Why | Cost |
|---|---|---|---|
| RTCP (SR/RR, NACK, PLI) | nothing is sent or read | a client cannot ask for a keyframe, so recovery waits for the next IDR; `docs/PROTOCOL.md:286-288` | with `keyint=30` at 30 fps (`tools/gen_samples.sh:35`) a loss costs up to 1 s of grey; on a link that loses 1 % of packets this is the difference between watchable and not |
| Interleaved RTP over TCP | `RTP/AVP/TCP` is parsed and refused 461 (`src/rtsp/transport.c:85-92`, `src/rtsp/methods.c:138-147`) | UDP is the path that exposes sequence numbers and timestamps, which is the point of writing this | a client behind a UDP-hostile firewall cannot play at all; the refusal is precise, but it is still a refusal |
| Authentication | any peer that reaches the port reads the stream (`docs/PROTOCOL.md:292-293`) | a demo server on loopback; Digest requires its own nonce state and credential store | this is a server that must never be exposed; there is no configuration in which it is safe |
| Seeking | any `Range` is answered `npt=0.000-` (`src/rtsp/methods.c:251`) | no index and no random access into an elementary stream (`docs/PROTOCOL.md:294-295`) | a client that asks to start at 30 s silently starts at 0 |
| `server_port` in SETUP | omitted entirely (`src/rtsp/methods.c:175-189`) | there is no RTCP and no socket pair at SETUP time, so a value would be a lie a client can act on | a client that insists on the parameter cannot use this server; the field is optional in the grammar, and every client tested accepts its absence |

**What re-SETUP does today.** `transport_parse()` (`src/rtsp/transport.c:111-131`)
rejects `client_port=0`, and `SETUP` replaces `session->transport` while keeping the
existing session id and SSRC (`src/rtsp/methods.c:157-172`). When `conn->pump`
already exists, `dispatch()` pauses it, snapshots its live sequence and timestamp,
and tears down both the pump and the cloned source (`src/rtsp/connection.c:135-139`)
so the following `PLAY` constructs a fresh pump bound to the updated `client_port`.

**One-line answer.** "No RTCP, no interleaved TCP, no auth, no seek and no
`server_port` are five deliberate absences with written reasons — the first two are
the ones a real deployment would have to pay for, and the auth omission means this
server is loopback-only by construction."

---

## Q9. If the structure were done again, what would change?

**Question.** Which of the decisions above would survive a second attempt, and which
would not?

**Decision.** Three remaining changes at the boundary seams. None of them alters the
protocol state machine, and the earlier per-client cursor sharing is already solved
by cloning `media_source_t` per connection (`include/media/source.h:60`,
`src/media/source_file.c:232-257`, `src/rtsp/connection.c:152-160`) over a
refcounted immutable file buffer.

**1. The request should carry an absolute URI parsed at the edge.** `RTP-Info`
concatenates `req->uri` with `/trackID=0` (`src/rtsp/methods.c:249`), and
`Content-Base` does the same (`methods.c:111`). Both are correct only because every
client tested sends the base URL. A parsed base URI on the session would remove two
string concatenations and one class of client-specific surprise.

**2. The body buffer should be sized from the SDP's real maximum, not 8192.** The
`PARAM_SET_MAX` / `sprop[3072]` / `SDP_RECOMMENDED_SIZE 2048` chain (Q6) has one
constant that is too small and no check tying the three together. Adding a
`_Static_assert` across those three constants — alongside the RTP header checks
already in `src/rtp/packet.c:9-12` — would prevent a caller from sizing an SDP
buffer too small for a legal parameter set.

**3. The 400-line ceiling should be replaced by a per-file rule that names the
seam.** `README.md` treats 400 lines as a cap, and every source file stays under it
(`src/rtsp/connection.c` is 372 lines and `src/rtsp/server.c` is 361). The split
did its job by keeping listener lifecycle and connection loop apart, but a line
count is only a proxy: the sharper rule is "one translation unit per responsibility,
and no file holds both a lifecycle and a loop". `This is a judgement; the basis is
this tree, where the splits by responsibility stayed clean even after adding poll
timeouts, socket tracking, and per-connection source cloning.`

**What would not change.** The FU-A/pump split (Q5), the computed `step` (Q3),
byte-by-byte header serialisation (Q4), socket-free handlers (Q1), and cloned
per-connection cursors all survived contact with real clients and multi-client
runs; each is small enough to read in one sitting and each has a tool that fails
loudly if it breaks.

**One-line answer.** "The protocol and per-connection cursor seams held; what remains
is parsing the base URI at the edge, tying `SDP_RECOMMENDED_SIZE` to
`PARAM_SET_MAX` with `_Static_assert`, and framing the file split by responsibility
rather than line count."

---

## Open questions / measurements owed

The following remain unmeasured in this tree:

1. **The 6 912 000 B playback figure.** An earlier playback run delivered
   6 912 000 B in total, but the per-frame and per-packet breakdown (`event=pump_exit
   frames=... packets=...`, `src/rtp/pump_thread.c:271-273`) was not archived with
   that capture.
2. **The 364 packets / 30 frames counter.** Recorded from a one-second `pump_exit`
   run: 12.13 packets per frame, consistent with multi-slice pictures plus FU-A
   splits; how many of those 364 packets were FU-A fragments versus single-NAL
   packets was not recorded alongside it (`tools/dump_rtp.py:140-141` prints both
   separately).
3. **Path MTU below 1440 bytes.** No discovery and no test: the 1400-byte constant
   is an IPv4 assumption (Q2). Behaviour on a 1280-byte path (such as IPv6 or a
   constrained VPN tunnel) has not been tested.
4. **Variable frame rate streams.** No per-frame duration exists (Q3). Behaviour
   under a live camera stream that drops frames — whether a given client stretches,
   stalls, or resyncs at the next IDR — has not been measured.
