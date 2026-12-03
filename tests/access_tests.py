#!/usr/bin/env python3
"""Real-server tests: sessions, ownership, atomic quota reservation and sequential keep-alive."""
import concurrent.futures
import http.client
import json
import secrets
import sys
import urllib.parse

base = urllib.parse.urlsplit(sys.argv[1])
host, port = base.hostname, base.port or 80


def call(method,path,token="",data=None,headers=None):
    c = http.client.HTTPConnection(host,port,timeout=30)
    h = dict(headers or {})
    if method == "POST" and path == "/api/videos":
        h.setdefault("X-Category", "life")
    if token:
        h["Authorization"] = "Bearer " + token
    body = None
    if data is not None:
        body = json.dumps(data).encode()
        h["Content-Type"] = "application/json"
    try:
        c.request(method,path,body,h)
        r = c.getresponse()
        return r.status,json.loads(r.read())
    finally:
        c.close()


def account():
    credentials = {"username":"access_"+secrets.token_hex(5),"password":secrets.token_hex(16)}
    assert call("POST","/api/auth/register",data=credentials)[0] == 201
    assert call("POST","/api/auth/register",data=credentials)[0] == 409
    wrong = dict(credentials,password="incorrect-password")
    assert call("POST","/api/auth/login",data=wrong)[0] == 401
    status, result = call("POST","/api/auth/login",data=credentials)
    assert status == 200
    return result["token"]


a,b = account(),account()
assert call("GET","/api/me")[0] == 401
status, me = call("GET","/api/me",a)
assert status == 200 and int(me["reserved_bytes"]) == 0
quota, maximum = int(me["quota_bytes"]),int(me["max_upload_bytes"])
assert quota > 0
# Reserve the account's entire logical capacity without uploading fake huge files.
reservations = []
remaining = quota
while remaining:
    amount = min(remaining,maximum)
    status,result = call("POST","/api/videos",a,headers={"X-File-Name":"quota.bin","X-File-Size":str(amount)})
    assert status == 201, result
    reservations.append(result["id"])
    remaining -= amount
assert call("POST","/api/videos",a,headers={"X-File-Name":"overflow.bin","X-File-Size":"1"})[0] == 409
video = reservations[0]
for path,method in [(f"/api/videos/{video}","GET"),(f"/api/videos/{video}/playback","GET"),
                    (f"/api/videos/{video}/complete","POST"),(f"/api/videos/{video}/cancel","POST")]:
    assert call(method,path,b)[0] == 404
assert call("PUT",f"/api/videos/{video}/upload",b,headers={"Content-Length":str(min(quota,maximum))})[0] == 404
for video in reservations:
    assert call("POST",f"/api/videos/{video}/cancel",a)[0] == 200
    assert call("POST",f"/api/videos/{video}/cancel",a)[0] == 200
assert int(call("GET","/api/me",a)[1]["reserved_bytes"]) == 0

# Concurrent creations together cannot exceed quota; no physical media is allocated.
amount = min(maximum,quota)
def reserve(_):
    return call("POST","/api/videos",a,headers={"X-File-Name":"race.bin","X-File-Size":str(amount)})
with concurrent.futures.ThreadPoolExecutor(max_workers=8) as executor:
    results = list(executor.map(reserve,range(8)))
assert all(s in (201,409) for s,_ in results)
accepted = [r["id"] for s,r in results if s == 201]
assert len(accepted)*amount <= quota
assert int(call("GET","/api/me",a)[1]["reserved_bytes"]) == len(accepted)*amount
for video in accepted:
    assert call("POST",f"/api/videos/{video}/cancel",a)[0] == 200

# Inspect the actual socket, so implicit reconnection cannot masquerade as keep-alive.
c = http.client.HTTPConnection(host,port,timeout=30)
first_socket = None
for index in range(3):
    c.request("GET","/healthz")
    r = c.getresponse()
    assert r.status == 200 and r.getheader("Connection") == "keep-alive"
    assert json.loads(r.read())["ok"]
    assert c.sock is not None
    if index == 0:
        first_socket = c.sock
    else:
        assert c.sock is first_socket
c.request("GET","/healthz",headers={"Connection":"close"})
r = c.getresponse()
assert r.getheader("Connection") == "close"
r.read()
c.close()
assert call("POST","/api/auth/logout",a)[0] == 200
assert call("GET","/api/me",a)[0] == 401
print("PASS: ownership, quota, cancel idempotency, session revocation, keep-alive")
