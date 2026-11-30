"""Build an offline VS Code candidate package from local source and your two built helpers."""
import argparse, hashlib, json, struct, zipfile
from pathlib import Path
from xml.sax.saxutils import quoteattr


def helper(p, machine):
    b=p.read_bytes()
    if b[:2]!=b'MZ' or len(b)<64:raise ValueError('not a Windows executable')
    at=struct.unpack_from('<I',b,60)[0]
    if b[at:at+4]!=b'PE\0\0' or struct.unpack_from('<H',b,at+4)[0]!=machine:raise ValueError('helper machine mismatch')
    return b


def build(src, x64, x86, dest):
    pkg=(src/'package.json').read_text('utf-8-sig');j=json.loads(pkg);q=quoteattr
    manifest=f'''<?xml version="1.0" encoding="utf-8"?>
<PackageManifest Version="2.0.0" xmlns="http://schemas.microsoft.com/developer/vsx-schema/2011">
<Metadata><Identity Language="en-US" Id={q(j['name'])} Version={q(j['version'])} Publisher={q(j['publisher'])}/><DisplayName>Pulse Local Picker</DisplayName><Description xml:space="preserve">Explicit picker commands for local Windows workspaces.</Description><Categories>Other</Categories><Properties><Property Id="Microsoft.VisualStudio.Code.Engine" Value={q(j['engines']['vscode'])}/><Property Id="Microsoft.VisualStudio.Code.ExtensionKind" Value="ui"/></Properties></Metadata>
<Installation><InstallationTarget Id="Microsoft.VisualStudio.Code"/></Installation><Dependencies/>
<Assets><Asset Type="Microsoft.VisualStudio.Code.Manifest" Path="extension/package.json" Addressable="true"/></Assets></PackageManifest>'''
    types='''<?xml version="1.0" encoding="utf-8"?><Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="vsixmanifest" ContentType="text/xml"/><Default Extension="json" ContentType="application/json"/><Default Extension="js" ContentType="application/javascript"/><Default Extension="exe" ContentType="application/octet-stream"/></Types>'''
    files={'extension.vsixmanifest':manifest.encode(),'[Content_Types].xml':types.encode(),'extension/package.json':(pkg.rstrip('\n')+'\n').encode(),
           'extension/extension.js':((src/'extension.js').read_text('utf-8-sig').rstrip('\n')+'\n').encode(),
           'extension/bin/x64/PulsePick.exe':helper(x64,0x8664),'extension/bin/x86/PulsePick.exe':helper(x86,0x14c)}
    with zipfile.ZipFile(dest,'x') as z:
        for n,b in sorted(files.items()):
            i=zipfile.ZipInfo(n);i.create_system=0;z.writestr(i,b,compress_type=zipfile.ZIP_DEFLATED,compresslevel=9)
    with zipfile.ZipFile(dest) as z:
        if z.testzip() is not None or any(z.read(n)!=b for n,b in files.items()):raise ValueError('VSIX readback mismatch')
    return hashlib.sha256(dest.read_bytes()).hexdigest()


if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--x64',required=True,type=Path);p.add_argument('--x86',required=True,type=Path);p.add_argument('--output',required=True,type=Path);a=p.parse_args();print(build(Path(__file__).resolve().parent,a.x64,a.x86,a.output))
