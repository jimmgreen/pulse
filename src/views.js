/* ---------- 逐个看界面：和上面的体验窗口用同一套渲染代码，只是换了一份状态 ---------- */
const stack=$('#stack');applyTheme(stack,theme);
const mk=(tabs,act,o={})=>()=>({...S,tabs,tab:act,glass:true,dark:!!TH[theme].dark,ai:false,side:false,stage:[],clip:null,menu:null,ql:null,br:null,toast:null,ren:null,log:[],ws:[{n:'素材整理',d:['art','todo']},{n:'交付对比',d:['da','db'],c:true}],...o});
const byN=(d,s)=>kids(d).find(n=>n.name.includes(s)).id,pick=(...i)=>{pane().sel=new Set(i);pane().foc=i[0]};
// 把 app / S / N 临时换成某个复刻窗口的，执行完立刻换回
function inside(v,f){const o=[app,S,N,VIEW,undo,lastKey,flipOld,drawOver.was];[app,S,N,VIEW,undo,lastKey,flipOld,drawOver.was]=[v.app,v.S,v.N,v.V,v.undo,v.lk,[],v.was];try{return f()}finally{Object.assign(v,{S,N,was:drawOver.was});[app,S,N,VIEW,undo,lastKey,flipOld,drawOver.was]=o}}
const typeIn=async(go,q,set)=>{for(let k=1;k<=q.length;k++){if(!go(()=>set(q.slice(0,k))))return;await wait(210)}};
const NAV=[['home','设置首页','on'],['history','最近修改'],['options','已修改','','9'],0,['color','外观'],['layout_cell_four','界面布局','','新'],0,['text_bullet_list','文件列表'],['tab_desktop','标签页与窗口'],0,['power','启动与集成'],['copy','文件操作'],0,['search','搜索与索引'],['eye','快速预览'],['puzzle_piece','扩展商店'],['sparkle','AI 助手','','新'],['text_bullet_list','右键菜单'],['keyboard','快捷键']];
const OPT=[['power','#8b83e8','开机自启','登录 Windows 后自动打开 Pulse',1],['save','#3f8ee0','关闭后继续运行','关闭窗口时最小化到托盘',0],['eye_off','#2ba487','显示隐藏文件','在列表中显示隐藏的文件和文件夹',0],['delete','#dd8a3c','删除前确认','移到回收站前先询问',0],['keyboard','#8b83e8','双击 Ctrl 呼出搜索','需先调整 · 全局搜索',null],['image','#3f8ee0','预览方式','选中文件后按空格键预览','悬停预览']];
const SCN=[['#c98a3a','浏览文件','显示、选择与排序'],['#3f78c9','管理标签页','多开、排列与恢复'],['#7c5cc4','查找文件','搜索快捷键与索引'],['#2a9d83','打开与保存','文件对话框与路径跳转']];
function setPage(){Z('left').innerHTML=`<div class="a-side sset"><h4>设置</h4>${NAV.map(n=>n?`<button type="button" class="s ${n[2]||''}">${I(n[0])}<span>${n[1]}</span>${n[3]?`<em class="${n[3]==='新'?'nw':''}">${n[3]}</em>`:''}</button>`:'<hr>').join('')}</div>`;
  const m=$('.a-main',app);m.classList.add('setm');m.innerHTML=`<div class="fld">${I('search')}<span>搜索设置，试试“关闭到托盘”或“双击 Ctrl”</span><kbd>Ctrl+F</kbd></div><h5>常用设置<small>自定义</small></h5><div class="sg2">${OPT.map(([i,c,t,d,v])=>`<div><span class="q" style="--q:${c}">${I(i)}</span><p><b>${t}</b><small>${d}</small></p>${typeof v==='string'?`<select><option>${v}</option></select>`:`<input type="checkbox" class="sw" ${v?'checked':''} ${v===null?'style="opacity:.4"':''}>`}</div>`).join('')}</div><h5>按场景查找<small>全部场景</small></h5><div class="sc4">${SCN.map(([c,t,d],i)=>`<div style="--q:${c}"><img src="${ICO['scene'+i]}" alt="">${I('arrow_right')}<b>${t}</b><small>${d}</small></div>`).join('')}</div><h5 class="nil0">最近修改<small>查看全部</small></h5><div class="nil">修改设置后，可在这里查看和还原最近的更改。</div>`}
/* t 标题，d 说明，s 初始状态，i 首次绘制，p 循环演示 (go 在画面切走后返回 false) */
const VS8=[
 {t:'照片墙',d:'横图竖图按原比例铺开，不裁成一样的方格。拖一下滑块，整面墙重新排。',s:mk([newTab('art'),newTab('docs')],0),i(){pane().size=170;draw();pick(byN('art','极夜'),byN('art','晨曦'));paint()},
  async p(go){const z=v=>go(()=>{pane().size=v;$('.ph input',app).value=v;drawPanes()});for(;;){await wait(1900);if(!z(230))return;await wait(2100);if(!z(120))return;await wait(1900);if(!z(170))return;if(!go(()=>{const a=kids('art').map(n=>n.id),k=Math.random()*a.length|0;pick(a[k],a[(k+3)%20],a[(k+7)%20]);paint()}))return}}},
 {t:'拼音搜索',d:'输入 sh，「山」「沙」「设计」都会留下，匹配的字高亮。xiagu 就是峡谷。',s:mk([newTab('art'),newTab('todo')],0),i(){VIEW.art='details';pane().filter='sh';draw()},
  async p(go){const set=q=>{pane().filter=q;drawNav();drawPanes()};for(;;)for(const q of['xiagu','yj','sh']){await wait(2300);await typeIn(go,q,set);if(!go(()=>0))return}}},
 {t:'空格预览',d:'Markdown 带排版，表格、代码和图片也能直接看，不用打开别的软件。',s:mk([newTab('docs')],0),i(){const n=byN('docs','画册说明');pick(n);S.ql=n;draw()},
  async p(go){for(;;)for(const f of['重庆行程','窗口布局','音乐清单','画册说明']){await wait(2700);if(!go(()=>{const n=byN('docs',f);pick(n);paint();S.ql=n;drawOver();anim($('.qb',app),[{opacity:.1,transform:'translateX(40px)'},{}],{duration:260})}))return}}},
 {t:'双窗格与暂存托盘',d:'一边文档，一边照片。路上看到有用的先丢进左下角托盘，最后一起复制走。',s:mk([newTab('docs','art'),newTab('da')],0),i(){VIEW.art='wall';tab().act=1;pane().size=110;draw();pick(byN('art','海岸'));paint()},
  async p(go){for(;;)for(const f of['海岸','沙丘','林间','秋日',0]){await wait(1500);if(!go(()=>{if(!f){S.stage=[];drawLeft();return}const n=byN('art',f);pick(n);paint();S.stage=[...S.stage,n];drawLeft();anim($('.tray',app),[{transform:'scale(1.05)'},{}],{duration:260,easing:easeBack})}))return}}},
 {t:'批量重命名',d:'把替换、删除、大小写组合成步骤，执行前看清每个新名字。',s:mk([newTab('todo')],0),i(){draw();batch(items(pane()).map(n=>n.id))},
  async p(go){for(;;)for(const[k,t]of[['date','按日期 + 三位序号'],['low','全部小写，空格换成 -'],['dir','按文件夹名编号'],['clean','']]){await wait(2600);if(t){for(let i=2;i<=t.length;i+=2){if(!go(()=>{const e=$('.bai p span',app);e.textContent=t.slice(0,i);e.className='said'}))return;await wait(70)}}if(!go(()=>{useP(k,t);drawOver();$$('.rr:not(.h)',app).forEach((r,i)=>anim(r,[{opacity:0,transform:'translateX(14px)'},{}],{duration:220,delay:i*28}))}))return}}},
 {t:'目录对比',d:'两份交付并排，差异逐行上色：绿色只在这一侧，蓝色较新，琥珀色较旧。',s:mk([{...newTab('da','db'),cmp:true}],0),i(){draw()},async p(go){for(;;){await wait(2600);if(!go(()=>{tab().only=!tab().only;drawPanes()}))return}}},
 {t:'Pulse 助手',d:'用一句话提需求，先看方案，确认后才动文件，还能整组撤销。',s:mk([newTab('todo')],0,{ai:true}),i(){draw();ask('name')},
  async p(go){for(;;){await wait(3000);if(!go(()=>{const m=S.log[1];m.plan.forEach(x=>N[x.id].name=x.to);m.done=`已执行 ${m.plan.length} 项，可以整组撤销。`;draw()}))return;await wait(3200);if(!go(()=>{N=JSON.parse(N0);S.log=[];draw()}))return;await wait(900);if(!go(()=>ask('name')))return}}},
 {t:'设置首页',d:'常用开关放在最前面，其余按场景找。不用记它藏在哪一级菜单。',c:'set',s:mk([newTab('art')],0),i(){draw();setPage()},async p(go){for(let i=0;;i=(i+1)%4){await wait(1500);if(!go(()=>{const b=$$('.sw',app)[i];b.checked=!b.checked}))return}}}];
stack.innerHTML=VS8.map((v,i)=>`<div class="rep ${v.c||''}" role="img" aria-label="Pulse 界面复刻：${v.t}"><div class="app" inert aria-hidden="true"></div></div>`).join('');
const reps=$$('.rep',stack);let repI=-1,repOn=false,run8=0;
function build8(i){const v=VS8[i];if(!v||v.app)return;v.app=$('.app',reps[i]);v.app.innerHTML=SKEL;Object.assign(v,{N:JSON.parse(N0),V:{art:'wall',todo:'icons'},undo:[],lk:[],was:{}});v.S=v.s();
  inside(v,()=>v.i());}
function play8(){const id=++run8,i=repI,v=VS8[i];if(!repOn||RM||!v?.app)return;v.p(f=>{if(id!==run8||document.hidden&&(run8++,true))return false;inside(v,f);return true}).catch(e=>console.error(e))}
const idle=f=>(window.requestIdleCallback||setTimeout)(f,{timeout:600});
function showRep(i){repI=i;if(!stack.dataset.go)return;build8(i);reps.forEach((r,j)=>{r.classList.toggle('on',j===i);r.classList.toggle('past',j<i)});play8();for(const j of[i+1,i-1])if(VS8[j]&&!VS8[j].app)idle(()=>build8(j))}
const zoom=()=>{const w=stack.clientWidth;stack.style.setProperty('--z',w/1160);if(innerWidth<=760&&stack.dataset.w!=w)VS8.forEach(v=>v.app&&inside(v,()=>{if(app.closest('.set'))return;drawPanes()}));stack.dataset.w=w};
new ResizeObserver(zoom).observe(stack);
near($('#real'),()=>{stack.dataset.go=1;zoom();showRep(repI)},'60%');
new IntersectionObserver(x=>{repOn=x[0].isIntersecting;repOn?play8():run8++},{threshold:.2}).observe(stack);
document.addEventListener('visibilitychange',()=>!document.hidden&&repOn&&play8());
