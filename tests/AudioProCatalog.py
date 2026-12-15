"""Opt-in local VST3 audit. Only use with the identified, trusted macOS builds."""
import argparse
import csv
import json
from pathlib import Path
import platform
import secrets
import struct
import subprocess
import tempfile
import wave

from AudioProHostProbe import digest, read_wav, verify

CATALOG = Path(__file__).resolve().parents[1] / 'docs/experiments/EXP-AUTONOMY-001/audio-pro-binaries.tsv'
CATALOG_SHA = 'ba5b3e1a1a0bf140bcef891c50b14d9461f7db59fdb069d2395eda36b7e04827'
CHANGES = {
    'VitaPlug Gainer80': ('Bass', .75),
    'VitaPlug HARMOHIT MASTER': ('stereo drive', .6),
    'Impossible Spaces': ('Mix', .85),
    'LAB-D': ('Mix', .75),
    'LAB-RC': ('Mix', .50),
    'VitaPlug LAB-T': ('Drive', .6),
    'LAB2576C': ('Threshold', .2),
    'LAB2C': ('Threshold', .2),
    'LABQ8': ('Band 1 Gain', .75),
    'LAB-L8': ('Gain', .70),
    'VitaPlug HARMOHIT MIX': ('Drive', .6),
    'LAB-MB8': ('Output', .35),
}
FRAMES = 48017
LIMIT = 20


def invoke(worker, directory, request, name):
    req = directory / (name + ' request.json')
    res = directory / (name + ' response.json')
    req.write_text(json.dumps(request))
    p = subprocess.run([worker, req, res], cwd=directory, timeout=LIMIT,
                       stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    verify(res.is_file() and res.stat().st_size <= 24 * 1024 * 1024, f'bad reply, exit {p.returncode}')
    result = json.loads(res.read_bytes())
    verify(p.returncode == 0 and result['ok'], f'exit {p.returncode}, {result.get("error", "unknown")}')
    return result


def probe(worker, root, entry):
    binary = Path(entry['binary']).expanduser()
    bundle = binary.parents[2]
    row = dict(name=binary.name, version=entry['version'], path=entry['binary'],
               sha256=entry['sha256_MachO'], scan=False, operational=False, wet=False, restored=False)
    if row['name'] not in CHANGES:
        row.update(status='SKIPPED', reason='No approved test for this effect.')
        return row
    stage = 'binary'
    try:
        verify(binary.is_file() and digest(binary) == row['sha256'], 'binary missing or changed')
        verify(not bundle.is_symlink() and not binary.is_symlink(), 'unexpected symlink')
        subprocess.run(['codesign', '--verify', '--strict', bundle], check=True, timeout=10)
        with tempfile.TemporaryDirectory(dir=root) as folder:
            directory = Path(folder)
            src = directory / 'probe.wav'
            if row['name'] == 'LAB-RC':
                # Never feed an impulse into an IR processor. Use independent bounded
                # noise, with neither samples nor seed retained beyond this check.
                row['stimulus'] = 'stereo noise / independently random PCM16 / -2048..2047'
                random_bytes = secrets.token_bytes(4 * FRAMES)
                pcm = [val >> 4 for (val,) in struct.iter_unpack('<h', random_bytes)]
            else:
                row['stimulus'] = 'nine synthetic impulses'
                pcm = [0] * (2 * FRAMES)
                for i in (0, 511, 512, 514, 4098, 20576, 32107, 43109, FRAMES - 1):
                    pcm[2*i:2*i+2] = [24576, -12288]
            with wave.open(str(src), 'wb') as audio:
                audio.setparams((2, 2, 48000, FRAMES, 'NONE', ''))
                audio.writeframes(struct.pack(f'<{len(pcm)}h', *pcm))
            initial = digest(src)
            row["source_sha256"] = initial
            stage = 'scan'
            request = {'plugin': str(bundle)}
            scan = invoke(worker, directory, request, 'scan')
            verify(scan['format'] == 'VST3', 'format')
            row.update(scan=True, identity=scan['identity'], params=len(scan['parameters']))
            request.update(input=str(src), identity=scan['identity'])

            def render(name, **options):
                target = directory / (name + '.wav')
                result = invoke(worker, directory, dict(request, output=str(target), **options), name)
                verify(result['frames'] == FRAMES and result['identity'] == scan['identity'], 'format mismatch')
                verify(target.stat().st_size <= 1024 * 1024, 'oversized render')
                verify(digest(src) == initial, 'source changed')
                return result, read_wav(target, 2, 2 * FRAMES)

            stage = 'default'
            base, x = render('default')
            verify(max(map(abs, x)) > 1e-5, 'silent default output')
            row.update(operational=True, latency=base['latency'])
            stage = 'bypass'
            _, dry = render('bypass', bypass=True)
            row['bypass_error'] = max(abs(a - b / 32768) for a, b in zip(dry, pcm))
            stage = 'edit'
            name, goal = CHANGES[row['name']]
            idx = next(i for i, param in enumerate(scan['parameters']) if param['name'] == name)
            row.update(parameter=name, requested=goal, before=scan['parameters'][idx]['value'])
            changed, y = render('wet', changes=[dict(index=idx, value=goal)])
            value = changed['parameters'][idx]['value']
            delta = max(abs(a-b) for a, b in zip(x, y))
            row.update(actual=value, max_delta=delta, peak=max(map(abs, y)), wet_latency=changed['latency'])
            row['wet'] = abs(value - goal) < .01 and delta > 1e-5 and row['peak'] > 1e-5
            stage = 'restore'
            verify(bool(changed.get('state')), 'empty state')
            restored, z = render('state', state=changed['state'])
            row.update(state_chars=len(changed['state']), restored_value=restored['parameters'][idx]['value'],
                       state_error=max(abs(a-b) for a, b in zip(y, z)))
            row['restored'] = abs(value - row['restored_value']) <= 1e-5 and row['state_error'] <= 1e-5
            row['status'] = 'PASS' if row['wet'] and row['restored'] and row['bypass_error'] == 0 else 'PARTIAL'
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError, KeyError,
            StopIteration, IndexError, TypeError, struct.error) as error:
        row.update(status='FAIL', stage=stage, reason=f'{type(error).__name__} {str(error)[:150]}')
    return row


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('worker', type=Path)
    parser.add_argument('report', type=Path, help='new JSON file')
    parser.add_argument('--trusted-local-builds', action='store_true', required=True)
    parser.add_argument('--only-lab-rc', action='store_true', help='run only the bounded-noise check')
    args = parser.parse_args()
    verify(digest(CATALOG) == CATALOG_SHA, 'catalog changed')
    verify(not args.report.exists(), 'report exists')
    worker = args.worker.resolve(strict=True)
    summary = dict(worker_sha256=digest(worker), catalog_sha256=CATALOG_SHA, macOS=platform.mac_ver()[0],
                   arch=platform.machine(), frames=FRAMES, sample_rate=48000, channels=2,
                   timeout_per_request=LIMIT, results=[])
    with CATALOG.open() as stream, tempfile.TemporaryDirectory(prefix='VitaDAW suite ') as work:
        for record in csv.DictReader(stream, delimiter='\t'):
            path = record['binary']
            if '.vst3/Contents/' not in path or path.startswith('~/Library/Audio/'):
                continue  # Installed LAB-T has the same digest as the reviewed package.
            if args.only_lab_rc and record['bundle_id'] != 'com.vitaplug.labrc':
                continue
            verify(digest(worker) == summary['worker_sha256'], 'helper changed')
            item = probe(worker, Path(work).resolve(), record)
            summary['results'].append(item)
            print(item['name'], item['status'], item.get('max_delta'), item.get('state_error'),
                  item.get('reason', ''), flush=True)
    verify(digest(worker) == summary['worker_sha256'], 'helper changed')
    with args.report.open('x') as stream:
        json.dump(summary, stream, indent=2, allow_nan=False)
        stream.write('\n')
    expected = 1 if args.only_lab_rc else len(CHANGES)
    verify(len(summary['results']) == expected, 'unexpected suite size')
    raise SystemExit(0 if all(r['status'] == 'PASS' for r in summary['results']) else 1)
