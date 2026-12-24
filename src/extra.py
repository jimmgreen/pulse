"""从源码生成：设置首页插画 (settings_scene_art.h)、壁纸中图 mid/、预模糊的亚克力底 acr/。用法: python3 extra.py <pulse 仓库>"""
import re,sys,os
from PIL import Image,ImageFilter
H=os.path.dirname(os.path.abspath(__file__));R=sys.argv[1]
t=open(R+'/src/ui/settings_scene_art.h',encoding='utf8').read();t=t[t.index('kLayers[]'):];t=re.sub(r'//.*','',t)
rows=re.findall(r'\{(\d),\s*((?:"[^"]*"\s*)+),(.*?)\}(?=,\s*(?:\{\d,|\}))',t,re.S);svg={}
def paint(s):
    n=re.findall(r'0x[0-9a-f]+|[\d.]+f?',s);n=[x for x in n];c=n[0];e=n[1] if len(n)>1 else '0';o=n[2].rstrip('f') if len(n)>2 else '1'
    return (int(c,16) if c.startswith('0x') else 0),(int(e,16) if e.startswith('0x') else 0),float(o)
for k,(sc,p,rest) in enumerate(rows):
    p=''.join(re.findall(r'"([^"]*)"',p));a=re.findall(r'\{[^{}]*\}|[^,{}\s]+',rest)
    f=paint(a[0]) if a[0]!='{}' else None;l=paint(a[1]) if len(a)>1 and a[1]!='{}' else None;w=float(a[2].rstrip('f')) if len(a)>2 else 1;ang=float(a[3].rstrip('f')) if len(a)>3 else 0;pv=re.findall(r'[\d.]+',a[4]) if len(a)>4 else [0,0]
    d,o=svg.setdefault(int(sc),([],[]));x=''
    for nm,q in(('fill',f),('stroke',l)):
        if not q: x+=f' {nm}="none"';continue
        if q[1]: d.append(f'<linearGradient id="g{k}{nm[0]}" x1="0" y1="0" x2="0" y2="1"><stop stop-color="#{q[0]:06x}"/><stop offset="1" stop-color="#{q[1]:06x}"/></linearGradient>');x+=f' {nm}="url(#g{k}{nm[0]})"'
        else: x+=f' {nm}="#{q[0]:06x}"'
        if q[2]!=1: x+=f' {nm}-opacity="{q[2]}"'
    if l:x+=f' stroke-width="{w}" stroke-linecap="round" stroke-linejoin="round"'
    if ang:x+=f' transform="rotate({ang:g} {pv[0]} {pv[1]})"'
    o.append(f'<path d="{p}"{x}/>')
for i,(d,o) in svg.items(): open(f'{H}/ico/scene{i}_20_color.svg','w').write('<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 72 64"><defs>'+''.join(d)+'</defs>'+''.join(o)+'</svg>')
print({i:len(o) for i,(d,o) in svg.items()})
for d in('mid','acr','soft'):os.makedirs(H+'/'+d,exist_ok=True)
for f in os.listdir(H+'/wall'):
    im=Image.open(H+'/wall/'+f).convert('RGB');im.resize((800,500),1).save(f'{H}/mid/{f}',quality=74,method=6);im.resize((96,60),1).filter(ImageFilter.GaussianBlur(5)).save(f'{H}/acr/{f}',quality=80,method=6)
for d in('tex','art'):
    for f in os.listdir(f'{H}/{d}'):
        im=Image.open(f'{H}/{d}/{f}').convert('RGB');w=64;im.resize((w,round(w*im.height/im.width)),1).filter(ImageFilter.GaussianBlur(2.6)).save(f'{H}/soft/{f}',quality=84,method=6)
