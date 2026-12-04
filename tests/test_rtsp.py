#!/usr/bin/env python3
"""
End-to-end RTSP/RTP behavioral test suite driven against a live rtspd child.

Spawns rtspd on a free ephemeral port with a sample H.264 stream, drives real
TCP/UDP sockets, and tears the server process down cleanly in finally.
"""
import argparse
from collections import OrderedDict
from contextlib import contextmanager
import os
import pathlib
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

RTP_HEADER = struct.Struct("!BBHII")


class RtpPacket:
    """Decoded RTP packet header fields."""

    __slots__ = ("version", "marker", "pt", "seq", "ts", "ssrc", "payload_len")

    def __init__(self, version, marker, pt, seq, ts, ssrc, payload_len):
        self.version = version
        self.marker = marker
        self.pt = pt
        self.seq = seq
        self.ts = ts
        self.ssrc = ssrc
        self.payload_len = payload_len


def decode_rtp(data):
    """Parse fixed 12-byte RTP header plus optional CSRC/extension."""
    if len(data) < 12:
        return None
    b0, b1, seq, ts, ssrc = RTP_HEADER.unpack_from(data, 0)
    version = b0 >> 6
    if version != 2:
        return None
    offset = 12 + 4 * (b0 & 0x0F)
    if b0 & 0x10:
        if len(data) < offset + 4:
            return None
        ext_words = struct.unpack_from("!H", data, offset + 2)[0]
        offset += 4 + 4 * ext_words
    if offset > len(data):
        return None
    return RtpPacket(
        version=version,
        marker=bool(b1 & 0x80),
        pt=b1 & 0x7F,
        seq=seq,
        ts=ts,
        ssrc=ssrc,
        payload_len=len(data) - offset,
    )


def pick_free_tcp_port():
    """Reserve a free ephemeral loopback TCP port."""
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def bind_udp_socket(rcvbuf=1 << 20):
    """Bind an ephemeral UDP socket on loopback."""
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
    except OSError:
        pass
    sock.bind(("127.0.0.1", 0))
    sock.settimeout(2.0)
    return sock, sock.getsockname()[1]


class ServerProcess:
    """Manage an rtspd child process on a dedicated ephemeral TCP port."""

    def __init__(self, rtspd_path, source_path):
        self.rtspd_path = str(rtspd_path)
        self.source_path = str(source_path)
        self.port = None
        self.proc = None
        self.log_file = None

    def __enter__(self):
        last_err = None
        for _ in range(3):
            port = pick_free_tcp_port()
            log_file = tempfile.TemporaryFile(mode="w+b")
            proc = subprocess.Popen(
                [self.rtspd_path, "--port", str(port), "--source", self.source_path],
                stdout=log_file,
                stderr=subprocess.STDOUT,
            )
            deadline = time.monotonic() + 5.0
            ready = False
            while time.monotonic() < deadline:
                if proc.poll() is not None:
                    break
                try:
                    with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                        ready = True
                        break
                except OSError:
                    time.sleep(0.02)
            if ready:
                self.port = port
                self.proc = proc
                self.log_file = log_file
                return self

            log_file.seek(0)
            last_err = log_file.read().decode(errors="replace")
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=3.0)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
            log_file.close()
        raise RuntimeError(f"rtspd failed to start: {last_err}")

    def url(self):
        return f"rtsp://127.0.0.1:{self.port}/live"

    def tail_log(self, max_bytes=4096):
        if self.log_file is None:
            return ""
        self.log_file.seek(0)
        data = self.log_file.read()
        if len(data) > max_bytes:
            data = data[-max_bytes:]
        return data.decode(errors="replace")

    def __exit__(self, exc_type, exc, tb):
        try:
            if exc_type is not None:
                tail = self.tail_log()
                if tail:
                    print("--- rtspd log tail ---\n" + tail, file=sys.stderr)
            if self.proc is not None and self.proc.poll() is None:
                self.proc.terminate()
                try:
                    self.proc.wait(timeout=5.0)
                except subprocess.TimeoutExpired:
                    self.proc.kill()
                    self.proc.wait()
        finally:
            if self.log_file is not None:
                self.log_file.close()
                self.log_file = None


class RtspClient:
    """Minimal RTSP/1.0 TCP client supporting pipelining and header parsing."""

    def __init__(self, host, port, timeout=5.0):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.settimeout(timeout)
        self.buf = b""
        self.cseq = 0
        self.session = ""

    def format_request(self, method, url, headers=None, session_override=None):
        self.cseq += 1
        lines = [f"{method} {url} RTSP/1.0", f"CSeq: {self.cseq}"]
        sess = self.session if session_override is None else session_override
        if sess:
            lines.append(f"Session: {sess}")
        for key, value in (headers or {}).items():
            lines.append(f"{key}: {value}")
        lines += ["", ""]
        return self.cseq, "\r\n".join(lines).encode()

    def send_raw(self, payload):
        self.sock.sendall(payload)

    def read_response(self, timeout=None):
        if timeout is not None:
            self.sock.settimeout(timeout)
        while b"\r\n\r\n" not in self.buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise RuntimeError("RTSP server closed connection unexpectedly")
            self.buf += chunk
        head, _, rest = self.buf.partition(b"\r\n\r\n")
        head_text = head.decode(errors="replace")
        lines = head_text.split("\r\n")
        status_parts = lines[0].split(" ", 2)
        if len(status_parts) < 2 or not status_parts[0].startswith("RTSP/1.0"):
            raise RuntimeError(f"Malformed RTSP status line: {lines[0]!r}")
        status_code = int(status_parts[1])

        headers_out = {}
        for line in lines[1:]:
            key, _, value = line.partition(":")
            headers_out[key.strip().lower()] = value.strip()

        length = int(headers_out.get("content-length", "0"))
        while len(rest) < length:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise RuntimeError("RTSP connection closed mid-body")
            rest += chunk
        body = rest[:length]
        self.buf = rest[length:]

        if status_code == 200 and "session" in headers_out:
            self.session = headers_out["session"].split(";")[0].strip()

        return status_code, lines[0], headers_out, body

    def request(self, method, url, headers=None, session_override=None, timeout=None):
        cseq, payload = self.format_request(
            method, url, headers=headers, session_override=session_override
        )
        self.send_raw(payload)
        code, status_line, hdrs, body = self.read_response(timeout=timeout)
        if hdrs.get("cseq") != str(cseq):
            raise AssertionError(
                f"{method} CSeq mismatch: sent {cseq}, got {hdrs.get('cseq')!r}"
            )
        return code, status_line, hdrs, body

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def parse_rtp_info(headers):
    value = headers.get("rtp-info", "")
    seq = re.search(r"seq=(\d+)", value)
    rtptime = re.search(r"rtptime=(\d+)", value)
    if seq is None or rtptime is None:
        raise AssertionError(f"RTP-Info missing seq or rtptime: {value!r}")
    return int(seq.group(1)), int(rtptime.group(1))


def drain_udp(sock, quiet_timeout=0.25):
    """Read packets until the socket is silent for quiet_timeout seconds."""
    drained = []
    old_timeout = sock.gettimeout()
    sock.settimeout(quiet_timeout)
    try:
        while True:
            try:
                data, _ = sock.recvfrom(65535)
            except socket.timeout:
                break
            pkt = decode_rtp(data)
            if pkt is not None:
                drained.append(pkt)
    finally:
        sock.settimeout(old_timeout)
    return drained


def collect_rtp_for(sock, duration_s):
    """Collect RTP packets for duration_s seconds."""
    packets = []
    deadline = time.monotonic() + duration_s
    while time.monotonic() < deadline:
        rem = max(0.01, min(0.5, deadline - time.monotonic()))
        sock.settimeout(rem)
        try:
            data, _ = sock.recvfrom(65535)
        except socket.timeout:
            continue
        pkt = decode_rtp(data)
        if pkt is not None:
            packets.append(pkt)
    return packets


def assert_stream_invariants(packets, label="stream", min_aus=30, check_multi_pkt=True):
    """Verify seq continuity, single SSRC, PT=96, and 1 marker==1 per AU."""
    if not packets:
        raise AssertionError(f"{label}: received 0 RTP packets")

    ssrcs = {p.ssrc for p in packets}
    if len(ssrcs) != 1:
        raise AssertionError(f"{label}: expected 1 SSRC, saw {ssrcs}")

    bad_pt = [p.pt for p in packets if p.pt != 96]
    if bad_pt:
        raise AssertionError(f"{label}: unexpected payload type {bad_pt[0]}")

    seq_gaps = 0
    for prev, cur in zip(packets, packets[1:]):
        if (prev.seq + 1) % 65536 != cur.seq:
            seq_gaps += 1
    if seq_gaps != 0:
        raise AssertionError(f"{label}: detected {seq_gaps} RTP sequence gap(s)")

    groups = OrderedDict()
    for pkt in packets:
        groups.setdefault(pkt.ts, []).append(pkt)

    if len(groups) < min_aus:
        raise AssertionError(
            f"{label}: expected >= {min_aus} access units, got {len(groups)}"
        )

    if check_multi_pkt:
        max_pkts = max(len(pkts) for pkts in groups.values())
        if max_pkts < 2:
            raise AssertionError(
                f"{label}: expected multi-packet access units, max was {max_pkts}"
            )

    for ts, pkts in groups.items():
        marker_indices = [idx for idx, pkt in enumerate(pkts) if pkt.marker]
        if len(marker_indices) != 1:
            raise AssertionError(
                f"{label}: ts={ts} has {len(marker_indices)} marker(s) across "
                f"{len(pkts)} packet(s); expected exactly 1"
            )
        if marker_indices[0] != len(pkts) - 1:
            raise AssertionError(
                f"{label}: ts={ts} marker at packet {marker_indices[0]} of "
                f"{len(pkts)} (must be last packet of AU)"
            )

    return groups


def run_smoke(srv):
    """Verify full RTSP lifecycle, 406/454/461 rejections, and re-SETUP port switch."""
    url = srv.url()
    track_url = url.rstrip("/") + "/trackID=0"
    udp1, port1 = bind_udp_socket()
    udp2, port2 = bind_udp_socket()
    client = RtspClient("127.0.0.1", srv.port)
    try:
        code, _, hdrs, _ = client.request("OPTIONS", url)
        assert code == 200, f"OPTIONS expected 200, got {code}"
        for method in ("OPTIONS", "DESCRIBE", "SETUP", "PLAY", "PAUSE", "TEARDOWN"):
            assert method in hdrs.get("public", ""), f"Public missing {method}"

        code, _, hdrs, body = client.request(
            "DESCRIBE", url, {"Accept": "application/sdp"}
        )
        assert code == 200, f"DESCRIBE expected 200, got {code}"
        assert "application/sdp" in hdrs.get("content-type", ""), "missing sdp content-type"
        assert int(hdrs.get("content-length", "0")) == len(body), "Content-Length mismatch"
        sdp = body.decode()
        assert "m=video 0 RTP/AVP 96" in sdp, "SDP missing video media line"
        assert "profile-level-id=4D401F" in sdp, f"SDP unexpected profile: {sdp}"
        assert "sprop-parameter-sets=" in sdp, "SDP missing sprop-parameter-sets"
        assert "a=x-dimensions:1280,720" in sdp, "SDP missing 1280x720 dimensions"
        assert "a=framerate:30" in sdp, "SDP missing framerate 30"

        code, _, _, _ = client.request("DESCRIBE", url, {"Accept": "text/plain"})
        assert code == 406, f"bad Accept expected 406, got {code}"

        for bad_transport in (
            "RTP/AVP;unicast;client_port=0-1",
            "RTP/AVP;unicast;client_port=0",
            "RTP/AVP/TCP;unicast;interleaved=0-1",
        ):
            code, _, _, _ = client.request(
                "SETUP", track_url, {"Transport": bad_transport}
            )
            assert code == 461, f"{bad_transport} expected 461, got {code}"

        code, _, hdrs, _ = client.request(
            "SETUP",
            track_url,
            {"Transport": f"RTP/AVP;unicast;client_port={port1}-{port1 + 1}"},
        )
        assert code == 200 and client.session, "SETUP failed to establish session"
        assert f"client_port={port1}-{port1 + 1}" in hdrs.get("transport", "")
        assert "ssrc=" in hdrs.get("transport", "")

        code, _, _, _ = client.request(
            "PLAY", url, session_override="0000000000000000"
        )
        assert code == 454, f"stale session expected 454, got {code}"

        code, _, hdrs, _ = client.request("PLAY", url)
        assert code == 200, f"PLAY expected 200, got {code}"
        parse_rtp_info(hdrs)

        pkts1 = collect_rtp_for(udp1, 0.8)
        assert len(pkts1) >= 10, f"expected RTP packets on port {port1}, got {len(pkts1)}"

        # Re-SETUP onto a new UDP port and confirm delivery switches ports.
        code, _, hdrs, _ = client.request(
            "SETUP",
            track_url,
            {"Transport": f"RTP/AVP;unicast;client_port={port2}-{port2 + 1}"},
        )
        assert code == 200, f"re-SETUP expected 200, got {code}"
        drain_udp(udp1, 0.15)

        code, _, hdrs, _ = client.request("PLAY", url)
        assert code == 200, f"PLAY after re-SETUP expected 200, got {code}"
        parse_rtp_info(hdrs)
        pkts2 = collect_rtp_for(udp2, 0.8)
        stray1 = drain_udp(udp1, 0.1)
        assert len(pkts2) >= 10, f"expected RTP on new port {port2}, got {len(pkts2)}"
        assert len(stray1) == 0, f"old port {port1} still got {len(stray1)} packets"

        code, _, _, _ = client.request("TEARDOWN", url)
        assert code == 200, f"TEARDOWN expected 200, got {code}"
        print(
            f"OK: smoke lifecycle passed (port1={len(pkts1)} pkts, re-SETUP port2={len(pkts2)} pkts)"
        )
    finally:
        client.close()
        udp1.close()
        udp2.close()


def run_resume(srv):
    """Execute tools/test_resume.py against the spawned rtspd server."""
    repo_root = pathlib.Path(__file__).resolve().parent.parent
    script = repo_root / "tools" / "test_resume.py"
    subprocess.run(
        [sys.executable, str(script), "--url", srv.url()],
        check=True,
    )


def run_marker(srv):
    """Assert every access unit carries exactly one marker=1 on its final packet."""
    url = srv.url()
    track_url = url.rstrip("/") + "/trackID=0"
    udp, port = bind_udp_socket()
    client = RtspClient("127.0.0.1", srv.port)
    try:
        assert client.request("OPTIONS", url)[0] == 200
        assert client.request("DESCRIBE", url, {"Accept": "application/sdp"})[0] == 200
        assert client.request(
            "SETUP",
            track_url,
            {"Transport": f"RTP/AVP;unicast;client_port={port}-{port + 1}"},
        )[0] == 200
        code, _, hdrs, _ = client.request("PLAY", url)
        assert code == 200
        parse_rtp_info(hdrs)

        pkts = collect_rtp_for(udp, 2.5)
        assert client.request("PAUSE", url)[0] == 200
        pkts.extend(drain_udp(udp, 0.25))

        groups = assert_stream_invariants(pkts, label="marker_invariant", min_aus=50)
        ts_list = list(groups.keys())
        for prev_ts, cur_ts in zip(ts_list, ts_list[1:]):
            delta = (cur_ts - prev_ts) % (1 << 32)
            assert delta == 3000, f"expected 30fps increment 3000 ticks, got {delta}"

        assert client.request("TEARDOWN", url)[0] == 200
        print(
            f"OK: marker invariant passed ({len(pkts)} packets across {len(groups)} AUs, 1 marker/AU)"
        )
    finally:
        client.close()
        udp.close()


def run_pause_play_race(srv):
    """Pipeline PAUSE immediately followed by PLAY (no sleep) across 10 cycles."""
    url = srv.url()
    track_url = url.rstrip("/") + "/trackID=0"
    udp, port = bind_udp_socket()
    client = RtspClient("127.0.0.1", srv.port, timeout=3.0)
    try:
        assert client.request("OPTIONS", url)[0] == 200
        assert client.request("DESCRIBE", url, {"Accept": "application/sdp"})[0] == 200
        assert client.request(
            "SETUP",
            track_url,
            {"Transport": f"RTP/AVP;unicast;client_port={port}-{port + 1}"},
        )[0] == 200
        code, _, hdrs, _ = client.request("PLAY", url)
        assert code == 200
        seq_prev, ts_prev = parse_rtp_info(hdrs)

        # Wait for the first RTP packet so the pump thread is active.
        udp.settimeout(2.0)
        data, _ = udp.recvfrom(65535)
        assert decode_rtp(data) is not None, "expected initial RTP packet before race loop"

        for cycle in range(10):
            cseq_pause, req_pause = client.format_request("PAUSE", url)
            cseq_play, req_play = client.format_request("PLAY", url)

            t_start = time.monotonic()
            # Pipeline PAUSE + PLAY back-to-back without waiting or sleeping.
            client.send_raw(req_pause + req_play)

            code_p, _, hdrs_p, _ = client.read_response(timeout=3.0)
            assert code_p == 200 and hdrs_p.get("cseq") == str(cseq_pause), (
                f"cycle {cycle}: bad PAUSE reply {code_p} cseq={hdrs_p.get('cseq')}"
            )

            code_r, _, hdrs_r, _ = client.read_response(timeout=3.0)
            elapsed = time.monotonic() - t_start
            assert code_r == 200 and hdrs_r.get("cseq") == str(cseq_play), (
                f"cycle {cycle}: bad PLAY reply {code_r} cseq={hdrs_r.get('cseq')}"
            )
            assert elapsed < 3.0, f"cycle {cycle}: PLAY response took {elapsed:.2f}s"

            seq_cur, ts_cur = parse_rtp_info(hdrs_r)
            assert ts_cur >= ts_prev, (
                f"cycle {cycle}: rtptime regressed {ts_prev} -> {ts_cur}"
            )
            seq_prev, ts_prev = seq_cur, ts_cur

            # Wait for the first packet emitted by the resumed PLAY without sleeping.
            udp.settimeout(2.0)
            pkt = None
            pkt_deadline = time.monotonic() + 2.0
            while time.monotonic() < pkt_deadline:
                pkt_data, _ = udp.recvfrom(65535)
                cand = decode_rtp(pkt_data)
                if cand is not None and ((cand.seq - seq_cur) % 65536) < 1000:
                    pkt = cand
                    break
            assert pkt is not None, f"cycle {cycle}: pump failed to emit RTP after resumed PLAY"

        assert client.request("TEARDOWN", url, timeout=3.0)[0] == 200
        print(
            f"OK: pipelined PAUSE->PLAY race passed across 10 cycles (final seq={seq_prev}, ts={ts_prev})"
        )
    finally:
        client.close()
        udp.close()


def run_dual_clients(srv):
    """Run two concurrent RTSP clients for 3s and verify independent fair delivery."""
    url = srv.url()
    track_url = url.rstrip("/") + "/trackID=0"
    barrier = threading.Barrier(2)
    results = {}
    errors = []

    def worker(name):
        udp, port = bind_udp_socket()
        client = RtspClient("127.0.0.1", srv.port)
        try:
            assert client.request("OPTIONS", url)[0] == 200
            assert client.request("DESCRIBE", url, {"Accept": "application/sdp"})[0] == 200
            assert client.request(
                "SETUP",
                track_url,
                {"Transport": f"RTP/AVP;unicast;client_port={port}-{port + 1}"},
            )[0] == 200

            barrier.wait(timeout=5.0)
            code, _, hdrs, _ = client.request("PLAY", url)
            assert code == 200
            parse_rtp_info(hdrs)

            pkts = collect_rtp_for(udp, 3.0)
            assert client.request("PAUSE", url)[0] == 200
            pkts.extend(drain_udp(udp, 0.25))
            assert client.request("TEARDOWN", url)[0] == 200

            groups = assert_stream_invariants(pkts, label=f"client_{name}", min_aus=70)
            au_sigs = [
                (len(au_pkts), sum(p.payload_len for p in au_pkts))
                for au_pkts in groups.values()
            ]
            results[name] = {
                "packets": len(pkts),
                "aus": len(groups),
                "ssrc": pkts[0].ssrc,
                "sigs": au_sigs,
            }
        except Exception as exc:
            errors.append((name, exc))
        finally:
            client.close()
            udp.close()

    t1 = threading.Thread(target=worker, args=("A",))
    t2 = threading.Thread(target=worker, args=("B",))
    t1.start()
    t2.start()
    t1.join(timeout=15.0)
    t2.join(timeout=15.0)

    if errors:
        name, exc = errors[0]
        raise AssertionError(f"client {name} failed: {exc}") from exc

    a = results["A"]
    b = results["B"]
    assert a["ssrc"] != b["ssrc"], "concurrent sessions must have distinct SSRCs"

    max_aus = max(a["aus"], b["aus"])
    min_aus = min(a["aus"], b["aus"])
    delta_ratio = abs(a["aus"] - b["aus"]) / float(max_aus)
    assert delta_ratio < 0.05, (
        f"dual client AU delta too high: A={a['aus']}, B={b['aus']} "
        f"({delta_ratio * 100.0:.2f}% >= 5%)"
    )
    assert a["sigs"][0][1] > 10000 and b["sigs"][0][1] > 10000, (
        f"expected both clients to start at IDR frame 0, got {a['sigs'][0]} vs {b['sigs'][0]}"
    )
    assert a["sigs"][:min_aus] == b["sigs"][:min_aus], (
        "concurrent clients received divergent AU byte/packet sequences (cursor shared?)"
    )
    print(
        f"OK: dual concurrent clients passed (A={a['aus']} AUs/{a['packets']} pkts, "
        f"B={b['aus']} AUs/{b['packets']} pkts, delta={delta_ratio * 100.0:.2f}%)"
    )


def run_long_playback(srv):
    """Passively receive RTP for >=63s without RTSP requests; verify no 60s timeout."""
    url = srv.url()
    track_url = url.rstrip("/") + "/trackID=0"
    udp, port = bind_udp_socket(rcvbuf=2 << 20)
    client = RtspClient("127.0.0.1", srv.port)
    try:
        assert client.request("OPTIONS", url)[0] == 200
        assert client.request("DESCRIBE", url, {"Accept": "application/sdp"})[0] == 200
        assert client.request(
            "SETUP",
            track_url,
            {"Transport": f"RTP/AVP;unicast;client_port={port}-{port + 1}"},
        )[0] == 200
        code, _, hdrs, _ = client.request("PLAY", url)
        assert code == 200
        parse_rtp_info(hdrs)

        duration_s = 63.0
        t0 = time.monotonic()
        deadline = t0 + duration_s
        total_packets = 0
        packets_after_61s = 0
        last_pkt_at = None
        last_pkt_elapsed = 0.0
        max_gap_s = 0.0
        prev_seq = None
        seq_gaps = 0

        while True:
            now = time.monotonic()
            if now >= deadline:
                break
            udp.settimeout(min(1.0, max(0.05, deadline - now)))
            try:
                data, _ = udp.recvfrom(65535)
            except socket.timeout:
                continue
            pkt = decode_rtp(data)
            if pkt is None:
                continue

            recv_now = time.monotonic()
            elapsed = recv_now - t0
            total_packets += 1
            if elapsed >= 61.0:
                packets_after_61s += 1
            if last_pkt_at is not None:
                gap = recv_now - last_pkt_at
                if gap > max_gap_s:
                    max_gap_s = gap
            last_pkt_at = recv_now
            last_pkt_elapsed = elapsed

            if prev_seq is not None and (prev_seq + 1) % 65536 != pkt.seq:
                seq_gaps += 1
            prev_seq = pkt.seq

        # Exact FU-A packet count varies slightly across libx264 builds (~12.6k-16k over 63s at 1.5 Mbps).
        assert total_packets >= 10000, f"expected >= 10000 packets, got {total_packets}"
        assert packets_after_61s >= 200, (
            f"stream stopped around 60s idle timeout: packets_after_61s={packets_after_61s}, "
            f"last_packet_at={last_pkt_elapsed:.2f}s"
        )
        assert last_pkt_elapsed >= 62.0, (
            f"last RTP packet arrived at {last_pkt_elapsed:.2f}s (< 62.0s)"
        )
        assert max_gap_s < 2.0, f"stall detected during playback: max_gap={max_gap_s:.2f}s"
        assert seq_gaps == 0, f"detected {seq_gaps} RTP sequence gap(s)"

        # Control socket must remain alive after 63s of passive playback.
        code, _, _, _ = client.request("TEARDOWN", url)
        assert code == 200, f"TEARDOWN after 63s expected 200, got {code}"

        print(
            f"OK: passive playback >60s passed (total={total_packets} pkts, "
            f"after_61s={packets_after_61s}, last={last_pkt_elapsed:.2f}s, "
            f"max_gap={max_gap_s:.3f}s)"
        )
    finally:
        client.close()
        udp.close()


CASES = {
    "smoke": run_smoke,
    "resume": run_resume,
    "marker": run_marker,
    "pause_play_race": run_pause_play_race,
    "dual_clients": run_dual_clients,
    "long_playback": run_long_playback,
}


@contextmanager
def ensure_source(source_path):
    """Yield source_path if present, or synthesize a matching 720p Annex-B stream."""
    path = pathlib.Path(source_path)
    if path.is_file():
        yield str(path)
        return

    ffmpeg = shutil.which("ffmpeg")
    if ffmpeg is None:
        raise FileNotFoundError(
            f"Sample {source_path} not found and ffmpeg unavailable; run tools/gen_samples.sh"
        )

    tmp_fd, tmp_name = tempfile.mkstemp(prefix="rtsp_sample_", suffix=".h264")
    os.close(tmp_fd)
    try:
        subprocess.run(
            [
                ffmpeg,
                "-hide_banner",
                "-loglevel",
                "error",
                "-y",
                "-f",
                "lavfi",
                "-i",
                "testsrc2=size=1280x720:rate=30:duration=10",
                "-vf",
                "hue=H=2*PI*t/8",
                "-c:v",
                "libx264",
                "-preset",
                "veryfast",
                "-tune",
                "zerolatency",
                "-profile:v",
                "main",
                "-level",
                "3.1",
                "-pix_fmt",
                "yuv420p",
                "-x264-params",
                "keyint=30:min-keyint=30:scenecut=0:bframes=0:repeat-headers=1",
                "-b:v",
                "1500k",
                "-maxrate",
                "1500k",
                "-bufsize",
                "3000k",
                "-f",
                "h264",
                tmp_name,
            ],
            check=True,
        )
        yield tmp_name
    finally:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rtspd", required=True, help="Path to rtspd executable")
    ap.add_argument("--source", required=True, help="Path to H.264 Annex-B sample")
    ap.add_argument(
        "--case",
        choices=sorted(CASES.keys()),
        required=True,
        help="Behavioral test case to run",
    )
    args = ap.parse_args()

    with ensure_source(args.source) as source_file:
        with ServerProcess(args.rtspd, source_file) as srv:
            CASES[args.case](srv)
    return 0


if __name__ == "__main__":
    sys.exit(main())
