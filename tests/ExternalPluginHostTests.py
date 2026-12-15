"""Opt-in test. Only run with an explicitly trusted VitaPlug LAB-T VST3 bundle."""
import array
import hashlib
import json
import math
import pathlib
import struct
import subprocess
import sys
import tempfile
import wave

def samples(path, extra=0):
    raw = path.read_bytes()
    assert raw[:4] == b"RIFF" and raw[8:12] == b"WAVE"
    pos = 12
    while pos + 8 <= len(raw):
        kind, length = struct.unpack_from("<4sI", raw, pos)
        pos += 8
        if kind == b"fmt ":
            tag, channels, hz, _, _, bits = struct.unpack_from("<HHIIHH", raw, pos)
            assert tag in (3, 65534) and channels == 2 and hz == 48000 and bits == 32
        if kind == b"data":
            assert length == 8 * (frames + extra)
            return struct.unpack_from(f"<{2 * (frames + extra)}f", raw, pos)
        pos += length + length % 2
    raise AssertionError("missing data")

worker, bundle = (pathlib.Path(p).resolve() for p in sys.argv[1:3])
assert bundle.name == 'VitaPlug LAB-T.vst3' and worker.is_file() and bundle.exists()
frames = 48017
with tempfile.TemporaryDirectory(prefix="VitaDAW FX test ") as temp:
    root = pathlib.Path(temp)
    source = root / 'impulses.wav'
    pcm = array.array('h', [0] * (2 * frames))
    for pos in (0, 511, 512, 514, 4098, 32001, frames - 1):
        pcm[pos * 2] = 8192
        pcm[pos * 2 + 1] = -4096
    with wave.open(str(source), "wb") as w:
        w.setparams((2, 2, 48000, 0, 'NONE', ''))
        w.writeframes(pcm.tobytes())
    original = hashlib.sha256(source.read_bytes()).digest()

    def call(name, expect=True, **args):
        req = root / (name + ' request.json')
        res = root / (name + ' response.json')
        req.write_text(json.dumps({'plugin': str(bundle), **args}))
        p = subprocess.run([worker, req, res], timeout=30)
        reply = json.loads(res.read_text())
        assert p.returncode == (0 if expect else 1) and reply['ok'] == expect, (name, reply.get('error'))
        print(name, 'PASS', reply.get('error', reply.get('frames', reply.get('identity'))))
        return reply

    scan = call('scan')
    assert scan['format'] == 'VST3' and scan['state']
    idx = next(i for i, p in enumerate(scan['parameters']) if p['name'] == 'Output')
    dry, wet, again = [root / (n + '.wav') for n in ('dry', 'wet', 'restored')]
    opts = {'identity': scan['identity'], 'input': str(source)}
    call('bypass', output=str(dry), bypass=True, **opts)
    x = samples(dry)
    assert x == tuple(v / 32768.0 for v in pcm)
    changed = call('wet', output=str(wet), changes=[{'index': idx, 'value': 0.25}], **opts)
    y = samples(wet)
    peak_delta = max(abs(a - b) for a, b in zip(x, y))
    assert all(map(math.isfinite, y)) and max(map(abs, y)) > .01 and peak_delta > .01
    restored = call('restore', output=str(again), state=changed['state'], **opts)
    z = samples(again)
    error = max(abs(a - b) for a, b in zip(y, z))
    print('peak_delta', peak_delta, 'state_max_error', error, 'latency', changed['latency'])
    assert error < 1e-5
    padded = root / 'padded.wav'
    extended = call('dry tail', output=str(padded), bypass=True, tailSeconds=2, **opts)
    assert extended['frames']==frames+96000 and extended['tailFrames']==96000
    pad = samples(padded,96000)
    assert pad[:2*frames]==x and not any(pad[2*frames:])
    future = root / 'wet extended.wav'
    call('wet tail',output=str(future),tailSeconds=1,state=changed['state'],**opts)
    full=samples(future,48000)
    assert all(map(math.isfinite,full)) and max(abs(a-b) for a,b in zip(z,full))<1e-5
    for i, bad in enumerate((-1,11,0.5,'1',True,2**40)):
        rejected=root/'reject.wav'
        call(f'tail invalid {i}',False,output=str(rejected),tailSeconds=bad,**opts)
        assert not rejected.exists()
    call('refuse overwrite', False, output=str(wet), **opts)
    assert samples(wet) == y
    call('refuse source', False, output=str(source), **opts)
    call('bad identity', False, identity='wrong', state=changed['state'])
    call('bad state', False, identity=scan['identity'], state='!?!')
    call('bad index', False, changes=[{'index': 999999, 'value': 0.2}])
    call('bad value', False, changes=[{'index': idx, 'value': -1}])
    call('bad bundle', False, plugin=str(source))
    nan = bytearray(dry.read_bytes())
    struct.pack_into('<f', nan, nan.index(b'data') + 8, math.nan)
    damaged = root / 'nan.wav'
    damaged.write_bytes(nan)
    absent = root / 'must stay absent.wav'
    call('non finite', False, input=str(damaged), output=str(absent))
    assert not absent.exists() and not list(root.glob('.vitadaw-*'))
    assert hashlib.sha256(source.read_bytes()).digest() == original
