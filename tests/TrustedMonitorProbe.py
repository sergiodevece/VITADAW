"""Private opt-in. Test known VST3 executables from the signed-off local inventory only."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile

def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

def one(item, worker, runner, chans=2, block=512, sr=48000):
    exe=Path(item['path']).expanduser()
    bundle=exe.parents[2]
    print('TEST', item['name'], chans, block, sr, flush=True)
    if not exe.is_file() or sha(exe)!=item['sha256']:
        print('SKIP missing or changed executable')
        return False
    with tempfile.TemporaryDirectory() as tmp:
        request=Path(tmp)/'input.json'
        response=Path(tmp)/'scan.json'
        request.write_text(json.dumps({'plugin':str(bundle),'identity':item['identity']}))
        scan=subprocess.run([worker,request,response],timeout=25)
        if scan.returncode or not response.is_file():
            print('FAIL scan',scan.returncode)
            return False
        result=json.loads(response.read_bytes())
        index=next(i for i,k in enumerate(result['parameters']) if k['name']==item['parameter'])
        cmd=[runner,bundle,response,str(chans),str(block),str(sr),str(index),str(item['requested'])]
        if item['name']=='VitaPlug LAB-T' and block==512:
            cmd.append('--pace-lab-t')
        run=subprocess.run(cmd,timeout=25)
        if run.returncode: print('FAIL smoke',run.returncode)
        return run.returncode==0

if __name__=='__main__':
    p=argparse.ArgumentParser()
    p.add_argument('helper',type=Path)
    p.add_argument('smoke',type=Path)
    p.add_argument('--trusted-local-builds',required=True,action='store_true')
    a=p.parse_args()
    inventory=Path(__file__).resolve().parents[1]/'docs/experiments/EXP-AUTONOMY-001/evidence/candidate-vst3.json'
    print('Catalog',sha(inventory),'helper',sha(a.helper),'smoke',sha(a.smoke),flush=True)
    cases=[]
    for item in json.loads(inventory.read_text())['results']:
        cases.append(one(item,a.helper,a.smoke))
        if item['name']=='VitaPlug LAB-T':
            cases.append(one(item,a.helper,a.smoke,1,128,44100))
            cases.append(one(item,a.helper,a.smoke,2,1024,96000))
    print(sum(cases),'/',len(cases),'passed')
    raise SystemExit(0 if all(cases) else 1)
