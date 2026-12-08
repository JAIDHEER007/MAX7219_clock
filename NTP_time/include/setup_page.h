// Setup page served on the hotspot only (GET / while on 192.168.4.1).
// One static document, no external resources (the hotspot has no internet),
// no animations. All device-supplied text is inserted with textContent / Option().
#pragma once
#include <Arduino.h>

static const char SETUP_PAGE[] PROGMEM = R"HTML(<!DOCTYPE html>
<html lang=en><head><meta charset=utf-8>
<meta name=viewport content="width=device-width,initial-scale=1">
<title>Clock setup</title>
<style>
:root{--bg:#f4f4f6;--fg:#1b1b1f;--card:#fff;--bd:#c9c9d1;--ac:#0b6bcb;--err:#c62828;--ok:#2e7d32}
@media(prefers-color-scheme:dark){:root{--bg:#121316;--fg:#e8e8ec;--card:#1e2025;--bd:#3a3d45;--ac:#2f7fd8;--err:#ff6b6b;--ok:#6bd16f}}
body{margin:0;background:var(--bg);color:var(--fg);font:16px/1.4 system-ui,-apple-system,"Segoe UI",Roboto,sans-serif}
main{max-width:480px;margin:0 auto;padding:12px}
section{background:var(--card);border:1px solid var(--bd);border-radius:8px;padding:12px;margin:0 0 12px}
h1{font-size:1.3em;margin:4px 0 12px}
h2{font-size:1.05em;margin:0 0 8px}
input,select,button{box-sizing:border-box;width:100%;min-height:42px;font:inherit;margin:4px 0;padding:6px 8px;border:1px solid var(--bd);border-radius:6px;background:var(--bg);color:var(--fg)}
button{background:var(--ac);color:#fff;border:0}
button:disabled{opacity:.5}
input[type=checkbox]{width:auto;min-height:0;margin:0 8px 0 0}
input[type=range]{padding:0}
label{display:block;margin:6px 0}
#st{white-space:pre-wrap}
.e{min-height:1.2em;font-size:.9em;color:var(--err)}
.e.g{color:var(--ok)}
small{opacity:.75}
</style></head><body><main>
<h1>Clock setup</h1>
<section><h2>Status</h2><div id=st>Loading...</div></section>
<section><h2>WiFi network</h2>
<button id=scan>Scan</button>
<select id=nets hidden></select>
<input id=ssid maxlength=32 placeholder=SSID autocomplete=off autocapitalize=none>
<input id=pw type=password maxlength=63 autocomplete=off placeholder="Password (empty = open network)">
<label><input type=checkbox id=show>show</label>
<button id=save>Save &amp; connect</button>
<div class=e id=e1></div></section>
<section><h2>WiFi power</h2><div id=p0></div>
<button id=pwr>...</button><div class=e id=e2></div></section>
<section><h2>Time</h2>
<input id=tzf placeholder="Filter: city, zone or UTC+05:30" autocomplete=off autocapitalize=none>
<select id=tzs><option value=-1>Custom POSIX string...</option></select>
<input id=tz maxlength=63 placeholder="POSIX TZ, e.g. UTC0" autocomplete=off autocapitalize=none>
<button id=settz>Save timezone</button>
<button id=rst>Reset to UTC</button>
<label><input type=checkbox id=sec>Show seconds</label>
<button id=ntp>Sync NTP now</button>
<div class=e id=e3></div></section>
<section><h2>Display</h2>
<label>Brightness: <b id=bv></b><input type=range id=br min=0 max=15 value=1></label>
<small>Above 4 may need a 5 V 2 A supply</small>
<div class=e id=e4></div></section>
<section><button id=cl>Close setup</button><div class=e id=e5></div></section>
</main><script>
const $=i=>document.getElementById(i),wait=ms=>new Promise(r=>setTimeout(r,ms));
let S=null,init=0,tm=0,closed=0,Z=null;
async function api(p,b){
 try{
  const r=await fetch(p,b===undefined?{}:{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(b)});
  const j=await r.json().catch(()=>({}));
  if(!r.ok&&!j.error)j.error='HTTP '+r.status;
  j._s=r.status;return j;
 }catch(e){return{ok:false,error:'No connection to the clock',_s:0}}
}
function say(id,t,g){const e=$(id);e.textContent=t;e.className=g?'e g':'e'}
function ago(s){return s<60?s+' s ago':Math.floor(s/60)+' min ago'}
function render(s){
 const w=s.wifi,t=s.time,r=s.rtc,l=[];
 l.push('Time: '+(t.local?t.local.replace('T',' '):'not set')+(s.zone?' '+s.zone:'')+' ('+t.source+')');
 l.push('Last NTP sync: '+(t.last_ntp_sync_s==null?'never':ago(t.last_ntp_sync_s)));
 l.push('RTC: '+(r.present?(r.valid?'valid':'not set')+', battery '+r.battery:'not found'));
 l.push('WiFi: '+w.state);
 if(w.ip)l.push('IP '+w.ip+' or esp8266clock.local');
 if(w.rssi_dbm!=null)l.push('Signal: '+w.rssi_dbm+' dBm');
 l.push('Hotspot clients: '+s.ap.clients+(s.ap.closes_in_s==null?'':', closes in '+s.ap.closes_in_s+' s'));
 $('st').textContent=l.join('\n');
  $('p0').textContent='WiFi is '+(w.enabled?'On':'Off');
 $('pwr').textContent=w.enabled?'Turn WiFi off (clock runs on RTC)':'Turn WiFi on';
 $('ntp').disabled=w.state!='connected';
 if(!init){init=1;$('tz').value=s.tz;pickTz();$('sec').checked=s.seconds;$('br').value=s.brightness;$('bv').textContent=s.brightness}
}
async function refresh(){
 if(closed)return;
 const j=await api('/setupstate');
 if(j.ok){S=j;render(j)}else $('st').textContent=j.error;
 tm=setTimeout(refresh,5000);
}
function kick(){clearTimeout(tm);refresh()}
$('show').onchange=()=>{$('pw').type=$('show').checked?'text':'password'};
$('nets').onchange=()=>{if($('nets').value)$('ssid').value=$('nets').value};
$('scan').onclick=async()=>{
 const b=$('scan'),n=$('nets');let done=0;
 b.disabled=true;say('e1','Scanning...',1);
 for(let i=0;i<25&&!done;i++){
  const j=await api('/scan');
  if(j._s===0){await wait(1000);continue}
  if(!j.ok){say('e1',j.error);done=1;break}
  if(j.scanning===false){
   n.textContent='';n.add(new Option('-- choose a network --',''));
   j.networks.forEach(x=>n.add(new Option(x.ssid+' ('+x.rssi_dbm+' dBm'+(x.secure?'':', open')+')',x.ssid)));
   n.hidden=false;say('e1',j.networks.length+' networks found',1);done=1;break;
  }
  await wait(1000);
 }
 if(!done)say('e1','Scan did not finish, try again');
 b.disabled=false;
};
$('save').onclick=async()=>{
 const b={ssid:$('ssid').value,password:$('pw').value};
 const j=await api('/setwifi',b);
 say('e1',j.ok?'Saved. Connecting, see Status above.':j.error,j.ok);
 if(j.ok){$('pw').value='';setTimeout(kick,1500)}
};
$('pwr').onclick=async()=>{
 const on=S?!S.wifi.enabled:false;
 if(!on&&!confirm('The clock will run on the RTC. To turn WiFi back on, hold FLASH for 3 s and use this page.'))return;
 const j=await api('/wifipower',{enabled:on});
 say('e2',j.ok?'WiFi '+(on?'on':'off'):j.error,j.ok);
 if(j.ok)setTimeout(kick,1500);
};
function buildTz(k){
 const f=$('tzf').value.trim().toLowerCase(),sel=$('tzs'),keep=k===undefined?+sel.value:k;
 let g=null,r='';
 sel.textContent='';sel.add(new Option('Custom POSIX string...',-1));
 Z.forEach((z,i)=>{
  if(i!=keep&&f&&(z[0]+' '+z[2]+' '+z[3]).toLowerCase().replace(/_/g,' ').indexOf(f)<0)return;
  const a=z[0].split('/')[0];
  if(a!=r){r=a;g=document.createElement('optgroup');g.label=a;sel.appendChild(g)}
  g.appendChild(new Option(z[2]+' — '+z[3],i));
 });
 sel.value=keep;
 $('tz').hidden=keep>=0;
}
function pickTz(){
 if(!Z||!S)return;
 const i=S.zone?Z.findIndex(z=>z[0]==S.zone):-1;
 buildTz(i);
}
async function loadTz(){
 try{const r=await fetch('/tzlist');Z=await r.json();pickTz()}
 catch(e){say('e3','Could not load the zone list')}
}
$('tzf').oninput=()=>{if(Z)buildTz()};
$('tzs').onchange=()=>{$('tz').hidden=+$('tzs').value>=0};
$('settz').onclick=async()=>{
 const v=+$('tzs').value;
 const j=await api('/settz',v>=0?{tz:Z[v][1],zone:Z[v][0]}:{tz:$('tz').value.trim()});
 say('e3',j.ok?'Timezone saved':j.error,j.ok);
 if(j.ok)kick();
};
$('rst').onclick=async()=>{
 const j=await api('/resettz',{});
 if(j.ok){$('tz').value=j.tz;$('tzs').value=-1;$('tz').hidden=false}
 say('e3',j.ok?'Reset to UTC':j.error,j.ok);
 if(j.ok)kick();
};
$('sec').onchange=async()=>{
 const j=await api('/setformat',{seconds:$('sec').checked});
 say('e3',j.ok?'':j.error,j.ok);
};
$('ntp').onclick=async()=>{
 const prev=S?S.time.last_ntp_sync_s:null,j=await api('/syncntp',{});
 if(!j.ok){say('e3',j.error);return}
 say('e3','Waiting for reply...',1);
 for(let i=0;i<10;i++){
  await wait(1000);
  const s=await api('/setupstate');
  if(!s.ok)continue;
  S=s;render(s);
  const n=s.time.last_ntp_sync_s;
  if(n!=null&&(prev==null||n<prev)){say('e3','Synced',1);return}
 }
 say('e3','No reply yet');
};
$('br').oninput=()=>{$('bv').textContent=$('br').value};
$('br').onchange=async()=>{
 const j=await api('/setbrightness',{brightness:+$('br').value});
 say('e4',j.ok?'':j.error,j.ok);
};
$('cl').onclick=async()=>{
 const j=await api('/closesetup',{});
 if(!j.ok){say('e5',j.error);return}
 closed=1;document.body.textContent='Setup closed. Reconnect your phone to your normal WiFi.';
 document.body.style.padding='16px';
};
refresh();
loadTz();
</script></body></html>
)HTML";
