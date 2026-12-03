#!/usr/bin/env python3
"""Real FFmpeg/HLS pipeline and whole-upload regression in the isolated database."""
import hashlib
import pathlib
import subprocess
import sys
import time
import urllib.request
import chunk_upload_tests as t

root=t.root
clip=pathlib.Path('/home/niexihang/upload-test-video.mp4')
subprocess.run(['ffmpeg','-hide_banner','-loglevel','error','-y','-f','lavfi','-i',
                'testsrc2=size=1280x720:rate=24','-t','3','-c:v','libx264','-preset','ultrafast',
                '-crf','0','-pix_fmt','yuv420p',str(clip)],check=True)
content=clip.read_bytes()
assert len(content)>2*1048576,len(content)
# Do not transcode synthetic corruption-test binaries.
t.sql("UPDATE jobs SET available_at=TIMESTAMPADD(YEAR,1,NOW()) WHERE state='QUEUED'")
log=open('/home/niexihang/upload-test-worker.log','ab')
worker=subprocess.Popen([str(root/'build/sv-media-worker'),str(t.config_path)],stdout=log,stderr=log,start_new_session=True)
try:
    token,uid=t.account();created=t.create(token,content);id=created['id'];chunk=created['chunk_size']
    pieces=[content[i:i+chunk] for i in range(0,len(content),chunk)]
    for i in reversed(range(len(pieces))): t.put(token,id,i+1,pieces[i])
    t.call('POST',f'{t.base}/{id}/complete',token,expected=202)
    until=time.monotonic()+300
    while True:
        row=t.call('GET',f'{t.base}/{id}',token)
        if row['state']=='READY': break
        assert row['state']!='FAILED',row
        assert time.monotonic()<until,row
        time.sleep(.5)
    assert row['content_sha256']==hashlib.sha256(content).hexdigest()
    playback=t.call('GET',f'{t.base}/{id}/playback',token)
    url=playback['url']
    master=urllib.request.urlopen(url,timeout=15).read().decode()
    assert master.startswith('#EXTM3U')
    variants=[line for line in master.splitlines() if line and not line.startswith('#')]
    from urllib.parse import urljoin
    for variant in variants:
        child_url=urljoin(url,variant)
        playlist=urllib.request.urlopen(child_url,timeout=15).read().decode()
        assert '#EXT-X-ENDLIST' in playlist
        for segment in playlist.splitlines():
            if segment and not segment.startswith('#'):
                assert urllib.request.urlopen(urljoin(child_url,segment),timeout=15).read()
    assert t.create(token,content)['instant']
    print(f'PASS: chunked real video bytes={len(content)} parts={len(pieces)} READY variants={len(variants)}, HLS playlists/segments accessible, instant upload',flush=True)
    subprocess.run([sys.executable,str(root/'tests/integration.py'),'http://192.168.157.129:18080',str(clip),'--timeout','300','--ffprobe','/usr/bin/ffprobe'],check=True)
finally:
    worker.terminate()
    try: worker.wait(timeout=20)
    except subprocess.TimeoutExpired: worker.kill();worker.wait()
