#pragma once

// Status page, served from flash. Self-contained: no CDN, no web fonts, no
// outbound requests -- the box must be able to explain itself on a network
// with no route to the internet.
static const char WEB_PAGE[] PROGMEM = R"HTML(<!DOCTYPE html><html lang="en"><head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>GPS Time Server</title>
<style>
:root{--bg:#090d12;--panel:#111821;--line:#1d2732;--ink:#e6edf3;--dim:#79889a;
--ok:#3fb950;--bad:#f85149;--accent:#58a6ff}
*{box-sizing:border-box;margin:0;padding:0}
body{background:var(--bg);color:var(--ink);padding:26px 18px;display:flex;
justify-content:center;font:14px/1.55 ui-monospace,SFMono-Regular,Menlo,Consolas,monospace}
.wrap{width:100%;max-width:780px}
.bar{display:flex;gap:8px;flex-wrap:wrap;margin-bottom:10px;justify-content:center}
.chip{border:1px solid var(--line);background:var(--panel);border-radius:999px;
padding:6px 14px;font-size:11px;letter-spacing:.1em;text-transform:uppercase;
color:var(--dim);display:flex;align-items:center;gap:8px}
.chip .dot{width:7px;height:7px;border-radius:50%;background:var(--dim);flex:none}
.chip.on{color:var(--ink);border-color:#24404f}
.chip.on .dot{background:var(--ok);box-shadow:0 0 8px var(--ok)}
.chip.off .dot{background:var(--bad);box-shadow:0 0 8px var(--bad)}
.beat{animation:beat 1s ease-out infinite}
@keyframes beat{0%{opacity:1;transform:scale(1.35)}60%{opacity:.3;transform:scale(1)}100%{opacity:.3}}
.clock{text-align:center;padding:26px 0 30px;border-bottom:1px solid var(--line);margin-bottom:22px}
.t{font-size:clamp(38px,10.5vw,74px);font-weight:600;letter-spacing:-.02em;
font-variant-numeric:tabular-nums}
.t .ms{color:var(--accent);font-size:.44em;font-weight:500}
.lbl{color:var(--dim);font-size:11px;letter-spacing:.18em;text-transform:uppercase;margin-top:4px}
.sub{color:var(--dim);margin-top:9px;font-size:13px}
.grid{display:grid;grid-template-columns:repeat(2,1fr);gap:13px}
@media(max-width:560px){.grid{grid-template-columns:1fr}}
.card{background:var(--panel);border:1px solid var(--line);border-radius:10px;padding:15px 16px}
.card h2{font-size:10px;letter-spacing:.16em;text-transform:uppercase;color:var(--dim);
font-weight:600;margin-bottom:11px}
.row{display:flex;justify-content:space-between;gap:10px;padding:3px 0}
.row b{color:var(--dim);font-weight:400}
.row span{font-variant-numeric:tabular-nums;text-align:right}
.foot{margin-top:18px;color:var(--dim);font-size:12px;text-align:center}
.stale{opacity:.45}
</style></head><body><div class="wrap">
<div class="bar">
<div class="chip" id="cSync"><i class="dot"></i><span id="tSync">waiting</span></div>
<div class="chip" id="cStr"><i class="dot"></i><span id="tStr">stratum -</span></div>
<div class="chip" id="cPps"><i class="dot beat"></i><span id="tPps">1pps -</span></div>
<div class="chip" id="cFix"><i class="dot"></i><span id="tFix">fix -</span></div>
</div>

<div class="clock">
<div class="t"><span id="hms">--:--:--</span><span class="ms" id="msf">.---</span></div>
<div class="lbl">UTC &middot; GPS disciplined</div>
<div class="sub" id="dateline">&nbsp;</div>
<div class="sub" id="localline">&nbsp;</div>
</div>

<div class="grid">
<div class="card"><h2>Satellites</h2>
<div class="row"><b>used in fix</b><span id="su">-</span></div>
<div class="row"><b>in view</b><span id="sv">-</span></div>
<div class="row"><b>HDOP</b><span id="hd">-</span></div>
<div class="row"><b>fix age</b><span id="fa">-</span></div>
</div>
<div class="card"><h2>GPS link</h2>
<div class="row"><b>baud</b><span id="bd">-</span></div>
<div class="row"><b>throughput</b><span id="rt">-</span></div>
<div class="row"><b>1PPS</b><span id="pp">-</span></div>
<div class="row"><b>reported year</b><span id="yr">-</span></div>
</div>
<div class="card"><h2>Time service</h2>
<div class="row"><b>stratum</b><span id="st">-</span></div>
<div class="row"><b>root dispersion</b><span id="rd">-</span></div>
<div class="row"><b>NTP replies</b><span id="ns">-</span></div>
<div class="row"><b>reference</b><span id="rf">-</span></div>
</div>
<div class="card"><h2>Station</h2>
<div class="row"><b>latitude</b><span id="la">-</span></div>
<div class="row"><b>longitude</b><span id="lo">-</span></div>
<div class="row"><b>altitude</b><span id="al">-</span></div>
<div class="row"><b>uptime</b><span id="up">-</span></div>
</div>
</div>
<div class="foot">u-blox NEO-6M &middot; ESP32 &middot; <span id="addr">&nbsp;</span> &middot; <span id="conn">connecting</span></div>
</div>
<script>
var base=0,baseAt=0,live=false,miss=0;
function p(n,w){return String(n).padStart(w,"0")}
function chip(id,txt,state){
 var e=document.getElementById("c"+id);
 e.className="chip"+(state===1?" on":state===0?" off":"");
 document.getElementById("t"+id).textContent=txt;
}
function set(id,v){document.getElementById(id).textContent=v}
function dur(s){
 var d=Math.floor(s/86400),h=Math.floor(s%86400/3600),m=Math.floor(s%3600/60);
 return (d?d+"d ":"")+(d||h?h+"h ":"")+m+"m";
}
function tick(){
 if(live){
  var d=new Date(base+(performance.now()-baseAt));
  set("hms",p(d.getUTCHours(),2)+":"+p(d.getUTCMinutes(),2)+":"+p(d.getUTCSeconds(),2));
  set("msf","."+p(d.getUTCMilliseconds(),3));
  set("dateline",d.toUTCString().slice(0,16));
  try{
   set("localline",d.toLocaleString(undefined,{hour:"2-digit",minute:"2-digit",
     second:"2-digit"})+"  "+Intl.DateTimeFormat().resolvedOptions().timeZone);
  }catch(e){}
 }
 requestAnimationFrame(tick);
}
function poll(){
 fetch("/api",{cache:"no-store"}).then(function(r){return r.json()}).then(function(j){
  miss=0;document.body.classList.remove("stale");
  set("conn","live");
  base=j.epoch*1000+j.ms;baseAt=performance.now();live=j.synced;
  if(!j.synced){set("hms","--:--:--");set("msf",".---")}
  chip("Sync",j.synced?"synchronised":"unsynchronised",j.synced?1:0);
  chip("Str","stratum "+j.stratum,j.stratum<=2?1:0);
  chip("Pps",j.pps?"1pps lock":"no 1pps",j.pps?1:0);
  chip("Fix",j.loc?"position fix":"no fix",j.loc?1:0);
  set("su",j.sats_used);set("sv",j.sats_view);
  set("hd",j.hdop?j.hdop.toFixed(2):"-");
  set("fa",j.loc?j.fix_age+" ms":"-");
  set("bd",j.baud);set("rt",j.rate+" B/s");
  set("pp",j.pps?"locked":"absent");set("yr",j.year);
  set("st",j.stratum);set("rd",(j.disp*1000).toFixed(1)+" ms");
  set("ns",j.served.toLocaleString());set("rf",j.refid);
  set("la",j.loc?j.lat.toFixed(6)+"°":"-");
  set("lo",j.loc?j.lon.toFixed(6)+"°":"-");
  set("al",j.loc?j.alt.toFixed(1)+" m":"-");
  set("up",dur(j.up));set("addr",j.ip);
 }).catch(function(){
  if(++miss>2){document.body.classList.add("stale");set("conn","unreachable")}
 });
}
requestAnimationFrame(tick);poll();setInterval(poll,1000);
</script></body></html>)HTML";
