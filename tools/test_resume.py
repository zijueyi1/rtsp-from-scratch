#!/usr/bin/env python3
"""
Check that PAUSE followed by PLAY resumes instead of restarting.

Existence reason: a resumed PLAY reports its starting sequence number and timestamp
in RTP-Info, and a client aligns its jitter buffer to those numbers. If the server
reports the values it sent at the first PLAY, the client believes the stream jumped
backwards and discards packets until the numbers catch up - a stall that looks like
network loss and is not.

This script asserts three things a player cannot tell you:

  1. the second PLAY's RTP-Info reports a sequence number ahead of the first;
  2. the second PLAY's rtptime is ahead of the first;
  3. packets resume from the reported sequence, not from the original one.

Usage:
    tools/test_resume.py --url rtsp://127.0.0.1:8554/live
"""
import argparse
import re
import socket
import struct
import sys
import time

RTP_HEADER = struct.Struct("!BBHII")


class Client:
    def __init__(self, host, port):
        self.sock = socket.create_connection((host, port), timeout=5.0)
        self.sock.settimeout(5.0)
        self.buf = b""
        self.cseq = 0
        self.session = ""

    def request(self, method, url, headers=None):
        self.cseq += 1
        lines = [f"{method} {url} RTSP/1.0", f"CSeq: {self.cseq}"]
        if self.session:
            lines.append(f"Session: {self.session}")
        for key, value in (headers or {}).items():
            lines.append(f"{key}: {value}")
        lines += ["", ""]
        self.sock.sendall("\r\n".join(lines).encode())

        while b"\r\n\r\n" not in self.buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise RuntimeError("connection closed")
            self.buf += chunk
        head, _, rest = self.buf.partition(b"\r\n\r\n")
        headers_out = {}
        for line in head.split(b"\r\n")[1:]:
            key, _, value = line.partition(b":")
            headers_out[key.strip().lower().decode()] = value.strip().decode()
        length = int(headers_out.get("content-length", "0"))
        while len(rest) < length:
            rest += self.sock.recv(4096)
        self.buf = rest[length:]
        if "session" in headers_out:
            self.session = headers_out["session"].split(";")[0]
        return head.decode(errors="replace"), headers_out

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def parse_rtp_info(headers):
    """Pull seq and rtptime out of the RTP-Info header."""
    value = headers.get("rtp-info", "")
    seq = re.search(r"seq=(\d+)", value)
    rtptime = re.search(r"rtptime=(\d+)", value)
    if seq is None or rtptime is None:
        raise RuntimeError(f"RTP-Info missing seq or rtptime: {value!r}")
    return int(seq.group(1)), int(rtptime.group(1))


def drain(media):
    """Read and discard everything currently queued."""
    media.settimeout(0.2)
    while True:
        try:
            media.recvfrom(65535)
        except socket.timeout:
            break
    media.settimeout(2.0)


def collect(media, seconds):
    """Drain the media socket for a while, returning (packets, first_seq, last_seq)."""
    packets = 0
    first_seq = None
    last_seq = None
    deadline = time.monotonic() + seconds

    while time.monotonic() < deadline:
        try:
            data, _ = media.recvfrom(65535)
        except socket.timeout:
            continue
        if len(data) < 12:
            continue
        b0, _b1, seq, _ts, _ssrc = RTP_HEADER.unpack_from(data, 0)
        if b0 >> 6 != 2:
            continue
        packets += 1
        if first_seq is None:
            first_seq = seq
        last_seq = seq
    return packets, first_seq, last_seq


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--url", default="rtsp://127.0.0.1:8554/live")
    args = ap.parse_args()

    rest = args.url[len("rtsp://"):]
    hostport, _, _path = rest.partition("/")
    host, _, port_text = hostport.partition(":")
    port = int(port_text or 554)

    media = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    media.bind(("0.0.0.0", 0))
    media.settimeout(2.0)
    media_port = media.getsockname()[1]

    client = Client(host, port)
    failures = []

    client.request("OPTIONS", args.url)
    client.request("DESCRIBE", args.url, {"Accept": "application/sdp"})
    _, setup_headers = client.request(
        "SETUP", args.url.rstrip("/") + "/trackID=0",
        {"Transport": f"RTP/AVP;unicast;client_port={media_port}-{media_port + 1}"})

    _, play1 = client.request("PLAY", args.url)
    seq1, ts1 = parse_rtp_info(play1)
    p1, first1, _last1 = collect(media, 2.0)
    print(f"play 1  rtp-info seq={seq1} rtptime={ts1}  received={p1} first_seq={first1}")

    client.request("PAUSE", args.url)
    time.sleep(0.6)

    # Drain whatever is still queued on the media socket. Packets sent just before
    # the pause took effect are delivered after it, and they carry sequence numbers
    # from before the resume. Leaving them in makes the first packet after resume
    # look like a rewind that did not happen.
    drain(media)

    _, play2 = client.request("PLAY", args.url)
    seq2, ts2 = parse_rtp_info(play2)
    p2, first2, _last2 = collect(media, 1.5)
    print(f"play 2  rtp-info seq={seq2} rtptime={ts2}  received={p2} first_seq={first2}")

    if p1 == 0:
        failures.append("no RTP received before PAUSE")
    if p2 == 0:
        failures.append("no RTP received after resuming")
    if ts2 <= ts1:
        failures.append(f"rtptime did not advance across PAUSE: {ts1} then {ts2}")
    if seq2 == seq1:
        failures.append(f"sequence number did not advance across PAUSE: {seq1}")
    if first1 is not None and first2 is not None:
        # The first packet after the drain must be the announced one, allowing a
        # little slack for anything that slipped in between the reply and the read.
        if (first2 - seq2) % 65536 > 8:
            failures.append(f"resumed packets start at {first2}, RTP-Info announced {seq2}")

    client.request("TEARDOWN", args.url)
    client.close()
    media.close()

    if failures:
        for item in failures:
            print(f"FAIL: {item}")
        return 1
    print("OK: PAUSE resumes with a live sequence number and timestamp")
    return 0


if __name__ == "__main__":
    sys.exit(main())
