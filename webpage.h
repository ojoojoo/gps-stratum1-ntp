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
.foot a{color:var(--accent)}
.stale{opacity:.45}
/* Shown only when polling has never once succeeded, which on this board almost
   always means another browser already holds the single TLS session. */
.notice{display:none;margin:14px 0 0;padding:12px 14px;border-radius:10px;
 background:#3a2a12;color:#f0c674;font-size:13px;line-height:1.5;text-align:center}
.notice.on{display:block}
</style></head><body><div class="wrap">
<div class="bar">
<div class="chip" id="cSync"><i class="dot"></i><span id="tSync">waiting</span></div>
<div class="chip" id="cStr"><i class="dot"></i><span id="tStr">stratum -</span></div>
<div class="chip" id="cPps"><i class="dot beat"></i><span id="tPps">1pps -</span></div>
<div class="chip" id="cFix"><i class="dot"></i><span id="tFix">fix -</span></div>
</div>

<div class="notice" id="busy">This board serves <b>one browser at a time</b> &mdash;
it has only enough memory for a single secure connection. Another tab or
device is connected right now. Close it and reload this page.<br>
Timekeeping is unaffected: NTP clients are still being served normally.</div>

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
<div class="foot">u-blox NEO-6M &middot; ESP32 &middot; <span id="addr">&nbsp;</span> &middot;
<span id="conn">connecting</span> &middot; <a href="/config">configure</a></div>
</div>
<script>
var base=0,baseAt=0,live=false,miss=0,ever=0;
// Three consecutive failed polls (6 s) before saying anything, so a single
// dropped request on a busy network does not flash a warning.
var POLL_FAIL_LIMIT=2;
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
 // A blocked poll must fail rather than hang. The board serves one browser at
 // a time, and a second one is left waiting with no reply at all, so without a
 // deadline this page would sit on dashes forever with nothing to show for it.
 var ac=("AbortController" in window)?new AbortController():null;
 var killer=ac?setTimeout(function(){ac.abort()},4000):0;
 fetch("/api",{cache:"no-store",signal:ac?ac.signal:undefined}).then(function(r){
  clearTimeout(killer);return r.json()}).then(function(j){
  miss=0;ever=1;document.body.classList.remove("stale");
  document.getElementById("busy").classList.remove("on");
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
  clearTimeout(killer);
  // Never once succeeded: the board is up (it served this very page) but will
  // not give us a second TLS session, so say so plainly instead of leaving a
  // screen full of dashes with no explanation.
  if(++miss>POLL_FAIL_LIMIT){
   document.body.classList.add("stale");
   if(ever){set("conn","unreachable")}
   else{set("conn","busy");document.getElementById("busy").classList.add("on")}
  }
 });
}
// The clock is interpolated locally, so this only needs to resync telemetry.
// Over TLS each new connection costs a handshake, so poll gently and let the
// browser reuse the session via keep-alive.
requestAnimationFrame(tick);poll();setInterval(poll,2000);
</script></body></html>)HTML";

// Shared look for the login and configuration pages.
#define UI_CSS \
":root{--bg:#090d12;--panel:#111821;--line:#1d2732;--ink:#e6edf3;--dim:#79889a;" \
"--ok:#3fb950;--bad:#f85149;--accent:#58a6ff}" \
"*{box-sizing:border-box;margin:0;padding:0}" \
"body{background:var(--bg);color:var(--ink);padding:26px 18px;display:flex;" \
"justify-content:center;font:14px/1.55 ui-monospace,SFMono-Regular,Menlo,Consolas,monospace}" \
"a{color:var(--accent)}" \
".card{background:var(--panel);border:1px solid var(--line);border-radius:10px;padding:20px;margin-bottom:14px}" \
".card h2{font-size:10px;letter-spacing:.16em;text-transform:uppercase;color:var(--dim);" \
"font-weight:600;margin-bottom:14px}" \
"label{display:block;color:var(--dim);font-size:12px;margin:10px 0 4px}" \
"input,select{width:100%;background:#0b1118;color:var(--ink);border:1px solid var(--line);" \
"border-radius:7px;padding:9px 10px;font:13px ui-monospace,Menlo,Consolas,monospace}" \
"input:focus,select:focus{outline:none;border-color:var(--accent)}" \
"button{background:var(--accent);color:#04121f;border:0;border-radius:7px;padding:10px 16px;" \
"font:600 13px ui-monospace,Menlo,Consolas,monospace;cursor:pointer;margin-top:14px}" \
"button.ghost{background:transparent;color:var(--dim);border:1px solid var(--line)}" \
"button:disabled{opacity:.5;cursor:default}" \
".note{color:var(--dim);font-size:12px;margin-top:10px;line-height:1.6}" \
".msg{margin-top:12px;font-size:13px;min-height:18px}" \
".msg.ok{color:var(--ok)}.msg.bad{color:var(--bad)}" \
".row2{display:grid;grid-template-columns:1fr 1fr;gap:10px}" \
".hd{display:flex;justify-content:space-between;align-items:center;margin-bottom:16px}" \
".hd h1{font-size:15px;font-weight:600}" \
".recover{border-top:1px solid var(--line);margin-top:16px;padding-top:14px}"

static const char LOGIN_PAGE[] PROGMEM = R"HTML(<!DOCTYPE html><html lang="en"><head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Sign in - GPS Time Server</title><style>)HTML" UI_CSS R"HTML(
.wrap{width:100%;max-width:380px}
</style></head><body><div class="wrap">
<div class="hd"><h1 id="title">Sign in</h1><a href="/">status</a></div>
<div class="card">
<form id="f">
<label for="u">Username</label><input id="u" value="admin" autocomplete="username">
<label for="p">Password</label>
<input id="p" type="password" autocomplete="current-password">
<div id="c2" style="display:none"><label for="p2">Confirm password</label>
<input id="p2" type="password" autocomplete="new-password"></div>
<button id="b" type="submit">Sign in</button>
</form>
<div class="msg" id="m"></div>
<div class="recover note" id="rec">
<b style="color:var(--ink)">Lost your password?</b><br>
Hold the <b style="color:var(--ink)">BOOT</b> button on the ESP32 for 5 seconds while it is
running. That clears the admin password, and this page will then ask you to set a new one.
It needs physical access to the board on purpose &mdash; a remote reset would just be a way
around this login.
</div>
</div></div>
<script>
var setup=false;
fetch("/api",{cache:"no-store"}).then(function(r){return r.json()}).then(function(j){
 setup=!!j.setup;
 if(setup){
  document.getElementById("title").textContent="Set a password";
  document.getElementById("b").textContent="Set password";
  document.getElementById("c2").style.display="block";
  document.getElementById("p").setAttribute("autocomplete","new-password");
  document.getElementById("m").className="msg";
  document.getElementById("m").textContent="No admin password is set. Choose one now (min 8 characters).";
 }
}).catch(function(){});
document.getElementById("f").addEventListener("submit",function(e){
 e.preventDefault();
 var m=document.getElementById("m");
 var p=document.getElementById("p").value;
 if(setup&&p!==document.getElementById("p2").value){
  m.className="msg bad";m.textContent="Passwords do not match";return;
 }
 m.className="msg";m.textContent="Checking...";
 fetch("/api/login",{method:"POST",headers:{"Content-Type":"application/x-www-form-urlencoded"},
  body:"user="+encodeURIComponent(document.getElementById("u").value)+"&pass="+encodeURIComponent(p)})
 .then(function(r){return r.text().then(function(t){return{ok:r.ok,t:t}})})
 .then(function(x){
  if(x.ok){location.href="/config"}
  else{m.className="msg bad";m.textContent=x.t}
 }).catch(function(){m.className="msg bad";m.textContent="Connection failed"});
});
</script></body></html>)HTML";

static const char CONFIG_PAGE[] PROGMEM = R"HTML(<!DOCTYPE html><html lang="en"><head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Configuration - GPS Time Server</title><style>)HTML" UI_CSS R"HTML(
.wrap{width:100%;max-width:560px}
</style></head><body><div class="wrap">
<div class="hd"><h1>Configuration</h1>
<span><a href="/">status</a> &middot; <a href="#" id="out">sign out</a></span></div>

<div class="card"><h2>Wi-Fi</h2>
<label for="ssid">Network</label>
<select id="ssid"><option value="">scanning...</option></select>
<button class="ghost" id="rescan" type="button">Rescan</button>
<label for="ssidm">or type a hidden network name</label><input id="ssidm" placeholder="SSID">
<label for="wpass">Password</label>
<input id="wpass" type="password" autocomplete="new-password" placeholder="leave blank to keep current">
<label for="host">Hostname</label><input id="host">
</div>

<div class="card"><h2>Address</h2>
<label><input type="radio" name="m" id="mdhcp" style="width:auto"> Obtain automatically (DHCP)</label>
<label><input type="radio" name="m" id="mfix" style="width:auto"> Fixed address</label>
<div id="fix">
<div class="row2"><div><label for="ip">IP address</label><input id="ip"></div>
<div><label for="mask">Subnet mask</label><input id="mask"></div></div>
<div class="row2"><div><label for="gw">Gateway</label><input id="gw"></div>
<div><label for="host2">&nbsp;</label><input id="host2" style="visibility:hidden"></div></div>
<div class="row2"><div><label for="dns1">DNS 1</label><input id="dns1"></div>
<div><label for="dns2">DNS 2</label><input id="dns2"></div></div>
</div>
<button id="savenet">Save and reboot</button>
<div class="msg" id="mnet"></div>
<div class="note">The board reboots and tries these settings. If it cannot get onto the
network it puts the previous working settings back and reboots again, so a typo here
cannot strand it. If it never reaches your Wi-Fi it raises its own
<b style="color:var(--ink)">ntp-setup</b> access point instead.</div>
</div>

<div class="card"><h2>Admin password</h2>
<label for="cur">Current password</label><input id="cur" type="password" autocomplete="current-password">
<label for="np">New password</label><input id="np" type="password" autocomplete="new-password">
<label for="np2">Confirm new password</label><input id="np2" type="password" autocomplete="new-password">
<button id="savepw">Change password</button>
<div class="msg" id="mpw"></div>
<div class="recover note">
<b style="color:var(--ink)">Lost your password?</b><br>
Hold the <b style="color:var(--ink)">BOOT</b> button on the ESP32 for 5 seconds while it is
running. That clears the admin password, and the sign-in page will then ask you to set a
new one. It needs physical access to the board on purpose &mdash; a remote reset would just
be a way around this login.
</div>
</div>
<div class="card"><h2>Device</h2><button class="ghost" id="rb">Reboot now</button>
<div class="msg" id="mrb"></div></div>
</div>
<script>
function $(i){return document.getElementById(i)}
function post(url,body){return fetch(url,{method:"POST",
 headers:{"Content-Type":"application/x-www-form-urlencoded"},body:body})}
function say(el,ok,txt){el.className="msg "+(ok?"ok":"bad");el.textContent=txt}
function mode(){$("fix").style.opacity=$("mdhcp").checked?".4":"1";
 var ins=$("fix").querySelectorAll("input");
 for(var i=0;i<ins.length;i++)ins[i].disabled=$("mdhcp").checked}
$("mdhcp").addEventListener("change",mode);$("mfix").addEventListener("change",mode);

fetch("/api/config",{cache:"no-store"}).then(function(r){
 if(r.status===401||r.redirected){location.href="/login";return null}return r.json()
}).then(function(j){
 if(!j)return;
 $("host").value=j.host;$("ip").value=j.ip;$("mask").value=j.mask;
 $("gw").value=j.gw;$("dns1").value=j.dns1;$("dns2").value=j.dns2;
 $("mdhcp").checked=j.dhcp;$("mfix").checked=!j.dhcp;mode();
 window.curSsid=j.ssid;
}).catch(function(){});

function scan(){
 var s=$("ssid");s.innerHTML='<option value="">scanning...</option>';
 fetch("/api/scan",{cache:"no-store"}).then(function(r){return r.json()}).then(function(l){
  s.innerHTML="";
  var seen={};
  l.sort(function(a,b){return b.rssi-a.rssi});
  for(var i=0;i<l.length;i++){
   if(!l[i].ssid||seen[l[i].ssid])continue;seen[l[i].ssid]=1;
   var o=document.createElement("option");o.value=l[i].ssid;
   o.textContent=l[i].ssid+"   "+l[i].rssi+" dBm"+(l[i].open?"  (open)":"");
   if(l[i].ssid===window.curSsid)o.selected=true;
   s.appendChild(o);
  }
  if(!s.options.length){s.innerHTML='<option value="">no networks found</option>'}
 }).catch(function(){s.innerHTML='<option value="">scan failed</option>'});
}
$("rescan").addEventListener("click",scan);scan();

$("savenet").addEventListener("click",function(){
 var ssid=$("ssidm").value||$("ssid").value;
 if(!ssid){say($("mnet"),false,"Pick or type a network name");return}
 var b="ssid="+encodeURIComponent(ssid)+"&pass="+encodeURIComponent($("wpass").value)
  +"&host="+encodeURIComponent($("host").value)+"&dhcp="+($("mdhcp").checked?"1":"0")
  +"&ip="+encodeURIComponent($("ip").value)+"&mask="+encodeURIComponent($("mask").value)
  +"&gw="+encodeURIComponent($("gw").value)+"&dns1="+encodeURIComponent($("dns1").value)
  +"&dns2="+encodeURIComponent($("dns2").value);
 say($("mnet"),true,"Saving and rebooting...");
 $("savenet").disabled=true;
 post("/api/net",b).then(function(){
  say($("mnet"),true,"Rebooting. If the address changed, open the new one.");
 }).catch(function(){
  say($("mnet"),true,"Rebooting. If the address changed, open the new one.");
 });
});

$("savepw").addEventListener("click",function(){
 if($("np").value!==$("np2").value){say($("mpw"),false,"New passwords do not match");return}
 if($("np").value.length<8){say($("mpw"),false,"New password must be at least 8 characters");return}
 post("/api/pass","current="+encodeURIComponent($("cur").value)
  +"&newpass="+encodeURIComponent($("np").value))
 .then(function(r){return r.text().then(function(t){return{ok:r.ok,t:t}})})
 .then(function(x){
  if(x.ok){say($("mpw"),true,"Changed. Signing you in again...");
   setTimeout(function(){location.href="/login"},1200)}
  else say($("mpw"),false,x.t);
 }).catch(function(){say($("mpw"),false,"Connection failed")});
});

$("rb").addEventListener("click",function(){
 say($("mrb"),true,"Rebooting...");post("/api/reboot","").catch(function(){});
});
$("out").addEventListener("click",function(e){e.preventDefault();
 post("/api/logout","").then(function(){location.href="/login"}).catch(function(){location.href="/login"});
});
</script></body></html>)HTML";
