/* ---------- 页面动效 ---------- */
const clamp=(x,a=0,b=1)=>Math.max(a,Math.min(b,x));
[['.l1','不只是'],['.l2','打开文件夹']].forEach(([s,t],k)=>$('h1 '+s).innerHTML=[...t].map((c,i)=>`<span style="--d:${(k*3+i)*70+250}ms"><i>${c}</i></span>`).join(''));
requestAnimationFrame(()=>document.documentElement.classList.add('go'));
const io=new IntersectionObserver(x=>x.forEach(e=>{if(e.isIntersecting){e.target.classList.add('in');io.unobserve(e.target)}}),{rootMargin:'0px 0px -8% 0px'});$$('.rv').forEach(e=>io.observe(e));
/* 界面复刻：随滚动切换 */
const real=$('#real'),SH=VS8;let shotI=-1;real.style.setProperty('--n',SH.length);
$('#shotlist').innerHTML=SH.map((s,i)=>`<button type="button" role="tab" id="st${i}" aria-controls="shotpanel" data-i="${i}"><b>${s.t}</b><span><i>${s.d}</i></span></button>`).join('');
const wide=()=>innerWidth>1000&&innerHeight>620,tabsR=$$('#shotlist button');
function shot(i){if(i===shotI)return;shotI=i;tabsR.forEach((b,j)=>{b.setAttribute('aria-selected',i===j);b.tabIndex=i===j?0:-1});$('#shotpanel').setAttribute('aria-labelledby','st'+i);showRep(i)}
function toShot(i){if(!wide())return shot(i);scrollTo({top:G.real+(G.realH-G.vh)*(i+.35)/SH.length,behavior:RM?'auto':'smooth'})}
$('#shotlist').onclick=e=>{const b=e.target.closest('button');if(b)toShot(+b.dataset.i)};
$('#shotlist').onkeydown=e=>{const d={ArrowDown:1,ArrowRight:1,ArrowUp:-1,ArrowLeft:-1}[e.key];if(d){e.preventDefault();const i=clamp(+e.target.dataset.i+d,0,SH.length-1);toShot(i);$('#st'+i).focus({preventScroll:true})}};
shot(0);
/* 滚动驱动：位置只在尺寸变化时量一次，滚动中不读布局，只改 transform */
const tilt=$('#tilt'),front=$('#front'),pile=$('#pile'),slots=$$('#nav nav a'),tabs=$$('.tab'),G={};let tick=0,lastP=-1,cur=-1;
function measure(){const y=scrollY,r=real.getBoundingClientRect();Object.assign(G,{vh:innerHeight,tilt:tilt.getBoundingClientRect().top+y,real:r.top+y,realH:r.height,wide:wide(),tops:tabs.map(t=>t.nextElementSibling.getBoundingClientRect().top+y)});if(innerWidth>1000)slots.forEach((a,i)=>{const b=a.getBoundingClientRect();tabs[i].style.setProperty('--x',b.left+'px');tabs[i].style.setProperty('--w',b.width+'px')});lastP=cur=-1;onScroll()}
function onScroll(){tick=0;const y=scrollY,vh=G.vh;let c=-1;G.tops.forEach((t,i)=>{if(t<=y+58)c=i});if(c!==cur){cur=c;tabs.forEach((t,i)=>t.classList.toggle('past',i<c))}
  if(!RM){const p=clamp((vh*1.02-G.tilt+y)/(vh*.6)),e=1-(1-p)*(1-p);if(p!==lastP){lastP=p;app.style.transform=p<1?`translateY(${(1-e)*46}%) scale(${.9+e*.1})`:''}
    if(y<vh*1.2){const q=clamp(y/vh);front.style.transform=q?`perspective(1500px) rotateX(${q*-26}deg)`:'';pile.style.transform=q?`translateY(${q*-70}px)`:''}}
  if(G.wide&&y>G.real-vh)shot(clamp(Math.floor(clamp((y-G.real)/(G.realH-vh))*SH.length+.1),0,SH.length-1))}
addEventListener('scroll',()=>{if(!tick)tick=requestAnimationFrame(onScroll)},{passive:true});addEventListener('resize',measure);new ResizeObserver(measure).observe(document.body);measure();
// 屏幕外的分区跳过排版和绘制；先量好真实高度，锚点跳转才不会偏
const park=$$('.dialog,.cards,.more,.know,.get');let parkW=0;function parkAll(){if(innerWidth===parkW)return;parkW=innerWidth;park.forEach(e=>e.style.cssText+=';content-visibility:visible');const hs=park.map(e=>{const c=getComputedStyle(e);return e.getBoundingClientRect().height-parseFloat(c.paddingTop)-parseFloat(c.paddingBottom)});park.forEach((e,i)=>{e.style.containIntrinsicSize='auto '+hs[i]+'px';e.style.contentVisibility='auto'})}
idle(parkAll);let pkt;addEventListener('resize',()=>{clearTimeout(pkt);pkt=setTimeout(parkAll,200)});
/* 拼音演示：真的在用同一套匹配器 */
const PN=['重庆行程.csv','音乐清单.json','城市夜景.jpg','品牌设计','山湖晨雾.jpg','画册说明.md','交付明细.csv'],PQ=['cq','yinyue','shms','yj','jfmx','sh'].filter(q=>PN.some(n=>match(q,n.replace(/\.\w+$/,''))));
const pyEl=$('#py');function pyDraw(q){pyEl.innerHTML=`<div class="pyi">${I('search')}<span>${q}</span><u></u></div>`+PN.map(n=>{const b=n.replace(/\.\w+$/,''),m=q?match(q,b):[0,0];return`<p class="${m?'':'off'}"><img src="${/jpg/.test(n)?ICO.image:/\./.test(n)?ICO.document_text:ICO.folder}" alt=""><span>${m&&m[1]?b.slice(0,m[0])+'<mark>'+b.slice(m[0],m[0]+m[1])+'</mark>'+b.slice(m[0]+m[1]):b}</span></p>`}).join('')}
pyDraw(RM?'cq':'');
const AL=[['D:\\2026\\KH-0417_v3_final','秋季画册'],['E:\\备份\\新建文件夹 (3)','老照片'],['\\\\NAS\\pub\\2026Q4_ref','参考素材']],al=$('#alias');function alDraw(i){al.innerHTML=`<s>${AL[i][0]}</s><b><img src="${ICO.folder}" alt=""><span>${[...AL[i][1]].map((c,k)=>`<i style="--d:${k*60+200}ms">${c}</i>`).join('')}</span></b>`}alDraw(0);
const vis=(el,f)=>{let on=false;new IntersectionObserver(x=>{const n=x[0].isIntersecting;if(n&&!on){on=true;f(()=>on)}else on=n}).observe(el)};
if(!RM){vis(pyEl,async ok=>{for(let i=0;ok();i++){const q=PQ[i%PQ.length];for(let k=1;k<=q.length&&ok();k++){pyDraw(q.slice(0,k));await wait(190)}await wait(1700);for(let k=q.length-1;k>=0&&ok();k--){pyDraw(q.slice(0,k));await wait(60)}await wait(350)}});
  vis(al,async ok=>{for(let i=1;ok();i++){await wait(2600);if(ok())alDraw(i%3)}});
  $$('.btn.solid').forEach(b=>b.addEventListener('pointermove',e=>{const r=b.getBoundingClientRect();b.style.setProperty('--mx',e.clientX-r.left+'px')}))}
const kb=$$('#keys kbd'),kset=(e,on)=>{const k=e.key===' '?' ':e.key.length===1?e.key.toLowerCase():e.key;kb.forEach(b=>b.dataset.k===k&&b.classList.toggle('hit',on))};addEventListener('keydown',e=>kset(e,true));addEventListener('keyup',e=>kset(e,false));addEventListener('blur',()=>kb.forEach(b=>b.classList.remove('hit')));
/* 首屏文件夹里的东西：抽一份，就在下面的体验窗口里打开 */
[['极夜','4%','20vw','-7deg','64px'],['画册说明','23%','17vw','4deg','20px'],['海岸','42.5%','13.5vw','-3deg','40px'],['晨雾','57.5%','21vw','5deg','74px'],['红岩','78%','19vw','-4deg','58px']].forEach(([k,l,w,r,up],i)=>{const n=Object.values(N).find(n=>n.name.includes(k)&&(n.art||n.parent==='docs')),b=document.createElement('button');b.type='button';if(!n.art)b.className='top';b.style.cssText=`--l:${l};--pw:${w};--r:${r};--up:${up};--d:${.25+i*.08}s`;b.setAttribute('aria-label','在体验窗口里打开 '+n.name);b.title=n.name;
  b.innerHTML=n.art?`<img src="${art(n.art)}" alt="">`:`<span class="doc"><b>秋季画册</b><em>要交付的内容</em>封面主图 1 张<br>内页横图 8 张<br>社交竖图 4 张</span>`;
  b.onclick=()=>{const m=N[n.id];if(!m)return;Object.assign(S,{br:null,menu:null,ql:null});go(m.parent);pick(m.id);S.ql=m.id;draw();$('#try').scrollIntoView({block:'start'})};pile.append(b)});
setTimeout(()=>pile.classList.add('set'),1700);
/* 有多快：所有条同时出发，按真实毫秒数放慢 40 倍 */
{const race=$('#race'),bars=$$('.lane i',race),SLOW=40;let rid=0,seen=false;
const go8=()=>{if(RM)return;const id=++rid,t0=performance.now(),nums=$$('u',race);bars.forEach(b=>{b.getAnimations().forEach(a=>a.cancel());b.animate([{transform:'scaleX(0)'},{transform:`scaleX(${b.dataset.v/100})`}],{duration:b.dataset.v*SLOW,easing:'linear'})});
  const f=()=>{if(id!==rid)return;const ms=(performance.now()-t0)/SLOW;let live=false;nums.forEach((u,i)=>{const v=+bars[i].dataset.v,on=ms<v;live||=on;const t=on?String(ms|0):u.dataset.n;if(u.textContent!==t)u.textContent=t});if(live)requestAnimationFrame(f)};f()};
$('#rgo').onclick=go8;new IntersectionObserver(x=>{if(x[0].isIntersecting&&!seen){seen=true;go8()}},{threshold:.45}).observe(race)}
/* 下载：按钮直接指向最新正式版的安装包；读不到时保留 releases/latest 页面 */
idle(async()=>{try{const r=await(await fetch('https://api.github.com/repos/jimmgreen/pulse/releases/latest')).json(),w81=/NT 6\.3/.test(navigator.userAgent),pick=o=>r.assets.find(a=>(o?/^PulseSetup-[\d.]+-win81\.exe$/:/^PulseSetup-[\d.]+\.exe$/).test(a.name)),m=pick(false),d=w81?pick(true):m;
  if(d&&d.browser_download_url.startsWith('https://github.com/jimmgreen/pulse/releases/download/'))$$('[data-dl]').forEach(b=>{b.href=d.browser_download_url;b.title=d.name});
  if(m){$('#dlsize').textContent=(m.size/1e6).toFixed(1)+' MB';$('#dlver').textContent=m.name.match(/[\d.]+\d/)[0]}}catch{}});
