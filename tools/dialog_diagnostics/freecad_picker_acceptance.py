"""Real FreeCAD Windows GUI acceptance on a fresh non-input desktop. No user profile install."""
import argparse, json, os, shutil, subprocess, sys, tempfile, time
from pathlib import Path
import portable_picker_matrix as m


def worker(a, root):
    m.scoped()
    if (root/'fixture-owned').read_text(encoding='ascii') != 'owned FreeCAD fixture':return 2
    env=os.environ.copy()
    for k,n in [('APPDATA','roam'),('LOCALAPPDATA','local'),('TEMP','tmp'),('TMP','tmp'),('PULSE_TEST_DATA_DIR','pulse'),
                ('FREECAD_USER_HOME','home'),('FREECAD_USER_CONFIG','cfg'),('FREECAD_USER_DATA','data'),('FREECAD_USER_TEMP','fc-temp')]:
        q=root/n;q.mkdir(exist_ok=True);env[k]=str(q)
    env.update(MATRIX_OWN_CAD=str(root), MATRIX_RUNTIME=str(a.runtime), QT_OPENGL='software')
    dst=root/'data/Mod/PulsePicker';dst.mkdir(parents=True)
    for n in ('InitGui.py','pulse_picker_freecad.py'):shutil.copyfile(a.plugin/n,dst/n)
    (dst/'bin/x64').mkdir(parents=True);shutil.copyfile(a.helper,dst/'bin/x64/PulsePick.exe')
    macro=Path(__file__).resolve().with_name('freecad_picker_project.FCMacro')
    cmd=[a.freecad,'-u',root/'cfg/user.cfg','-s',root/'cfg/system.cfg','--log-file',root/'freecad.log',macro]
    actions={};error=None
    with (root/'app-console.txt').open('wb') as trace:
        p=subprocess.Popen([str(x) for x in cmd],cwd=root,env=env,stdout=trace,stderr=subprocess.STDOUT,creationflags=m.HIDDEN)
        try:
            end=time.monotonic()+90
            while time.monotonic()<end and not (root/'done').is_file():
                if p.poll() is not None:break
                try:phase=(root/'phase').read_text(encoding='ascii')
                except OSError:phase=''
                if phase not in ('adapter-open','adapter-save','adapter-cancel-open','adapter-cancel-save','original-open') or phase in actions:
                    time.sleep(.08);continue
                v=m.picker(p.pid,a.runtime)
                if not v:time.sleep(.08);continue
                w,kind=v;actions[phase]=kind;time.sleep(.30)
                if not m.Exists(w) or not m.Visible(w):raise RuntimeError('window vanished before action')
                if phase.startswith('adapter-') and kind!='pulse':raise RuntimeError('explicit command did not show Pulse')
                if 'cancel' in phase:m.Post(w,0x10,0,0)
                elif phase=='adapter-save':m.type_and_submit(w,kind,'copy verified')
                else:m.type_and_submit(w,kind,str(root/'source.FCStd'))
        except Exception as exc:error=str(exc)[:150]
        finally:
            # Close only this fixture's processes on this desktop. The launcher
            # job reaps remaining descendants after the worker exits.
            for w in m.windows():
                if m.Visible(w) and (m.pid(w)==p.pid or os.path.normcase(m.image(w))==os.path.normcase(str(a.runtime))):m.Post(w,0x10,0,0)
            if p.poll() is None:
                try:p.wait(timeout=6)
                except subprocess.TimeoutExpired:p.terminate();p.wait(timeout=5)
    events=[]
    if (root/'events.ndjson').is_file():
        for line in (root/'events.ndjson').read_text(encoding='utf-8-sig').splitlines():
            try:events.append(json.loads(line))
            except ValueError:error='incomplete fixture event'
    checks={x['check']:x.get('passed') is True for x in events if 'check' in x}
    original=actions.get('original-open') or next((x['originalSurface'] for x in events if 'originalSurface' in x),'unobserved')
    version=next((x['version'] for x in events if 'version' in x),None)
    expected=['workbench-discovery','adapter-open','adapter-save','adapter-cancel-open','adapter-cancel-save','original-open']
    cases=[{'case':n,'surface':('workbench' if n=='workbench-discovery' else original if n=='original-open' else actions.get(n,'unobserved')),
            'pass':checks.get(n,False) and (not n.startswith('adapter-') or actions.get(n)=='pulse')} for n in expected]
    isolated=any(x.get('user_isolated') is True for x in events)
    report={'version':1,'application':'FreeCAD','appVersion':version,'isolatedProfile':isolated,'cases':cases,
            'pass':not error and (root/'done').is_file() and isolated and original!='unobserved' and all(x['pass'] for x in cases)}
    if error:report['error']=error
    (root/'result.json').write_text(json.dumps(report,ensure_ascii=True),encoding='ascii');return 0


def main():
    pa=argparse.ArgumentParser();pa.add_argument('--freecad',required=True,type=Path);pa.add_argument('--runtime',required=True,type=Path)
    pa.add_argument('--helper',required=True,type=Path);pa.add_argument('--plugin',required=True,type=Path)
    pa.add_argument('--launcher',type=Path,default=Path(__file__).resolve().with_name('PickerMatrixDesktop.exe'))
    pa.add_argument('--scratch',type=Path,default=Path.cwd());pa.add_argument('--worker',type=Path,help=argparse.SUPPRESS);a=pa.parse_args()
    for f,n in ((a.freecad,'freecad.exe'),(a.runtime,'pulse.exe'),(a.helper,'pulsepick.exe')):
        if not f.is_absolute() or not f.is_file() or f.name.lower()!=n:pa.error('Supply an absolute trusted path to '+n)
    if not a.plugin.is_absolute() or not (a.plugin/'InitGui.py').is_file():pa.error('Supply an absolute trusted plugin source directory')
    if a.worker:return worker(a,a.worker.resolve())
    if not a.launcher.is_absolute() or not a.launcher.is_file() or not a.scratch.is_dir():pa.error('Missing private desktop launcher or scratch parent')
    with tempfile.TemporaryDirectory(prefix='PulseFreeCADMatrix-',dir=a.scratch.resolve()) as tmp:
        root=Path(tmp);(root/'fixture-owned').write_text('owned FreeCAD fixture',encoding='ascii')
        args=[a.launcher,sys.executable,Path(__file__).resolve(),'--worker',root,'--freecad',a.freecad,'--runtime',a.runtime,'--helper',a.helper,'--plugin',a.plugin]
        rc=subprocess.run([str(x) for x in args],cwd=root,creationflags=m.HIDDEN).returncode
        if rc:return rc
        r=json.loads((root/'result.json').read_text('ascii'));print(json.dumps(r,ensure_ascii=True,indent=2));return 0 if r.get('pass') is True else 1
if __name__=='__main__':sys.exit(main())
