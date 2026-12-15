"""Opt-in local cross-check of three exact macOS VST3s recorded in the catalog."""
import argparse
import hashlib
import json
import math
from pathlib import Path
import struct
import subprocess
import tempfile
import wave

DIGESTS = {
    'g80': ('VitaPlug Gainer80', 'ad9edc1e048d74d5466c957d8002ac84edad4e004babe1d137d8c1e449d25f44'),
    'labt': ('VitaPlug LAB-T', '6e5f1864ca8fa4468d89415530830b0395e8f5dcee8451a859f7d5437f2c69cb'),
    'mix': ('VitaPlug HARMOHIT MIX', 'd7d3f7e373d99a8bf3e9df02547c33b3a8ea04bac7c927d67b30af09eb156689'),
}
# LAB-T normalizes the SC HPF logarithmically, with the bottom 2% reserved for Off.
HPF_125 = .02 + .98 * math.log(125 / 20) / math.log(25)
CHANGES = {'g80': [(0, .375), (1, .5), (2, 1.)], 'labt': [(0, .75), (5, .25), (6, HPF_125)], 'mix': []}


def verify(condition, message):
    if not condition:
        raise RuntimeError(message)


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def read_wav(path, channels, count):
    data = path.read_bytes()
    verify(data[:4] == b'RIFF' and data[8:12] == b'WAVE', 'not WAV')
    pos, valid_format = 12, False
    while pos + 8 <= len(data):
        tag, length = struct.unpack_from('<4sI', data, pos)
        pos += 8
        if tag == b'fmt ':
            codec, width, rate, _, _, bits = struct.unpack_from('<HHIIHH', data, pos)
            valid_format = (codec, width, rate, bits) == (3, channels, 48000, 32)
        if tag == b'data':
            verify(valid_format and length == 4 * count, 'unexpected format or frame count')
            samples = struct.unpack_from(f'<{count}f', data, pos)
            verify(all(map(math.isfinite, samples)), 'nonfinite output')
            return samples
        pos += length + length % 2
    raise RuntimeError('missing data chunk')


def host(args, root, kind, channels, samples):
    n = len(samples) // channels
    with tempfile.TemporaryDirectory(dir=root) as tmp:
        directory = Path(tmp)
        src, dst = directory / 'probe.wav', directory / 'print.wav'
        with wave.open(str(src), 'wb') as audio:
            audio.setparams((channels, 2, 48000, n, 'NONE', ''))
            audio.writeframes(struct.pack(f'<{len(samples)}h', *samples))
        request = {'plugin': str(getattr(args, kind).resolve()), 'input': str(src), 'output': str(dst),
                   'changes': [dict(index=i, value=v) for i, v in CHANGES[kind]]}
        req, res = directory / 'request.json', directory / 'response.json'
        req.write_text(json.dumps(request))
        subprocess.run([args.worker.resolve(), req, res], timeout=30, check=True)
        reply = json.loads(res.read_text())
        verify(reply['ok'] and reply['format'] == 'VST3' and reply['frames'] == n, 'bad response')
        verify(reply['latency'] == (6 if kind == 'mix' else 0), 'unexpected latency')
        return read_wav(dst, channels, len(samples))


def run(args, root):
    for kind in ('g80', 'labt'):
        maximum, effect = 0.0, 0.0
        for channels, n in [(1, 1), (2, 13), (2, 511), (1, 512), (2, 513), (2, 1027), (2, 96007)]:
            pcm = [(8192 if i == 0 else -4096 if i == n - 1 else round(4000 * math.sin(0.023*i)))
                   * (-1 if c else 1) for i in range(n) for c in range(channels)]
            result = host(args, root, kind, channels, pcm)
            fmt = f'<{len(pcm)}f'
            dry = [v / 32768 for v in pcm]
            raw = subprocess.check_output([args.native.resolve(), kind, str(channels)],
                                          input=struct.pack(fmt, *dry), timeout=10)
            expected = struct.unpack(fmt, raw)
            verify(all(map(math.isfinite, expected)), 'nonfinite native reference')
            maximum = max(maximum, max(abs(x-y) for x, y in zip(expected, result)))
            effect = max(effect, max(abs(x-y) for x, y in zip(dry, result)))
        print(kind, 'fixtures=7 max_abs_error=', maximum, 'wet_delta=', effect, flush=True)
        verify(maximum < 2e-6 and effect > 0.01, 'native vs VST3 difference or ineffective DSP')
    for offset in (0, 3, 505, 507, 511, 512, 520, 800, 1026):
        pcm = [0] * 1027
        pcm[offset] = 8192
        data = host(args, root, 'mix', 1, pcm)
        peak = max(range(len(data)), key=lambda i: abs(data[i]))
        verify(peak == offset and abs(data[peak]) > .1, f'peak at {peak}, expected {offset}')
    print('mix latency=6 aligned impulse peaks=9/9')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for item in ('worker', 'native', *DIGESTS):
        parser.add_argument(item, type=Path)
    options = parser.parse_args()
    for item, (name, sha) in DIGESTS.items():
        binary = getattr(options, item) / 'Contents' / 'MacOS' / name
        verify(digest(binary) == sha, f'{name} executable differs from the measured build')
    print('worker', digest(options.worker), 'native', digest(options.native))
    with tempfile.TemporaryDirectory(prefix='Audio Pro probes ') as folder:
        run(options, Path(folder).resolve())
