(()=>{'use strict';
const $=(s,r=document)=>r.querySelector(s),$$=(s,r=document)=>[...r.querySelectorAll(s)];
const h=s=>String(s).replace(/[&<>"]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;'}[c]));
const I=n=>`<svg class="i" aria-hidden="true"><use href="#i-${n}"/></svg>`;
const ICO={{ICO}},LOGO=ICO.logo;

/* ---------- 拼音 ---------- */
const PY={};`{{PINYIN}}`.split(';').forEach(g=>{const[p,cs]=g.split(':');for(const c of cs||'')(PY[c]=PY[c]||[]).push(p)});
// 返回 [起点, 长度]；每个汉字可用其拼音的任意前缀匹配，多音字逐一尝试
function match(q,name){
  q=q.trim().toLowerCase().replace(/\s+/g,'');if(!q)return[0,0];
  const n=name.toLowerCase(),d=n.indexOf(q);if(d>=0)return[d,q.length];
  const go=(i,j)=>{
    if(j>=q.length)return i;if(i>=n.length)return-1;
    if(n[i]===' ')return j?go(i+1,j):-1;
    if(n[i]===q[j])return go(i+1,j+1);
    for(const p of PY[n[i]]||[]){let k=0;while(k<p.length&&q[j+k]===p[k])k++;for(;k;k--){const r=go(i+1,j+k);if(r>=0)return r}}
    return-1};
  for(let i=0;i<n.length;i++){const e=go(i,0);if(e>=0)return[i,e-i]}
  return null}

