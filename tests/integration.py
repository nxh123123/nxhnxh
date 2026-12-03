#!/usr/bin/env python3
"""Run against a separately started server + Worker + MySQL. Uses only Python's standard library."""
import argparse
import concurrent.futures
import hashlib
import http.client
import json
import pathlib
import socket
import subprocess
import tempfile
import time
import urllib.parse
import secrets

parser = argparse.ArgumentParser()
parser.add_argument("base", help="http://host:8080")
parser.add_argument("video", type=pathlib.Path)
parser.add_argument("--timeout", type=int, default=600)
parser.add_argument("--min-variants", type=int, default=1)
parser.add_argument("--ffprobe", help="optional local ffprobe executable; checks each TS starts with a keyframe")
args = parser.parse_args()
base = urllib.parse.urlsplit(args.base)
assert base.scheme == "http" and not base.path.rstrip("/")
host, port = base.hostname, base.port or 80
size = args.video.stat().st_size
assert size > 1024
token = ""


def request(method, path, body=None, headers=None):
    c = http.client.HTTPConnection(host, port, timeout=30)
    try:
        headers = dict(headers or {})
        if method == "POST" and path == "/api/videos":
            headers.setdefault("X-Category", "life")
        if token and not path.startswith("/media/"):
            headers.setdefault("Authorization", "Bearer " + token)
        c.request(method, path, body=body, headers=headers)
        r = c.getresponse()
        return r.status, dict((k.lower(), v) for k, v in r.getheaders()), r.read()
    finally:
        c.close()


def api(method, path, expected=200, headers=None):
    status, _, body = request(method, path, headers=headers)
    assert status == expected, (status, body[:300])
    return json.loads(body)


def create():
    return api("POST", "/api/videos", 201, {"X-File-Name": "integration.mp4", "X-File-Size": str(size)})["id"]


def upload(video_id):
    c = http.client.HTTPConnection(host, port, timeout=60)
    try:
        c.putrequest("PUT", f"/api/videos/{video_id}/upload")
        c.putheader("Content-Length", str(size))
        c.putheader("Authorization", "Bearer " + token)
        c.endheaders()
        with args.video.open("rb") as file:
            while chunk := file.read(16384):
                c.send(chunk)
        r = c.getresponse()
        body = r.read()
        assert r.status == 202, (r.status, body[:300])
    finally:
        c.close()


assert api("GET", "/healthz")["ok"] is True
credentials = json.dumps({"username":"it_"+secrets.token_hex(6),"password":secrets.token_hex(16)}).encode()
status, _, _ = request("POST","/api/auth/register",credentials,{"Content-Type":"application/json"})
assert status == 201
status, _, login = request("POST","/api/auth/login",credentials,{"Content-Type":"application/json"})
assert status == 200
token = json.loads(login)["token"]
video_id = create()
assert api("GET", f"/api/videos/{video_id}")["state"] == "UPLOADING"
api("GET", f"/api/videos/{video_id}/playback", 409)

# Start a partial upload, wait for its exclusive lock by observing a second request's 409.
partial = socket.create_connection((host, port), timeout=10)
partial.sendall((f"PUT /api/videos/{video_id}/upload HTTP/1.1\r\nHost: test\r\n"
                 f"Authorization: Bearer {token}\r\nContent-Length: {size}\r\n\r\n").encode() + b"x")
time.sleep(0.3)
status, _, _ = request("PUT", f"/api/videos/{video_id}/upload", headers={"Content-Length": str(size)})
assert status == 409, status
partial.close()
time.sleep(0.5)
# Retry from byte zero; this is intentionally not resumable upload.
upload(video_id)
api("POST", f"/api/videos/{video_id}/complete")  # Idempotent; no second job is inserted.
deadline = time.monotonic() + args.timeout
while True:
    metadata = api("GET", f"/api/videos/{video_id}")
    state = metadata["state"]
    if state == "FAILED":
        raise AssertionError(metadata)
    if state == "READY":
        break
    assert time.monotonic() < deadline, metadata
    time.sleep(1)
assert int(metadata["upload_bytes"]) == size
playback = api("GET", f"/api/videos/{video_id}/playback")
play_url = urllib.parse.urlsplit(playback["url"])
assert play_url.hostname == host and (play_url.port or 80) == port, "public_base_url differs from test base"
master_path = play_url.path
status, headers, master = request("GET", master_path)
assert status == 200 and "mpegurl" in headers["content-type"]
assert master.startswith(b"#EXTM3U")
variants = [line.strip() for line in master.decode().splitlines() if line.strip() and not line.startswith("#")]
assert len(variants) >= args.min_variants, variants
segment_paths = []
variant_durations = []
keyframe_times = []
with tempfile.TemporaryDirectory(prefix="sv-check-") as temporary:
    for i, variant in enumerate(variants):
        path = urllib.parse.urljoin(master_path, variant)
        status, _, data = request("GET", path)
        assert status == 200 and b"#EXT-X-ENDLIST" in data
        durations, starts, start = [], [], 0.0
        for line in data.decode().splitlines():
            if line.startswith("#EXTINF:"):
                duration = float(line[8:].split(",")[0])
                assert 0 < duration <= 4.2
                durations.append(duration)
            elif line and not line.startswith("#"):
                segment = urllib.parse.urljoin(path, line)
                segment_paths.append(segment)
                status, _, content = request("GET", segment)
                assert status == 200 and content
                if args.ffprobe:
                    local = pathlib.Path(temporary) / "segment.ts"
                    local.write_bytes(content)
                    result = subprocess.run([args.ffprobe, "-v", "error", "-select_streams", "v:0",
                        "-show_frames", "-show_entries", "frame=key_frame,best_effort_timestamp_time",
                        "-of", "json", str(local)], check=True, capture_output=True, timeout=30)
                    frames = json.loads(result.stdout)["frames"]
                    assert frames and frames[0]["key_frame"] == 1
                    starts.append(float(frames[0]["best_effort_timestamp_time"]))
                start += durations[-1]
        assert durations
        variant_durations.append(durations)
        keyframe_times.append(starts)
for durations in variant_durations[1:]:
    assert len(durations) == len(variant_durations[0])
    assert all(abs(a - b) <= 0.08 for a, b in zip(durations, variant_durations[0]))
if args.ffprobe:
    for starts in keyframe_times[1:]:
        assert len(starts) == len(keyframe_times[0])
        assert all(abs(a - b) <= 0.08 for a, b in zip(starts, keyframe_times[0]))

segment = segment_paths[0]
status, headers, content = request("GET", segment)
length = len(content)
assert status == 200 and int(headers["content-length"]) == length
status, head_headers, body = request("HEAD", segment)
assert status == 200 and body == b"" and int(head_headers["content-length"]) == length
for value, expected in [("bytes=0-99", content[:100]), ("bytes=-100", content[-100:]), ("bytes=100-", content[100:])]:
    status, headers, part = request("GET", segment, headers={"Range": value})
    assert status == 206 and part == expected
    assert headers["content-range"].endswith("/" + str(length))
status, headers, _ = request("GET", segment, headers={"Range": f"bytes={length}-"})
assert status == 416 and headers["content-range"] == f"bytes */{length}"
assert request("GET", "/media/../config/server.conf")[0] == 400
assert request("GET", "/media/%2e%2e/config/server.conf")[0] == 400
assert request("GET", master_path.rsplit('/',1)[0] + "/missing.ts")[0] == 404

# Duplicate framing headers are rejected. A complete request survives a TCP write-half-close.
for raw, expected in [
    (b"GET /healthz HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\nContent-Length: 0\r\n\r\n", 400),
    (b"GET /healthz HTTP/1.1\r\nHost: x\r\n\r\n", 200),
]:
    with socket.create_connection((host, port), timeout=10) as sock:
        sock.sendall(raw)
        sock.shutdown(socket.SHUT_WR)
        reply = b""
        while chunk := sock.recv(4096):
            reply += chunk
        assert reply.startswith(f"HTTP/1.1 {expected} ".encode()), reply[:200]

slow = socket.create_connection((host, port), timeout=10)
slow.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
slow.sendall(f"GET {segment} HTTP/1.1\r\nHost: test\r\n\r\n".encode())
with concurrent.futures.ThreadPoolExecutor(max_workers=8) as executor:
    results = list(executor.map(lambda _: request("GET", segment), range(24)))
    assert all(status == 200 and hashlib.sha256(data).digest() == hashlib.sha256(content).digest()
               for status, _, data in results)
    assert api("GET", "/healthz")["ok"] is True
slow.close()
print(f"PASS video={video_id}, variants={len(variants)}, segments={len(segment_paths)}")
print("playback:", playback["url"])
api("POST","/api/auth/logout")
assert request("GET",master_path)[0] == 401
