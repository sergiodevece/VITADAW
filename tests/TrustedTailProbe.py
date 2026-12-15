"""Private tail check on two identified local VST3s. No hardware or retained audio."""
import argparse
import array
import hashlib
import json
import math
from pathlib import Path
import secrets
import struct
import subprocess
import tempfile
import wave

def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

def audio(path,frames):
    data=path.read_bytes()
    assert data[:4]==b'RIFF' and data[8:12]==b'WAVE'
    pos=12
    while pos+8<=len(data):
        tag,size=struct.unpack_from('<4sI',data,pos)
        pos+=8
        if tag==b'fmt ':
            encoding,n,sr,_,_,bits=struct.unpack_from('<HHIIHH',data,pos)
            assert encoding in (3,65534) and n==2 and sr==48000 and bits==32
        if tag==b'data':
            assert size==8*frames
            channels=struct.unpack_from(f'<{2*frames}f',data,pos)
            assert all(map(math.isfinite,channels))
            return channels
        pos+=size+size%2
    raise AssertionError('missing data')

def run(effect,helper,root):
    exe=Path(effect['path']).expanduser()
    if not exe.is_file() or sha(exe)!=effect['sha256']:
        raise RuntimeError('Unverified VST3 binary')
    frames=48137
    pcm=array.array('h',secrets.token_bytes(4*frames))
    samples=array.array('h',(x//16 for x in pcm))
    src=root/'source.wav'
    with wave.open(str(src),'wb') as out:
        out.setparams((2,2,48000,0,'NONE',''))
        out.writeframes(samples.tobytes())
    original=sha(src)
    renders=[]
    for seconds in (0,2):
        wav=root/f'{seconds}.wav'
        request=root/f'in-{seconds}.json'
        response=root/f'out-{seconds}.json'
        request.write_text(json.dumps({'plugin':str(exe.parents[2]),'identity':effect['identity'],
            'input':str(src),'output':str(wav),'tailSeconds':seconds}))
        subprocess.run([helper,request,response],check=True,timeout=30)
        result=json.loads(response.read_text())
        length=frames+seconds*48000
        assert result['ok'] and result['frames']==length and result['tailFrames']==length-frames
        assert result['latency']==effect['latency'] and sha(src)==original
        renders.append(audio(wav,length))
    base,full=renders
    err=max(abs(x-y) for x,y in zip(base,full))
    peak=max(map(abs,full[len(base):]))
    print(effect['name'],'latency',effect['latency'],'input frames',frames,
          'output frames',len(full)//2,'prefix error',err,'tail peak',peak)
    assert err<2e-6 and peak>1e-6
    print('PASS',effect['name'])

if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('helper',type=Path)
    parser.add_argument('--trusted-local-builds',required=True,action='store_true')
    a=parser.parse_args()
    inventory=Path(__file__).resolve().parents[1]/'docs/experiments/EXP-AUTONOMY-001/evidence/candidate-vst3.json'
    print('Catalog',sha(inventory),'helper',sha(a.helper),flush=True)
    tested=0
    for item in json.loads(inventory.read_text())['results']:
        if item['name'] not in ('Impossible Spaces','LAB-RC'):
            continue
        with tempfile.TemporaryDirectory() as temp:
            run(item,a.helper,Path(temp))
        tested+=1
    assert tested==2
