#!/usr/bin/env python3
"""
Drive the server through a full RTSP session and report what came back.

Existence reason: a player tells you it failed, not which response was wrong.
This client prints every response verbatim, then counts RTP packets on the media
port, so a broken handshake and a broken packetizer can be told apart.

Usage:
    tools/rtsp_client.py --url rtsp://127.0.0.1:8554/live --seconds 3
"""
import argparse
import socket
import struct
import sys
import time

RTP_HEADER = struct.Struct("!BBHII")


class Session:
    def __init__(self, host, port):
        self.sock = socket.create_connection((host, port), timeout=5.0)
        self.sock.settimeout(5.0)
        self.buf = b""
        self.cseq = 0

    def request(self, method, url, headers=None, body=b""):
        self.cseq += 1
        lines = [f"{method} {url} RTSP/1.0", f"CSeq: {self.cseq}"]
        for key, value in (headers or {}).items():
            lines.append(f"{key}: {value}")
        if body:
            lines.append(f"Content-Length: {len(body)}")
        lines.append("")
        lines.append("")
        payload = "\r\n".join(lines).encode() + body
        self.sock.sendall(payload)
        return self._read_response()

    def _read_response(self):
        while True:
            while b"\r\n\r\n" not in self.buf:
                chunk = self.sock.recv(4096)
                if not chunk:
                    raise RuntimeError("server closed the connection")
                self.buf += chunk
            head, _, rest = self.buf.partition(b"\r\n\r\n")
            headers = {}
            for line in head.split(b"\r\n")[1:]:
                key, _, value = line.partition(b":")
                headers[key.strip().lower().decode()] = value.strip().decode()
            length = int(headers.get("content-length", "0"))
            while len(rest) < length:
                chunk = self.sock.recv(4096)
                if not chunk:
                    break
                rest += chunk
            body = rest[:length]
            self.buf = rest[length:]
            return head.decode(errors="replace"), headers, body

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def parse_transport(value):
    for field in value.split(";"):
        field = field.strip()
        if field.startswith("client_port="):
            parts = field.split("=", 1)[1].split("-")
            return int(parts[0]), int(parts[1]) if len(parts) > 1 else int(parts[0]) + 1
    raise RuntimeError(f"no client_port in response transport: {value}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--url", default="rtsp://127.0.0.1:8554/live")
    ap.add_argument("--seconds", type=float, default=3.0)
    ap.add_argument("--show-sdp", action="store_true")
    args = ap.parse_args()

    if not args.url.startswith("rtsp://"):
        print("url must start with rtsp://", file=sys.stderr)
        return 2
    rest = args.url[len("rtsp://"):]
    hostport, _, _path = rest.partition("/")
    host, _, port_text = hostport.partition(":")
    port = int(port_text or 554)

    # Media socket first, so the SETUP can name this port and no packet races it.
    media = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    media.bind(("0.0.0.0", 0))
    media.settimeout(2.0)
    media_port = media.getsockname()[1]

    rtsp = Session(host, port)
    results = []

    def show(name, head, headers, body):
        first = head.split("\r\n")[0]
        results.append((name, first))
        print(f"--- {name} ---")
        print(head)
        if args.show_sdp and body:
            print()
            print(body.decode(errors="replace"))
        print()

    head, headers, body = rtsp.request("OPTIONS", args.url)
    show("OPTIONS", head, headers, body)

    head, headers, body = rtsp.request("DESCRIBE", args.url, {"Accept": "application/sdp"})
    show("DESCRIBE", head, headers, body)

    setup_url = args.url.rstrip("/") + "/trackID=0"
    head, headers, body = rtsp.request(
        "SETUP", setup_url,
        {"Transport": f"RTP/AVP;unicast;client_port={media_port}-{media_port + 1}"})
    show("SETUP", head, headers, body)

    head, headers, body = rtsp.request("PLAY", args.url, {"Session": headers.get("session", "")})
    show("PLAY", head, headers, body)

    print(f"--- receiving RTP on port {media_port} for {args.seconds}s ---")
    packets = 0
    markers = 0
    first_seq = None
    last_seq = None
    first_ts = None
    last_ts = None
    ssrc = None
    deadline = time.monotonic() + args.seconds

    while time.monotonic() < deadline:
        try:
            data, _ = media.recvfrom(65535)
        except socket.timeout:
            continue
        if len(data) < 12:
            continue
        b0, b1, seq, ts, packet_ssrc = RTP_HEADER.unpack_from(data, 0)
        if b0 >> 6 != 2:
            continue
        packets += 1
        if b1 & 0x80:
            markers += 1
        if first_seq is None:
            first_seq = seq
            first_ts = ts
            ssrc = packet_ssrc
        last_seq = seq
        last_ts = ts

    print(f"rtp packets  {packets}")
    print(f"markers      {markers}")
    print(f"first seq    {first_seq}")
    print(f"last seq     {last_seq}")
    print(f"first ts     {first_ts}")
    print(f"last ts      {last_ts}")
    print(f"ssrc         0x{ssrc:08X}" if ssrc is not None else "ssrc         none")
    if first_ts is not None and packets > 1:
        print(f"ts span      {last_ts - first_ts} ticks "
              f"({(last_ts - first_ts) / 90000.0:.3f}s)")

    head, headers, body = rtsp.request("PAUSE", args.url, {"Session": headers.get("session", "")})
    show("PAUSE", head, headers, body)

    head, headers, body = rtsp.request("TEARDOWN", args.url, {"Session": headers.get("session", "")})
    show("TEARDOWN", head, headers, body)

    rtsp.close()
    media.close()

    expected = {"OPTIONS": "200", "DESCRIBE": "200", "SETUP": "200",
                "PLAY": "200", "PAUSE": "200", "TEARDOWN": "200"}
    failures = [name for name, first in results
                if expected.get(name) and expected[name] not in first]
    if failures:
        print(f"FAILED methods: {', '.join(failures)}")
        return 1
    if packets == 0:
        print("FAILED: no RTP received")
        return 1
    print("OK: six methods and RTP delivery")
    return 0


if __name__ == "__main__":
    sys.exit(main())
