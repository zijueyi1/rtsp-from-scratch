# Protocol notes: RTSP control plane and RTP data plane

These notes describe the subset of RFC 2326 (RTSP 1.0) and RFC 6184 (RTP
payload for H.264) that this server implements. They are written to explain the
decisions in `src/rtsp/` and `src/rtp/`, not to restate the RFCs.

## 1. Two channels, two lifetimes

RTSP is a control protocol. It never carries media. A session is established
over a reliable stream (TCP), and the media flows separately over UDP:

| Channel | Transport | Lifetime | Carries |
|---|---|---|---|
| Control | TCP, default port 554 | from connect until TEARDOWN or socket close | text requests and responses |
| Media (RTP) | UDP, negotiated per track | from PLAY until PAUSE or TEARDOWN | binary packets, one per datagram |

The consequence that shapes the whole design: a client can vanish without
sending TEARDOWN. The server therefore has to notice a dead control socket and
tear down the media side itself, otherwise the send pump writes datagrams into a
black hole forever.

## 2. Request grammar

An RTSP request is a request line, header lines, an empty line, and optionally a
body:

```
METHOD rtsp://host:port/path RTSP/1.0\r\n
CSeq: <decimal>\r\n
<other headers>\r\n
\r\n
<body, length given by Content-Length>
```

`CSeq` is mandatory on every request and must be echoed verbatim in the
response, which is how a client matches a reply to its request on a pipelined
connection. Two other rules matter for a server that wants to interoperate:

- Header names are case insensitive; values generally are not.
- `Content-Length` decides whether a body follows. A DESCRIBE response without
  it is legal but clients commonly truncate the SDP, so this server always
  emits it.

## 3. The six methods

| Method | Direction | Purpose | Session required |
|---|---|---|---|
| `OPTIONS` | client → server | capability discovery; response lists supported methods in `Public:` | no |
| `DESCRIBE` | client → server | ask for the session description (SDP) | no |
| `SETUP` | client → server | create a track and negotiate transport; server allocates a session id | no (creates it) |
| `PLAY` | client → server | start or resume delivery | yes |
| `PAUSE` | client → server | stop delivery, keep the session | yes |
| `TEARDOWN` | client → server | destroy the session and free the transport | yes |

`ANNOUNCE`, `RECORD`, `GET_PARAMETER` and `SET_PARAMETER` are out of scope: this
is a playback-only server, and `GET_PARAMETER` with no body is only used by some
clients as a keepalive, which the TCP socket already covers.

### OPTIONS

Stateless. The response publicises exactly the implemented set, so a client
never tries a method that will be rejected:

```
RTSP/1.0 200 OK
CSeq: 1
Public: OPTIONS, DESCRIBE, SETUP, PLAY, PAUSE, TEARDOWN
```

### DESCRIBE

Returns SDP. The part that requires real work is the `a=fmtp` line, see §5.
The SDP body is transferred with `Content-Type: application/sdp` and an exact
`Content-Length`.

### SETUP

The client names a track in the URL (`.../trackID=0`) and proposes a transport
in the `Transport` header. The server parses that header, opens a UDP socket
aimed at the client's RTP port, allocates a session id, and answers with the
transport it settled on:

```
Transport: RTP/AVP;unicast;client_port=54320-54321;server_port=20000-20001
Session: 1A2B3C4D
```

`client_port` is a pair: the first number is where RTP goes, the second is RTCP.
Some clients send a single port and expect the RTCP port to be port+1; the
parser handles both forms.

### PLAY

Starts the pump and reports where the stream begins. `RTP-Info` tells the client
the sequence number and RTP timestamp of the first packet it will receive, so it
can align its jitter buffer without guessing:

```
Range: npt=0.000-
RTP-Info: url=rtsp://host/live/trackID=0;seq=1000;rtptime=0
```

`Range` with `npt=0.000-` means "from the beginning, to the end". A server that
cannot seek replies to any range with this line; the client treats it as "live".

### PAUSE and TEARDOWN

`PAUSE` stops the pump but keeps the session, the UDP socket and the sequence
number, so a following `PLAY` resumes without the client seeing a discontinuity.
`TEARDOWN` frees all three.

## 4. Session identity

The session id is opaque to the client. This server draws eight bytes from the
kernel entropy source at SETUP time and renders them as sixteen hex characters,
and it accepts that value in the `Session:` header.

Two schemes were rejected before settling on this one:

- **An array slot index.** A
  client that reconnects lands in a different slot, so an old identifier silently
  addresses another client's session once the slot is reused. It also exposes the
  server's internal slot count to anyone who watches a few ids.
- **An incrementing counter with a random prefix**, which fixes the reuse problem
  but still leaks ordering: the prefix does not hide how many sessions have been
  served, and two servers started from the same seed collide.

A full random value has neither problem, and nothing is gained from a shorter id
because the client never parses it. The identifier is not a secret and is not used
as a credential: it distinguishes sessions, it does not authorise them.

The header is checked on PLAY, PAUSE and TEARDOWN against the session bound to the
connection. A mismatch is answered 454 rather than served, because a client holding
a stale id should be told the session is gone instead of receiving a stream whose
timeline does not match what it believes. A client may append a timeout parameter
(`Session: 1A2B;timeout=60`); the comparison stops at the semicolon. A request with
no `Session` header at all is tolerated: the connection already identifies the
session, and some clients omit the header on PAUSE.

Keying sessions by array index without checking the header would let any client
address any slot.

## 5. SDP for H.264

A minimal but complete description for one video track:

```
v=0
o=- 0 0 IN IP4 127.0.0.1
s=H.264
c=IN IP4 0.0.0.0
t=0 0
a=control:*
m=video 0 RTP/AVP 96
a=control:trackID=0
a=rtpmap:96 H264/90000
a=fmtp:96 packetization-mode=1;profile-level-id=42C01E;sprop-parameter-sets=<b64sps>,<b64pps>
```

Field by field, the ones that matter:

- `m=video 0 RTP/AVP 96` — the port is 0 because the real port is negotiated in
  SETUP, not here. Payload type 96 is the first dynamic type; anything in 96–127
  is valid as long as `a=rtpmap` agrees.
- `a=rtpmap:96 H264/90000` — the 90000 is the RTP clock rate for video, fixed by
  RFC 6184. It is the unit the RTP timestamp counts in, so one frame period at
  30 fps equals 90000/30 = 3000 ticks.
- `packetization-mode=1` — non-interleaved mode, which is what makes FU-A
  fragmentation legal. Mode 0 forbids it.
- `profile-level-id` — three bytes of the SPS: profile_idc, the constraint flags,
  and level_idc. Consecutive SPS and PPS NAL units always start with the four
  byte Annex-B start code `00 00 00 01`; that prefix is *not* part of the
  parameter set and must be removed before base64 encoding.
- `sprop-parameter-sets=<sps>,<pps>` — the out-of-band SPS and PPS, base64 of the
  NAL bytes with the start code stripped, separated by a comma. This lets a
  decoder configure itself before the first IDR arrives. Getting these bytes
  right is what makes the difference between a description a decoder accepts and
  one it silently ignores.

## 6. H.264 over RTP

### 6.1 Packet layout

Every RTP packet is a 12 byte fixed header followed by payload:

```
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|V=2|P|X|  CC   |M|     PT      |       sequence number         |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                           timestamp                           |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                             SSRC                              |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

- `V=2` — RTP version, always 2.
- `M` — the marker bit. For H.264 its meaning is "this packet ends an access
  unit", i.e. the last packet of a frame. It is *not* "this packet contains an
  I-frame". Setting it on the last fragment of every NAL rather than of every
  frame makes a conforming client hand each slice to the decoder as if it were a
  whole frame.
- `PT` — payload type, must match the `a=rtpmap` in the SDP.
- `sequence number` — increments by one per packet, wraps at 65536. It counts
  packets, not frames.
- `timestamp` — the capture instant in units of the 90000 Hz clock, shared by
  every packet of one access unit.

### 6.2 Three payload shapes

RFC 6184 defines three ways to put a NAL unit in a packet:

| Shape | Used when | Header overhead |
|---|---|---|
| Single NAL unit | NAL fits in one packet | none, payload starts with the NAL header byte |
| STAP-A | aggregating several small NALs | 1 byte indicator + 2 byte size per NAL |
| FU-A | NAL is larger than the payload budget | 2 bytes: FU indicator + FU header |

This server implements single NAL and FU-A. STAP-A is an optimisation for
sending parameter sets or SEI with the first slice; it adds a second code path
for a case the client handles fine on its own, so it is left out.

### 6.3 FU-A in detail

A fragmentable NAL unit is split into a 1 byte FU indicator, a 1 byte FU header,
and a chunk of payload:

```
FU indicator:  | F | NRI | Type=28 |
FU header:     | S | E | R | Type  |
payload:       fragment bytes
```

The FU indicator keeps the `F` and `NRI` bits of the original NAL header and
replaces the type with 28, which is the reserved value that announces "this is a
fragment". The FU header carries the original type in its low five bits, plus
two flags:

- `S` (start) — set on the first fragment only. A receiver creates a new
  reassembly buffer when it sees `S=1`.
- `E` (end) — set on the last fragment only. A receiver flushes the buffer when
  it sees `E=1`.
- `R` — reserved, must be 0.

So a NAL split into three fragments produces `S=1 E=0`, `S=0 E=0`, `S=0 E=1`.
Both bits set on one fragment is malformed, and both clear means a middle
fragment whose start was lost.

Crucially, the marker bit lives in the RTP header, not the FU header. It goes on
the last packet of the last NAL of an access unit. The rule this server follows:

```
marker = (E == 1) && (this NAL is the last NAL of its access unit)
```

Whether a NAL ends its access unit is not encoded in the stream. The practical
tests are: a NAL whose type is a slice (1 or 5) with no further slice of the same
frame following it, which for a simple encoder output means "the next NAL starts
a new frame". The packetizer takes an explicit "last NAL of frame" flag from the
caller instead of guessing, since only the layer that parses the stream knows.

### 6.4 Payload budget

The datagram has to fit the path MTU without IP fragmentation, because a lost
fragment of a fragmented datagram costs the whole datagram and doubles the loss
rate:

```
MTU                 1500
- IP header           20
- UDP header           8
- RTP header          12
- FU indicator         1
- FU header            1
= usable payload    1458
```

The code uses 1400 and documents the 58 byte margin as headroom for PPPoE (8
bytes), VLAN tags (4), and tunnels. A larger value wastes the margin; a smaller
one costs packets. 1400 is also what most deployed RTP senders settle on, which
keeps captures comparable.

## 7. What is deliberately absent

- **RTCP.** No sender or receiver reports, no NACK, no PLI. The client cannot
  request a keyframe, so a lossy link recovers only at the next IDR. Fine for a
  local demo, insufficient for a real deployment, and out of scope here.
- **RTP over TCP (interleaved).** The `Transport: RTP/AVP/TCP` form with the
  `$`-framed channel is parsed but rejected with 461. UDP is the path that
  exposes sequence numbers and timestamps, which is the point of writing this.
- **Authentication.** No Basic, no Digest. Anything that can reach the port can
  read the stream.
- **Seeking.** `Range` is answered with the full-range reply; there is no index
  and no random access into the elementary stream.
- **A server-side port pair in SETUP.** The response omits `server_port`. That
  parameter only matters for RTCP, which this server does not send, and the sending
  socket is opened when delivery starts rather than at SETUP, so there is no stable
  pair to name. Omitting it is legal; reporting `0-0` would be a lie a client could
  act on.

## 7.1 The RTP timestamp refuses to be a constant

One value in this protocol looks like a constant and is not: the timestamp step
between frames. The clock is fixed at 90 kHz, so one frame at 30 fps is 3000 ticks,
at 25 fps 3600, at 60 fps 1500. Writing `90000 / 25` into the sender and running a
30 fps stream makes the client's timeline advance at 1.2 times real time: a
thirty-second clip reaches its end at twenty-five seconds, and a client that trusts
the timestamps for pacing drains its buffer and stalls or drops.

This server computes `rtp_timestamp_step(fps)` from the frame rate the stream
declares, and `--fps` overrides that when the declaration is wrong or absent. The
clock rate itself is `RTP_CLOCK_RATE` in `include/rtp/packet.h` and appears once.

Each of these is a deliberate scope boundary, not an oversight; see
`docs/BUILD-NOTES.md` for the corresponding runtime notes.
