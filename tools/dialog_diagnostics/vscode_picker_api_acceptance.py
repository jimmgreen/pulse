"""VS Code mock host API + *real* CLI/Windows picker. Not a VS Code GUI acceptance test."""
import argparse, json, os, shutil, subprocess, sys, tempfile, time
from pathlib import Path
import portable_picker_matrix as m


def worker(a,r):
    m.scoped()
    if (r/'fixture-owned').read_text('ascii')!='owned adapter contract':return 2
    plugin=r/'extension';(plugin/'bin/x64').mkdir(parents=True)
    shutil.copyfile(a.helper,plugin/'bin/x64/PulsePick.exe');shutil.copyfile(a.source/'extension.js',plugin/'extension.js')
    chosen=r/'chosen';chosen.mkdir();(chosen/'sample.txt').write_text('open-file-marker',encoding='ascii')
    env=os.environ.copy()
    for k,n in [('TEMP','tmp'),('TMP','tmp'),('LOCALAPPDATA','local'),('APPDATA','roam'),('PULSE_TEST_DATA_DIR','pulse')]:
        d=r/n;d.mkdir(exist_ok=True);env[k]=str(d)
    args=[a.node,Path(__file__).resolve().with_name('vscode_picker_api_contract.js'),r,plugin,a.runtime];actions={};last=''
    with (r/'node.log').open('wb') as log:
        p=subprocess.Popen([str(x) for x in args],cwd=r,env=env,stdout=log,stderr=subprocess.STDOUT,creationflags=m.HIDDEN)
        try:
            end=time.monotonic()+50
            while time.monotonic()<end and p.poll() is None:
                try:phase=(r/'phase').read_text('ascii')
                except OSError:phase=''
                if phase in ('open','folder','cancel') and phase!=last:
                    v=m.picker(runtime=a.runtime)
                    if v:
                        w,surface=v;time.sleep(.30);actions[phase]=surface;last=phase
                        if surface!='pulse' or not m.Exists(w):break
                        if phase=='open':m.type_and_submit(w,surface,str(chosen/'sample.txt'))
                        elif phase=='folder':m.Post(w,0x111,1,0)
                        else:(r/'request-cancel').write_text('mock host progress cancelled',encoding='ascii')
                time.sleep(.08)
        finally:
            if p.poll() is None:p.terminate();p.wait(timeout=4)
    obs=json.loads((r/'contract.json').read_text('utf-8')) if (r/'contract.json').is_file() else {'events':[],'errors':1}
    expected={'vscode.open','vscode.openFolder','cancel-no-open'};checks={x.get('check') for x in obs['events'] if x.get('passed') is True}
    obs.update(actions=actions,passOverall=(obs.get('errors')==0 and checks==expected and actions==dict.fromkeys(('open','folder','cancel'),'pulse')))
    (r/'result.json').write_text(json.dumps(obs,ensure_ascii=True),encoding='ascii');return 0


def main():
    p=argparse.ArgumentParser()
    for flag in ('node','runtime','helper','source'):p.add_argument('--'+flag,required=True,type=Path)
    p.add_argument('--launcher',type=Path,default=Path(__file__).resolve().with_name('PickerMatrixDesktop.exe'));p.add_argument('--scratch',type=Path,default=Path.cwd());p.add_argument('--worker',type=Path,help=argparse.SUPPRESS);a=p.parse_args()
    for f,n in ((a.node,'node.exe'),(a.runtime,'pulse.exe'),(a.helper,'pulsepick.exe')):
        if not f.is_absolute() or not f.is_file() or f.name.lower()!=n:p.error('Supply a trusted absolute path to '+n)
    if not a.source.is_absolute() or not (a.source/'extension.js').is_file():p.error('Supply the trusted local extension source directory')
    if a.worker:return worker(a,a.worker.resolve())
    if not a.launcher.is_absolute() or not a.launcher.is_file() or not a.scratch.is_dir():p.error('Missing private desktop launcher or scratch parent')
    with tempfile.TemporaryDirectory(prefix='PulseVSCodeContract-',dir=a.scratch.resolve()) as tmp:
        r=Path(tmp);(r/'fixture-owned').write_text('owned adapter contract',encoding='ascii');args=[a.launcher,sys.executable,Path(__file__).resolve(),'--worker',r,'--node',a.node,'--runtime',a.runtime,'--helper',a.helper,'--source',a.source]
        rc=subprocess.run([str(x) for x in args],cwd=r,creationflags=m.HIDDEN).returncode
        if rc:return rc
        doc=json.loads((r/'result.json').read_text('ascii'));print(json.dumps(doc,ensure_ascii=True,indent=2));return 0 if doc.get('passOverall') is True else 1
if __name__=='__main__':sys.exit(main())
