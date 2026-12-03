import concurrent.futures
import hashlib
import json
from pathlib import Path
import secrets
import subprocess
import sys
import time
from urllib.error import HTTPError
from urllib.request import Request, urlopen


BASE = sys.argv[1]
SOCKET = sys.argv[2]
MEDIA_ROOT = Path(sys.argv[3])
assert BASE == "http://127.0.0.1:18082" and Path(SOCKET).parent == MEDIA_ROOT.parent
assert MEDIA_ROOT.parent.name.startswith("sv-auth-db-")


def sql(statement):
    return subprocess.check_output(
        ["mysql", "--no-defaults", "-uroot", "--socket=" + SOCKET, "-BN", "shortvideo", "-e", statement],
        text=True,
    ).strip()


def api(path, method="GET", body=None, access=None, expected=200):
    headers = {"Content-Type": "application/json"} if isinstance(body, dict) else {}
    if access:
        headers["Authorization"] = f"Bearer {access}"
    if isinstance(body, dict):
        body = json.dumps(body).encode()
    request = Request(BASE + path, data=body, headers=headers, method=method)
    try:
        response = urlopen(request, timeout=10)
    except HTTPError as error:
        response = error
    with response:
        data = response.read()
        assert response.status == expected, (path, response.status, expected, data[:200])
        if response.headers.get("Content-Type", "").startswith("application/json"):
            return json.loads(data), response.headers
        return data, response.headers


def hashed(token):
    return hashlib.sha256(token.encode()).hexdigest()


credentials = {"username": "dual_" + secrets.token_hex(6), "password": secrets.token_hex(16)}
register, _ = api("/api/auth/register", "POST", credentials, expected=201)
user = register["id"]
assert set(register) == {"id"}
api("/api/auth/register", "POST", credentials, expected=409)
api("/api/auth/login", "POST", {**credentials, "password": "wrong-password"}, expected=401)
pair, headers = api("/api/auth/login", "POST", credentials)
access, refresh = pair["access_token"], pair["refresh_token"]
assert headers["Cache-Control"] == "no-store"
assert pair["token"] == access and pair["expires_in"] == pair["access_expires_in"] == 4
assert pair["refresh_expires_in"] == 60
assert access.startswith("a_") and refresh.startswith("r_") and len(access) == len(refresh) == 66
session = sql(f"SELECT session_hash FROM session_tokens WHERE access_hash='{hashed(access)}'")
assert session and len(session) == 64
assert sql(f"SELECT refresh_hash FROM session_tokens WHERE session_hash='{session}'") == hashed(refresh)
assert api("/api/me", access=access)[0]["name"] == credentials["username"]
api("/api/me", access=refresh, expected=401)
api("/api/auth/refresh", "POST", {"refresh_token": access}, expected=401)
api("/api/auth/refresh", "POST", {}, expected=400)
api("/api/auth/refresh", "POST", b"{", expected=400)

video = int(sql(f"INSERT INTO videos(user_id,original_name,upload_bytes,state,manifest_key) "
                f"VALUES({user},'auth media',1,'READY',''); SELECT LAST_INSERT_ID()"))
sql(f"UPDATE videos SET manifest_key='{video}/v1/master.m3u8' WHERE id={video}")
directory = MEDIA_ROOT / "published" / str(video) / "v1"
directory.mkdir(parents=True)
playlist = b"#EXTM3U\n#EXT-X-ENDLIST\n"
(directory / "master.m3u8").write_bytes(playlist)
url = api(f"/api/videos/{video}/playback", access=access)[0]["url"]
media = url.removeprefix(BASE)
assert api(media)[0] == playlist

time.sleep(4.4)
api("/api/me", access=access, expected=401)
assert api(media)[0] == playlist
rotated, _ = api("/api/auth/refresh", "POST", {"refresh_token": refresh})
access2, refresh2 = rotated["access_token"], rotated["refresh_token"]
assert access2 != access and refresh2 != refresh and 0 < rotated["refresh_expires_in"] < 60
assert sql(f"SELECT session_hash FROM session_tokens WHERE access_hash='{hashed(access2)}'") == session
api("/api/auth/refresh", "POST", {"refresh_token": refresh}, expected=401)
assert api("/api/me", access=access2)[0]["name"] == credentials["username"]
assert api(media)[0] == playlist


def concurrent_refresh():
    request = Request(BASE + "/api/auth/refresh", method="POST",
                      data=json.dumps({"refresh_token": refresh2}).encode(),
                      headers={"Content-Type": "application/json"})
    try:
        with urlopen(request, timeout=10) as response:
            return response.status, json.load(response)
    except HTTPError as error:
        return error.code, None


with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
    results = list(pool.map(lambda _: concurrent_refresh(), range(2)))
assert sorted(status for status, _ in results) == [200, 401]
winner = next(pair for status, pair in results if status == 200)
api("/api/me", access=access2, expected=401)
api("/api/me", access=winner["access_token"])
assert api(media)[0] == playlist
sql(f"UPDATE session_tokens SET access_expires_at=NOW() WHERE session_hash='{session}'")
api("/api/auth/logout", "POST", {"refresh_token": winner["refresh_token"]})
api("/api/auth/logout", "POST", {"refresh_token": winner["refresh_token"]})
api("/api/me", access=winner["access_token"], expected=401)
api("/api/auth/refresh", "POST", {"refresh_token": winner["refresh_token"]}, expected=401)
api(media, expected=401)
assert sql(f"SELECT COUNT(*) FROM session_tokens WHERE session_hash='{session}'") == "0"

second, _ = api("/api/auth/login", "POST", credentials)
sql(f"UPDATE sessions s JOIN session_tokens t ON s.token_hash=t.session_hash "
    f"SET s.expires_at=NOW() WHERE t.refresh_hash='{hashed(second['refresh_token'])}'")
api("/api/auth/refresh", "POST", {"refresh_token": second["refresh_token"]}, expected=401)
api("/api/me", access=second["access_token"], expected=401)

legacy = secrets.token_hex(32)
sql(f"INSERT INTO sessions VALUES('{hashed(legacy)}',{user},TIMESTAMPADD(MINUTE,1,NOW()))")
api("/api/me", access=legacy)
api("/api/auth/logout", "POST", access=legacy)
api("/api/me", access=legacy, expected=401)
print("PASS: register, login, token types, hashed storage, expiry, atomic rotation, concurrency, HLS continuity, logout, legacy session")
