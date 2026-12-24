"""把 src/ 打包成单文件 index.html。标题字体 Noto Sans SC Black (OFL，由可变字体固定到 wght=900)，用 HEAD_FONT 指定 ttf 路径。依赖: pip install pypinyin fonttools brotli pillow。素材先用 assets.py 提取
图标目录 (Fluent UI System Icons, MIT) 首次构建后缓存在 icons.json。"""
import base64,json,re,os,sys,subprocess,tempfile,collections
from pypinyin import pinyin,Style
H=os.path.dirname(os.path.abspath(__file__));rd=lambda p:open(os.path.join(H,p),encoding='utf8').read()
uri=lambda p,m:f'data:{m};base64,'+base64.b64encode(open(os.path.join(H,p),'rb').read()).decode()
page,css=rd('page.html'),rd('style.css')
js=''.join(rd(f) for f in('core.js','stage.js','app.js','dialog.js','views.js','motion.js'))+'})();'
from PIL import Image
pics=lambda d:{f[:-5]:uri(d+'/'+f,'image/webp') for f in sorted(os.listdir(os.path.join(H,d)))}
def arts():
    o={}
    for k,u in pics('art').items():
        w,h=Image.open(os.path.join(H,'art',k+'.webp')).size;o[k]=[u,round(w/h,3),w,h]
    return o
# 线性图标
cache=os.path.join(H,'icons.json');icons=json.load(open(cache)) if os.path.exists(cache) else {}
src=os.environ.get('FLUENT_ICONS')
need=set('window info warning checkmark color folder subtract maximize dismiss branch_compare layout_column_two chevron_down play arrow_swap eraser text_case_title text_t home history options color layout_column_two text_bullet_list tab_desktop power copy search eye puzzle_piece sparkle keyboard save eye_off delete image layout_cell_four'.split())|set(re.findall(r'#i-([a-z_0-9]+)',page))|set(re.findall(r"I\('([a-z_0-9]+)'\)",js))|{x for x in re.findall(r"\b(?:ib|mi|b|db)\('[a-z]+','([a-z_0-9]+)'",js)}|set(re.findall(r"^ \['([a-z_]+)','",js,re.M))
for n in sorted(need-set(icons)):
    icons[n]=''.join(re.findall(r'<path[^>]*>',open(f'{src}/{n}_20_regular.svg').read()))
json.dump(icons,open(cache,'w'),indent=0)
sym=''.join(f'<symbol id="i-{n}" viewBox="0 0 20 20">{re.sub(chr(32)+"fill=\"[^\"]*\"","",icons[n])}</symbol>' for n in sorted(need))
ico={f[:-13]:uri('ico/'+f,'image/svg+xml') for f in sorted(os.listdir(H+'/ico'))};logo=uri('pulse-logo.svg','image/svg+xml');ico['logo']=logo
# GB2312 一级汉字 + 常用多音字
ch=''.join(bytes([a,b]).decode('gb2312','ignore') for a in range(0xB0,0xD8) for b in range(0xA1,0xFF))+'畔藉岖'
g=collections.OrderedDict()
for c in dict.fromkeys(ch): g.setdefault(pinyin(c,style=Style.NORMAL)[0][0].replace('ü','v'),[]).append(c)
for c,ps in {'重':'chong zhong','长':'chang zhang','行':'xing hang','乐':'le yue','调':'diao tiao','还':'hai huan','都':'du dou','传':'chuan zhuan','藏':'cang zang','会':'hui kuai','参':'can shen','单':'dan shan','曾':'ceng zeng','朝':'chao zhao','降':'jiang xiang','校':'xiao jiao','觉':'jue jiao','数':'shu','便':'bian pian','差':'cha chai','得':'de dei','角':'jiao jue','率':'lv shuai','色':'se shai','石':'shi dan','音':'yin'}.items():
    for p in ps.split():
        if c not in g.setdefault(p,[]): g[p].append(c)
py=';'.join(p+':'+''.join(c) for p,c in g.items())
# 标题字体子集
heads='不只是打开文件夹Pulse秋季画册0123456789.MB秒'+''.join(re.findall(r'<h[12][^>]*>(.*?)</h[12]>',page,re.S));chars=''.join(sorted(set(re.sub(r'<[^>]+>|\s','',heads))))
fc=os.path.join(H,'head.woff2')
subprocess.run([sys.executable,'-m','fontTools.subset',os.environ.get('HEAD_FONT','/tmp/f2/black.ttf'),'--text='+chars,'--flavor=woff2','--output-file='+fc,'--layout-features=*'],check=True)
css=css.replace('{{HEADFONT}}',uri('head.woff2','font/woff2'))
soft={**pics('soft')}
js=js.replace('{{ICO}}',json.dumps(ico)).replace('{{MID}}',json.dumps(pics('mid'))).replace('{{ACR}}',json.dumps(pics('acr'))).replace('{{SOFT}}',json.dumps(soft)).replace('{{PINYIN}}',py).replace('{{THEMES}}',json.dumps(json.load(open(H+'/themes.json')),ensure_ascii=False)).replace('{{WALLS}}',json.dumps(pics('wall'))).replace('{{TEX}}',json.dumps(pics('tex'))).replace('{{ART}}',json.dumps(arts()))
for k,v in {'CSS':css,'SYMBOLS':sym,'LOGO':logo,'FOLDER':ico['folder'],'JS':js}.items(): page=page.replace('{{'+k+'}}',v)
open(os.path.join(H,'../index.html'),'w',encoding='utf8').write(page);print(len(page)//1024,'KB',len(need),'icons',chars)
