#!/usr/bin/env python3
"""Small additive smoke test: creates one dedicated account and two valid videos."""
import hashlib
import http.client
import json
import pathlib
import secrets
import subprocess
import time
import urllib.request
from urllib.parse import urljoin

clip=pathlib.Path('/home/niexihang/upload-live-smoke.mp4')
subprocess.run(['ffmpeg','-hide_banner','-loglevel','error','-y','-f','lavfi','-i',
                'testsrc2=size=1280x720:rate=24','-t','6','-c:v','libx264','-preset','ultrafast',
                '-crf','0','-pix_fmt','yuv420p',str(clip)],check=True)
content=clip.read_bytes(); digest=hashlib.sha256(content).hexdigest()
token=''
def call(method,path,body=None,headers=None,expected=200):
    h=dict(headers or {})
    if token:h['Authorization']='Bearer '+token
    c=http.client.HTTPConnection('127.0.0.1',8080,timeout=60)
    try:
        c.request(method,path,body,h);r=c.getresponse();payload=r.read()
        assert r.status==expected,(method,path,r.status,payload[:300])
        return json.loads(payload)
    finally:c.close()

credentials=json.dumps({'username':'deploy_test_'+secrets.token_hex(4),'password':secrets.token_hex(16)})
call('POST','/api/auth/register',credentials,expected=201)
token=call('POST','/api/auth/login',credentials)['token']
def create(key):
    return call('POST','/api/videos',headers={'X-File-Name':'verification.mp4','X-File-Size':str(len(content)),
                'X-File-SHA256':digest,'X-Upload-Key':key,'X-Category':'knowledge'},expected=201)
key=secrets.token_hex(16); created=create(key); id=created['id'];chunk=created['chunk_size']
assert chunk==8388608 and created['part_count']>=2
assert create(key)['id']==id
for number,offset in enumerate(range(0,len(content),chunk),1):
    block=content[offset:offset+chunk]
    call('PUT',f'/api/videos/{id}/parts/{number}',block,{'X-Part-SHA256':hashlib.sha256(block).hexdigest()},201)
    if number==1:
        status=call('GET',f'/api/videos/{id}/upload-status')
        assert len(status['parts'])==1 and status['parts'][0]['part_number']==1
call('POST',f'/api/videos/{id}/complete',expected=202)
call('POST',f'/api/videos/{id}/complete')
instant=create(secrets.token_hex(16));assert instant['instant']
deadline=time.monotonic()+300
for video in [id,instant['id']]:
    while True:
        row=call('GET',f'/api/videos/{video}')
        assert row['state']!='FAILED',row
        if row['state']=='READY':break
        assert time.monotonic()<deadline,row
        time.sleep(.5)
    assert row['content_sha256']==digest
    playback=call('GET',f'/api/videos/{video}/playback')
    master=urllib.request.urlopen(playback['url'],timeout=10).read().decode()
    assert master.startswith('#EXTM3U')
    for variant in master.splitlines():
        if variant and not variant.startswith('#'):
            url=urljoin(playback['url'],variant)
            playlist=urllib.request.urlopen(url,timeout=10).read().decode()
            assert '#EXT-X-ENDLIST' in playlist
            segment=next(line for line in playlist.splitlines() if line and not line.startswith('#'))
            assert urllib.request.urlopen(urljoin(url,segment),timeout=10).read()
videos=call('GET','/api/videos?category=knowledge')['videos']
assert {str(id),str(instant['id'])}.issubset({str(v['id']) for v in videos})
print(json.dumps({'result':'PASS','port':8080,'bytes':len(content),'chunk_bytes':chunk,
                  'parts':created['part_count'],'video_ids':[id,instant['id']],
                  'checks':['chunked upload','durable resume status','idempotent creation/completion',
                            'same-user instant upload','READY','HLS playback','category list']},indent=2))
call('POST','/api/auth/logout')
