const art=k=>ART[k][0];
/* ---------- 虚拟文件 ---------- */
let N={},uid=0;const dims=n=>`${ART[n.art][2]} × ${ART[n.art][3]}`;
const T0=new Date(2026,10,9,9,30).getTime(),MIN=6e4;
function add(parent,name,o={}){const id=o.id||'n'+(++uid);N[id]={id,parent,name,type:'file',size:0,time:T0-uid*47*MIN,tags:[],...o,id};return id}
const dir=(p,n,id)=>add(p,n,{id,type:'dir'});
dir(null,'此电脑','pc');dir('pc','素材盘 (R:)','r');dir('r','Pulse Studio','root');dir(null,'回收站','bin');
dir('root','素材','art');dir('root','待整理','todo');dir('root','交付 A','da');dir('root','交付 B','db');dir('root','文档','docs');
[['极夜','w-aurora-night'],['晨曦','w-aurora-dawn'],['夜潮','w-tide-night'],['晨雾','w-tide-mist'],['北境山湖','alpine'],['海岸日落','coast'],['沙丘光影','dunes'],['林间小径','forest'],['山间夜景','nightfall'],['群山云海','horizon'],['品牌设计','tidal'],['山湖薄雾','mist'],['秋日长坡','autumn'],['极光之夜','aurora'],['漂流时光','drift'],['湖畔暮色','still'],['红岩峡谷','canyon'],['港口清晨','harbor'],['北方来信','north'],['静水','shore']]
 .forEach(([n,a],i)=>add('art',String(i+1).padStart(2,'0')+' '+n+'.jpg',{art:a,ratio:ART[a][1],size:(1800+(i*937)%2600)*1024,tags:i===10?['blue']:i===8?['violet']:[]}));
[['IMG_2041.jpg','alpine',1.5],['IMG_2042.jpg','coast',.73],['IMG_2043 (1).jpg','dunes',1.67],['IMG_2044.jpg','forest',1],['IMG_2045  final.jpg','nightfall',1.5],['IMG_2046 (2).jpg','horizon',.73],['IMG_2047.jpg','tidal',1.67],['IMG_2048.jpg','mist',1]]
 .forEach(([n,a],i)=>add('todo',n,{art:a,ratio:ART[a][1],size:(2300+i*311)*1024}));
const brief='# 秋季画册\n\n把一组山景整理成可以交付的画册。\n\n## 要交付的内容\n\n- 封面主图一张\n- 内页横图八张\n- 社交平台竖图四张\n\n## 命名规则\n\n统一使用「项目_年份_编号」，方便按顺序查找。';
add('da','品牌指南.md',{body:'# 品牌指南\n\n主色取自潮汐，留白优先。',size:1240,time:T0-3e8});add('da','发布清单.md',{body:'# 发布清单\n\n- 核对尺寸\n- 核对命名\n- 打包发送',size:860,time:T0-2e8,id:'x1'});add('da','画册说明.md',{body:brief,size:2050,time:T0-5e7});add('da','原始笔记.txt',{body:'先看光线，再看构图。',size:410});
add('db','品牌指南.md',{body:'# 品牌指南\n\n主色取自潮汐，留白优先。\n\n补充：深色背景使用浅色标志。',size:1512,time:T0-1e8});add('db','发布清单.md',{body:'# 发布清单\n\n- 核对尺寸\n- 核对命名\n- 打包发送',size:860,time:T0-2e8});add('db','画册说明.md',{body:brief,size:1980,time:T0-9e7});add('db','秋季画册.jpg',{id:'album',art:'autumn',ratio:ART.autumn[1],size:2202009,time:T0-9e7});add('db','交付明细.csv',{body:'文件,尺寸,状态\n封面主图,960 × 640,已确认\n内页 01,1000 × 600,已确认\n内页 02,720 × 720,待修图',size:640});
add('docs','画册说明.md',{body:brief,size:2050,tags:['red']});add('docs','重庆行程.csv',{body:'日期,地点,安排\n10 月 2 日,洪崖洞,拍夜景\n10 月 3 日,长江索道,拍江面晨雾\n10 月 4 日,南山,整理素材',size:720});add('docs','音乐清单.json',{body:'{\n  "名称": "画册配乐",\n  "曲目": [\n    { "标题": "晨雾", "时长": 182 },\n    { "标题": "长夜", "时长": 236 }\n  ],\n  "循环": true\n}',size:540});add('docs','窗口布局.cpp',{body:'// 把可用宽度平均分给每个窗格\n#include <vector>\n\nstd::vector<int> split(int width, int count) {\n    std::vector<int> out(count, width / count);\n    out.back() += width % count;\n    return out;\n}',size:1130});

const TAGS=[['red','紧急','#e5484d'],['amber','待审核','#f0a020'],['green','进行中','#2f9e5b'],['violet','灵感','#9457e0'],['blue','参考','#3b82f6']];
const tagC=id=>TAGS.find(t=>t[0]===id);
const kids=p=>Object.values(N).filter(n=>n.parent===p);
const isImg=n=>!!n.art,ext=n=>n.type==='dir'?'':(n.name.match(/\.[^.]+$/)||[''])[0];
const base=n=>n.name.slice(0,n.name.length-ext(n).length);
const EXTC={'.jpg':'#D9822B','.png':'#2E9E6A','.webp':'#7A5AF8','.psd':'#1473E6','.csv':'#1F8A5B','.md':'#6E7C91'};
const TYPE={'.jpg':'图像','.md':'文本文档','.txt':'文本','.csv':'文件','.json':'JSON','.cpp':'C++ 源码'};
const sizeOf=n=>n.type==='dir'?kids(n.id).reduce((a,k)=>a+sizeOf(k),0):n.size;
const fs=b=>b<1024?b+' B':b<1048576?(b/1024).toFixed(1)+' KB':(b/1048576).toFixed(1)+' MB';
const ft=t=>{const d=new Date(t),p=x=>String(x).padStart(2,'0');return`${p(d.getMonth()+1)}-${p(d.getDate())} ${p(d.getHours())}:${p(d.getMinutes())}`};
const folderCard=n=>{const k=kids(n.id).find(x=>x.art),i=[...n.id].reduce((a,c)=>a*31+c.charCodeAt(0)|0,3)>>>0;return fcard(TK[i%7],i%97,k&&art(k.art))};
const icon=n=>n.art?art(n.art,n.ratio):n.type==='dir'?ICO.folder:ICO.document_text;
const chain=id=>{const a=[];while(id){a.unshift(id);id=N[id]?.parent}return a};
function uniq(p,name,skip){const has=x=>kids(p).some(k=>k.id!==skip&&k.name.toLowerCase()===x.toLowerCase());if(!has(name))return name;const m=name.match(/^(.*?)(\.[^.]+)?$/);let i=2;while(has(`${m[1]} (${i})${m[2]||''}`))i++;return`${m[1]} (${i})${m[2]||''}`}

const N0=JSON.stringify(N);
/* ---------- 状态 ---------- */
let app=$('#app'),VIEW={art:'wall',todo:'icons'};
const P=(d)=>({dir:d,back:[],fwd:[],sort:'name',desc:false,filter:'',q:'',tag:'',sel:new Set(),foc:null,size:150});
const newTab=(...d)=>({panes:d.map(P),act:0,cmp:false,only:false});
let S={tabs:[newTab('art')],tab:0,dark:true,glass:true,ai:false,side:false,stage:[],clip:null,menu:null,ql:null,br:null,toast:null,ren:null,log:[],
  ws:[{n:'素材整理',d:['art','todo']},{n:'交付对比',d:['da','db'],c:true}]};
let undo=[];
const tab=()=>S.tabs[S.tab],pane=()=>tab().panes[tab().act];
const view=p=>p.q||p.tag?'details':VIEW[p.dir]||'details';
function op(label,fn){undo.push({label,snap:JSON.stringify(N)});if(undo.length>40)undo.shift();fn();say(label,true)}
function unop(){const u=undo.pop();if(!u)return;N=JSON.parse(u.snap);S.tabs.forEach(t=>t.panes.forEach(p=>{if(!N[p.dir])p.dir='root';p.sel=new Set([...p.sel].filter(i=>N[i]))}));S.stage=S.stage.filter(i=>N[i]);say('已撤销：'+u.label);draw()}
let tt;function say(m,u){S.toast={m,u};clearTimeout(tt);tt=setTimeout(()=>{S.toast=null;drawOver()},5200)}
const inBin=n=>chain(n.id)[0]==='bin';

function items(p){
  let a;
  if(p.q)a=Object.values(N).filter(n=>n.parent&&!['r','root'].includes(n.id)&&!inBin(n)&&match(p.q,base(n)));
  else if(p.tag)a=Object.values(N).filter(n=>n.tags.includes(p.tag)&&!inBin(n));
  else a=kids(p.dir);
  if(p.filter)a=a.filter(n=>match(p.filter,base(n))||n.alias&&match(p.filter,n.alias));
  const t=tab();if(t.cmp&&t.only&&t.panes.length===2)a=a.filter(n=>diff(p,n));
  const f={name:(x,y)=>x.name.localeCompare(y.name,'zh-CN',{numeric:true}),time:(x,y)=>x.time-y.time,type:(x,y)=>ext(x).localeCompare(ext(y)),size:(x,y)=>sizeOf(x)-sizeOf(y)}[p.sort];
  return a.sort((x,y)=>(y.type==='dir')-(x.type==='dir')||f(x,y)*(p.desc?-1:1)||x.name.localeCompare(y.name,'zh-CN'))}
function diff(p,n){const t=tab();if(!t.cmp||t.panes.length!==2)return null;const o=t.panes[t.panes[0]===p?1:0],m=kids(o.dir).find(k=>k.name===n.name);
  if(!m)return['only','仅此侧'];if(n.type==='dir')return null;if(n.time!==m.time)return n.time>m.time?['newer','较新']:['older','较旧'];return n.size!==m.size?['diff','大小不同']:null}

/* ---------- 渲染 ---------- */
function nm(n,p){const e=ext(n),b=base(n),q=p&&(p.filter||p.q);
  const show=n.alias||b,hit=q&&match(q,show);
  let s=hit&&hit[1]?h(show.slice(0,hit[0]))+'<mark>'+h(show.slice(hit[0],hit[0]+hit[1]))+'</mark>'+h(show.slice(hit[0]+hit[1])):h(show);
  return s+(n.alias?`<small>${h(n.name)}</small>`:`<span class="ext">${h(e)}</span>`)}
const dots=n=>n.tags.length?`<span class="dots">${n.tags.map(t=>`<i class="dot" style="background:${tagC(t)[2]}"></i>`).join('')}</span>`:'';
const SKEL=`<div class="a-title"></div><div class="a-left" style="display:contents"></div><div class="a-main"><div class="a-nav"></div><div class="a-tool"></div><div class="a-panes"></div></div><div class="a-stat"></div><div class="a-over" style="display:contents"></div>`;app.innerHTML=SKEL;
const Z=k=>$('.a-'+k,app);
const ib=(a,i,t,x='')=>`<button type="button" class="ib" data-a="${a}" title="${t}" aria-label="${t}" ${x}>${I(i)}</button>`;
const pr=b=>`aria-pressed="${!!b}"`,dis=b=>b?'disabled':'';

function draw(){app.classList.toggle('dark',S.dark);app.classList.toggle('glass',S.glass);app.classList.toggle('ai',S.ai);app.classList.toggle('side',S.side);drawTitle();drawLeft();drawNav();drawPanes();drawOver()}
const title=p=>p.q?`搜索「${p.q}」`:p.tag?'标签：'+tagC(p.tag)[1]:N[p.dir].name;
const cap=[['subtract'],['maximize'],['dismiss']].map(x=>`<span>${I(x[0])}</span>`).join('');
function drawTitle(){Z('title').innerHTML=`<div class="a-logo"><img src="${LOGO}" width="22" height="22" alt="">Pulse<small>文件管理器</small></div>${ib('side','panel_left','侧栏')}<div class="a-tabs">${S.tabs.map((t,i)=>`<div class="a-tab ${i===S.tab?'on':''}"><img src="${ICO.folder}" alt=""><button type="button" data-a="tab" data-i="${i}">${h(title(t.panes[t.act]))}${t.panes.length>1?' · '+t.panes.length:''}</button><button type="button" class="x" data-a="tabx" data-i="${i}" aria-label="关闭标签页">${I('dismiss')}</button></div>`).join('')}${ib('tabn','add','新标签页')}</div><div class="cpill">${ib('glass','square_multiple','透明材质',pr(S.glass))}${ib('dark','dark_theme','切换深浅色')}</div><div class="capb" aria-hidden="true">${cap}</div>`}
function drawLeft(){
  if(S.ai){Z('left').innerHTML=aiHtml();const l=$('.log',app);l.scrollTop=l.scrollHeight;return}
  const p=pane(),plain=!p.q&&!p.tag,s=(d,i,n,c)=>`<button type="button" class="s ${plain&&p.dir===d?'on':''}" data-a="go" data-id="${d}" data-drop="${d}"><img src="${i}" alt=""><span>${n}</span>${c==null?'':`<em>${c}</em>`}</button>`;
  const all=Object.values(N).filter(n=>!inBin(n));
  const hd=(i,n,x='')=>`<h4><img src="${i}" alt="">${n}${x}</h4>`,st=S.stage.filter(i=>N[i]);
  Z('left').innerHTML=`<div class="a-side"><div class="sc">${hd(ICO.star,'快速访问')}${s('art',ICO.image,'素材',kids('art').length)}${s('todo',ICO.folder,'待整理',kids('todo').length)}${s('docs',ICO.document_text,'文档',kids('docs').length)}${s('root',ICO.folder,'Pulse Studio')}${s('bin',ICO.recycle,'回收站',kids('bin').length+' 项')}
  ${hd(ICO.workspace,'工作区',ib('wsadd','add','把当前窗格保存为工作区'))}${S.ws.map((w,i)=>`<button type="button" class="s" data-a="ws" data-i="${i}">${I(w.c?'branch_compare':'layout_column_two')}<span>${h(w.n)}</span><em>${w.d.length} 窗格</em></button>`).join('')}
  ${hd(ICO.tag,'标签')}${TAGS.map(t=>`<button type="button" class="s tg ${p.tag===t[0]?'on':''}" data-a="tagv" data-t="${t[0]}"><i class="dot" style="background:${t[2]}"></i><span>${t[1]}</span><em>${all.filter(n=>n.tags.includes(t[0])).length}</em></button>`).join('')}
  ${hd(ICO.desktop,'此电脑')}<button type="button" class="s drv ${plain&&p.dir==='r'?'on':''}" data-a="go" data-id="r"><img src="${ICO.drive}" alt=""><span>素材盘 (R:)</span><em>65G / 326G</em><i class="mt"><u></u></i></button></div>
  <button type="button" class="tray" data-a="stage" data-drop="stage"><b>临时暂存托盘</b><span class="tb">${st.length?`<span class="tl">${st.slice(-4).map(i=>`<img src="${icon(N[i])}" alt="">`).join('')}</span><strong>${st.length} 项</strong>`:'<strong>暂存区是空的</strong><small>拖入文件，集中复制/移动</small>'}</span></button></div>`}
function drawNav(){const p=pane(),none=!p.sel.size,c=chain(p.dir),bin=p.dir==='bin',n=tab().panes.length;
  Z('nav').innerHTML=ib('back','arrow_left','后退',dis(!p.back.length))+ib('fwd','arrow_right','前进',dis(!p.fwd.length)).replace('"ib"','"ib fw"')+ib('up','arrow_up','上一级',dis(!N[p.dir].parent))+
   `<div class="crumb">${p.q||p.tag?`<button type="button">${h(title(p))}</button>`:c.map(i=>`<button type="button" data-a="go" data-id="${i}" data-drop="${i}">${h(N[i].name)}</button>`).join(I('chevron_right'))}</div>
   <label class="fld gs">${I('search')}<input data-in="q" placeholder="搜索全部" aria-label="搜索全部文件" value="${h(p.q)}" autocomplete="off" spellcheck="false"><kbd>Ctrl+K</kbd></label>`;
  Z('tool').innerHTML=`<button type="button" class="nf" data-a="mk" ${dis(bin||p.q||p.tag)}>${I('add')}新建文件夹</button>${ib('cut','cut','剪切',dis(none))}${ib('copy','copy','复制',dis(none))}${ib('paste','clipboard_paste','粘贴',dis(!S.clip||bin))}${ib('rename','rename','重命名，多选时批量',dis(none))}${ib('del','delete','删除',dis(none))}<i class="vr"></i><button type="button" class="tx" data-a="sortm">${I('arrow_sort')}排序${I('chevron_down')}</button>
   <label class="fld ff">${I('filter')}<input data-in="filter" placeholder="筛选，支持拼音" aria-label="筛选当前文件夹" value="${h(p.filter)}" autocomplete="off" spellcheck="false"></label>${ib('peek','eye','预览',dis(none))}${ib('batch','table_simple','批量重命名')}<i class="sp"></i>${ib('lay','square','单窗格',`data-n="1" ${pr(n===1)}`)}${ib('lay','layout_column_two','双窗格',`data-n="2" ${pr(n===2&&!tab().cmp)}`)}${ib('lay','layout_cell_four','四宫格',`data-n="4" ${pr(n===4)}`).replace('"ib"','"ib lay4"')}${ib('cmp','branch_compare','对比两个窗格',pr(tab().cmp))}`;
  drawStat()}
function drawStat(){const p=pane(),k=[...p.sel].map(i=>N[i]).filter(Boolean),u=undo[undo.length-1],a=items(p),d=a.filter(n=>n.type==='dir').length;
  Z('stat').innerHTML=`<button type="button" class="pill" data-a="ai" ${pr(S.ai)}>${I('sparkle')}AI</button><span>${a.length} 个项目 (${d} 文件夹, ${a.length-d} 文件)</span><span class="ss">${k.length===1?`已选中 1 项: ${h(k[0].name)}  ${fs(sizeOf(k[0]))}`:k.length?`已选中 ${k.length} 项  ${fs(k.reduce((x,n)=>x+sizeOf(n),0))}`:''}</span><i class="sp"></i><button type="button" class="pill" data-a="undo" ${dis(!u)}>${I('arrow_undo')}${u?'撤销 '+h(u.label):'操作记录'}</button>`}
function drawPanes(){const t=tab(),z=Z('panes');flipOld=RM?[]:$$('.list',z).map(grab);const keep=$$('.list',z).map(l=>l.scrollTop);
  z.className='a-panes n'+t.panes.length;
  z.innerHTML=t.panes.map((p,i)=>{const v=view(p),lock=p.q||p.tag;
    let c='';if(t.cmp&&t.panes.length===2){const ds=kids(p.dir).map(n=>diff(p,n)).filter(Boolean);c=`<div class="cmp">${[['only','仅此侧'],['newer','较新'],['older','较旧'],['diff','不同']].map(([k,t])=>[k,t,ds.filter(d=>d[0]===k).length]).filter(x=>x[2]).map(([k,t,c])=>`<span class="${k}"><i class="dot"></i>${t} ${c}</span>`).join('')}<button type="button" data-a="only" ${pr(t.only)}>只看差异</button><button type="button" data-a="cmp">退出</button></div>`}
    return`<section class="pane ${i===t.act?'on':''}" data-p="${i}"><div class="ph"><b>${h(title(p))}</b>${v!=='details'?`<input type="range" min="90" max="280" value="${p.size}" data-in="size" aria-label="图片大小">`:''}${ib('view','text_bullet_list','详细信息',`data-v="details" ${pr(v==='details')} ${dis(lock)}`)}${ib('view','grid','图标',`data-v="icons" ${pr(v==='icons')} ${dis(lock)}`)}${ib('view','image_multiple','照片墙',`data-v="wall" ${pr(v==='wall')} ${dis(lock)}`)}</div>${c}<div class="list" role="listbox" aria-multiselectable="true" aria-label="${h(title(p))}" data-drop="${lock?'':p.dir}"></div></section>`}).join('');
  $$('.list',z).forEach((l,i)=>{fill(i);l.scrollTop=keep[i]||0});flipOld=[]}
let lastKey=[];
function fill(i,quiet){const l=$$('.list',app)[i];if(!l)return;const p=tab().panes[i],key=p.dir+p.q+p.tag,flip=!RM&&!quiet&&lastKey[i]===key?flipOld[i]||grab(l):null;lastKey[i]=key;fill0(i);plate(l,p);
  if(RM||quiet)return;const box=l.getBoundingClientRect();let k=0;$$('[role=option]',l).forEach(e=>{const r=e.getBoundingClientRect();if(r.bottom<box.top||r.top>box.bottom)return;const o=flip?.[e.dataset.id];
    if(o){const dx=o[0]-r.left+box.left,dy=o[1]-r.top+box.top;if(Math.abs(dx)+Math.abs(dy)+Math.abs(o[2]-r.width)>1)e.animate([{transformOrigin:'0 0',transform:`translate(${dx}px,${dy}px) scale(${o[2]/r.width},${o[3]/r.height})`},{transformOrigin:'0 0',transform:'none'}],{duration:o[2]/r.width!==1?260:180,easing:cubic})}
    else e.animate([{opacity:0,transform:flip?'none':'translateY(10px)'},{opacity:1,transform:'none'}],{duration:flip?160:280,delay:flip?60:Math.min(k++*14,220),easing:cubic,fill:'backwards'})})}
let flipOld=[];
const grab=l=>{const b=l.getBoundingClientRect(),o={};$$('[role=option]',l).forEach(e=>{const r=e.getBoundingClientRect();if(r.bottom>b.top-200&&r.top<b.bottom+200)o[e.dataset.id]=[r.left-b.left,r.top-b.top,r.width,r.height]});return o};
// 选中底板在项目之间滑动 (ui_motion.h RectMotion)
function plate(l,p,move){let e=$('.plate',l);const on=p.sel.size===1&&view(p)==='details'&&$(`[data-id="${[...p.sel][0]}"]`,l);l.classList.toggle('hasplate',!!on);if(!on){e?.remove();return}if(!e){e=document.createElement('i');e.className='plate';l.prepend(e);move=false}if(!move){e.style.transition='none'}e.style.transform=`translateY(${on.offsetTop}px)`;e.style.height=on.offsetHeight+'px';if(!move){e.offsetHeight;e.style.transition=''}}
function fill0(i){const p=tab().panes[i],l=$$('.list',app)[i];const a=items(p),v=view(p);
  const at=n=>`data-id="${n.id}" role="option" draggable="${S.ren!==n.id}" ${n.type==='dir'?`data-drop="${n.id}"`:''} aria-selected="${p.sel.has(n.id)}"`,cl=n=>(p.sel.has(n.id)?' sel':'')+(p.foc===n.id?' foc':'');
  const lab=n=>S.ren===n.id?`<input class="ren" data-in="ren" value="${h(n.name)}" aria-label="新名称">`:null;
  if(!a.length){l.innerHTML=`<p class="empty">${p.filter||p.q?`没有匹配「${h(p.filter||p.q)}」的文件，换个关键词试试`:p.dir==='bin'?'回收站是空的':p.tag?'还没有文件用这个标签，右键任意文件即可添加':'这个文件夹是空的，可以把文件拖进来'}</p>`;return}
  if(v==='details'){const c=(k,t,x='')=>`<button type="button" class="${p.sort===k?'on':''} ${x}" data-a="sort" data-k="${k}">${t}${p.sort===k?(p.desc?' ↓':' ↑'):''}</button>`;
    l.innerHTML=`<div class="th" role="presentation">${c('name','名称')}${c('time','修改日期','c-date')}${c('type','类型','c-type')}${c('size','大小')}</div>`+a.map(n=>{const d=diff(p,n);return`<div class="row${cl(n)} ${d?d[0]:''}" ${at(n)}><div class="nm"><img src="${icon(n)}" alt="">${lab(n)||`<span class="t">${nm(n,p)}${p.q||p.tag?`<small>${h(N[n.parent].name)}</small>`:''}</span>${dots(n)}${d?`<span class="chip">${d[1]}</span>`:''}`}</div><span class="c c-date">${ft(n.time)}</span><span class="c c-type">${n.type==='dir'?'文件夹':`<b class="ty" style="--y:${EXTC[ext(n)]||'#6E7C91'}">${ext(n).slice(1).toUpperCase()}</b>${TYPE[ext(n)]||'文件'}`}</span><span class="c c-size">${fs(sizeOf(n))}</span></div>`}).join('')}
  else if(v==='icons'){const s=p.size*.72|0;l.innerHTML=`<div class="grid" style="grid-template-columns:repeat(auto-fill,minmax(${s+26}px,1fr))">`+a.map(n=>`<div class="cell${cl(n)}" ${at(n)}><div class="th0" style="height:${s}px">${n.type==='dir'?`<span class="fcw" style="width:${s}px">${folderCard(n)}</span>`:`<img src="${icon(n)}" alt="" style="${n.art?`height:${n.ratio>1?'auto':s+'px'};width:${n.ratio>1?s+18+'px':'auto'}`:'width:44px'}">`}</div>${lab(n)||`<span class="t">${nm(n,p)}${dots(n)}</span>`}</div>`).join('')+'</div>'}
  else{const W=l.clientWidth-18,g=6;let y=0,row=[],rw=0,out='';const flush=last=>{if(!row.length)return;const hh=last&&rw*p.size<W*.75?p.size:(W-g*(row.length-1))/rw;let x=0;for(const n of row){const r=n.ratio||1,w=r*hh;out+=`<div class="cell${n.art?'':' file'}${cl(n)}" ${at(n)} style="left:${x.toFixed(1)}px;top:${y.toFixed(1)}px;width:${w.toFixed(1)}px;height:${hh.toFixed(1)}px"><img src="${icon(n)}" alt="">${lab(n)||`<span class="t">${nm(n,p)}${dots(n)}</span>`}</div>`;x+=w+g}y+=hh+g;row=[];rw=0};
    for(const n of a){row.push(n);rw+=n.ratio||1;if(rw*p.size+g*(row.length-1)>=W)flush()}flush(true);l.innerHTML=`<div class="wall" style="height:${y}px">${out}</div>`}
  const r=$('.ren',l);if(r){r.focus();r.setSelectionRange(0,base(N[S.ren]).length)}}
function paint(){const p=pane(),t=tab();$$('.pane',app).forEach((e,i)=>{e.classList.toggle('on',i===t.act);const q=t.panes[i];$$('[role=option]',e).forEach(c=>{const s=q.sel.has(c.dataset.id);c.classList.toggle('sel',s);c.classList.toggle('foc',q.foc===c.dataset.id);c.setAttribute('aria-selected',s)});plate($('.list',e),q,true)});drawNavKeep()}
function drawNavKeep(){const f=document.activeElement?.dataset?.in;if(f==='q'||f==='filter')return drawStat();drawNav()}

/* 浮层 */
function drawOver(){const z=Z('over');let s='';
  if(S.ql)s+=qlHtml();if(S.br)s+=brHtml();
  if(S.menu)s+=S.menu.html;
  if(S.toast)s+=`<div class="toast" role="status"><span>${h(S.toast.m)}</span>${S.toast.u?'<button type="button" data-a="undo">撤销</button>':'<i></i>'}</div>`;
  const ok={ql:S.ql,br:!!S.br,menu:S.menu?.html,toast:S.toast?.m},was=drawOver.was||{};drawOver.was=ok;z.innerHTML=s;
  if(ok.ql&&!was.ql){anim($('.veil',z),[{opacity:0},{opacity:1}],{duration:160});const f=$(`.pane.on [data-id="${S.ql}"]`,app),q=$('.ql',z);if(f){const a=f.getBoundingClientRect(),b=q.getBoundingClientRect();anim(q,[{transform:`translate(${a.left+a.width/2-b.left-b.width/2}px,${a.top+a.height/2-b.top-b.height/2}px) scale(${Math.max(.12,a.width/b.width)},${Math.max(.08,a.height/b.height)})`,opacity:.3},{transform:'none',opacity:1}],{duration:320,easing:flight})}}
  if(ok.br&&!was.br){anim($('.veil',z),[{opacity:0},{opacity:1}],{duration:160});anim($('.br',z),[{transform:'translateY(26px) scale(.96)',opacity:0},{}],{duration:300,easing:flight})}
  if(ok.menu&&ok.menu!==was.menu)anim($('.menu',z),[{transform:'translateY(-8px) scale(.97)',opacity:0},{}],{duration:170,easing:flight});
  if(ok.toast&&ok.toast!==was.toast)anim($('.toast',z),[{transform:'translate(-50%,24px) scale(.86)',opacity:0},{transform:'translate(-50%,0)',opacity:1}],{duration:360,easing:easeBack});
  if(S.menu){const m=$('.menu',z);m.style.left=Math.max(6,Math.min(S.menu.x,app.clientWidth-m.offsetWidth-6))+'px';m.style.top=Math.max(6,Math.min(S.menu.y,app.clientHeight-m.offsetHeight-6))+'px'}
  if(S.br)brFill()}
const mi=(a,i,t,k='',x='')=>`<button type="button" class="mi" data-a="${a}" ${x}>${I(i)}${t}<em>${k}</em></button>`;
function ctx(x,y){const p=pane(),k=[...p.sel].map(i=>N[i]);let s='';
  if(k.length){const o=k[0],bin=inBin(o);s+=mi('open','open','打开');if(o.type!=='dir')s+=mi('peek','eye','快速预览','空格');
    if(bin)s+=mi('restore','arrow_reset','还原');
    else{if(o.art?.startsWith('w-')&&k.length===1)s+=mi('wall','color','换上这张图的主题');s+='<hr>'+mi('cut','cut','剪切','Ctrl+X')+mi('copy','copy','复制','Ctrl+C')+mi('tostage','tray_item_add','加入暂存托盘')+'<hr>'+mi('rename','rename',k.length>1?`批量重命名 ${k.length} 项`:'重命名','F2');if(k.length===1)s+=mi('alias','tag',o.alias?'移除别名':'起个别名','Shift+F2');s+=`<div class="tagrow">${TAGS.map(t=>`<button type="button" data-a="tagset" data-t="${t[0]}" aria-label="标签 ${t[1]}" title="${t[1]}" ${pr(k.every(n=>n.tags.includes(t[0])))}><i class="dot" style="background:${t[2]}"></i></button>`).join('')}</div><hr>`+mi('del','delete','删除','Del')}}
  else s=mi('mk','folder_add','新建文件夹')+mi('paste','clipboard_paste','粘贴','Ctrl+V',dis(!S.clip))+mi('all','checkmark_circle','全选','Ctrl+A')+mi('batch','table_simple','批量重命名');
  S.menu={x,y,html:`<div class="menu" role="menu">${s}</div>`};drawOver()}

/* 快速预览 */
function qlHtml(){const n=N[S.ql];if(!n)return'';let b,c='';
  if(n.art){c='img';b=`<img src="${WALLS[n.art.slice(2)]||art(n.art)}" style="max-width:${ART[n.art][2]}px" alt="${h(base(n))}">`}
  else{const t=n.body||'';const e=ext(n);
    if(e==='.md')b='<div class="md">'+h(t).split('\n').map(l=>l.startsWith('# ')?`<h1>${l.slice(2)}</h1>`:l.startsWith('## ')?`<h2>${l.slice(3)}</h2>`:l.startsWith('- ')?`<li>${l.slice(2)}</li>`:l?`<p>${l}</p>`:'').join('')+'</div>';
    else if(e==='.csv')b='<table>'+t.split('\n').map((l,i)=>'<tr>'+l.split(',').map(x=>i?`<td>${h(x)}</td>`:`<th>${h(x)}</th>`).join('')+'</tr>').join('')+'</table>';
    else if(e==='.json'||e==='.cpp')b='<pre>'+t.replace(/(\/\/.*|#include.*)|("[^"]*")|\b(true|false|int|return|std|vector)\b|\b(\d+)\b|[&<>]/g,(m,a,s,k,d)=>a?`<span class="cm">${h(a)}</span>`:s?`<span class="st">${h(s)}</span>`:k?`<span class="k">${k}</span>`:d?`<span class="nu">${d}</span>`:h(m))+'</pre>';
    else b=`<pre>${h(t)}</pre>`}
  const info=n.art?`${dims(n)}，${fs(n.size)}`:fs(n.size);
  return`<div class="veil" data-a="shut"><div class="ql" role="dialog" aria-label="快速预览"><header><b>${h(n.name)}</b><small>${info}</small>${ib('qp','arrow_left','上一个')}${ib('qn','arrow_right','下一个')}${ib('shut','dismiss','关闭')}</header><div class="qb ${c}">${b}</div></div></div>`}
function peek(){const p=pane(),id=p.foc&&p.sel.has(p.foc)?p.foc:[...p.sel][0];if(id&&N[id].type!=='dir'){S.ql=id;drawOver()}}
function qlMove(d){const p=pane(),a=items(p).filter(n=>n.type!=='dir'),i=a.findIndex(n=>n.id===S.ql);const n=a[(i+d+a.length)%a.length];if(!n)return;S.ql=n.id;p.sel=new Set([n.id]);p.foc=n.id;paint();reveal();drawOver();anim($('.qb',app),[{opacity:.2,transform:`translateX(${d*46}px)`},{}],{duration:240})}
const reveal=()=>{const l=$$('.list',app)[tab().act],e=l&&$(`[data-id="${pane().foc}"]`,l);if(!e)return;const a=e.getBoundingClientRect(),b=l.getBoundingClientRect(),sc=1;if(a.top<b.top+32)l.scrollTop-=(b.top+32-a.top)*sc;else if(a.bottom>b.bottom)l.scrollTop+=a.bottom-b.bottom+6};

/* 批量重命名 */
const SV=(o={})=>({steps:['rep','cl','cs'],rep:1,cl:1,cs:1,tp:1,find:'_',to:' ',rx:0,cse:0,all:1,num:1,sp:1,dig:0,mode:'title',tpl:'{name}_{n}',...o});
const PRE={clean:{n:'清理下载的文件名',v:SV()},num:{n:'项目加编号',v:SV({steps:['tp'],tpl:'秋季画册_{n}'})},date:{n:'按日期编号',v:SV({steps:['tp'],tpl:'{date}_{n}'})},trim:{n:'去掉 (1) 和多余空格',v:SV({steps:['cl']})},low:{n:'全部小写，空格换成 -',v:SV({steps:['rep','cl','cs'],find:' ',to:'-',mode:'lower'})},dir:{n:'按文件夹名编号',v:SV({steps:['tp'],tpl:'{folder}_{n}'})}};
const SAY=[['trim','去掉 (1) 和多余空格'],['date','按日期 + 三位序号'],['low','全部小写，空格换成 -'],['dir','按文件夹名编号']];
const STEP={rep:['arrow_swap','替换'],cl:['eraser','删除'],cs:['text_case_title','大小写'],tp:['text_t','模板']};
function batch(ids,pre='clean'){ids=ids.filter(i=>N[i]&&!inBin(N[i]));if(!ids.length)return;S.br={ids,pre,said:'',f:'all',ex:0,clash:'num',...PRE[pre].v};S.menu=null;drawOver()}
const useP=(k,said='')=>{Object.assign(S.br,PRE[k].v,{pre:k,said,steps:[...PRE[k].v.steps]})};
const CASE={keep:x=>x,lower:x=>x.toLowerCase(),upper:x=>x.toUpperCase(),title:x=>x.replace(/(^|[\s_.(（-])([a-z])/g,(m,a,c)=>a+c.toUpperCase())};
function plan(){const b=S.br,out=[],own=new Set(b.ids),used={},esc=x=>x.replace(/[.*+?^${}()|[\]\\]/g,'\\$&');
  b.ids.forEach((id,i)=>{const n=N[id];let s=base(n),e=ext(n),err='';
    for(const k of b.steps){if(!b[k])continue;
      if(k==='rep'&&b.find){try{const r=new RegExp(b.rx?b.find:esc(b.find),(b.all?'g':'')+(b.cse?'':'i'));s=b.rx?s.replace(r,b.to):s.replace(r,()=>b.to)}catch{err='正则有误'}}
      if(k==='cl'){if(b.num)s=s.replace(/\s*\(\d+\)/g,'');if(b.dig)s=s.replace(/\d+/g,'');if(b.sp)s=s.replace(/\s+/g,' ').trim()}
      if(k==='cs'){s=CASE[b.mode](s);if(b.ex)e=CASE[b.mode==='title'?'lower':b.mode](e)}
      if(k==='tp'&&b.tpl)s=b.tpl.replace(/\{name\}/g,()=>s).replace(/\{n\}/g,String(i+1).padStart(3,'0')).replace(/\{folder\}/g,()=>N[n.parent].name).replace(/\{date\}/g,new Date(n.time).toISOString().slice(0,10))}
    if(/[\\/:*?"<>|]/.test(s))err='含非法字符';if(!s.trim())err='名称为空';
    let to=s+e,u=used[n.parent]=used[n.parent]||new Set(kids(n.parent).filter(k=>!own.has(k.id)).map(k=>k.name.toLowerCase())),st='';
    if(!err&&u.has(to.toLowerCase())){if(b.clash==='num'){let k=2;while(u.has(`${s} (${k})${e}`.toLowerCase()))k++;to=`${s} (${k})${e}`;st='已加序号'}else if(b.clash==='skip'){to=n.name;st='跳过'}else err='重名'}
    if(err)to=n.name;u.add(to.toLowerCase());out.push({id,from:n.name,to,err,st:err||st||(to===n.name?'无变化':'将修改')})});
  return out}
const sw=(k,on,t)=>`<input type="checkbox" class="sw" data-b="${k}" ${on?'checked':''} aria-label="${t}">`;
function brHtml(){const b=S.br,chip=(k,t)=>`<button type="button" class="bc" data-a="brc" data-k="${k}" ${pr(b[k])}>${t}</button>`,tx=(k,t,hint='')=>`<label class="ln3"><span>${t}</span><span class="fld"><input data-b="${k}" value="${h(b[k])}" autocomplete="off" spellcheck="false">${hint}</span></label>`,sel=(k,v,o,t)=>`<select data-b="${k}" aria-label="${t}">${o.map(([x,n])=>`<option value="${x}" ${v===x?'selected':''}>${n}</option>`).join('')}</select>`;
  const body={rep:()=>tx('find','查找')+tx('to','替换为')+`<div class="bcs in3">${chip('rx','正则')}${chip('cse','区分大小写')}${chip('all','全部')}</div>`,cl:()=>`<div class="bcs">${chip('num','括号编号 (1)')}${chip('sp','多余空格')}${chip('dig','数字')}</div>`,
    cs:()=>`<div class="bcs sg">${[['keep','不变'],['lower','全小写'],['upper','全大写'],['title','词首大写']].map(([v,t])=>`<button type="button" class="bc" data-a="brm" data-v="${v}" ${pr(b.mode===v)}>${t}</button>`).join('')}</div>`,tp:()=>tx('tpl','格式')+'<p>{name} 原名，{n} 编号，{date} 日期，{folder} 文件夹</p>'};
  const src=N[N[b.ids[0]]?.parent]?.name||'';
  return`<div class="veil"><div class="br" role="dialog" aria-label="批量重命名"><header><i class="bi">${I('rename')}</i><b>批量重命名</b><small>${h(src)} · ${b.ids.length} 个项目</small><i class="sp"></i><div class="bt"><span class="on">${I('text_bullet_list')}规则</span><button type="button" data-a="brai">${I('sparkle')}按内容命名</button></div>${ib('shut','dismiss','关闭')}</header>
  <div class="bai"><p>${I('sparkle')}<span class="${b.said?'said':''}">${b.said||'用一句话说想怎么改，网页版请从下面选一句'}</span></p><div class="bcs"><small>试试：</small>${SAY.map(([k,t])=>`<button type="button" class="bc" data-a="pre" data-k="${k}">${t}</button>`).join('')}</div></div>
  <div class="bb"><div class="steps"><div class="sc3"><div class="sh"><b>步骤</b><small>${b.steps.length}</small>${b.steps.length<4?`<button type="button" class="lk3" data-a="bradd">${I('add')}添加步骤</button>`:''}</div>${b.steps.map((k,i)=>`<div class="step"><div class="st3"><i class="no">${i+1}</i>${I(STEP[k][0])}<b>${STEP[k][1]}</b>${sw(k,b[k],'启用'+STEP[k][1])}<button type="button" class="ib" data-a="brx" data-k="${k}" aria-label="移除步骤 ${STEP[k][1]}">${I('dismiss')}</button></div>${body[k]()}</div>`).join('')||'<p class="empty">还没有步骤，点右上角添加</p>'}</div><div class="ps">预设${sel('pre',b.pre,Object.entries(PRE).map(([k,v])=>[k,v.n]),'预设')}</div></div><div class="res"></div></div>
  <footer><label class="exl">${sw('ex',b.ex,'同时修改扩展名')}<span>同时修改扩展名</span></label><i class="vr"></i><span class="cf">重名时</span>${sel('clash',b.clash,[['num','自动加序号'],['skip','跳过'],['stop','阻止执行']],'重名时')}<span class="nb"></span><button type="button" class="sb" data-a="shut">取消</button><button type="button" class="pb" data-a="brgo"></button></footer></div></div>`}
function brFill(){const r=plan(),b=S.br,F={all:()=>1,chg:x=>x.to!==x.from&&!x.err,bad:x=>x.err||/序号|跳过/.test(x.st),same:x=>x.to===x.from&&!x.err},k=r.filter(x=>x.to!==x.from).length,bad=r.some(x=>x.err);
  $('.res',app).innerHTML=`<div class="rt">${[['all','全部'],['chg','将修改'],['bad','需要注意'],['same','无变化']].map(([f,t])=>`<button type="button" data-a="brf" data-f="${f}" ${pr(b.f===f)}>${t}<small>${r.filter(F[f]).length}</small></button>`).join('')}</div><div class="rr h"><i></i><span>原名</span><i></i><span>新名</span><small>状态</small></div>`+r.filter(F[b.f]).map(x=>{let i=0,j=0;const a=x.from,c=x.to;while(i<a.length&&i<c.length&&a[i]===c[i])i++;while(j<a.length-i&&j<c.length-i&&a[a.length-1-j]===c[c.length-1-j])j++;const m=(s,t)=>h(s.slice(0,i))+(s.length-j>i?`<${t}>${h(s.slice(i,s.length-j))}</${t}>`:'')+h(s.slice(s.length-j));return`<div class="rr ${x.err?'bad':x.to===x.from?'same':''}"><img src="${ICO.image}" alt=""><span>${m(a,'del')}</span>${I('arrow_right')}<span>${m(c,'ins')}</span><small>${x.st}</small></div>`}).join('');
  $('.nb',app).innerHTML=`<b>${k}</b> 个将被重命名 · ${r.length-k} 个无变化`;const g=$('[data-a=brgo]',app);g.textContent=k?`重命名 ${k} 项`:'没有变化';g.disabled=!k||bad}

/* 助手（预设演示） */
const Q=[['name','给「待整理」里的图片提一套统一的命名'],['big','哪些文件最占地方？'],['night','找出和夜晚有关的图片'],['diff','两份交付差在哪？']];
function aiPlan(){return items({...P('todo')}).filter(isImg).map((n,i)=>({id:n.id,from:n.name,to:`工作室_2026_${String(i+1).padStart(3,'0')}.jpg`}))}
function ask(k){const q=Q.find(x=>x[0]===k)[1];let r;const lk=n=>`<button type="button" class="lk" data-a="find" data-id="${n.id}">${h(n.name)}</button>`;
  const files=Object.values(N).filter(n=>n.type!=='dir'&&!inBin(n));
  if(k==='name'){const p=aiPlan();r=p.length?{plan:p,html:`<p>按列表顺序编号，保留扩展名。确认之前不会改动任何文件。</p><table><tr><th>现在</th><th>建议</th></tr>${p.slice(0,4).map(x=>`<tr><td>${h(x.from)}</td><td>${h(x.to)}</td></tr>`).join('')}</table><p>共 ${p.length} 项${p.length>4?`，另外 ${p.length-4} 项同理`:''}。</p>`}:{html:'<p>「待整理」里没有图片了。</p>'}}
  if(k==='big')r={html:`<p>按大小排在最前的是：</p><table>${files.sort((a,b)=>b.size-a.size).slice(0,5).map(n=>`<tr><td>${lk(n)}</td><td>${fs(n.size)}</td></tr>`).join('')}</table>`};
  if(k==='night'){const a=files.filter(n=>n.art&&/夜|暮/.test(n.name));r={html:`<p>从文件名看，找到 ${a.length} 张：</p>${a.map(n=>`<p>${lk(n)}</p>`).join('')}`}}
  if(k==='diff'){const A=kids('da'),B=kids('db'),o=(x,y)=>x.filter(n=>!y.some(m=>m.name===n.name)).map(n=>h(n.name)).join('、')||'无',d=A.filter(n=>B.some(m=>m.name===n.name&&(m.size!==n.size||m.time!==n.time))).map(n=>h(n.name)).join('、')||'无';r={html:`<p>只在交付 A：${o(A,B)}</p><p>只在交付 B：${o(B,A)}</p><p>同名但不同：${d}</p><div class="acts"><button type="button" class="sb" data-a="ws" data-i="1">打开对比视图</button></div>`}}
  S.log.push({me:q},r);drawLeft()}
function aiHtml(){return`<div class="as"><header>${I('sparkle')}<b>Pulse 助手</b>${ib('ai','dismiss','关闭助手')}</header><div class="log"><p class="note">预设演示，没有连接模型</p>${S.log.length?'':'<p>选一个问题试试。涉及改动时，助手只给方案，由你确认后才执行。</p>'}${S.log.map((m,i)=>m.me?`<div class="me">${h(m.me)}</div>`:`<div class="bot">${m.html}${m.plan?(m.done?`<p><b>${m.done}</b></p>`:`<div class="acts"><button type="button" class="pb" data-a="aiok" data-i="${i}">确认执行</button><button type="button" class="sb" data-a="aino" data-i="${i}">拒绝</button><button type="button" class="sb" data-a="aibr" data-i="${i}">自己调整</button></div>`):''}</div>`).join('')}</div><div class="ask">${Q.map(q=>`<button type="button" class="pr" data-a="ask" data-k="${q[0]}">${q[1]}</button>`).join('')}</div></div>`}

/* ---------- 操作 ---------- */
function go(d,p=pane(),hist=true){if(!N[d])return;if(hist&&(p.dir!==d||p.q||p.tag)){p.back.push(p.dir);p.fwd=[]}Object.assign(p,{dir:d,q:'',tag:'',filter:'',foc:null});p.sel=new Set();S.ren=null;if(innerWidth<=760)S.side=false;draw();$$('.list',app).forEach((l,i)=>i===tab().act&&(l.scrollTop=0))}
function openN(id){const n=N[id];if(!n)return;if(n.type==='dir')go(id);else{S.ql=id;drawOver()}}
function clone(id,to){const n=N[id],k='n'+(++uid),ch=kids(id);N[k]={...n,id:k,parent:to,tags:[...n.tags],name:uniq(to,n.name)};ch.forEach(c=>clone(c.id,k))}
function put(ids,to,copy){ids=ids.filter(i=>N[i]&&!chain(to).includes(i)&&(copy||N[i].parent!==to));if(!ids.length)return;
  op(`${copy?'复制':'移动'} ${ids.length} 项到「${N[to].name}」`,()=>ids.forEach(i=>copy?clone(i,to):(N[i].name=uniq(to,N[i].name,i),N[i].parent=to)))}
function layout(n){const t=tab(),d=['todo','docs','da'];while(t.panes.length<n)t.panes.push(P(d[t.panes.length-1]));t.panes.length=n;t.act=Math.min(t.act,n-1);if(n!==2)t.cmp=false}
const A={
  side(){if(S.ai)S.ai=false;else if(innerWidth<=760)S.side=!S.side;else{app.classList.toggle('noside');setTimeout(drawPanes,RM?0:260);return}draw()},
  tab(e){S.tab=+e.dataset.i;draw()},tabn(){S.tabs.push(newTab('root'));S.tab=S.tabs.length-1;draw()},
  tabx(e){const i=+e.dataset.i;S.tabs.splice(i,1);if(!S.tabs.length)S.tabs=[newTab('art')];if(i<S.tab||S.tab>=S.tabs.length)S.tab=Math.max(0,S.tab-1);draw()},
  dark(b,e){setTheme(TH[theme].pair,e)},
  sortm(e){const r=e.getBoundingClientRect(),a=app.getBoundingClientRect(),p=pane();S.menu={x:r.left-a.left,y:r.bottom-a.top+4,html:`<div class="menu" role="menu">${[['name','名称'],['time','修改日期'],['type','文件类别'],['size','大小']].map(([k,t])=>`<button type="button" class="mi" data-a="sort" data-k="${k}">${p.sort===k?I('checkmark'):'<i class="i"></i>'}${t}<em>${p.sort===k?(p.desc?'降序':'升序'):''}</em></button>`).join('')}</div>`};drawOver()},glass(){S.glass=!S.glass;draw()},go(e){go(e.dataset.id)},
  back(){const p=pane(),d=p.back.pop();if(d){p.fwd.push(p.dir);go(d,p,false)}},fwd(){const p=pane(),d=p.fwd.pop();if(d){p.back.push(p.dir);go(d,p,false)}},up(){const u=N[pane().dir].parent;if(u)go(u)},
  ws(e){const w=S.ws[+e.dataset.i];S.tabs[S.tab]={...newTab(...w.d),cmp:!!w.c};if(innerWidth<=760){S.side=false;S.ai=false}draw()},
  wsadd(){const t=tab();S.ws.push({n:t.panes.map(p=>N[p.dir].name).join(' + ').slice(0,14),d:t.panes.map(p=>p.dir),c:t.cmp});say('已把当前窗格保存为工作区');draw()},
  tagv(e){const p=pane();p.tag=e.dataset.t;p.q=p.filter='';p.sel=new Set();S.side=false;draw()},
  tagset(e){const t=e.dataset.t,k=[...pane().sel],on=k.every(i=>N[i].tags.includes(t));S.menu=null;op(`${on?'移除':'添加'}标签「${tagC(t)[1]}」`,()=>k.forEach(i=>N[i].tags=on?N[i].tags.filter(x=>x!==t):[...new Set([...N[i].tags,t])]));draw()},
  view(e){const p=pane();VIEW[p.dir]=e.dataset.v;draw()},sort(e){const p=pane(),k=e.dataset.k;if(p.sort===k)p.desc=!p.desc;else{p.sort=k;p.desc=false}if(S.menu){S.menu=null;drawOver()}drawPanes()},
  lay(e){layout(+e.dataset.n);draw()},only(){tab().only=!tab().only;draw()},
  cmp(){const t=tab();if(t.cmp)t.cmp=t.only=false;else{layout(2);t.cmp=true}draw()},
  ai(){S.ai=!S.ai;app.classList.remove('noside');draw()},ask(e){ask(e.dataset.k)},
  aiok(e){const m=S.log[+e.dataset.i],p=m.plan.filter(x=>N[x.id]&&N[x.id].name===x.from);op(`助手重命名 ${p.length} 项`,()=>p.forEach(x=>N[x.id].name=uniq(N[x.id].parent,x.to,x.id)));m.done=`已执行 ${p.length} 项，可以整组撤销。`;if(pane().dir!=='todo')go('todo');draw()},
  aino(e){S.log[+e.dataset.i].done='已拒绝，没有改动文件。';drawLeft()},aibr(e){batch(S.log[+e.dataset.i].plan.map(x=>x.id),'num')},
  find(e){const n=N[e.dataset.id];if(!n)return;if(innerWidth<=760)S.ai=false;go(n.parent);pane().sel=new Set([n.id]);pane().foc=n.id;paint();reveal()},
  mk(){const p=pane();if(p.q||p.tag||p.dir==='bin')return;let id;op('新建文件夹',()=>id=add(p.dir,uniq(p.dir,'新建文件夹'),{type:'dir',time:Date.now()}));p.filter='';S.ren=id;p.sel=new Set([id]);S.menu=null;draw()},
  open(){S.menu=null;const i=[...pane().sel][0];drawOver();openN(i)},peek(){S.menu=null;peek()},
  cut(){S.clip={ids:[...pane().sel],cut:true};S.menu=null;say(`已剪切 ${S.clip.ids.length} 项`);draw()},copy(){S.clip={ids:[...pane().sel]};S.menu=null;say(`已复制 ${S.clip.ids.length} 项`);draw()},
  paste(){const c=S.clip,p=pane();S.menu=null;if(c&&!p.q&&!p.tag&&p.dir!=='bin'){put(c.ids,p.dir,!c.cut);if(c.cut)S.clip=null}draw()},
  all(){const p=pane();p.sel=new Set(items(p).map(n=>n.id));S.menu=null;drawOver();paint()},
  rename(){const k=[...pane().sel];if(!k.length)return;if(k.length>1)return batch(items(pane()).filter(n=>k.includes(n.id)).map(n=>n.id));S.menu=null;S.ren=k[0];drawOver();fill(tab().act)},
  batch(){const p=pane();let k=items(p).filter(n=>!p.sel.size||p.sel.has(n.id)).filter(n=>n.type!=='dir').map(n=>n.id);if(!k.length){say('这里没有可以重命名的文件');S.menu=null;return drawOver()}batch(k)},
  alias(){const n=N[[...pane().sel][0]];S.menu=null;if(!n)return;if(n.alias)op('移除别名',()=>delete n.alias);else return aliasUi(n);draw()},
  del(){const k=[...pane().sel];S.menu=null;if(!k.length)return;if(inBin(N[k[0]])){const all=[];const w=i=>{kids(i).forEach(c=>w(c.id));all.push(i)};op(`彻底删除 ${k.length} 项`,()=>{k.forEach(w);all.forEach(i=>delete N[i])})}else op(`删除 ${k.length} 项`,()=>k.forEach(i=>{N[i].from=N[i].parent;N[i].parent='bin'}));pane().sel=new Set();pane().foc=null;S.stage=S.stage.filter(i=>N[i]&&!inBin(N[i]));draw()},
  restore(){const k=[...pane().sel];S.menu=null;op(`还原 ${k.length} 项`,()=>k.forEach(i=>{const t=N[N[i].from]?N[i].from:'root';N[i].name=uniq(t,N[i].name,i);N[i].parent=t}));pane().sel=new Set();draw()},
  wall(b,e){const n=N[[...pane().sel][0]];S.menu=null;setTheme(n.art.slice(2),e);say('主题已换成「'+TH[theme].name+'」');drawOver()},
  tostage(){S.stage=[...new Set([...S.stage,...pane().sel])];S.menu=null;say(`暂存托盘里有 ${S.stage.length} 项`);draw()},
  stage(e){if(!S.stage.length){say('把文件拖到暂存托盘，或右键选择「加入暂存托盘」');return drawOver()}const r=e.getBoundingClientRect(),a=app.getBoundingClientRect();S.menu={x:r.left-a.left,y:r.top-a.top-190,html:`<div class="menu"><div class="stl">${S.stage.map(i=>`<div>${h(N[i].name)}</div>`).join('')}</div><hr>${mi('stput','copy','复制到当前文件夹')}${mi('stput','cut','移动到当前文件夹','','data-m="1"')}${mi('stclr','dismiss','清空暂存托盘')}</div>`};drawOver()},
  stput(e){const p=pane();S.menu=null;if(p.q||p.tag||p.dir==='bin')say('请先打开一个文件夹');else{put(S.stage,p.dir,!e.dataset.m);S.stage=[]}draw()},stclr(){S.stage=[];S.menu=null;draw()},
  undo(){unop()},qp(){qlMove(-1)},qn(){qlMove(1)},shut(){S.ql=S.br=null;drawOver();app.focus({preventScroll:true})},
  pre(e){useP(e.dataset.k,e.textContent);drawOver()},brc(e){const k=e.dataset.k;S.br[k]=+!S.br[k];e.setAttribute('aria-pressed',!!S.br[k]);brFill()},brm(e){S.br.mode=e.dataset.v;$$('[data-a=brm]',app).forEach(b=>b.setAttribute('aria-pressed',b===e));brFill()},brf(e){S.br.f=e.dataset.f;brFill()},brx(e){S.br.steps=S.br.steps.filter(k=>k!==e.dataset.k);drawOver()},bradd(){const k=['rep','cl','cs','tp'].find(k=>!S.br.steps.includes(k));if(k){S.br.steps=[...S.br.steps,k];S.br[k]=1;drawOver();const s=$('.sc3',app);s.scrollTop=s.scrollHeight}},
  brai(){say('按内容命名需要连接模型，网页版没有接入');drawOver()},
  brgo(){const r=plan().filter(x=>x.to!==x.from);S.br=null;op(`重命名 ${r.length} 项`,()=>r.forEach(x=>N[x.id].name=x.to));draw();app.focus({preventScroll:true})}};
function aliasUi(n){S.menu={x:app.clientWidth/2-130,y:120,html:`<div class="menu" style="padding:12px;width:280px"><b>给「${h(n.name)}」起个别名</b><label class="fld" style="margin:10px 0 6px"><input data-in="alias" data-id="${n.id}" placeholder="输入后按回车" aria-label="别名"></label><small>真实文件名不会改变</small></div>`};drawOver();$('[data-in=alias]',app).focus()}
function endRen(save){const id=S.ren,i=$('.ren',app);if(!id)return;S.ren=null;const v=i?i.value.trim():'';if(save&&v&&v!==N[id].name){if(/[\\/:*?"<>|]/.test(v))say('文件名不能包含 \\ / : * ? " < > |');else op(`重命名为「${v}」`,()=>N[id].name=uniq(N[id].parent,v,id))}draw()}

/* ---------- 事件 ---------- */
app.addEventListener('click',e=>{
  const pe=e.target.closest('.pane');if(pe&&+pe.dataset.p!==tab().act){tab().act=+pe.dataset.p;if(!e.target.closest('[role=option]'))paint()}
  if(S.menu&&!e.target.closest('.menu')){S.menu=null;drawOver();if(!e.target.closest('[data-a]'))return}
  const o=e.target.closest('[role=option]');
  if(o&&!e.target.closest('input')){const p=pane(),id=o.dataset.id,a=items(p).map(n=>n.id);
    if(coarse||e.detail>=2){p.sel=new Set([id]);p.foc=id;paint();return openN(id)}
    if(e.shiftKey&&p.foc){const i=a.indexOf(p.anchor||p.foc),j=a.indexOf(id);p.sel=new Set(a.slice(Math.min(i,j),Math.max(i,j)+1))}
    else{if(e.ctrlKey||e.metaKey)p.sel.has(id)?p.sel.delete(id):p.sel.add(id);else p.sel=new Set([id]);p.anchor=id}
    p.foc=id;app.focus({preventScroll:true});return paint()}
  const b=e.target.closest('[data-a]');
  if(b){if(b.classList.contains('veil')&&e.target!==b)return;if(b.disabled)return;return A[b.dataset.a](b,e)}
  if(e.target.closest('.list')&&!e.target.closest('input')){const p=pane();if(p.sel.size){p.sel=new Set();paint()}app.focus({preventScroll:true})}});
app.addEventListener('contextmenu',e=>{const l=e.target.closest('.list');if(!l)return;e.preventDefault();const pe=e.target.closest('.pane');tab().act=+pe.dataset.p;const o=e.target.closest('[role=option]'),p=pane();if(o){if(!p.sel.has(o.dataset.id))p.sel=new Set([o.dataset.id]);p.foc=o.dataset.id}else p.sel=new Set();paint();const a=app.getBoundingClientRect();ctx(e.clientX-a.left,e.clientY-a.top)});
app.addEventListener('input',e=>{const t=e.target,p=pane();
  if(t.dataset.b==='pre'){useP(t.value);return drawOver()}
  if(t.dataset.b){S.br[t.dataset.b]=t.type==='checkbox'?t.checked:t.value;return brFill()}
  if(t.dataset.in==='q'){p.q=t.value.trim();p.filter='';p.tag='';p.sel=new Set();const f=$('[data-in=filter]',app);if(f)f.value='';drawTitle();drawPanes();drawStat()}
  if(t.dataset.in==='filter'){p.filter=t.value;p.sel=new Set();drawPanes();drawStat()}
  if(t.dataset.in==='size'){const i=+t.closest('.pane').dataset.p;tab().panes[i].size=+t.value;fill(i,true)}});
app.addEventListener('focusout',e=>{if(e.target.dataset.in==='ren'&&S.ren)setTimeout(()=>endRen(true))});
app.addEventListener('keydown',e=>{
  const t=e.target,typ=t.matches('input:not([type=checkbox]):not([type=range]),select'),c=e.ctrlKey||e.metaKey,k=e.key,p=pane();
  if(e.isComposing)return;
  if(t.dataset.in==='ren'){if(k==='Enter')endRen(true);if(k==='Escape')endRen(false);e.stopPropagation();if(k==='Enter'||k==='Escape')app.focus({preventScroll:true});return}
  if(t.dataset.in==='alias'){if(k==='Enter'){const v=t.value.trim(),n=N[t.dataset.id];S.menu=null;if(v)op(`起别名「${v}」`,()=>n.alias=v);draw();app.focus({preventScroll:true})}if(k==='Escape'){S.menu=null;drawOver();app.focus({preventScroll:true})}return}
  if(k==='Escape'){if(S.menu)S.menu=null;else if(S.ql||S.br)S.ql=S.br=null;else if(p.q||p.filter||p.tag){p.q=p.filter=p.tag='';draw();return app.focus({preventScroll:true})}else p.sel=new Set(),paint();drawOver();return app.focus({preventScroll:true})}
  if(typ||S.br)return;
  if(S.ql){if(k===' '){e.preventDefault();return A.shut()}if(/^Arrow(Left|Up)$/.test(k)){e.preventDefault();return qlMove(-1)}if(/^Arrow(Right|Down)$/.test(k)){e.preventDefault();return qlMove(1)}return}
  if(t.closest('button')&&(k===' '||k==='Enter'))return;
  const run=f=>{e.preventDefault();f()};
  if(c){const m={a:A.all,c:()=>p.sel.size&&A.copy(),x:()=>p.sel.size&&A.cut(),v:A.paste,z:A.undo,j:A.ai,k:()=>$('[data-in=q]',app).focus()}[k.toLowerCase()];if(m&&!e.shiftKey&&!(k.toLowerCase()==='c'&&String(getSelection())))run(m);return}
  if(k===' ')return run(peek);if(k==='Enter')return p.foc&&run(()=>openN(p.foc));if(k==='F2')return run(e.shiftKey?A.alias:A.rename);if(k==='Delete')return run(A.del);if(k==='Backspace')return run(A.up);
  if(/^Arrow|^Home$|^End$/.test(k)){const a=items(p),els=$$('[role=option]',$$('.list',app)[tab().act]);if(!a.length||t.type==='range')return;e.preventDefault();let i=a.findIndex(n=>n.id===p.foc);
    if(i<0)i=0;else if(k==='Home')i=0;else if(k==='End')i=a.length-1;else if(k==='ArrowLeft')i--;else if(k==='ArrowRight')i++;else{const s=k==='ArrowDown'?1:-1,r=els[i].getBoundingClientRect(),cx=r.left+r.width/2;let best=-1,bd=1e9;els.forEach((x,j)=>{const q=x.getBoundingClientRect(),dy=(q.top+q.height/2-r.top-r.height/2)*s;if(dy>6){const d=dy*3+Math.abs(q.left+q.width/2-cx);if(d<bd)bd=d,best=j}});if(best>=0)i=best}
    i=Math.max(0,Math.min(a.length-1,i));const id=a[i].id;if(e.shiftKey){const s=a.findIndex(n=>n.id===(p.anchor||id));p.sel=new Set(a.slice(Math.min(s,i),Math.max(s,i)+1).map(n=>n.id))}else{p.sel=new Set([id]);p.anchor=id}p.foc=id;paint();reveal()}});
/* 拖放 */
let drag=null;const undrop=()=>$$('.drop',app).forEach(x=>x.classList.remove('drop'));
app.addEventListener('dragstart',e=>{const o=e.target.closest?.('[role=option]');if(!o)return e.preventDefault();tab().act=+o.closest('.pane').dataset.p;const p=pane();if(!p.sel.has(o.dataset.id)){p.sel=new Set([o.dataset.id]);p.foc=o.dataset.id;paint()}drag=[...p.sel];e.dataTransfer.setData('text/plain',drag.map(i=>N[i].name).join('\n'));e.dataTransfer.effectAllowed='copyMove'});
const dz=e=>{const d=drag&&e.target.closest?.('[data-drop]');return d&&d.dataset.drop&&!drag.includes(d.dataset.drop)?d:null};
app.addEventListener('dragover',e=>{const d=dz(e);undrop();if(d){e.preventDefault();e.dataTransfer.dropEffect=d.dataset.drop==='stage'||e.ctrlKey?'copy':'move';d.classList.add('drop')}});
app.addEventListener('drop',e=>{const d=dz(e);if(!d)return;e.preventDefault();const to=d.dataset.drop;if(to==='stage'){S.stage=[...new Set([...S.stage,...drag])];say(`暂存托盘里有 ${S.stage.length} 项`)}else if(to==='bin'){pane().sel=new Set(drag);A.del()}else{put(drag,to,e.ctrlKey);pane().sel=new Set()}drag=null;draw()});
app.addEventListener('dragend',()=>{drag=null;undrop()});
let lw=0;new ResizeObserver(()=>{if(app.clientWidth!==lw){lw=app.clientWidth;$$('.list',app).forEach((_,i)=>S.ren||fill(i,true))}}).observe(app);

/* ---------- 体验任务 ---------- */
const only=(...d)=>{Object.assign(S,{ql:null,br:null,menu:null,ai:false,ren:null,side:false});app.classList.remove('noside');S.tabs[S.tab]=newTab(...d)};
const TOUR=[
 ['search','用拼音找文件','已经输入了 sh。山、沙、城市、设计，都能靠拼音匹配。把它改成 xiagu 或 yejing 再看看。',()=>{only('art');VIEW.art='details';pane().filter='sh';draw();const f=$('[data-in=filter]',app);if(!coarse){f.focus({preventScroll:true});f.setSelectionRange(2,2)}}],
 ['eye','按空格预览','左右方向键切换图片，再按一次空格关闭。文档、表格和代码也能这样看。',()=>{only('art');VIEW.art='wall';const n=kids('art')[4]||kids('art')[0];if(n){pane().sel=new Set([n.id]);pane().foc=n.id;S.ql=n.id}draw();app.focus({preventScroll:true})}],
 ['rename','批量重命名','左边改规则，右边立刻看到新名字。满意了再执行，执行后也能撤销。',()=>{only('todo');draw();batch(items(pane()).filter(isImg).map(n=>n.id))}],
 ['branch_compare','对比两份交付','绿色只在这一侧，蓝色较新，琥珀色较旧。可以点「只看差异」，或把缺的文件拖到另一边。',()=>{only('da','db');tab().cmp=true;draw()}],
 ['sparkle','让助手出方案','助手先列出命名方案，等你点确认才会改。这里是预设对话，没有连接模型。',()=>{only('todo');S.ai=true;S.log=[];draw();ask('name')}],
 ['color','换一套主题','图片还是那些图片，窗口和身后的天色一起变。窗口下面一共有八套，随便点。',()=>{only('art');VIEW.art='wall';setTheme(theme==='tide-mist'?'aurora-night':'tide-mist')}],
 ['folder','文件夹卡片','把鼠标停在文件夹上，纸会从里面展开。封面用的是文件夹里的第一张图。',()=>{only('root');VIEW.root='icons';pane().size=270;draw();$$('.a-panes .fcw',app).forEach((c,i)=>{setTimeout(()=>spring(c,1),400+i*130);setTimeout(()=>spring(c,0),1000+i*130)})}]];
$('#tours').innerHTML=TOUR.map((t,i)=>`<button type="button" data-i="${i}" aria-pressed="false">${I(t[0])}${t[1]}</button>`).join('');
$('#coach').textContent='双击打开，右键看菜单，拖动文件换位置。也可以从上面选一件事开始。';
if(coarse)$('#coach').textContent='点一下就能打开。也可以从上面选一件事开始。';
$('#tours').onclick=e=>{const b=e.target.closest('button');if(!b)return;const t=TOUR[+b.dataset.i];$$('#tours button').forEach(x=>x.setAttribute('aria-pressed',x===b));anim($('#coach'),[{opacity:0,transform:'translateY(8px)'},{}],{duration:260});$('#coach').textContent=coarse&&({1:'点右上角的箭头切换图片，点叉号关闭。文档、表格和代码也能这样看。',3:'绿色只在这一侧，蓝色较新，琥珀色较旧。点「只看差异」可以隐藏相同的文件。',6:'点一下文件夹就能进去。封面用的是文件夹里的第一张图。'})[b.dataset.i]||t[2];t[3]();const r=app.getBoundingClientRect();if(r.bottom>innerHeight)$('#try').scrollIntoView({block:'start'})};

$('#copycmd').onclick=async e=>{const b=e.target;try{await navigator.clipboard.writeText($('#cmd').textContent);b.textContent='已复制'}catch{const r=document.createRange();r.selectNodeContents($('#cmd'));const s=getSelection();s.removeAllRanges();s.addRange(r);b.textContent='已选中，请按 Ctrl+C'}setTimeout(()=>b.textContent='复制',2200)};
{const k=kids('art').filter((n,i)=>[0,3,16].includes(i));pane().sel=new Set(k.map(n=>n.id));pane().foc=k[0].id}draw();

