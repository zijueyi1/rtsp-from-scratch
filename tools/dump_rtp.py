#!/usr/bin/env python3
"""
Capture the RTP datagrams this server sends and report what is in them.

Existence reason: a player's error message says what it could not use, not what
arrived. This script binds a UDP port, prints one decoded header per packet, and
reassembles FU-A fragments back into Annex-B so the result can be compared byte
for byte with the source file. That comparison is the only direct proof that the
fragmentation is correct.

Usage:
    tools/dump_rtp.py --port 40000 --count 300 --out /tmp/reassembled.h264
"""
import argparse
import socket
import struct
import sys

RTP_HEADER = struct.Struct("!BBHII")
FU_A_TYPE = 28


def decode(packet):
    """Return (marker, payload_type, seq, timestamp, ssrc, payload)."""
    if len(packet) < 12:
        return None
    b0, b1, seq, ts, ssrc = RTP_HEADER.unpack_from(packet, 0)
    version = b0 >> 6
    if version != 2:
        return None
    marker = bool(b1 & 0x80)
    pt = b1 & 0x7F
    offset = 12
    cc = b0 & 0x0F
    offset += 4 * cc
    if b0 & 0x10:  # extension
        if len(packet) < offset + 4:
            return None
        ext_len = struct.unpack_from("!H", packet, offset + 2)[0]
        offset += 4 + 4 * ext_len
    return marker, pt, seq, ts, ssrc, packet[offset:]


class Reassembler:
    """Rebuild Annex-B from single NAL units and FU-A fragment runs."""

    def __init__(self):
        self.out = bytearray()
        self.pending = None
        self.units = 0
        self.fragments = 0
        self.errors = 0

    def feed(self, payload):
        if not payload:
            return
        nal_type = payload[0] & 0x1F
        if nal_type == FU_A_TYPE:
            if len(payload) < 3:
                self.errors += 1
                return
            fu_header = payload[1]
            start = bool(fu_header & 0x80)
            end = bool(fu_header & 0x40)
            real_type = fu_header & 0x1F
            nri = payload[0] & 0x60

            if start:
                if self.pending is not None:
                    self.errors += 1
                self.pending = bytearray([nri | real_type])
            if self.pending is None:
                self.errors += 1
                return
            self.pending += payload[2:]
            self.fragments += 1
            if end:
                self._flush()
            return

        if self.pending is not None:
            self.errors += 1
            self._flush()
        self.out += b"\x00\x00\x00\x01" + payload
        self.units += 1

    def _flush(self):
        if self.pending is not None:
            self.out += b"\x00\x00\x00\x01" + bytes(self.pending)
            self.units += 1
            self.pending = None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, required=True)
    ap.add_argument("--count", type=int, default=200)
    ap.add_argument("--out", default=None)
    ap.add_argument("--quiet", action="store_true")
    args = ap.parse_args()

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(("0.0.0.0", args.port))
    sock.settimeout(5.0)

    reassembler = Reassembler()
    seen = []
    markers = 0
    first_ts = None
    ts_deltas = []

    try:
        for _ in range(args.count):
            packet, _addr = sock.recvfrom(65535)
            decoded = decode(packet)
            if decoded is None:
                continue
            marker, pt, seq, ts, ssrc, payload = decoded
            if marker:
                markers += 1
            if first_ts is None:
                first_ts = ts
            elif ts != (seen[-1][3] if seen else ts):
                ts_deltas.append(ts - (seen[-1][3] if seen else ts))
            seen.append((marker, pt, seq, ts, ssrc, len(payload)))
            reassembler.feed(payload)
    except socket.timeout:
        pass

    print(f"packets      {len(seen)}")
    if seen:
        print(f"payload type {seen[0][1]}")
        print(f"ssrc         0x{seen[0][4]:08X}")
        print(f"first seq    {seen[0][2]}")
        print(f"last seq     {seen[-1][2]}")
        print(f"first ts     {seen[0][3]}")
        print(f"last ts      {seen[-1][3]}")
        print(f"markers      {markers}")
    print(f"fragments    {reassembler.fragments}")
    print(f"units        {reassembler.units}")
    print(f"errors       {reassembler.errors}")

    # Sequence continuity: any gap means the sender skipped a number.
    gaps = 0
    for prev, cur in zip(seen, seen[1:]):
        if (prev[2] + 1) % 65536 != cur[2]:
            gaps += 1
    print(f"seq gaps     {gaps}")

    if not args.quiet:
        print("--- first 12 packets ---")
        for row in seen[:12]:
            print(f"marker={int(row[0])} pt={row[1]} seq={row[2]} "
                  f"ts={row[3]} len={row[5]}")

    if args.out:
        with open(args.out, "wb") as fh:
            fh.write(reassembler.out)
        print(f"wrote        {args.out} ({len(reassembler.out)} bytes)")

    return 0


if __name__ == "__main__":
    sys.exit(main())
