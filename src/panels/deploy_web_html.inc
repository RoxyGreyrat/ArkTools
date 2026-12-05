R"HTM(<!doctype html>
<html lang="zh-CN"><head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<meta name="theme-color" content="#0d0f13">
<title>ArkDeploy</title>
<style>
.sld{margin:16px 0 22px}
.sld-head{display:flex;align-items:center;gap:11px;margin-bottom:10px}
.sld-head span{color:#c8ccd0;font-size:15px;font-weight:600}
.sld-val{margin-left:auto;color:#f0c07a;font-size:18px;font-weight:800;font-variant-numeric:tabular-nums}
.sld-sw{position:relative;flex:0 0 auto;width:46px;height:27px;border-radius:14px;
  background:#353a40;cursor:pointer;transition:background .18s ease;-webkit-tap-highlight-color:transparent}
.sld-sw::after{content:"";position:absolute;top:3px;left:3px;width:21px;height:21px;border-radius:50%;
  background:#fff;box-shadow:0 1px 4px rgba(0,0,0,.45);transition:transform .18s ease}
.sld-sw.on{background:linear-gradient(90deg,#2f9e5a,#4ec97a);box-shadow:0 0 12px rgba(78,201,122,.3)}
.sld-sw.on::after{transform:translateX(19px)}
.sld.off .sld-track{opacity:.42;pointer-events:none}
.sld.off .sld-fill{filter:grayscale(1)}
.sld.off .sld-knob{filter:grayscale(1);opacity:.6}
.sld.off .sld-val{color:#7d838b}
.sld.off .sld-num{opacity:.55}
.sld-tip{display:flex;align-items:center;justify-content:space-between;gap:10px;margin:2px 0 12px}
.sld-tip small{color:#7e8794;font-size:12.5px;line-height:1.4}
.sld-track{position:relative;height:46px;border-radius:23px;background:#1a1c1f;
  box-shadow:inset 0 1px 3px rgba(0,0,0,.6);touch-action:none;overflow:visible}
.sld-fill{position:absolute;left:0;top:0;bottom:0;width:10%;border-radius:23px;
  background:linear-gradient(90deg,#2f9e5a,#4ec97a);box-shadow:0 0 14px rgba(78,201,122,.35)}
.sld-knob{position:absolute;top:-3px;left:0;width:52px;height:52px;border-radius:18px;
  background:linear-gradient(160deg,#5fd68a,#33a866);border:2px solid rgba(255,255,255,.14);
  box-shadow:0 6px 16px rgba(0,0,0,.45),0 0 0 4px rgba(78,201,122,.12);
  display:flex;align-items:center;justify-content:center;will-change:left}
.sld-knob::after{content:"";width:18px;height:18px;border-radius:50%;background:#fff;
  box-shadow:0 1px 4px rgba(0,0,0,.35)}
.sld-num{width:100%;margin-top:12px;padding:12px 14px;border-radius:12px;background:#17191c;
  border:1px solid #2b2e32;color:#e6e8ea;font-size:15px;font-variant-numeric:tabular-nums}
.sld-num:focus{outline:none;border-color:#3fbf6e}
:root{
  --bg:#0d0f13; --card:#161a22; --card2:#1c2129; --line:#252c38;
  --tx:#e7ebf2; --dim:#8b95a7; --gold:#e3bb74; --red:#e06c75; --cyan:#5cc8d7;
  --r:14px;
}
*{box-sizing:border-box;-webkit-tap-highlight-color:transparent}
body{margin:0;background:var(--bg);color:var(--tx);
  font:15px/1.45 -apple-system,"PingFang SC","Microsoft YaHei",system-ui,sans-serif;
  padding-bottom:calc(64px + env(safe-area-inset-bottom));}
header{position:sticky;top:0;z-index:20;background:rgba(13,15,19,.92);
  backdrop-filter:blur(12px);border-bottom:1px solid var(--line);
  padding:12px 14px 10px;display:flex;align-items:center;gap:10px}
header h1{font-size:16px;margin:0;font-weight:600;letter-spacing:.5px}
.pill{margin-left:auto;font-size:12px;padding:4px 10px;border-radius:999px;
  background:var(--card2);color:var(--dim);border:1px solid var(--line)}
.pill.on{color:#0d0f13;background:var(--gold);border-color:var(--gold);font-weight:600}
main{max-width:760px;margin:0 auto;padding:12px 14px 20px}
section{display:none} section.on{display:block}
.hint{color:var(--dim);font-size:12.5px;margin:2px 0 10px}
.row{display:flex;gap:8px;align-items:center}
.grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(88px,1fr));gap:8px}
.card{background:var(--card);border:1px solid var(--line);border-radius:var(--r);
  padding:10px 6px 8px;text-align:center;cursor:pointer;transition:.15s;position:relative}
.card:active{transform:scale(.97)}
.card.sel{border-color:var(--gold);background:linear-gradient(180deg,#221d15,#161a22)}
.av{position:relative;overflow:hidden;width:46px;height:46px;border-radius:50%;margin:0 auto 6px;display:flex;
  align-items:center;justify-content:center;font-size:19px;font-weight:600;color:#fff;
  text-shadow:0 1px 3px rgba(0,0,0,.45);
  background:linear-gradient(135deg,hsl(var(--h) 52% 44%),hsl(calc(var(--h) + 42) 55% 27%));
  box-shadow:inset 0 0 0 2px rgba(255,255,255,.08)}
.av img{position:absolute;inset:0;width:100%;height:100%;object-fit:cover}
.card .nm{font-size:12px;line-height:1.25;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.badge{position:absolute;top:6px;right:6px;font-size:10px;padding:1px 5px;border-radius:6px;
  background:#00000055;color:var(--gold)}
.btn{display:inline-flex;align-items:center;justify-content:center;gap:6px;
  padding:11px 14px;border-radius:12px;border:1px solid var(--line);
  background:var(--card2);color:var(--tx);font-size:14px;font-weight:500;cursor:pointer}
.btn:active{transform:scale(.98)}
.btn.primary{background:var(--gold);color:#151516;border-color:var(--gold);font-weight:700}
.btn.ghost{background:transparent}
.btn.wide{width:100%}
.btn:disabled{opacity:.45}
input,select{background:var(--card);border:1px solid var(--line);color:var(--tx);
  border-radius:11px;padding:11px 12px;font-size:15px;width:100%;outline:none}
input:focus,select:focus{border-color:var(--gold)}
label.f{display:block;font-size:12px;color:var(--dim);margin:10px 0 5px}
.chips{display:flex;flex-wrap:wrap;gap:7px;margin-top:8px}
.chip{display:flex;align-items:center;gap:7px;padding:8px 11px;border-radius:11px;
  background:var(--card);border:1px solid var(--line);font-size:13px;cursor:pointer}
.chip.on{border-color:var(--gold);background:#221d15;color:var(--gold)}
.sk{display:inline-flex;width:20px;height:20px;border-radius:6px;align-items:center;
  justify-content:center;font-size:11px;font-weight:700;background:#2a3140;color:var(--cyan)}
.list{background:var(--card);border:1px solid var(--line);border-radius:var(--r);overflow:hidden}
.item{display:flex;gap:10px;align-items:center;padding:11px 12px;border-bottom:1px solid var(--line);cursor:pointer}
.item:last-child{border-bottom:0}
.item:active{background:var(--card2)}
.item .t{flex:1;min-width:0}
.item .t b{font-weight:500;font-size:14px}
.item .t small{display:block;color:var(--dim);font-size:11.5px;font-family:ui-monospace,Consolas,monospace;
  white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.tick{color:var(--gold);font-size:13px}
nav{position:fixed;left:0;right:0;bottom:0;z-index:30;display:flex;
  background:rgba(16,19,25,.96);backdrop-filter:blur(14px);border-top:1px solid var(--line);
  padding-bottom:env(safe-area-inset-bottom)}
nav button{flex:1;background:none;border:0;color:var(--dim);padding:9px 0 10px;
  font-size:11.5px;display:flex;flex-direction:column;align-items:center;gap:3px;cursor:pointer}
nav button.on{color:var(--gold)}
nav svg{width:21px;height:21px;stroke:currentColor;fill:none;stroke-width:1.7}
pre{background:#0a0c10;border:1px solid var(--line);border-radius:12px;padding:11px;
  font:11.5px/1.5 ui-monospace,Consolas,monospace;color:#b9c4d4;overflow:auto;max-height:62vh;
  white-space:pre-wrap;word-break:break-all}
.sheet{position:fixed;inset:0;z-index:40;display:none;background:rgba(0,0,0,.55)}
.sheet.on{display:block}
.sheet .box{position:absolute;left:0;right:0;bottom:0;max-height:76vh;overflow:auto;
  background:var(--bg);border-radius:18px 18px 0 0;border-top:1px solid var(--line);
  padding:14px 14px calc(18px + env(safe-area-inset-bottom));animation:up .18s ease-out}
@keyframes up{from{transform:translateY(24px);opacity:.4}to{transform:none;opacity:1}}
.sheet h3{margin:0 0 4px;font-size:15px}
.toast{position:fixed;left:50%;bottom:84px;transform:translateX(-50%);z-index:50;
  background:#000c;color:#fff;padding:9px 16px;border-radius:999px;font-size:13px;
  opacity:0;transition:.2s;pointer-events:none}
.toast.on{opacity:1}
.empty{color:var(--dim);text-align:center;padding:26px 0;font-size:13px}
</style></head><body>

<header>
  <h1>ArkDeploy</h1>
  <span class="pill" id="state">未连接</span>
</header>

<main>
  <!-- 部署 -->
  <section id="tab-deploy" class="on">
    <div class="row" style="margin-bottom:10px">
      <button class="btn" onclick="doScan()">扫描卡组</button>
      <button class="btn ghost" onclick="loadStatus()">刷新</button>
      <span class="hint" id="msg" style="margin:0;flex:1"></span>
    </div>
    <div class="grid" id="cards"></div>
    <div id="deployBox" style="display:none;margin-top:16px">
      <label class="f">技能</label>
      <div class="chips" id="skills"></div>
      <div class="row" style="margin-top:12px;gap:10px">
        <div style="flex:1"><label class="f">行</label><input id="row" type="number" value="0" inputmode="numeric"></div>
        <div style="flex:1"><label class="f">列</label><input id="col" type="number" value="0" inputmode="numeric"></div>
        <div style="flex:1"><label class="f">方向</label><input id="dir" type="number" value="1" inputmode="numeric"></div>
      </div>
      <div class="hint">坐标从 0 开始；方向默认 1，一般不用改</div>
      <button class="btn primary wide" style="margin-top:12px" onclick="doDeploy()">部署到该格</button>
    </div>
    <div class="empty" id="cardsEmpty">点「扫描卡组」读取本局编队</div>
  </section>

  <!-- 换肤 -->
  <section id="tab-skin">
    <div class="row" style="margin-bottom:8px">
      <button class="btn primary" onclick="toggleSkin()" id="skinBtn">换肤：关</button>
      <button class="btn" onclick="latestAll()">一键最新</button>
      <span class="hint" id="skinMsg" style="margin:0;flex:1"></span>
    </div>
    <div style="margin:14px 0 6px" class="row">
      <b style="font-size:14px">卫戍主题</b>
      <button class="btn" style="margin-left:auto;padding:8px 12px;font-size:13px" onclick="unlockThemes()">全部可用</button>
    </div>
    <div class="list" id="themeList"><div class="empty">点主题即切换</div></div>

    <input id="charQ" placeholder="搜索干员（名字 / id）" oninput="renderChars()" style="margin-top:14px">
    <div class="hint" id="charCount"></div>
    <div class="list" id="charList"><div class="empty">加载中…</div></div>
  </section>

  <!-- 战斗 -->
  <section id="tab-fight">
    <div class="card">
      <div class="row" style="justify-content:space-between">
        <b>无敌</b>
        <input type="checkbox" id="cInv" onchange="setCheat('inv',this.checked?1:0)">
      </div>
      <div class="row" style="justify-content:space-between;margin-top:10px">
        <b>无限技力</b>
        <input type="checkbox" id="cSp" onchange="setCheat('sp',this.checked?1:0)">
      </div>
    </div>

    <div class="card">
      <div class="sld-tip">
        <small>左侧开关关闭 = 恢复游戏原始数值；再次打开自动回到上次设定</small>
        <button class="btn" style="flex:0 0 auto;padding:9px 13px;font-size:13px" onclick="allCheatOff()">全部恢复</button>
      </div>
      <div class="sld" data-k="atk" data-label="攻击倍率">
        <div class="sld-head"><div class="sld-sw on" data-k="atk" title="关闭即恢复原始数值"></div><span>攻击倍率</span><b class="sld-val">1.00x</b></div>
        <div class="sld-track"><div class="sld-fill"></div><div class="sld-knob"></div></div>
        <input class="sld-num" data-k="atk" type="number" min="0.1" max="10" step="0.1" value="1" inputmode="decimal">
      </div>
      <div class="sld" data-k="def" data-label="防御倍率">
        <div class="sld-head"><div class="sld-sw on" data-k="def" title="关闭即恢复原始数值"></div><span>防御倍率</span><b class="sld-val">1.00x</b></div>
        <div class="sld-track"><div class="sld-fill"></div><div class="sld-knob"></div></div>
        <input class="sld-num" data-k="def" type="number" min="0.1" max="10" step="0.1" value="1" inputmode="decimal">
      </div>
      <div class="sld" data-k="speed" data-label="战斗倍速">
        <div class="sld-head"><div class="sld-sw on" data-k="speed" title="关闭即恢复原始数值"></div><span>战斗倍速</span><b class="sld-val">1.00x</b></div>
        <div class="sld-track"><div class="sld-fill"></div><div class="sld-knob"></div></div>
        <input class="sld-num" data-k="speed" type="number" min="0.1" max="10" step="0.1" value="1" inputmode="decimal">
      </div>
      <div class="row" style="margin-top:14px"><b>法抗（-1 不改）</b></div>
      <input type="number" id="nRes" step="1" value="-1" onchange="onNum('res',this.value)">
    </div>

    <div class="card">
      <button class="btn primary wide" onclick="cheatBtn('kill')">杀戮光环（场上敌人立即死亡）</button>
      <button class="btn wide" style="margin-top:10px" onclick="cheatBtn('win')">立即胜利</button>
      <div class="hint">对所有战斗生效（含卫戍协议），作用于场上全部角色</div>
    </div>
  </section>

  <!-- 敌人 -->
  <section id="tab-enemy">
    <div class="row" style="margin-bottom:8px">
      <button class="btn" onclick="loadEnemies()">载入图鉴</button>
      <span class="hint" id="enemyMsg" style="margin:0;flex:1"></span>
    </div>
    <input id="enemyQ" placeholder="搜索敌人" oninput="renderEnemies()">
    <div class="hint">出怪落在「部署」页设的行 / 列</div>
    <div class="list" id="enemyList"><div class="empty">点「载入图鉴」</div></div>
  </section>

  <!-- 日志 -->
  <section id="tab-log">
    <div class="row" style="margin-bottom:8px">
      <button class="btn ghost" onclick="loadLog()">刷新日志</button>
      <span class="hint" style="margin:0;flex:1">最后 60 行 · 2 秒自动刷新</span>
    </div>
    <pre id="log">…</pre>
  </section>
</main>

<nav>
  <button class="on" data-tab="deploy" onclick="tab('deploy')">
    <svg viewBox="0 0 24 24"><path d="M4 6h16M4 12h16M4 18h10"/></svg>部署</button>
  <button data-tab="skin" onclick="tab('skin')">
    <svg viewBox="0 0 24 24"><path d="M12 3l7 4v10l-7 4-7-4V7z"/><path d="M12 3v18"/></svg>换肤</button>
  <button data-tab="fight" onclick="tab('fight')">
    <svg viewBox="0 0 24 24"><path d="M13 3L4 14h6l-1 7 9-11h-6z"/></svg>战斗</button>
  <button data-tab="enemy" onclick="tab('enemy')">
    <svg viewBox="0 0 24 24"><circle cx="12" cy="12" r="8"/><path d="M12 4v3M12 17v3M4 12h3M17 12h3"/></svg>敌人</button>
  <button data-tab="log" onclick="tab('log')">
    <svg viewBox="0 0 24 24"><path d="M5 5h14v14H5z"/><path d="M8 9h8M8 13h6"/></svg>日志</button>
</nav>

<div class="sheet" id="sheet" onclick="if(event.target.id==='sheet')closeSheet()">
  <div class="box"><h3 id="sheetTitle"></h3><div class="hint" id="sheetSub"></div>
    <div class="list" id="skinList"></div></div>
</div>
<div class="toast" id="toast"></div>

<script>
let S={cards:[],sel:null,skills:[],chars:[],enemies:[],skinOn:0,dirTimer:0};
const $=s=>document.querySelector(s);
const hue=s=>{let h=0;for(const c of s)h=(h*31+c.charCodeAt(0))>>>0;return h%360};
const ini=n=>(n||'?')[0];
function toast(t){const e=$('#toast');e.textContent=t;e.classList.add('on');clearTimeout(e._t);e._t=setTimeout(()=>e.classList.remove('on'),1600)}
async function api(p,body){
  const r=await fetch(p,body?{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body}:undefined);
  const t=await r.text(); try{return JSON.parse(t)}catch(e){return {err:t}}
}
function tab(n){
  document.querySelectorAll('section').forEach(s=>s.classList.remove('on'));
  document.querySelectorAll('nav button').forEach(b=>b.classList.toggle('on',b.dataset.tab===n));
  $('#tab-'+n).classList.add('on');
  if(n==='skin'){if(!S.chars.length)loadChars();loadThemes();}
  if(n==='fight'){initSliders();loadFight();}
  if(n==='log')loadLog();
}

/* ---------- 部署 ---------- */
async function loadStatus(){
  const d=await api('/api/status'); if(!d||d.err)return;
  S.cards=d.cards||[]; S.skinOn=d.skinOn;
  $('#state').textContent=d.state===2?'战斗就绪':(d.state===3?'不在战斗':'待命');
  $('#state').classList.toggle('on',d.state===2);
  $('#msg').textContent=d.msg||'';
  $('#skinMsg').textContent=(d.skinMsg||'')+' · '+d.rules+' 条';
  $('#skinBtn').textContent='换肤：'+(d.skinOn?'开':'关');
  $('#skinBtn').classList.toggle('primary',!!d.skinOn);
  $('#enemyMsg').textContent='图鉴 '+(d.enemies||0)+' 条';
  renderCards();
}
function renderCards(){
  const box=$('#cards'); box.innerHTML='';
  $('#cardsEmpty').style.display=S.cards.length?'none':'block';
  S.cards.forEach((c,i)=>{
    const d=document.createElement('div');
    d.className='card'+(S.sel===i?' sel':'');
    d.innerHTML=`<div class="av" style="--h:${hue(c.id)}"><img src="/av/${c.id}.png" onerror="this.remove()" alt="">${ini(c.name)}</div>
      <div class="nm">${c.name||c.id}</div><span class="badge">S${(c.skill||0)+1}</span>`;
    d.onclick=()=>{S.sel=i;renderCards();loadSkills(c.id)};
    box.appendChild(d);
  });
}
async function loadSkills(ch){
  const d=await api('/api/skills?char='+encodeURIComponent(ch));
  S.skills=(d&&d.list)||[];
  const box=$('#skills'); box.innerHTML='';
  S.skills.forEach((s,i)=>{
    const e=document.createElement('div');
    e.className='chip'+(i===(S.cards[S.sel].skill||0)?' on':'');
    e.innerHTML=`<span class="sk">S${s.i+1}</span>${s.name||''}`;
    e.onclick=()=>{S.cards[S.sel].skill=s.i;
      document.querySelectorAll('#skills .chip').forEach((x,j)=>x.classList.toggle('on',j===s.i));};
    box.appendChild(e);
  });
  $('#deployBox').style.display='block';
}
function doScan(){api('/api/scan','').then(()=>setTimeout(loadStatus,600));toast('扫描中…')}
function doDeploy(){
  if(S.sel===null)return;
  const c=S.cards[S.sel];
  const b=new URLSearchParams({char:c.id,skill:c.skill||0,
    row:$('#row').value||0,col:$('#col').value||0,dir:$('#dir').value||1});
  api('/api/deploy',b.toString()).then(()=>{toast('已提交部署');setTimeout(loadStatus,700)});
}

/* ---------- 换肤 ---------- */
async function loadChars(){
  if(S.chars.length){renderChars();return}
  const d=await api('/api/chars');
  S.chars=(d&&d.list)||[];
  renderChars();
}
function renderChars(){
  const q=($('#charQ').value||'').trim();
  const list=q?S.chars.filter(c=>c.name.includes(q)||c.id.includes(q)):S.chars;
  $('#charCount').textContent=S.chars.length?`共 ${S.chars.length} 个 · 显示 ${list.length}`:'';
  const box=$('#charList');
  if(!S.chars.length){box.innerHTML='<div class="empty">读取中…</div>';return}
  box.innerHTML='';
  list.slice(0,300).forEach(c=>{
    const d=document.createElement('div');
    d.className='item';
    d.innerHTML=`<div class="av" style="--h:${hue(c.id)};width:34px;height:34px;font-size:15px;margin:0"><img src="/av/${c.id}.png" onerror="this.remove()" alt="">${ini(c.name)}</div>
      <div class="t"><b>${c.name||c.id}</b><small>${c.id}</small></div><span class="tick">›</span>`;
    d.onclick=()=>openSkin(c);
    box.appendChild(d);
  });
  if(!list.length)box.innerHTML='<div class="empty">没有匹配</div>';
}
async function openSkin(c){
  $('#sheetTitle').textContent=c.name||c.id;
  $('#sheetSub').textContent=c.id;
  $('#skinList').innerHTML='<div class="empty">读取皮肤…</div>';
  $('#sheet').classList.add('on');
  const d=await api('/api/skins?char='+encodeURIComponent(c.id));
  const list=(d&&d.list)||[];
  const cur=d&&d.cur;
  const box=$('#skinList'); box.innerHTML='';
  if(!list.length){box.innerHTML='<div class="empty">这个角色没有可用皮肤</div>';return}
  list.forEach(s=>{
    const e=document.createElement('div');
    e.className='item';
    e.innerHTML=`<div class="t"><b>${s.name||s.id}</b><small>${s.id}</small></div>
      ${s.id===cur?'<span class="tick">✓</span>':'<span class="tick">›</span>'}`;
    e.onclick=async()=>{
      await api('/api/skin',new URLSearchParams({char:c.id,skin:s.id}).toString());
      toast('已设置：'+s.id.split('@').pop()); closeSheet(); loadStatus();
    };
    box.appendChild(e);
  });
}
function closeSheet(){$('#sheet').classList.remove('on')}
function toggleSkin(){api('/api/skin_on',new URLSearchParams({on:S.skinOn?0:1}).toString())
  .then(()=>{S.skinOn=S.skinOn?0:1;
    $('#skinBtn').textContent='换肤：'+(S.skinOn?'开':'关');
    $('#skinBtn').classList.toggle('primary',!!S.skinOn);toast(S.skinOn?'已开启':'已关闭')})}
function latestAll(){if(!confirm('把所有干员设成各自最新皮肤？'))return;
  api('/api/skin_latest','').then(()=>{toast('生成中，几秒后看日志')})}

/* ---------- 战斗 ---------- */
const CHEAT_MIN=0.1, CHEAT_MAX=10, CHEAT_DEFAULT=1;
const _sliders={}, _sliderVal={atk:1,def:1,speed:1}, _sliderOn={atk:true,def:true,speed:true};
function fmtV(v){ return (Math.round(v*100)/100).toFixed(2)+'x'; }
function postCheat(k,v){ api('/api/cheat',new URLSearchParams({[k]:v}).toString()); }
function effV(k){ return _sliderOn[k] ? _sliderVal[k] : CHEAT_DEFAULT; }

function initSliders(){
  document.querySelectorAll('.sld').forEach(el=>{
    const k=el.dataset.k; _sliders[k]=el;
    const bar=el.querySelector('.sld-track');
    if(bar.dataset.bound) return;              // 切 tab 时不重复叠加监听
    bar.dataset.bound='1';
    const apply=(clientX)=>{
      const r=bar.getBoundingClientRect();
      if(!r.width) return;
      let p=(clientX-r.left)/r.width; p=Math.min(1,Math.max(0,p));
      setSlider(k,CHEAT_MIN+(CHEAT_MAX-CHEAT_MIN)*p,true);
    };
    let dragging=false;
    bar.addEventListener('pointerdown',e=>{
      e.preventDefault(); dragging=true;
      try{bar.setPointerCapture(e.pointerId)}catch(_){}
      apply(e.clientX);
    });
    bar.addEventListener('pointermove',e=>{if(dragging)apply(e.clientX);});
    const stop=e=>{dragging=false;try{bar.releasePointerCapture(e.pointerId)}catch(_){}};
    bar.addEventListener('pointerup',stop);
    bar.addEventListener('pointercancel',stop);
  });
  document.querySelectorAll('.sld-sw').forEach(sw=>{
    if(sw.dataset.bound) return;
    sw.dataset.bound='1';
    sw.addEventListener('click',()=>toggleSwitch(sw.dataset.k));
  });
  document.querySelectorAll('.sld-num').forEach(inp=>{
    if(inp.dataset.bound) return;
    inp.dataset.bound='1';
    const commit=()=>{
      const v=parseFloat(inp.value);
      if(isNaN(v)) return;
      const k=inp.dataset.k;
      if(!_sliderOn[k]) setSwitch(k,true);        // 手动填值视为重新启用
      setSlider(k, v, true);
    };
    inp.addEventListener('change',commit);
    inp.addEventListener('blur',commit);
  });
}
function renderSlider(k){
  const el=_sliders[k]; if(!el) return;
  const v=effV(k), p=(v-CHEAT_MIN)/(CHEAT_MAX-CHEAT_MIN);
  const pct=(p*100).toFixed(1)+'%';
  el.querySelector('.sld-fill').style.width=pct;
  const knob=el.querySelector('.sld-knob');
  knob.style.left='calc('+pct+' - 26px)';                                  // 兼容旧 WebView
  knob.style.left='clamp(0px, calc('+pct+' - 26px), calc(100% - 52px))';   // 两端不溢出
  el.querySelector('.sld-val').textContent=fmtV(v);
  el.classList.toggle('off',!_sliderOn[k]);
  el.querySelector('.sld-sw').classList.toggle('on',!!_sliderOn[k]);
  const num=document.querySelector('.sld-num[data-k="'+k+'"]');
  if(num && document.activeElement!==num) num.value=(Math.round(_sliderVal[k]*100)/100).toFixed(2);
}
function setSlider(k,v,post){
  if(!_sliders[k]) return;
  _sliderVal[k]=Math.min(CHEAT_MAX,Math.max(CHEAT_MIN,v));
  renderSlider(k);
  if(post) queueCheat(k,effV(k));
}
function setSwitch(k,on){
  _sliderOn[k]=!!on;
  renderSlider(k);
}
function toggleSwitch(k){
  clearTimeout(_cheatTimer); _cheatLast={};        // 丢掉拖动中的待提交值
  setSwitch(k,!_sliderOn[k]);
  postCheat(k,effV(k));                            // 立即生效，不走防抖
  const name={atk:'攻击倍率',def:'防御倍率',speed:'战斗倍速'}[k]||k;
  toast(name+(_sliderOn[k]?' 已开启 · ':' 已关闭 · ')+fmtV(effV(k)));
}
function allCheatOff(){
  clearTimeout(_cheatTimer); _cheatLast={};
  ['atk','def','speed'].forEach(k=>{ setSwitch(k,false); postCheat(k,CHEAT_DEFAULT); });
  toast('三项已全部恢复正常 (1.00x)');
}
let _cheatTimer=null,_cheatLast={};
function queueCheat(k,v){
  _cheatLast[k]=v;
  clearTimeout(_cheatTimer);
  _cheatTimer=setTimeout(()=>{
    Object.keys(_cheatLast).forEach(kk=>{
      api('/api/cheat',new URLSearchParams({[kk]:_cheatLast[kk]}).toString());
    });
    _cheatLast={};
  },140);
}
async function loadFight(){
  const d=await api('/api/cheat'); if(!d) return;
  $('#cInv').checked=!!d.inv; $('#cSp').checked=!!d.sp;
  ['atk','def','speed'].forEach(k=>{
    const v=+d[k]||1;
    _sliderVal[k]=Math.min(CHEAT_MAX,Math.max(CHEAT_MIN,v));
    _sliderOn[k]=true;                              // 服务端值为 1 时无法区分开关，默认开启
    renderSlider(k);
  });
  $('#nRes').value=d.res;
}
async function cheatBtn(k){
  await api('/api/cheat_'+k,''); toast(k==='kill'?'已发动':'已提交');
}

/* ---------- 卫戍主题 ---------- */
async function unlockThemes(){
  await api('/api/ac_unlock','');
  toast('已全部标为可用');
  setTimeout(loadThemes,1200);
}
async function loadThemes(){
  const d=await api('/api/ac_themes');
  const box=$('#themeList'); if(!d||!d.list){box.innerHTML='<div class="empty">读取失败</div>';return}
  box.innerHTML='';
  d.list.forEach(t=>{
    const e=document.createElement('div');
    e.className='item';
    const cur=(t.id===d.cur);
    e.innerHTML=`<div class="t"><b>${t.name||t.id}</b><small>${t.id}</small></div>
      <span class="tick" style="${cur?'color:var(--gold)':'color:var(--dim)'}">${cur?'使用中':'使用 ›'}</span>`;
    e.onclick=async()=>{
      await api('/api/ac_select',new URLSearchParams({id:t.id}).toString());
      toast('已切换到 '+ (t.name||t.id)); loadThemes();
    };
    box.appendChild(e);
  });
  if(!d.list.length) box.innerHTML='<div class="empty">没有主题数据</div>';
}

/* ---------- 敌人 ---------- */
function loadEnemies(){api('/api/enemies_load','').then(()=>{
  toast('载入中…');setTimeout(async()=>{
    const d=await api('/api/enemies');S.enemies=(d&&d.list)||[];renderEnemies();loadStatus();},900)})}
async function renderEnemies(){
  if(!S.enemies.length){const d=await api('/api/enemies');S.enemies=(d&&d.list)||[]}
  const q=($('#enemyQ').value||'').trim();
  const list=q?S.enemies.filter(e=>e.name.includes(q)||e.key.includes(q)):S.enemies;
  const box=$('#enemyList'); box.innerHTML='';
  list.slice(0,300).forEach(e=>{
    const d=document.createElement('div');
    d.className='item';
    d.innerHTML=`<div class="t"><b>${e.name||e.key}</b><small>${e.key}</small></div><span class="tick">+</span>`;
    d.onclick=()=>api('/api/spawn',new URLSearchParams({key:e.key,row:$('#row').value||0,col:$('#col').value||0}).toString()).then(()=>toast('出怪已提交'));
    box.appendChild(d);
  });
  if(!list.length)box.innerHTML='<div class="empty">没有匹配</div>';
}

/* ---------- 日志 ---------- */
async function loadLog(){
  const d=await api('/api/log');
  if(d&&d.log!==undefined){const p=$('#log');const atBottom=p.scrollTop+p.clientHeight>=p.scrollHeight-30;
    p.textContent=d.log;if(atBottom)p.scrollTop=p.scrollHeight;}
}

setInterval(()=>{if($('#tab-log').classList.contains('on'))loadLog();},2000);
setInterval(()=>{loadStatus();},4000);
loadStatus();
</script></body></html>)HTM"
