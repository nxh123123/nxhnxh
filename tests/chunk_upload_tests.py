#!/usr/bin/env python3
"""Destructive fault tests ONLY against the dedicated shortvideo_upload_test instance."""
import concurrent.futures
import hashlib
import http.client
import json
import os
import pathlib
import secrets
import signal
import socket
import subprocess
import sys
import time

root = pathlib.Path(__file__).resolve().parents[1]
config_path = root / 'config/upload-test.conf'
cfg = dict(line.split('=', 1) for line in config_path.read_text().splitlines() if '=' in line and not line.startswith('#'))
assert cfg['mysql_database'] == 'shortvideo_upload_test' and cfg['listen_port'] == '18080'
data = pathlib.Path(cfg['data_root'])
assert data == pathlib.Path('/home/niexihang/upload-test-data')
base = '/api/videos'

def sql(statement):
    env = dict(os.environ, MYSQL_PWD=cfg['mysql_password'])
    return subprocess.run(['mysql','-h',cfg.get('mysql_host','127.0.0.1'),'-u',cfg.get('mysql_user','shortvideo'),
                           '-N','--batch',cfg['mysql_database'],'-e',statement],env=env,capture_output=True,text=True,check=True).stdout.strip()

def call(method,path,token='',body=None,headers=None,expected=200):
    h = dict(headers or {})
    if token: h['Authorization']='Bearer '+token
    c = http.client.HTTPConnection('127.0.0.1',18080,timeout=60)
    try:
        try:
            c.request(method,path,body,h)
        except (BrokenPipeError,ConnectionResetError):
            # An endpoint may reject the headers before a large invalid body is sent.
            pass
        r=c.getresponse(); payload=r.read()
        assert r.status == expected,(method,path,r.status,payload[:400])
        return json.loads(payload)
    finally: c.close()

def retry_call(*args,**kwargs):
    for attempt in range(50):
        try: return call(*args,**kwargs)
        except AssertionError as e:
            if ', 409,' not in str(e): raise
            time.sleep(.05)
    raise AssertionError('lock remained busy')

def account():
    name='chunk_'+secrets.token_hex(5);password=secrets.token_hex(12)
    body=json.dumps(dict(username=name,password=password))
    call('POST','/api/auth/register',body=body,expected=201)
    token=call('POST','/api/auth/login',body=body)['token']
    uid=int(call('GET','/api/me',token)['id'])
    return token,uid

def create(token,content,key=None,digest=None):
    headers={'X-File-Name':'test.bin','X-File-Size':str(len(content)),'X-Category':'game',
             'X-File-SHA256':digest or hashlib.sha256(content).hexdigest(),'X-Upload-Key':key or secrets.token_hex(16)}
    return retry_call('POST',base,token,headers=headers,expected=201)

def put(token,id,n,content,expected=201,digest=None):
    return call('PUT',f'{base}/{id}/parts/{n}',token,content,
                {'X-Part-SHA256':digest or hashlib.sha256(content).hexdigest()},expected)

def restart():
    pidfile=root/'config/upload-test.pid'
    if pidfile.exists():
        pid=int(pidfile.read_text())
        assert 'sv-server' in pathlib.Path(f'/proc/{pid}/cmdline').read_text()
        os.kill(pid,signal.SIGTERM)
        for _ in range(100):
            try:
                os.kill(pid,0)
                # /proc can remain a zombie after termination.
                if pathlib.Path(f'/proc/{pid}/stat').read_text().split()[2] == 'Z': break
            except ProcessLookupError: break
            time.sleep(.05)
    log=open('/home/niexihang/upload-test-server.log','ab')
    p=subprocess.Popen([str(root/'build/sv-server'),str(config_path)],stdout=log,stderr=log,start_new_session=True)
    pidfile.write_text(str(p.pid))
    for _ in range(100):
        try:
            call('GET','/healthz'); return
        except (OSError,AssertionError): time.sleep(.05)
    raise AssertionError('server restart failed')

def main():
    token,uid=account(); other,other_uid=account()
    content=os.urandom(2*1024*1024+12345); size=len(content); chunk=1048576
    parts=[content[i:i+chunk] for i in range(0,size,chunk)]
    key=secrets.token_hex(16); first=create(token,content,key); id=first['id']
    assert first['upload_mode']=='chunks' and first['part_count']==3
    assert create(token,content,key)['id']==id
    assert int(sql(f'SELECT reserved_bytes FROM users WHERE id={uid}'))==size
    call('GET',f'{base}/{id}/upload-status',other,expected=404)
    call('POST',f'{base}/{id}/complete',token,expected=409)
    put(token,id,4,b'x',400)
    put(token,id,1,b'x',400)
    put(token,id,1,parts[0],422,'0'*64)
    call('PUT',f'{base}/{id}/parts/1',token,parts[0],expected=400)
    call('PUT',f'{base}/{id}/upload',token,content,expected=409)
    put(token,id,2,parts[1]); put(token,id,2,parts[1])
    put(token,id,2,b'x'*len(parts[1]),409)
    status=call('GET',f'{base}/{id}/upload-status',token)
    assert [p['part_number'] for p in status['parts']]==[2]
    # Abandon a half-written request. It must never count as a successful part.
    sock=socket.create_connection(('127.0.0.1',18080))
    header=(f'PUT {base}/{id}/parts/1 HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer {token}\r\n'
            f'Content-Length: {chunk}\r\nX-Part-SHA256: {hashlib.sha256(parts[0]).hexdigest()}\r\n\r\n').encode()
    sock.sendall(header+parts[0][:4096]); time.sleep(.15)
    call('POST',f'{base}/{id}/complete',token,expected=409)
    call('POST',f'{base}/{id}/cancel',token,expected=409)
    sock.close(); time.sleep(.15)
    restart()
    assert [p['part_number'] for p in call('GET',f'{base}/{id}/upload-status',token)['parts']]==[2]
    # Corruption must remove the durable progress row and permit replacement.
    path=data/f'incoming/{id}/parts/part-2'
    path.write_bytes(b'x'*len(parts[1]))
    assert call('GET',f'{base}/{id}/upload-status',token)['parts']==[]
    with concurrent.futures.ThreadPoolExecutor(3) as pool:
        futures=[pool.submit(put,token,id,i+1,p) for i,p in reversed(list(enumerate(parts)))]
        for future in futures: future.result()
    assert len(call('GET',f'{base}/{id}/upload-status',token)['parts'])==3
    call('POST',f'{base}/{id}/complete',token,expected=202)
    call('POST',f'{base}/{id}/complete',token)
    original=data/f'originals/{id}/source.bin'
    assert original.read_bytes()==content
    assert not (data/f'incoming/{id}/parts').exists()
    assert sql(f'SELECT COUNT(*) FROM jobs WHERE video_id={id}')=='1'
    assert int(sql(f'SELECT reserved_bytes FROM users WHERE id={uid}'))==size
    put(token,id,1,parts[0],409)
    call('POST',f'{base}/{id}/cancel',token,expected=409)
    print('PASS: layout, ownership, hashes, duplicates, interruption, restart, corruption repair, out-of-order merge, job/quota idempotency',flush=True)

    instant=create(token,content)
    assert instant['instant'] and instant['state']=='QUEUED'
    assert os.stat(data/f"originals/{instant['id']}/source.bin").st_ino==original.stat().st_ino
    foreign=create(other,content)
    assert not foreign['instant'] and foreign['state']=='UPLOADING'
    call('POST',f"{base}/{foreign['id']}/cancel",other)
    call('POST',f"{base}/{foreign['id']}/cancel",other)
    assert sql(f'SELECT reserved_bytes FROM users WHERE id={other_uid}')=='0'
    print('PASS: same-user instant hardlink, cross-user isolation, cancel quota exactly once',flush=True)

    mismatch=create(token,content,digest='1'*64); mid=mismatch['id']
    for i,p in enumerate(parts): put(token,mid,i+1,p)
    call('POST',f'{base}/{mid}/complete',token,expected=422)
    assert not (data/f'originals/{mid}/source.bin').exists()
    call('POST',f'{base}/{mid}/cancel',token)

    # Simulate original publication succeeding before SQL commit.
    recovery=create(token,content+b'new'); rid=recovery['id']
    recovered=data/f'originals/{rid}/source.bin';recovered.parent.mkdir(); recovered.write_bytes(content+b'new')
    call('POST',f'{base}/{rid}/complete',token,expected=202)
    call('POST',f'{base}/{rid}/complete',token)
    assert sql(f'SELECT COUNT(*) FROM jobs WHERE video_id={rid}')=='1'

    # Force an actual SQL rollback AFTER publication, then repair and retry complete.
    rollback_data=b'database-rollback-'+os.urandom(5000)
    bid=create(token,rollback_data)['id'];put(token,bid,1,rollback_data)
    sql(f"INSERT INTO jobs(video_id,state) VALUES({bid},'FAILED')")
    call('POST',f'{base}/{bid}/complete',token,expected=500)
    assert call('GET',f'{base}/{bid}',token)['state']=='UPLOADING'
    assert (data/f'originals/{bid}/source.bin').read_bytes()==rollback_data
    sql(f'DELETE FROM jobs WHERE video_id={bid}')
    call('POST',f'{base}/{bid}/complete',token,expected=202)
    assert sql(f'SELECT COUNT(*) FROM jobs WHERE video_id={bid}')=='1'

    # Whole PUT remains compatible and its server-computed digest can be reused.
    raw=os.urandom(3000)
    rawid=call('POST',base,token,headers={'X-File-Name':'old.bin','X-File-Size':str(len(raw)),'X-Category':'life'},expected=201)['id']
    call('PUT',f'{base}/{rawid}/upload',token,raw,expected=202)
    assert create(token,raw)['instant']
    print('PASS: full-file mismatch cannot publish, publication/SQL recovery, whole-upload regression',flush=True)

    # Two simultaneous creations cannot oversubscribe quota.
    qt,qu=account();sql(f'UPDATE users SET quota_bytes={size} WHERE id={qu}')
    def quota_create():
        try: return create(qt,content)['id']
        except AssertionError: return None
    with concurrent.futures.ThreadPoolExecutor(2) as pool: ids=list(pool.map(lambda _:quota_create(),range(2)))
    assert len([i for i in ids if i])==1
    qid=next(i for i in ids if i)
    call('POST',f'{base}/{qid}/cancel',qt)
    expiry=create(qt,b'cleanup');eid=expiry['id'];put(qt,eid,1,b'cleanup')
    sql(f"UPDATE videos SET updated_at=TIMESTAMPADD(DAY,-8,NOW()) WHERE id={eid}")
    restart()
    for _ in range(100):
        if call('GET',f'{base}/{eid}',qt)['state']=='CANCELLED': break
        time.sleep(.05)
    else: raise AssertionError('expiry did not run')
    assert sql(f'SELECT reserved_bytes FROM users WHERE id={qu}')=='0'
    assert not (data/f'incoming/{eid}').exists()
    print('PASS: concurrent quota reservation, expiration cleanup',flush=True)

if __name__=='__main__': main()
