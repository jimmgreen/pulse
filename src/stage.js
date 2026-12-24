/* ---------- 主题：FluentTokens.h 与主题包 manifest ---------- */
const TH={{THEMES}},WALLS={{WALLS}},TEX={{TEX}},ART={{ART}},MID={{MID}},ACR={{ACR}},SOFT={{SOFT}};
const RM=matchMedia('(prefers-reduced-motion:reduce)').matches,coarse=matchMedia('(hover:none)').matches;
const blob=u=>{const[m,b]=u.split(','),s=atob(b),a=new Uint8Array(s.length);for(let i=0;i<s.length;i++)a[i]=s.charCodeAt(i);return URL.createObjectURL(new Blob([a],{type:m.slice(5).split(';')[0]}))};
for(const o of[WALLS,TEX,MID,ACR,SOFT,ICO])for(const k in o)o[k]=blob(o[k]);for(const k in ART)ART[k][0]=blob(ART[k][0]);
for(const k in WALLS)ART['w-'+k]=[MID[k],1.6,2048,1280];
// 预先模糊好的小图：窗口的亚克力底、文件夹卡片的磨砂正面，不用浏览器实时模糊
const soft=new Map();for(const k in TEX)soft.set(TEX[k],SOFT[k]);for(const k in ART)soft.set(ART[k][0],SOFT[k]||ACR[k.slice(2)]);
const near=(el,f,m='70%')=>new IntersectionObserver((x,o)=>{if(x[0].isIntersecting){o.disconnect();f()}},{rootMargin:m+' 0px'}).observe(el);
let still=0;addEventListener('scroll',()=>{still=performance.now()+140},{passive:true});
const VARS={background:'bg',text:'tx',textSecondary:'t2',fillHover:'hv',fillInput:'in',strokeCard:'cl',strokeDivider:'ln',surfaceTitle:'ttl',surfaceSheet:'sheet',surfaceCard:'card',surfaceFlyout:'fly',iconFolder:'folder',success:'ok',warning:'warn',danger:'bad',accentText:'ont',fillSelected:'sel',listSelectedStart:'s0',listSelectedEnd:'s1',addressBackground:'addr'};
function applyTheme(el,id){const t=TH[id];el.style.setProperty('--ac',t.accent);for(const k in VARS)el.style.setProperty('--'+VARS[k],t.t[k]);el.style.setProperty('--rw',t.r[0]+'px');el.style.setProperty('--rc',Math.min(t.r[1],8)+'px');el.style.setProperty('--pan',t.wall?100-Math.max(t.mat[0],18)+'%':'96%');el.style.setProperty('--acr',ACR[id]?`url(${ACR[id]})`:'none');el.style.colorScheme=t.dark?'dark':'light';el.dataset.dark=t.dark}
const easeBack='cubic-bezier(.34,1.56,.64,1)',cubic='cubic-bezier(.33,1,.68,1)',flight='cubic-bezier(.2,.8,.2,1)',shutE='cubic-bezier(.4,0,.6,1)';
const anim=(e,k,o)=>!RM&&e?.animate?e.animate(k,{easing:cubic,duration:180,fill:'backwards',...o}):null;

/* ---------- 壁纸：WebGL 让原图里的极光和水面动起来 ---------- */
const VS='attribute vec2 p;varying vec2 v;void main(){v=p*.5+.5;gl_Position=vec4(p,0,1);}';
const FS=`precision highp float;varying vec2 v;uniform sampler2D a,b;uniform vec2 r,m,o;uniform float t,k,sc;uniform vec4 pa,pb;
float h(vec2 p){return fract(sin(dot(p,vec2(127.1,311.7)))*43758.5);}
float n(vec2 p){vec2 i=floor(p),f=fract(p);f=f*f*(3.-2.*f);return mix(mix(h(i),h(i+vec2(1,0)),f.x),mix(h(i+vec2(0,1)),h(i+1.),f.x),f.y);}
vec3 S(sampler2D s,vec4 p,vec2 u){float hz=p.x,q=hz-u.y;vec2 d=vec2(0);float g=1.;vec2 mm=m-u;mm.x*=r.x/r.y;float near=exp(-dot(mm,mm)*9.);
 if(p.y>.5&&q>0.){float w=smoothstep(hz,0.,q);
  d.x+=(n(vec2(u.x*5.,u.y*3.-t*.12))-.5)*.05*w+(n(vec2(u.x*42.+t*.7,u.y*9.+t*.25))-.5)*.022*w;
  d.y+=(n(vec2(u.x*14.-t*.18,u.y*20.+t*.5))-.5)*.03*w;d.x+=near*sin(u.y*60.-t*5.)*.004;
  g+=(n(vec2(u.x*90.+t*1.6,u.y*34.-t*.6))-.5)*.35*w*p.z;}
 else if(p.y>.5&&q<=0.){float e=smoothstep(0.,.14,u.y-hz);
  d.y+=(sin(u.x*70.+t*.9)*.35+n(vec2(u.x*22.-t*.5,1.))-.5)*.0016*smoothstep(.05,0.,-q);g+=(n(vec2(u.x*3.+t*.08,t*.1))-.5)*.06;e*=0.;d+=e;}
 if(p.y<.5&&p.z>.5){if(q<0.){float sk=smoothstep(.12,.34,-q);
   d.x+=(n(vec2(u.x*3.2+t*.09,u.y*1.4))-.5)*.085*sk;d.y+=(n(vec2(u.x*5.-t*.13,t*.05))-.5)*.10*sk;d.x+=(n(vec2(u.x*26.+t*.32,2.))-.5)*.008*sk;
   d.y-=near*.02*sk;g+=((n(vec2(u.x*20.-t*.42,t*.12))-.42)*.85+near*.7)*sk*p.w;}
  else{float w=smoothstep(0.,.2,q);d.x+=(n(vec2(u.x*9.,u.y*44.-t*.8))-.5)*.022*w;d.y+=(n(vec2(u.x*20.+t*.4,u.y*30.+t*.7))-.5)*.014*w;g+=near*.25*p.w;}}
 if(p.x<.01){d+=vec2(n(u*2.+t*.05),n(u*2.-t*.05))*.03;g+=near*.28+(n(u*1.6+vec2(t*.09,-t*.06))-.5)*.12;}
 vec3 c=texture2D(s,clamp(u+d,.002,.998)).rgb;return mix(c,c*g,p.w>0.?1.:.6);}
void main(){vec2 u=v;float A=r.x/r.y,I=1.6;if(A>I)u.y=(u.y-1.)*I/A+1.;else u.x=(u.x-.5)*A/I+.5;u.y=(u.y-1.)*.985+1.;u=(u-.5)/1.03+.5;u+=(m-.5)*vec2(-.012,-.006);u.y-=sc;
 vec3 c;if(k<=0.)c=S(b,pb,u);else if(k>=1.)c=S(b,pb,u);else{vec2 z=v-o;z.x*=A;float D=length(z)+(n(v*7.+t)-.5)*.07,R=k*(1.25*max(A,1.));float e=smoothstep(R,R-.05,D);c=mix(S(a,pa,u),S(b,pb,u),e);c+=smoothstep(.05,0.,abs(D-R+.02))*.16*(1.-k);}
 c+=(h(v*r+fract(t))-.5)/170.;gl_FragColor=vec4(c,1);}`;
// 每张图：地平线高度、是否水面、强度参数
const WP={'aurora-night':[.29,0,1,1],'aurora-dawn':[.29,0,1,.32],'tide-night':[.435,1,1,1],'tide-mist':[.44,1,.55,.5],'oat-cocoa':[0,0,0,1],'oat-paper':[0,0,0,.25],'pulse-light':[0,0,0,.2],'pulse-dark':[0,0,0,1]};
function plainWall(id){const c=document.createElement('canvas');c.width=1024;c.height=640;const g=c.getContext('2d'),t=TH[id];g.fillStyle=t.dark?'#17191a':'#e9ece8';g.fillRect(0,0,1024,640);for(const[x,y,r,k]of t.dark?[[200,120,520,'#27433b'],[860,520,520,'#23303f'],[700,40,360,'#3a3226']]:[[180,100,560,'#cfded6'],[860,540,560,'#d3dcea'],[720,40,380,'#efe3cf']]){const q=g.createRadialGradient(x,y,0,x,y,r);q.addColorStop(0,k);q.addColorStop(1,k+'00');g.fillStyle=q;g.fillRect(0,0,1024,640)}return c}
class Wall{
  constructor(el,id){this.el=el;this.cv=$('canvas',el);this.tex={};this.id=id;this.m=[.5,.5];this.mt=[.5,.5];this.o=[.5,.5];this.k=1;this.on=false;this.back(id);this.init().catch(e=>{console.warn(e);this.g=null;this.cv.hidden=true})}
  async init(){const el=this.el;if(Wall.soft){this.cv.hidden=true;return}
    const g=this.g=RM?null:this.cv.getContext('webgl',{alpha:false,antialias:false,powerPreference:'low-power',failIfMajorPerformanceCaveat:true});// 没有显卡加速时（远程桌面、虚拟机）直接用静态壁纸
    const gi=g?.getExtension('WEBGL_debug_renderer_info');if(!g||gi&&/swiftshader|llvmpipe|basic render|software/i.test(g.getParameter(gi.UNMASKED_RENDERER_WEBGL))){Wall.soft=true;g?.getExtension('WEBGL_lose_context')?.loseContext();this.g=null;this.cv.hidden=true;return}
    const sh=(t,s)=>{const x=g.createShader(t);g.shaderSource(x,s);g.compileShader(x);return x},p=g.createProgram();g.attachShader(p,sh(g.VERTEX_SHADER,VS));g.attachShader(p,sh(g.FRAGMENT_SHADER,FS));g.linkProgram(p);const kp=g.getExtension('KHR_parallel_shader_compile');if(kp)for(let i=0;i<200&&!g.getProgramParameter(p,kp.COMPLETION_STATUS_KHR);i++)await new Promise(r=>setTimeout(r,16));if(!g.getProgramParameter(p,g.LINK_STATUS))throw Error(g.getProgramInfoLog(p));g.useProgram(p);
    g.bindBuffer(g.ARRAY_BUFFER,g.createBuffer());g.bufferData(g.ARRAY_BUFFER,new Float32Array([-1,-1,3,-1,-1,3]),g.STATIC_DRAW);const l=g.getAttribLocation(p,'p');g.enableVertexAttribArray(l);g.vertexAttribPointer(l,2,g.FLOAT,false,0,0);
    this.u=Object.fromEntries(['a','b','r','m','o','t','k','sc','pa','pb'].map(n=>[n,g.getUniformLocation(p,n)]));g.uniform1i(this.u.a,0);g.uniform1i(this.u.b,1);
    this.cv.addEventListener('webglcontextlost',e=>{e.preventDefault();this.g=null;this.cv.hidden=true});
    const id=this.id;this.load(id).then(()=>{this.cur=this.prev=this.tex[this.id]?this.id:id;this.size();this.cv.classList.add('ok');this.kick()});
    new ResizeObserver(()=>{this.size();this.kick()}).observe(el);new IntersectionObserver(x=>{this.on=x[0].isIntersecting;this.kick()}).observe(el);
    el.parentElement.addEventListener('pointermove',e=>{const r=el.getBoundingClientRect();this.mt=[(e.clientX-r.left)/r.width,1-(e.clientY-r.top)/r.height]},{passive:true})}
  back(id){this.el.style.backgroundImage=TH[id].wall?`url(${WALLS[id]})`:'none';this.el.style.backgroundColor=TH[id].t.background}
  async load(id){if(this.tex[id])return;const g=this.g;let s;if(TH[id].wall){s=new Image;s.src=WALLS[id];await s.decode()}else s=plainWall(id);const t=this.tex[id]=g.createTexture();g.bindTexture(g.TEXTURE_2D,t);g.pixelStorei(g.UNPACK_FLIP_Y_WEBGL,true);g.texImage2D(g.TEXTURE_2D,0,g.RGB,g.RGB,g.UNSIGNED_BYTE,s);for(const[a,b]of[[g.TEXTURE_MIN_FILTER,g.LINEAR],[g.TEXTURE_MAG_FILTER,g.LINEAR],[g.TEXTURE_WRAP_S,g.CLAMP_TO_EDGE],[g.TEXTURE_WRAP_T,g.CLAMP_TO_EDGE]])g.texParameteri(g.TEXTURE_2D,a,b)}
  size(){const d=Math.min(devicePixelRatio||1,1.1)*.8*Wall.q,w=this.el.clientWidth*d|0,h=this.el.clientHeight*d|0;if(w&&h&&(w!==this.cv.width||h!==this.cv.height)){this.cv.width=w;this.cv.height=h;this.g?.viewport(0,0,w,h)}}
  async set(id,o){this.id=id;if(!this.g||!this.cur){this.back(id);return}await this.load(id);if(this.id!==id)return;this.back(id);this.prev=this.cur;this.cur=id;this.o=o||[.5,.3];this.k=Wall.still?1:0;this.t0=performance.now();this.kick()}
  // 自适应：平时约 30 帧；机器吃力就降分辨率，再不行就停在静态画面
  pace(t){const dt=t-(this.lt||t);this.lt=t;if(dt<=0||dt>1000){this.ac=this.nf=0;return}this.ac=(this.ac||0)+dt;this.nf=(this.nf||0)+1;if(this.ac<1200||this.nf<4)return;const av=this.ac/this.nf;this.ac=this.nf=0;if(av>45){if(Wall.q>.45&&av<120){Wall.q*=.65;walls.forEach(w=>w.size?.())}else Wall.still=true}}
  kick(){if(this.on&&this.g&&this.cur&&!this.raf&&!document.hidden)this.raf=requestAnimationFrame(t=>this.draw(t))}
  draw(t){this.raf=0;const g=this.g,u=this.u;if(!g||!this.on)return;if(Wall.q<1&&this.k>=1&&t<still)return this.kick();this.pace(t);if(this.k>=1&&t-(this.dt||0)<30){return this.kick()}this.dt=t;for(const i of[0,1])this.m[i]+=(this.mt[i]-this.m[i])*.05;
    if(this.k<1)this.k=Math.min(1,((t-this.t0)/1300));const e=this.k<1?this.k*this.k*(3-2*this.k):1;
    g.activeTexture(g.TEXTURE0);g.bindTexture(g.TEXTURE_2D,this.tex[this.prev]);g.activeTexture(g.TEXTURE1);g.bindTexture(g.TEXTURE_2D,this.tex[this.cur]);
    g.uniform2f(u.r,this.cv.width,this.cv.height);g.uniform2f(u.m,...this.m);g.uniform2f(u.o,...this.o);g.uniform1f(u.t,t/1000%900);g.uniform1f(u.k,e);g.uniform1f(u.sc,this.sc||0);g.uniform4f(u.pa,...WP[this.prev]);g.uniform4f(u.pb,...WP[this.cur]);g.drawArrays(g.TRIANGLES,0,3);if(!Wall.still||this.k<1)this.kick()}
}
Wall.q=1;Wall.soft=false;
const mkWall=(s,id)=>{try{return new Wall($(s),id)}catch(e){console.warn(e);$(s+' canvas').hidden=true;return{set(i){this.el=$(s);Wall.prototype.back.call(this,i)},kick(){}}}};
const walls=[mkWall('#sky','aurora-night')];
document.addEventListener('visibilitychange',()=>walls.forEach(w=>w.kick()));
let theme='aurora-night';
function setTheme(id,ev){theme=id;const r=ev?.currentTarget?.getBoundingClientRect?.call(ev.target.closest('button')||ev.target);const s=$('#sky').getBoundingClientRect(),o=r?[(r.left+r.width/2-s.left)/s.width,1-(r.top+r.height/2-s.top)/s.height]:[.5,.35];
  walls[0].set(id,o);applyTheme($('#desk'),id);$$('#dock button').forEach(b=>b.setAttribute('aria-pressed',b.dataset.t===id));const pd=$('.dg.pul');if(pd)applyTheme(pd,id);applyTheme($('#stack'),id);if(typeof S!=='undefined'){S.dark=!!TH[id].dark;draw()}}
$('#dock').innerHTML=['aurora-night','aurora-dawn','tide-night','tide-mist','oat-cocoa','oat-paper','pulse-light','pulse-dark'].map(id=>{const t=TH[id];return`<button type="button" data-t="${id}" aria-pressed="${id===theme}"><span class="mini" style="--b:${t.t.surfaceSheet};--c:${t.t.surfaceCard};--a:${t.accent};--f:${t.t.iconFolder};${t.wall?`background-image:url(${MID[id]})`:`background:${t.t.background}`}"><i><u></u><u></u><u></u></i></span>${t.name}</button>`}).join('');
$('#dock').onclick=e=>{const b=e.target.closest('button');if(b&&b.dataset.t!==theme)setTheme(b.dataset.t,e)};
applyTheme($('#desk'),theme);

/* ---------- 文件夹卡片：ui_pane_list.cpp DrawFolderCard ---------- */
const BACK='M0 40A14 14 0 0 1 14 26H92C102 26 104 24 108 18C112 10 116 6 126 6H226A14 14 0 0 1 240 20V178A14 14 0 0 1 226 192H14A14 14 0 0 1 0 178Z',FRONT='M0 72A14 14 0 0 1 14 58H96C106 58 108 60 112 66C116 74 120 78 130 78H226A14 14 0 0 1 240 92V178A14 14 0 0 1 226 192H14A14 14 0 0 1 0 178Z';
const TEXN={silver:['银丝',0],champagne:['香槟',0],violet:['紫铜',1],crimson:['绯红',1],jade:['墨绿金',1],mist:['雾蓝',0],plum:['暗夜',1]},TK=Object.keys(TEXN);
let fcn=0;
function fcard(tex,seed=0,photo){const g='f'+(++fcn),tone=photo?0:TEXN[tex][1],src=photo||TEX[tex],W=v=>`stop-color="#fff" stop-opacity="${v}"`,fl=!photo&&seed&1?'transform="matrix(-1 0 0 1 240 0)"':'';
  const fan=[[-30,-108,-9],[-10,-124,-3],[10,-120,3.5],[30,-104,9]].map(([x,y,a],i)=>{const dk=(seed+i)%2===0,ink=dk?'#fff':'#000',tl=46+((seed*7+i*5)&15)*2;return`<g class="pg" style="--x:${x}px;--y:${y}px;--a:${a}deg"><g transform="translate(${45+4*i} ${86+2*i})"><rect width="150" height="100" rx="8" fill="${dk?'#1c1c1f':'#fafafa'}" stroke="#000" stroke-opacity=".18" stroke-width=".6"/><g fill="${ink}"><rect x="10" y="7" width="${tl}" height="5" rx="2.5" opacity=".7"/><rect x="124" y="8" width="16" height="3.5" rx="1.7" opacity=".35"/><rect x="2" y="18" width="146" height="80" rx="6" opacity="${dk?.05:.035}"/><rect x="10" y="30" width="96" height="4" rx="2" opacity=".22"/><rect x="10" y="40" width="120" height="4" rx="2" opacity=".14"/><rect x="10" y="50" width="70" height="4" rx="2" opacity=".14"/></g></g></g>`}).join('');
  return`<svg class="fc tone${tone}" viewBox="0 0 256 256" aria-hidden="true"><defs><clipPath id="${g}b"><path d="${BACK}"/></clipPath><clipPath id="${g}f"><path d="${FRONT}"/></clipPath><linearGradient id="${g}s" x1="0" y1="0" x2="0" y2="1"><stop ${W(.16)}/><stop offset=".5" stop-color="#000" stop-opacity="0"/><stop offset="1" stop-color="#000" stop-opacity=".22"/></linearGradient><linearGradient id="${g}v" x1="0" y1="0" x2="0" y2="192" gradientUnits="userSpaceOnUse"><stop class="v0"/><stop class="v1" offset="1"/></linearGradient><linearGradient id="${g}r" x1="0" y1="58" x2="0" y2="192" gradientUnits="userSpaceOnUse"><stop ${W(tone?.55:.95)}/><stop offset=".35" ${W(tone?.12:.35)}/><stop offset="1" ${W(tone?.08:.5)}/></linearGradient><radialGradient id="${g}p" gradientUnits="userSpaceOnUse" cx="120" cy="52" r="180" gradientTransform="matrix(1 0 0 .583 0 21.7)"><stop ${W(tone?.32:.55)}/><stop offset="1" ${W(0)}/></radialGradient><radialGradient id="${g}h"><stop stop-opacity="${tone?.42:.3}"/><stop offset="1" stop-opacity="0"/></radialGradient></defs>
  <ellipse class="sh" cx="128" cy="242" rx="112" ry="14" fill="url(#${g}h)"/><g class="up"><g transform="translate(8 52)"><g clip-path="url(#${g}b)"><image href="${src}" width="240" height="192" preserveAspectRatio="xMidYMid slice" ${fl}/></g><path d="${BACK}" fill="url(#${g}s)" stroke="#fff" stroke-opacity="${tone?.22:.6}" stroke-width=".8"/>${fan}<g clip-path="url(#${g}f)"><image href="${soft.get(src)||src}" x="-6" y="-5" width="252" height="202" preserveAspectRatio="xMidYMid slice" ${fl}/><path d="${FRONT}" fill="url(#${g}v)"/><path class="sp0" d="${FRONT}" fill="url(#${g}p)"/></g><path d="${FRONT}" fill="none" stroke="url(#${g}r)" stroke-width="1.3"/></g></g></svg>`}
/* 悬停弹簧：k=420，zeta=0.72，约 180 ms 收敛 */
const springs=new Map();let sraf=0,slast=0;
function spring(el,target){let s=springs.get(el);if(!s)springs.set(el,s={t:0,v:0});s.g=target;if(RM){s.t=target;el.style.setProperty('--t',target);return}if(!sraf){slast=performance.now();sraf=requestAnimationFrame(sstep)}}
function sstep(now){let dt=Math.min(now-slast,48)/1000;slast=now;let live=false;const c=2*.72*20.4939;for(const[el,s]of springs){let d=dt;while(d>0){const h=Math.min(d,.008);s.v+=(420*(s.g-s.t)-c*s.v)*h;s.t+=s.v*h;d-=h}if(Math.abs(s.g-s.t)<.004&&Math.abs(s.v)<.05){s.t=s.g;s.v=0;if(!s.g)springs.delete(el)}else live=true;el.style.setProperty('--t',Math.max(0,s.t).toFixed(4))}sraf=live?requestAnimationFrame(sstep):0}
document.addEventListener('pointerover',e=>{const c=e.target.closest?.('.fcw');if(c&&!coarse)spring(c,1)});
document.addEventListener('pointerout',e=>{const c=e.target.closest?.('.fcw');if(c&&!c.contains(e.relatedTarget)&&!coarse)spring(c,0)});
const fan=$('#fan');let photoOn=false;
function drawFan(){const ph=['aurora-night','tide-mist','aurora-dawn','tide-night'],A2=['canyon','forest','nightfall'];fan.innerHTML=TK.map((t,i)=>{const p=photoOn?(i%2?ART[A2[(i-1)/2]][0]:MID[ph[i/2]]):null;return`<button type="button" class="fcw" style="--i:${i-3}" aria-label="文件夹卡片：${TEXN[t][0]}">${fcard(t,i*3+1,p)}<span>${photoOn?['极夜','红岩峡谷','晨雾','林间','晨曦','暮色','夜潮'][i]:TEXN[t][0]}</span></button>`}).join('')}
near(fan,drawFan,'80%');
fan.onclick=e=>{const c=e.target.closest('.fcw');if(c)spring(c,(springs.get(c)?.g||0)&&coarse?0:1)};
fan.addEventListener('focusin',e=>e.target.matches(':focus-visible')&&spring(e.target,1));fan.addEventListener('focusout',e=>spring(e.target.closest('.fcw'),0));
const glass=$('#glass');function setGlass(){const g=glass.value/100,r=document.documentElement.style;$('#glassv').textContent=glass.value;r.setProperty('--l0',.12+.38*g);r.setProperty('--l1',.3+.45*g);r.setProperty('--d0',.04+.22*g);r.setProperty('--d1',.2+.4*g)}glass.oninput=setGlass;setGlass();
$('#photos').onclick=e=>{photoOn=!photoOn;e.currentTarget.setAttribute('aria-pressed',photoOn);drawFan();$$('.fcw',fan).forEach((c,i)=>{anim(c,[{opacity:0,transform:`translateY(calc(var(--i)*var(--i)*7px + 40px)) rotate(calc(var(--i)*3deg)) scale(.9)`},{}],{duration:420,delay:i*45,easing:flight})});sweep()};
let swept;function sweep(){if(RM)return;clearTimeout(swept);const c=$$('.fcw',fan);c.forEach((x,i)=>{setTimeout(()=>spring(x,1),700+i*150);setTimeout(()=>{if(!x.matches(':hover'))spring(x,0)},1250+i*150)})}
new IntersectionObserver((x,o)=>{if(x[0].isIntersecting){fan.classList.add('in');sweep();o.disconnect()}},{threshold:.35}).observe(fan);
