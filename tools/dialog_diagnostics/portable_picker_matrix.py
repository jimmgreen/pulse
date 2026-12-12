"""Windows-only, standard-library acceptance runner. Never drives the input desktop.
python portable_picker_matrix.py --runtime D:\\trusted\\pulse.exe --helper D:\\kit\\PulsePick.exe
Place the supplied PickerMatrixDesktop.exe beside this file, or pass --launcher.
Optional --managed compiles real .NET Framework WinForms / WPF callers (no feature installation).
--scratch selects an existing writable parent for an exclusive, self-cleaning fixture.
"""
import argparse, ctypes as C, json, os, platform, subprocess, sys, tempfile, time, uuid
from ctypes import wintypes as W
from pathlib import Path
if os.name != 'nt': raise SystemExit('Windows is required; refusing to simulate UI.')
U=C.WinDLL('user32',use_last_error=True);K=C.WinDLL('kernel32',use_last_error=True)
H=C.c_void_p; D=W.DWORD; P=C.c_size_t; SP=C.c_ssize_t

def bind(lib,symbol,ret,*types):
    f=getattr(lib,symbol);f.argtypes=list(types);f.restype=ret;return f

GetDesk=bind(U,'GetThreadDesktop',H,D);Tid=bind(K,'GetCurrentThreadId',D);GetInfo=bind(U,'GetUserObjectInformationW',W.BOOL,H,C.c_int,H,D,C.POINTER(D))
Close=bind(K,'CloseHandle',W.BOOL,H);ControlId=bind(U,'GetDlgCtrlID',C.c_int,H);Parent=bind(U,'GetParent',H,H)
CB=C.WINFUNCTYPE(W.BOOL,H,SP);Enum=bind(U,'EnumDesktopWindows',W.BOOL,H,CB,SP);EnumChild=bind(U,'EnumChildWindows',W.BOOL,H,CB,SP)
Class=bind(U,'GetClassNameW',C.c_int,H,W.LPWSTR,C.c_int);Title=bind(U,'GetWindowTextW',C.c_int,H,W.LPWSTR,C.c_int);Visible=bind(U,'IsWindowVisible',W.BOOL,H);Enabled=bind(U,'IsWindowEnabled',W.BOOL,H);Exists=bind(U,'IsWindow',W.BOOL,H)
Owner=bind(U,'GetWindow',H,H,C.c_uint);Item=bind(U,'GetDlgItem',H,H,C.c_int);Pid=bind(U,'GetWindowThreadProcessId',D,H,C.POINTER(D));Prop=bind(U,'GetPropW',H,H,W.LPCWSTR)
Post=bind(U,'PostMessageW',W.BOOL,H,C.c_uint,P,SP);Send=bind(U,'SendMessageTimeoutW',H,H,C.c_uint,P,SP,C.c_uint,C.c_uint,C.POINTER(P));OpenProc=bind(K,'OpenProcess',H,D,W.BOOL,D);ProcName=bind(K,'QueryFullProcessImageNameW',W.BOOL,H,D,W.LPWSTR,C.POINTER(D))
HIDDEN=subprocess.CREATE_NO_WINDOW

def private_name():
    b=C.create_unicode_buffer(256);n=D();return b.value if GetInfo(GetDesk(Tid()),2,b,C.sizeof(b),C.byref(n)) else ''

def scoped():
    if not private_name().startswith('Pulse.Matrix.'):raise RuntimeError('Refusing to automate a non-fixture desktop')
def windows(parent=None):
    scoped();out=[];cb=CB(lambda h,_:out.append(h) is None)
    if parent:EnumChild(parent,cb,0)
    else:Enum(GetDesk(Tid()),cb,0)
    return out

def text(fn,h):
    b=C.create_unicode_buffer(600);fn(h,b,len(b));return b.value

def pid(h):p=D();Pid(h,C.byref(p));return p.value

def image(h):
    p=OpenProc(0x1000,False,pid(h));n=D(32768);b=C.create_unicode_buffer(n.value)
    if not p:return ''
    try:return b.value if ProcName(p,0,b,C.byref(n)) else ''
    finally:Close(p)

def until(fn,sec=8):
    end=time.monotonic()+sec
    while time.monotonic()<end:
        v=fn()
        if v:return v
        time.sleep(.045)
    return None

def picker(p=None,runtime=None,tag=None):
    for w in windows():
        if not Visible(w):continue
        c=text(Class,w)
        if c=='PulseFolderPickerWindow':
            if (p and pid(w)==p) or (runtime and os.path.normcase(image(w))==os.path.normcase(str(runtime))) or (tag and text(Title,w)==tag):return w,'pulse'
        if c=='#32770' and (p and pid(w)==p or tag and text(Title,w)==tag) and (Item(w,0x047c) or Item(w,0x0480) or Item(w,0x460)):
            return w,'windows-native'
    return None

def native_edit(w):
    # Modern common dialogs can contain hidden compatibility controls as well as
    # a live filename combo deeper in the tree. Never type into an arbitrary Edit.
    descendants=windows(w)
    for h in descendants:
        if not Visible(h) or not Enabled(h):continue
        cls=text(Class,h).lower();cid=ControlId(h)
        if cid==0x0480 and cls=='edit':return h
        if cid==0x047c and cls in ('comboboxex32','combobox'):
            found=next((c for c in windows(h) if text(Class,c).lower()=='edit' and Visible(c) and Enabled(c)),None)
            if found:return found
    # Windows' modern Save dialog often exposes no cmb13. Its editable filename
    # combo is hosted by FloatNotifySink; navigation and search have other parents.
    # Require the full observed structure and uniqueness, not a translated label.
    candidates=[]
    for h in descendants:
        if text(Class,h)!='Edit' or ControlId(h)!=1001 or not Visible(h) or not Enabled(h):continue
        a=Parent(h);b=Parent(a) if a else None
        if a and b and text(Class,a)=='ComboBox' and text(Class,b)=='FloatNotifySink':candidates.append(h)
    return candidates[0] if len(candidates)==1 else None

def send(w,msg,wp=0,lp=0):
    out=P();return bool(Send(w,msg,wp,lp,3,1500,C.byref(out)))
def type_and_submit(w,kind,value):
    e=until(lambda:(Item(w,102) if kind=='pulse' else native_edit(w)),4)
    if not e or not until(lambda:Enabled(e) and Visible(e),4):raise RuntimeError('filename edit not ready')
    v=C.create_unicode_buffer(value);back=C.create_unicode_buffer(len(value)+64)
    if not(send(e,0xB1,0,-1) and send(e,0xC2,0,C.addressof(v)) and send(e,0xD,len(back),C.addressof(back)) and back.value==value):raise RuntimeError('filename edit did not echo the requested text')
    if kind=='pulse':Post(e,0x100,13,0)
    else:Post(w,0x111,1,0)

def run_case(label,cmd,runtime,root,token,expected,action,explicit=True,tag=None):
    rec={'case':label,'surface':'unobserved','pass':False};p=None;w=None
    try:
        p=subprocess.Popen([str(x) for x in cmd],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,creationflags=HIDDEN)
        win=until(lambda:picker(p.pid,runtime,tag) or ('early' if p.poll() is not None else None),12)
        if not win or win=='early':raise RuntimeError('no correlated file window; process exit=' + str(p.poll()))
        w,kind=win;rec['surface']=kind
        if kind=='pulse':
            host=image(w)
            # Automatic callers can be served by another installed runtime.
            # Avoid exporting the actual executable path in diagnostics.
            rec['host']='caller' if pid(w)==p.pid else ('unknown' if not host else
                'requested' if os.path.normcase(host)==os.path.normcase(str(runtime)) else 'other')
        time.sleep(.30)
        if p.poll() is not None or not Exists(w) or not Visible(w):raise RuntimeError('window closed before test action')
        if explicit and kind!='pulse':raise RuntimeError('not a Pulse window')
        if action=='cancel':Post(w,0x10,0,0)
        elif action=='parent-eof':p.stdin.close();p.stdin=None
        elif action=='folder':Post(w,0x111,1,0)
        elif action in ('refuse','replace'):
            type_and_submit(w,kind,'occupied.step')
            if kind!='pulse' or not until(lambda:Prop(w,'Pulse.PickerOverwriteGeneration'),6):raise RuntimeError('no overwrite banner observed')
            rec['overwriteBanner']=True
            if action=='refuse':
                Post(w,0x100,27,0)
                if not until(lambda:Exists(w) and not Prop(w,'Pulse.PickerOverwriteGeneration'),4):raise RuntimeError('refusal did not return to original window')
                type_and_submit(w,kind,'new-after-refusal')
            else:
                # Tab enters the visible actions at Rename. Advance to
                # Replace, then confirm once. A lone Right now lands on Rename.
                Post(w,0x100,9,0);Post(w,0x100,39,0);Post(w,0x100,13,0)
        else:type_and_submit(w,kind,action)
        # Keep stdin connected until terminal exit; communicate() would itself cancel this API.
        p.wait(timeout=12);raw=p.stdout.read(131072);r=json.loads(raw.decode('utf-8-sig'));paths=r.get('paths');cancel=action in ('cancel','parent-eof')
        rec.update(status=r.get('status'),count=len(paths) if isinstance(paths,list) else None,filterIndex=r.get('filterIndex'),code=p.returncode)
        paths_match=(paths is not None and
            [os.path.normcase(os.path.normpath(x)) for x in paths]==[os.path.normcase(str(x)) for x in expected])
        if cancel:
            valid=p.returncode==1 and r.get('status')=='cancelled' and paths==[]
        else:
            valid=p.returncode==0 and r.get('status')=='accepted' and paths_match
        if not cancel and token is not None:valid=valid and r.get('filterIndex')==token
        if label.endswith('/multi') and not explicit:valid=valid and r.get('content')==['part-marker','notes-marker']
        if not cancel and explicit and cmd[1]=='save':
            valid=valid and all(t.name=='occupied.step' or not t.exists() for t in expected)
        valid=valid and (root/'occupied.step').read_bytes()==b'untouched-original' and not (root/'new-after-refusal.step').exists()
        if action in ('cancel','parent-eof') and until(lambda:picker(p.pid,runtime,tag),.4):valid=False;rec['secondWindow']=True
        if not valid:
            if r.get('status')!=('cancelled' if cancel else 'accepted'):
                raise RuntimeError('unexpected terminal status')
            if token is not None and r.get('filterIndex')!=token:raise RuntimeError('unexpected filter index')
            if not paths_match:
                raise RuntimeError('unexpected result paths or order')
            raise RuntimeError('caller result, file contents or fixture integrity mismatch')
        rec['pass']=True
    except Exception as exc:rec['reason']=str(exc)[:150]
    finally:
        if p and p.poll() is None:
            if w and Exists(w):Post(w,0x10,0,0)
            if p.stdin and not p.stdin.closed:p.stdin.close()
            try:p.wait(timeout=2)
            except subprocess.TimeoutExpired:p.kill();p.wait(timeout=3)
        if p:
            for v in (p.stdin,p.stdout,p.stderr):
                if v and not v.closed:v.close()
    return rec

def managed_build(root,bits):
    fx=Path(os.environ['WINDIR'])/'Microsoft.NET'/'Framework'/'v4.0.30319';wpf=fx/'WPF';out=root/('managed-'+bits+'.exe');src=Path(__file__).with_name('managed_picker_fixture.cs');args=[str(fx/'csc.exe'),'/nologo','/target:exe','/platform:'+bits,'/out:'+str(out),'/reference:System.Windows.Forms.dll','/reference:System.Web.Extensions.dll']
    args+=['/reference:'+str(wpf/(name+'.dll')) for name in ('PresentationFramework','PresentationCore','WindowsBase')];args.append(str(src));r=subprocess.run(args,capture_output=True,timeout=35,creationflags=HIDDEN)
    if r.returncode:raise RuntimeError('local .NET Framework C# build failed: '+r.stdout.decode(errors='replace')[-200:])
    return out

def worker(a,root):
    scoped();r=[];f=root/'files';f.mkdir();sub=f/'subdir';sub.mkdir();p1=f/'部件 A.step';p2=f/'manual data.txt';p1.write_bytes(b'part-marker');p2.write_bytes(b'notes-marker');(f/'occupied.step').write_bytes(b'untouched-original')
    def c(label,mode,flags,ex,action,token=None,d=f):
        cmd=[a.helper,mode,'--runtime',a.runtime,'--directory',str(d),'--watch-stdin',*flags];r.append(run_case('explicit/'+label,cmd,a.runtime,f,token,ex,action))
    ordered='"'+p1.name+'" "'+p2.name+'"';filt=['--filter','Engineering','*.step;*.stp','--ext','step'];c('multi','open',['--multi','--filter','All','*.*','--filter','Engineering','*.step','--index','1'],[p1,p2],ordered,1)
    c('folder','folder',[],[sub],'folder',d=sub);c('cancel','open',[],[],'cancel');c('parent-eof','open',[],[],'parent-eof');c('suffix','save',filt,[f/'新零件.step'],'新零件',0);c('explicit-extension','save',filt,[f/'drawing.stp'],'drawing.stp',0);c('overwrite-refuse','save',filt,[f/'new-after-refusal.step'],'refuse',0);c('overwrite-confirm','save',filt,[f/'occupied.step'],'replace',0)
    if a.managed:
        for bits in ('x86','x64'):
            try:exe=managed_build(root,bits)
            except Exception as exc:r.append({'case':'managed/'+bits,'pass':False,'surface':'not-run','reason':str(exc)});continue
            for framework in ('winforms','wpf'):
                for label,ex,action,idx in [('multi',[p1,p2],ordered,1),('save',[f/'managed-new.step'],'managed-new',0),('cancel',[],'cancel',None)]:
                    tag='Pulse fixture '+uuid.uuid4().hex;r.append(run_case('/'.join((framework,bits,label)),[exe,framework,label,f,tag],a.runtime,f,idx,ex,action,False,tag))
    return r

def main():
    p=argparse.ArgumentParser();p.add_argument('--runtime',required=True,type=Path);p.add_argument('--helper',required=True,type=Path);p.add_argument('--managed',action='store_true');p.add_argument('--launcher',type=Path,default=Path(__file__).resolve().with_name('PickerMatrixDesktop.exe'));p.add_argument('--scratch',type=Path,default=Path.cwd());p.add_argument('--worker',type=Path,help=argparse.SUPPRESS);a=p.parse_args()
    for x,n in ((a.runtime,'pulse.exe'),(a.helper,'pulsepick.exe')):
        if not x.is_absolute() or x.name.lower()!=n or not x.is_file():p.error('Supply a trusted absolute path to '+n)
    if a.worker:
        scoped();root=a.worker.resolve()
        if (root/'fixture-owned').read_text(encoding='ascii')!='owned matrix fixture':return 2
        for key,leaf in [('LOCALAPPDATA','Local'),('APPDATA','Roaming'),('PULSE_TEST_DATA_DIR','pulse-settings'),('TEMP','temp'),('TMP','temp')]:q=root/leaf;q.mkdir(exist_ok=True);os.environ[key]=str(q)
        try:cases=worker(a,root);report={'version':1,'windows':platform.version(),'cases':cases}
        except Exception as e:report={'version':1,'error':str(e)[:240],'cases':[]}
        (root/'result.json').write_text(json.dumps(report,ensure_ascii=True),encoding='ascii');return 0
    if not a.launcher.is_absolute() or not a.launcher.is_file() or not a.scratch.is_dir():p.error('Supply a trusted private desktop launcher and an existing scratch parent')
    with tempfile.TemporaryDirectory(prefix='PulsePickerMatrix-',dir=a.scratch.resolve()) as tmp:
        root=Path(tmp);(root/'fixture-owned').write_text('owned matrix fixture',encoding='ascii');args=[sys.executable,Path(__file__).resolve(),'--worker',root,'--runtime',a.runtime,'--helper',a.helper]
        if a.managed:args.append('--managed')
        code=subprocess.run([str(a.launcher),*[str(x) for x in args]],cwd=root,creationflags=HIDDEN).returncode
        if code:return code
        report=json.loads((root/'result.json').read_text('ascii'));print(json.dumps(report,ensure_ascii=True,indent=2));return 0 if report.get('cases') and all(t['pass'] for t in report['cases']) else 1
if __name__=='__main__':sys.exit(main())
