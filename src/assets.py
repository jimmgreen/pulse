"""从 Pulse 仓库提取页面素材与主题令牌。用法: python3 assets.py <pulse 仓库路径>"""
import sys,os,json,shutil
from PIL import Image
R=sys.argv[1];H=os.path.dirname(os.path.abspath(__file__));J=lambda *a:os.path.join(H,*a)
for d in('wall','tex','art','img'):
    shutil.rmtree(J(d),ignore_errors=True);os.makedirs(J(d))
E=R+'/examples/themes/'
WALL={'aurora-night':'aurora/wall/aurora-night','aurora-dawn':'aurora/wall/aurora-dawn','tide-night':'tide/wall/tide','tide-mist':'tide/wall/mist','oat-cocoa':'oat/wall/cocoa','oat-paper':'oat/wall/paper'}
for k,f in WALL.items():
    im=Image.open(E+f+'.jpg').convert('RGB');im.resize((2048,1280),Image.LANCZOS).save(J('wall',k+'.webp'),quality=92 if 'oat' not in k else 70,method=6)
for t in('silver','champagne','violet','crimson','jade','mist','plum'): Image.open(f'{R}/assets/folder-cards/{t}.jpg').convert('RGB').save(J('tex',t+'.webp'),quality=80,method=6)
# 官方照片墙截图 (docs/images/1.0.59/photo-wall.png) 里的示例图；标题区补成纯天空
im=Image.open(R+'/docs/images/1.0.59/photo-wall.png').convert('RGB')
xs=[[(214,493),(499,634),(641,951),(957,1143),(1149,1428)],[(214,332),(338,609),(615,778),(784,1027),(1033,1151),(1157,1428)],[(214,416),(422,725),(731,878),(884,1220),(1226,1428)]]
names=iter('alpine coast dunes forest nightfall horizon tidal mist autumn aurora drift still canyon harbor north shore'.split())
for r,(y0,y1) in zip(xs,[(180,366),(372,535),(541,743)]):
    for x0,x1 in r:
        c=im.crop((x0+3,y0+3,x1-3,y1-3));p=c.load();w,h=c.size
        for y in range(int(h*.255)):
            for x in range(int(w*.6)): p[x,y]=p[w-3,y]
        for y in range(h):
            for x in(0,1): p[x,y]=p[2,y]
        c.resize((w*2,h*2),Image.LANCZOS).save(J('art',next(names)+'.webp'),quality=84,method=6)
for n,f in {'wall':'1.0.59/hero','panes':'panes','quicklook':'quicklook','search':'search','settings':'settings','rename':'1.0.59/batch-rename','compare':'1.0.59/compare','assistant':'1.0.59/assistant'}.items():
    s=Image.open(f'{R}/docs/images/{f}.png').convert('RGB');s=s.crop((1,1,s.width-1,s.height-1));s.save(J('img',n+'.webp'),quality=80,method=6)
# 主题：FluentTokens.h MakeThemeWith 的默认值 + 主题包 manifest
base={'light':dict(background='#F3F5F1',text='#303B50',textSecondary='#66748A',textDisabled='#929CAE',fillHover='#527D700E',fillPressed='#527D7017',fillInput='#FFFFFFE6',strokeCard='#DCE3D9',strokeDivider='#E5EAE3',surfaceTitle='#F1F3EE',surfaceSheet='#F7F8F4',surfaceCard='#FFFFFF',surfaceFlyout='#FFFFFF',headerBackground='#F7F8F4',addressBackground='#FFFFFF',iconFolder='#BCA270',success='#0F7B0F',warning='#9D5D00',danger='#C42B1C',accentText='#FFFFFF'),
 'dark':dict(background='#1A1A1A',text='#FFFFFF',textSecondary='#FFFFFF9B',textDisabled='#FFFFFF66',fillHover='#FFFFFF14',fillPressed='#FFFFFF0F',fillInput='#FFFFFF0F',strokeCard='#FFFFFF0B',strokeDivider='#FFFFFF0F',surfaceTitle='#1A1A1A',surfaceSheet='#202020',surfaceCard='#272727',surfaceFlyout='#2B2B2B',headerBackground='#1E1E1E',addressBackground='#2D2D2D',iconFolder='#FFCD70',success='#6CCB5F',warning='#FCE100',danger='#FF99A4',accentText='#FFFFFF')}
out={}
def put(id,name,pair,dark,wall,accent,tok,met,mat):
    t={**base['dark' if dark else 'light'],**tok};a=accent
    t.setdefault('fillSelected',a+('26' if dark else '18'));t.setdefault('listSelectedStart',a+('73' if dark else '4D'));t.setdefault('listSelectedEnd',a+('1F' if dark else '14'))
    out[id]=dict(name=name,pair=pair,dark=dark,wall=wall,accent=a,t=t,r=met,mat=mat)
put('pulse-light','Pulse 浅色','pulse-dark',0,'','#527D70',{},[12,8],[0,14]);put('pulse-dark','Pulse 深色','pulse-light',1,'','#6E9C8E',{'accentText':'#0E1F1A'},[12,8],[0,14])
for p,l,d in(('aurora','dawn','night'),('tide','mist','night'),('oat','paper','cocoa')):
    m=json.load(open(E+p+'/manifest.json'))['contributes']['themes'][0];mm=m['metrics'];ma=m['material']
    for v,k in((l,'light'),(d,'dark')):
        put(f'{p}-{v}',m['name']['zh']+' '+m['variantNames'][k]['zh'],f'{p}-{d if k=="light" else l}',int(k=='dark'),f'{p}-{v}',m['accentDark'] if k=='dark' else m['accent'],{x:y for x,y in m[k].items()},[mm['radiusWindow'],mm['radiusControl']],[ma.get('panelTransparency',0),ma.get('wallpaperBlur',0)])
json.dump(out,open(J('themes.json'),'w'),ensure_ascii=False,indent=0)
