// ============================================================
//  WEBSEITEN (Status, Konsole, Konfiguration) - eingebunden in OBD_Dashboard.ino
//  Eigene Datei, damit der .ino-Vorverarbeiter (Arduino/PlatformIO) das
//  JavaScript in den Raw-Strings nicht als C++-Funktionen missdeutet.
// ============================================================
#pragma once
#include <pgmspace.h>

static const char STATUS_PAGE[] PROGMEM = R"HTML(<!DOCTYPE html><html><head><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'><title>ESPulse Status</title>
<style>body{font-family:sans-serif;background:#111;color:#eee;max-width:560px;margin:1em auto;padding:0 1em}h2{margin:.2em 0}small{color:#888}
table{width:100%;border-collapse:collapse;margin-top:1em}td{padding:6px 4px;border-bottom:1px solid #333}td:first-child{color:#9ab}td:last-child{text-align:right;font-weight:bold}
.big{display:flex;gap:1em;margin-top:1em}.big div{flex:1;background:#1c1c1c;border-radius:8px;padding:10px;text-align:center}.big b{font-size:2em;display:block}a{color:#6cf}</style></head><body>
<h2>ESPulse <small id=v></small></h2><small id=m>lade ...</small>
<div class=big><div><b id=speed>-</b>km/h</div><div><b id=soc>-</b>% SOC</div><div><b id=tout>-</b>&deg;C au&szlig;en</div></div>
<table id=t></table><p><small><a href=/config>Einstellungen</a> &middot; <a href=/console>Konsole</a> &middot; <a href=/update>Firmware-Update</a> &middot; <a href=/status.json>JSON</a></small></p>
<p><small>&copy; 2026 by Bj&ouml;rn Hage</small></p>
<script>
var L=[['modus','Fahrzeugdaten'],['ble','Bluetooth'],['adapter','Adapter'],['rssi','Signal (dBm)'],['profil','Profil'],['seite','Seite am Display'],['temp_akku','Akkutemperatur (&deg;C)'],['energie_kwh','Restenergie (kWh)'],['verbrauch','Verbrauch (kWh/100 km)'],['odo','Kilometerstand'],['anfragen_ok','Anfragen ok'],['anfragen_fehler','Anfragen Fehler'],['board_akku','Board-Akku (%)'],['helligkeit','Helligkeit (%)'],['wlan','WLAN'],['wlan_netz','WLAN-Netz'],['wlan_ip','WLAN-Adresse'],['ap','Eigener AP'],['ap_clients','AP-Clients'],['zeit','Uhr (RTC)'],['zeit_sync','Zeit'],['letzter_abgleich','Letzter Abgleich'],['konfig_quelle','Konfiguration'],['heap_frei','Freier Speicher (Byte)'],['uptime_s','Laufzeit (s)']];
function f(x){return x===null||x===undefined?'-':x}
function u(){fetch('/status.json').then(function(r){return r.json()}).then(function(d){
document.getElementById('v').textContent='V'+d.version;document.getElementById('speed').textContent=f(d.speed);document.getElementById('soc').textContent=f(d.soc);document.getElementById('tout').textContent=f(d.temp_aussen);
var h='';L.forEach(function(e){h+='<tr><td>'+e[1]+'</td><td>'+f(d[e[0]])+'</td></tr>'});document.getElementById('t').innerHTML=h;document.getElementById('m').textContent='aktualisiert '+new Date().toLocaleTimeString()}).catch(function(){document.getElementById('m').textContent='keine Verbindung'})}
u();setInterval(u,2000);
</script></body></html>)HTML";

static const char CONSOLE_PAGE[] PROGMEM = R"HTML(<!DOCTYPE html><html><head><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'><title>ESPulse Konsole</title>
<style>body{font-family:sans-serif;background:#111;color:#eee;margin:0;display:flex;flex-direction:column;height:100vh}
#bar{padding:6px 10px;background:#1c1c1c;display:flex;gap:6px;flex-wrap:wrap;align-items:center}#bar b{margin-right:8px}
button{background:#2a2a2a;color:#eee;border:1px solid #444;border-radius:4px;padding:4px 9px;cursor:pointer}button:hover{background:#3a3a3a}
#o{flex:1;margin:0;padding:8px 10px;overflow:auto;background:#000;color:#cfc;font:13px/1.35 monospace;white-space:pre-wrap;word-break:break-all}
#in{display:flex;gap:6px;padding:6px 10px;background:#1c1c1c}textarea{flex:1;background:#000;color:#fff;border:1px solid #444;border-radius:4px;padding:6px;font:14px monospace;resize:none}
a{color:#6cf}small{color:#888}</style></head><body>
<div id=bar><b>ESPulse Konsole</b><button onclick="q('0')">0</button><button onclick="q('1')">1</button><button onclick="q('2')">2</button><button onclick="q('3')">3</button> Debug &middot;
<button onclick="q('s')">s Status</button><button onclick="q('k')">k Konfig</button><button onclick="q('r')">r Reconnect</button><button onclick="q('h')">h Hilfe</button>
<button onclick="o.textContent=''">leeren</button><label><input type=checkbox id=sc checked> mitscrollen</label><small id=st></small><a href=/ style=margin-left:auto>Status</a></div>
<pre id=o></pre>
<div id=in><textarea id=c rows=1 placeholder="Befehl (z. B. s) oder schluessel=wert; Enter = senden, Umschalt+Enter = neue Zeile; mehrzeilig einfuegen nach w" autofocus></textarea><button onclick=send()>Senden</button></div>
<script>
var o=document.getElementById('o'),c=document.getElementById('c'),st=document.getElementById('st'),pos=0,dec=new TextDecoder('utf-8'),hist=[],hi=0,busy=false;
function poll(){if(busy)return;busy=true;fetch('/console/out?from='+pos).then(function(r){var p=parseInt(r.headers.get('X-Pos'));return r.arrayBuffer().then(function(b){return[p,b]})}).then(function(a){
if(a[0]<pos)dec=new TextDecoder('utf-8');pos=a[0];if(a[1].byteLength){o.textContent+=dec.decode(a[1],{stream:true});if(o.textContent.length>200000)o.textContent=o.textContent.slice(-100000);if(document.getElementById('sc').checked)o.scrollTop=o.scrollHeight}st.textContent=' verbunden';busy=false}).catch(function(){st.textContent=' keine Verbindung';busy=false})}
function post(t){return fetch('/console/in',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'c='+encodeURIComponent(t)}).then(function(r){if(!r.ok)r.text().then(function(m){o.textContent+='['+m+']\n'});poll()})}
function q(t){post(t)}
function send(){var t=c.value;if(!t.trim())return;post(t);if(hist[hist.length-1]!==t)hist.push(t);hi=hist.length;c.value=''}
c.addEventListener('keydown',function(e){if(e.key==='Enter'&&!e.shiftKey){e.preventDefault();send()}else if(e.key==='ArrowUp'&&c.value.indexOf('\n')<0&&hi>0){e.preventDefault();c.value=hist[--hi]}else if(e.key==='ArrowDown'&&hi<hist.length){e.preventDefault();c.value=++hi<hist.length?hist[hi]:''}});
poll();setInterval(poll,700);
</script></body></html>)HTML";

static const char CONFIG_PAGE[] PROGMEM = R"CFG(<!DOCTYPE html>
<html lang="de"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>ESPulse Einstellungen</title>
<style>
:root{--bg:#0c1016;--panel:#151a22;--panel2:#1b222d;--line:#273040;--txt:#e7edf5;--mut:#8f9cae;--acc:#4f8cff;--acc2:#3a72e0;--ok:#2fb177;--warn:#e3a53a;--bad:#ee5d55;--r:14px;--sh:0 1px 2px rgba(0,0,0,.25),0 8px 24px rgba(0,0,0,.18)}
@media(prefers-color-scheme:light){:root{--bg:#f2f5fa;--panel:#fff;--panel2:#f1f4f9;--line:#dce3ed;--txt:#17202c;--mut:#627086;--acc:#2f6df0;--acc2:#2358cf;--sh:0 1px 2px rgba(20,30,50,.06),0 8px 24px rgba(20,30,50,.07)}}
*{box-sizing:border-box}html{scroll-behavior:smooth}
body{margin:0;background:var(--bg);color:var(--txt);font:15px/1.5 system-ui,-apple-system,"Segoe UI",Roboto,sans-serif;-webkit-font-smoothing:antialiased}
header{position:sticky;top:0;z-index:20;background:color-mix(in srgb,var(--bg) 82%,transparent);backdrop-filter:blur(12px);border-bottom:1px solid var(--line)}
.bar{max-width:1080px;margin:0 auto;padding:12px 20px;display:flex;align-items:center;gap:14px}
.logo{display:flex;align-items:center;gap:10px;font-weight:700;font-size:18px;letter-spacing:.2px}
.logo svg{width:30px;height:30px}.logo small{display:block;font-weight:500;font-size:12px;color:var(--mut);letter-spacing:0}
.sp{flex:1}
.chip{display:inline-flex;align-items:center;gap:6px;padding:4px 10px;border-radius:99px;background:var(--panel2);border:1px solid var(--line);font-size:12.5px;color:var(--mut);white-space:nowrap}
.chip i{width:8px;height:8px;border-radius:50%;background:var(--mut)}.chip.ok i{background:var(--ok)}.chip.warn i{background:var(--warn)}
.wrap{max-width:1080px;margin:0 auto;padding:22px 20px 120px;display:grid;grid-template-columns:230px 1fr;gap:24px}
nav{position:sticky;top:76px;align-self:start;display:flex;flex-direction:column;gap:4px}
nav button{all:unset;cursor:pointer;display:flex;align-items:center;gap:12px;padding:10px 12px;border-radius:10px;color:var(--mut);font-weight:500}
nav button svg{width:20px;height:20px;fill:none;stroke:currentColor;stroke-width:1.7;stroke-linecap:round;stroke-linejoin:round;flex:none}
nav button:hover{background:var(--panel2);color:var(--txt)}nav button.on{background:color-mix(in srgb,var(--acc) 16%,transparent);color:var(--acc)}
nav button .dot{margin-left:auto;width:8px;height:8px;border-radius:50%;background:var(--warn);display:none}nav button.dirty .dot{display:block}
section{display:none}section.on{display:block;animation:fi .25s ease}
@keyframes fi{from{opacity:0;transform:translateY(6px)}to{opacity:1;transform:none}}
h1{font-size:22px;margin:0 0 4px}.lead{color:var(--mut);margin:0 0 18px}
.card{background:var(--panel);border:1px solid var(--line);border-radius:var(--r);box-shadow:var(--sh);margin-bottom:16px;overflow:hidden}
.card>h2{margin:0;padding:14px 18px;font-size:12.5px;text-transform:uppercase;letter-spacing:.9px;color:var(--mut);border-bottom:1px solid var(--line);background:var(--panel2)}
.row{display:grid;grid-template-columns:minmax(0,1fr) minmax(0,1.05fr);gap:8px 24px;padding:14px 18px;align-items:center;border-bottom:1px solid var(--line)}
.row:last-child{border-bottom:0}
.row label.l{font-weight:600;display:block}.row .h{color:var(--mut);font-size:13px;margin-top:2px}
.ctl{display:flex;align-items:center;gap:8px;min-width:0}
input[type=text],input[type=number],input[type=password],select{width:100%;min-width:0;background:var(--bg);color:var(--txt);border:1px solid var(--line);border-radius:10px;padding:9px 12px;font:inherit;outline:none;transition:border-color .15s,box-shadow .15s}
input:focus,select:focus{border-color:var(--acc);box-shadow:0 0 0 3px color-mix(in srgb,var(--acc) 22%,transparent)}
input.err{border-color:var(--bad)}.em{color:var(--bad);font-size:12.5px;grid-column:2;margin-top:-4px}
.unit{color:var(--mut);font-size:13px;white-space:nowrap}
.mono{font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace;font-size:13.5px}
.sw{position:relative;width:46px;height:26px;flex:none}.sw input{position:absolute;inset:0;opacity:0;width:100%;height:100%;margin:0;cursor:pointer;z-index:2}
.sw span{position:absolute;inset:0;border-radius:99px;background:var(--line);transition:.2s}.sw span:after{content:"";position:absolute;top:3px;left:3px;width:20px;height:20px;border-radius:50%;background:#fff;box-shadow:0 1px 3px rgba(0,0,0,.35);transition:.2s}
.sw input:checked+span{background:var(--acc)}.sw input:checked+span:after{transform:translateX(20px)}
.sw input:focus-visible+span{box-shadow:0 0 0 3px color-mix(in srgb,var(--acc) 30%,transparent)}
.btn{all:unset;cursor:pointer;display:inline-flex;align-items:center;justify-content:center;gap:8px;padding:9px 16px;border-radius:10px;font-weight:600;background:var(--panel2);border:1px solid var(--line);color:var(--txt);white-space:nowrap}
.btn:hover{border-color:var(--acc)}.btn.pri{background:var(--acc);border-color:var(--acc);color:#fff}.btn.pri:hover{background:var(--acc2)}
.btn.dng{color:var(--bad)}.btn.dng:hover{border-color:var(--bad)}.btn[disabled]{opacity:.45;pointer-events:none}.btn.sm{padding:6px 10px;font-weight:500;font-size:13px}
.eye{flex:none}.tag{font-size:12px;padding:2px 8px;border-radius:99px;background:color-mix(in srgb,var(--ok) 18%,transparent);color:var(--ok);white-space:nowrap}.tag.no{background:var(--panel2);color:var(--mut)}
.banner{display:flex;gap:12px;padding:14px 16px;border-radius:12px;margin-bottom:16px;background:color-mix(in srgb,var(--warn) 14%,transparent);border:1px solid color-mix(in srgb,var(--warn) 45%,transparent)}
.banner b{display:block}.banner.info{background:color-mix(in srgb,var(--acc) 12%,transparent);border-color:color-mix(in srgb,var(--acc) 40%,transparent)}
.kv{display:grid;grid-template-columns:auto 1fr;gap:6px 18px;padding:14px 18px;font-size:14px}.kv span:nth-child(odd){color:var(--mut)}
.acts{display:flex;flex-wrap:wrap;gap:10px;padding:14px 18px}
.sav{position:fixed;left:0;right:0;bottom:0;z-index:30;transform:translateY(110%);transition:transform .25s;padding:12px 20px;background:color-mix(in srgb,var(--panel) 92%,transparent);backdrop-filter:blur(12px);border-top:1px solid var(--line)}
.sav.on{transform:none}.sav .in{max-width:1080px;margin:0 auto;display:flex;align-items:center;gap:10px;flex-wrap:wrap}.sav .t{flex:1;color:var(--mut);min-width:140px}
#toast{position:fixed;left:50%;bottom:84px;transform:translate(-50%,20px);background:var(--panel);border:1px solid var(--line);box-shadow:var(--sh);padding:10px 16px;border-radius:12px;opacity:0;pointer-events:none;transition:.25s;z-index:40;max-width:90vw}
#toast.on{opacity:1;transform:translate(-50%,0)}#toast.bad{border-color:var(--bad)}#toast.ok{border-color:var(--ok)}
#ov{position:fixed;inset:0;background:rgba(5,8,12,.78);display:none;align-items:center;justify-content:center;z-index:50;text-align:center;color:#fff}#ov.on{display:flex}
.spin{width:38px;height:38px;border:4px solid rgba(255,255,255,.25);border-top-color:#fff;border-radius:50%;margin:0 auto 14px;animation:r 1s linear infinite}@keyframes r{to{transform:rotate(360deg)}}
@media(max-width:820px){.wrap{grid-template-columns:1fr;padding-top:14px}nav{position:static;flex-direction:row;overflow-x:auto;gap:6px;padding-bottom:6px;margin:0 -4px}nav button{padding:8px 12px;white-space:nowrap;background:var(--panel2)}nav button svg{display:none}.row{grid-template-columns:1fr}.em{grid-column:1}.hidem{display:none}}
</style></head><body>
<header><div class="bar">
<div class="logo"><svg viewBox="0 0 32 32"><rect width="32" height="32" rx="8" fill="#4f8cff"/><path d="M4 17h6l3-8 5 15 3-9 2 2h5" fill="none" stroke="#fff" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"/></svg><div>ESPulse<small>Einstellungen</small></div></div>
<div class="sp"></div><span class="chip hidem" id="cv">V -</span><span class="chip" id="cap"><i></i><span>AP</span></span>
</div></header>
<div class="wrap"><nav id="nav"></nav><form id="main" onsubmit="return false"></form></div>
<div class="sav" id="sav"><div class="in"><div class="t" id="st"></div><button class="btn" id="bd">Verwerfen</button><button class="btn" id="bs">Speichern</button><button class="btn pri" id="br">Speichern &amp; Neustart</button></div></div>
<div id="toast"></div><div id="ov"><div><div class="spin"></div><div id="ovt">Gerät startet neu …</div></div></div>
<script>
const IC={fz:'M5 16l1.5-5a2 2 0 0 1 1.9-1.4h7.2a2 2 0 0 1 1.9 1.4L19 16M4 16h16v3H4zM7 19v1.5M17 19v1.5',wl:'M2 9a15 15 0 0 1 20 0M5 12.5a10 10 0 0 1 14 0M8.5 16a5 5 0 0 1 7 0M12 19.5h.01',ap:'M12 12v8M8 20h8M7.5 7.5a6 6 0 0 0 0 8.5M16.5 7.5a6 6 0 0 1 0 8.5M4.5 4.5a10 10 0 0 0 0 14.5M19.5 4.5a10 10 0 0 1 0 14.5',sy:'M12 3l8 3v6c0 5-3.5 8-8 9-4.5-1-8-4-8-9V6z',ad:'M5 5h14v14H5zM9 9h6v6H9zM9 2v3M15 2v3M9 19v3M15 19v3M2 9h3M2 15h3M19 9h3M19 15h3',dm:'M8 5v14l11-7z',wt:'M14.7 6.3a4 4 0 0 0-5.4 5.4L3 18l3 3 6.3-6.3a4 4 0 0 0 5.4-5.4l-2.5 2.5-2.2-.5-.5-2.2z'};
const TZ=[['Mitteleuropa (Berlin, Wien, Zürich)','CET-1CEST,M3.5.0,M10.5.0/3'],['Westeuropa (London, Lissabon)','GMT0BST,M3.5.0/1,M10.5.0'],['Osteuropa (Athen, Helsinki)','EET-2EEST,M3.5.0/3,M10.5.0/4'],['UTC','UTC0'],['US Ost (New York)','EST5EDT,M3.2.0,M11.1.0'],['US West (Los Angeles)','PST8PDT,M3.2.0,M11.1.0']];
const DID=(p,n)=>({h:n,f:[{k:p+'_did',l:'DID',t:'s',ph:'z. B. 2AB6',mono:1,pat:'^[0-9A-Fa-f]{0,8}$',h:'Datenkennung in Hex; leer = nicht verwenden.'},{k:p+'_hdr',l:'Anfrage-Header',t:'s',mono:1,pat:'^[0-9A-Fa-f]{3,8}$'},{k:p+'_rx',l:'Antwort-Header',t:'s',mono:1,pat:'^[0-9A-Fa-f]{3,8}$'},{k:p+'_scale',l:'Faktor',t:'n',step:'any'},{k:p+'_offset',l:'Offset',t:'n',step:'any'},{k:p+'_len',l:'Länge',t:'sel',o:[['1','1 Byte'],['2','2 Byte'],['3','3 Byte'],['4','4 Byte']]},{k:p+'_signed',l:'Vorzeichenbehaftet',t:'b'}]});
const S=[
{id:'fz',t:'Fahrzeug',i:'fz',d:'Fahrzeugprofil, Sprache und OBD-Adapter.',g:[
 {h:'Profil',f:[{k:'profile',l:'Fahrzeugprofil',t:'sel',o:'profiles',h:'Legt Abfragen und Umrechnungen für das Fahrzeug fest.'},{k:'language',l:'Sprache der Anzeige',t:'sel',o:'languages'}]},
 {h:'Batterie und Verbrauch',f:[{k:'battery_kwh',l:'Nutzbare Batteriekapazität',t:'n',u:'kWh',min:10,max:150,step:'any',z:1,h:'0 oder leer = Wert aus dem Fahrzeugprofil.'},{k:'consumption_kwh100',l:'Referenzverbrauch',t:'n',u:'kWh/100 km',min:5,max:40,step:'any',z:1,h:'Für die Reichweite; 0 oder leer = Profilwert.'}]},
 {h:'OBD-Adapter (Bluetooth)',f:[{k:'obd_name',l:'Namensfilter',t:'s',ph:'VEEPEAK,OBD,ELM327,VLINK',h:'Kommagetrennte Namensteile; der erste Treffer hat Vorrang.'},{k:'obd_mac',l:'Feste MAC-Adresse',t:'s',ph:'aa:bb:cc:dd:ee:ff',mono:1,pat:'^([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}$|^$',h:'Optional. Leer = Suche über den Namen.'}]}]},
{id:'wl',t:'WLAN und Zeit',i:'wl',d:'Verbindung zu bekannten Netzen (2,4 GHz) für den Zeitabgleich.',g:[
 {h:'Verbindung',f:[{k:'wifi_keep',l:'WLAN-Verbindung dauerhaft halten',t:'b',h:'Ein: Das Gerät bleibt im WLAN verbunden, Einstellungen, Konsole und Update sind auch dort erreichbar. Aus: Es verbindet sich nur kurz für den Zeitabgleich (alle 6 Stunden) und trennt danach; die Weboberfläche ist dann nur über den eigenen Zugangspunkt erreichbar.'}]},
 {h:'Netzwerk 1',f:[{k:'wifi_ssid',l:'Netzname (SSID)',t:'s',max:32},{k:'wifi_pass',l:'Passwort',t:'p'}]},
 {h:'Netzwerk 2 (Reserve)',f:[{k:'wifi_ssid2',l:'Netzname (SSID)',t:'s',max:32,h:'Wird genutzt, wenn Netzwerk 1 nicht erreichbar ist.'},{k:'wifi_pass2',l:'Passwort',t:'p'}]},
 {h:'Uhrzeit',f:[{k:'ntp_server',l:'Zeitserver (NTP)',t:'s',ph:'ptbtime1.ptb.de',h:'Leer = kein Zeitabgleich, nur die Uhr (RTC) im Gerät.'},{k:'timezone',l:'Zeitzone',t:'s',mono:1,list:'tz',h:'POSIX-Format, Vorschläge über das Feld.'}]}]},
{id:'ap',t:'Zugangspunkt',i:'ap',d:'Eigenes WLAN des Geräts für Einstellungen, Konsole und Update.',g:[
 {h:'Betrieb',f:[{k:'ap_enable',l:'Zugangspunkt dauerhaft aktiv',t:'b',h:'Aus: Das Gerät öffnet seinen Zugangspunkt nur als Notfall (siehe unten).'},{k:'ap_fallback_tries',l:'Notfall-Zugangspunkt nach',t:'n',u:'erfolglosen Runden',min:0,max:20,step:1,h:'Nach so vielen Runden ohne Verbindung zu einem bekannten WLAN startet der Zugangspunkt automatisch. 0 = nur, wenn gar kein WLAN eingetragen ist. Ohne eingetragenes WLAN startet er immer sofort.'}]},
 {h:'Netz',f:[{k:'ap_ssid',l:'Netzname (SSID)',t:'s',max:32,min1:1},{k:'ap_pass',l:'Passwort',t:'p',h:'8 bis 63 Zeichen. Leer entfernen = offenes Netz.'},{k:'ap_channel',l:'Funkkanal',t:'n',min:1,max:13,step:1,h:'Gilt, solange keine Client-Verbindung besteht.'}]}]},
{id:'sy',t:'System',i:'sy',d:'Firmware-Update und Zugang zu Konsole und Einstellungen.',g:[
 {h:'Firmware-Update und Konsole',f:[{k:'ota_enable',l:'Update und Konsole freischalten',t:'b',h:'Schaltet /update und /console frei. Benutzer: admin.'},{k:'ota_pass',l:'Passwort',t:'p',h:'Mindestens 4 Zeichen. Mit Passwort sind auch die Einstellungen geschützt; ohne Passwort nur über den eigenen Zugangspunkt erreichbar.'}]}]},
{id:'ad',t:'Erweitert',i:'ad',d:'Zusätzliche Fahrzeugwerte per UDS-Abfrage (nur ändern, wenn die Werte bekannt sind).',g:[DID('energy','Restenergie'),DID('cons','Durchschnittsverbrauch'),DID('odo','Kilometerstand')]},
{id:'dm',t:'Demo',i:'dm',d:'Demo-Animation beim Start, solange keine Fahrzeugdaten vorliegen.',g:[{h:'Demo',f:[{k:'demo_duration_ms',l:'Dauer',t:'n',u:'ms',min:0,max:60000,step:1},{k:'demo_max_kmh',l:'Höchstgeschwindigkeit',t:'n',u:'km/h',step:'any'}]}]},
{id:'wt',t:'Wartung',i:'wt',d:'Sichern, Wiederherstellen und Neustart.',m:1}];
let D=null,ORIG={},CLR={},errs={},cur='fz';
const $=(s,r=document)=>r.querySelector(s),el=(t,a={},...c)=>{const e=document.createElement(t);for(const k in a){if(k=='class')e.className=a[k];else if(k=='html')e.innerHTML=a[k];else e.setAttribute(k,a[k])}c.flat().forEach(x=>e.append(x));return e};
function toast(m,k){const t=$('#toast');t.textContent=m;t.className='on '+(k||'');clearTimeout(t._t);t._t=setTimeout(()=>t.className='',k=='bad'?6000:3200)}
function fld(f){const n=f.k;let c;
 if(f.t=='b'){c=el('label',{class:'sw'},el('input',{type:'checkbox',id:n}),el('span'))}
 else if(f.t=='sel'){const s=el('select',{id:n});let o=f.o;if(o=='profiles')o=D.profiles.map(x=>[x,x]);else if(o=='languages')o=D.languages.map(x=>[x.c,x.n]);o.forEach(x=>s.append(el('option',{value:x[0]},x[1])));c=s}
 else if(f.t=='p'){const i=el('input',{type:'password',id:n,autocomplete:'new-password',placeholder:'unverändert'}),tg=el('span',{class:'tag',id:n+'_t'}),eye=el('button',{class:'btn sm eye',type:'button',title:'anzeigen'},'Anzeigen'),clr=el('button',{class:'btn sm',type:'button'},'Entfernen');
  eye.onclick=()=>{i.type=i.type=='password'?'text':'password';eye.textContent=i.type=='password'?'Anzeigen':'Verbergen'};clr.onclick=()=>{CLR[n]=!CLR[n];i.value='';chk();upd()};
  i._clr=clr;c=el('div',{class:'ctl',style:'flex-wrap:wrap'},i,tg,eye,clr)}
 else{const i=el('input',{type:f.t=='n'?'number':'text',id:n,autocomplete:'off'});if(f.ph)i.placeholder=f.ph;if(f.mono)i.classList.add('mono');if(f.list)i.setAttribute('list',f.list);if(f.t=='n'){if(f.step)i.step=f.step;if(f.min!=null)i.min=f.min;if(f.max!=null)i.max=f.max}c=f.u?el('div',{class:'ctl'},i,el('span',{class:'unit'},f.u)):i}
 const r=el('div',{class:'row'},el('div',{},el('label',{class:'l',for:n},f.l),f.h?el('div',{class:'h'},f.h):''),el('div',{class:f.t=='p'?'':'ctl'},c));
 r.append(el('div',{class:'em',id:n+'_e'}));$('.em',r).style.display='none';return r}
function build(){const nav=$('#nav'),main=$('#main');nav.innerHTML='';main.innerHTML='';
 S.forEach(s=>{const b=el('button',{'data-s':s.id,html:'<svg viewBox="0 0 24 24"><path d="'+IC[s.i]+'"/></svg>'+s.t+'<span class="dot"></span>'});b.onclick=()=>go(s.id);nav.append(b);
  const sec=el('section',{id:'s_'+s.id},el('h1',{},s.t),el('p',{class:'lead'},s.d));
  if(s.id=='ap'){sec.append(el('div',{class:'banner info',html:'<div><b>Wann öffnet das Gerät einen Zugangspunkt?</b>Immer sofort, wenn kein WLAN eingetragen ist, und automatisch nach der eingestellten Zahl erfolgloser Verbindungsrunden. Sobald wieder ein bekanntes WLAN erreichbar ist und zwei Minuten lang kein Gerät verbunden war, schließt er sich wieder (außer er ist dauerhaft aktiv).</div>'}))}
  if(s.m){maint(sec)}else s.g.forEach(g=>{const c=el('div',{class:'card'},el('h2',{},g.h));g.f.forEach(f=>c.append(fld(f)));sec.append(c)});
  main.append(sec)});
 if(!$('#tz')){const dl=el('datalist',{id:'tz'});TZ.forEach(z=>dl.append(el('option',{value:z[1]},z[0])));document.body.append(dl)}
 document.querySelectorAll('#main input,#main select').forEach(i=>{i.addEventListener('input',()=>{if(i.type=='password'&&i.value!=='')CLR[i.id]=false;chk();upd()});i.addEventListener('change',()=>{chk();upd()})})}
function maint(sec){const i=D.info;
 sec.append(el('div',{class:'card'},el('h2',{},'Gerät'),el('div',{class:'kv',html:'<span>Version</span><span>V'+i.version+'</span><span>Konfigurationsquelle</span><span>'+i.source+'</span><span>WLAN-Adresse</span><span>'+i.wlanIp+'</span><span>Zugangspunkt</span><span>'+i.ap+'</span><span>Freier Speicher</span><span>'+Math.round(i.heap/1024)+' KB</span><span>Laufzeit</span><span>'+Math.floor(i.up/3600)+' h '+Math.floor(i.up%3600/60)+' min</span>'})));
 const imp=el('input',{type:'file',accept:'.txt,.cfg,text/plain',style:'display:none'});imp.onchange=()=>{const f=imp.files[0];if(!f)return;f.text().then(t=>{let n=0;t.split(/\r?\n/).forEach(l=>{l=l.trim();if(!l||l[0]=='#'||l[0]==';')return;const q=l.indexOf('=');if(q<1)return;const k=l.slice(0,q).trim().toLowerCase();let v=l.slice(q+1).trim().replace(/^(["'])(.*)\1$/,'$2');setv(k,v)&&n++});chk();upd();toast(n+' Werte aus der Datei übernommen - bitte prüfen und speichern',n?'ok':'bad')});imp.value=''};
 const mk=(t,cl,fn)=>{const b=el('button',{class:'btn '+cl,type:'button'},t);b.onclick=fn;return b};
 sec.append(el('div',{class:'card'},el('h2',{},'Sichern und Wiederherstellen'),el('div',{class:'acts'},el('a',{class:'btn',href:'/config/export',download:'ESPulse-config.txt'},'Konfiguration exportieren'),mk('Konfiguration importieren','',()=>imp.click()),imp),el('div',{class:'row'},el('div',{class:'h'},'Die Exportdatei enthält die Passwörter im Klartext. Der Import füllt nur die Felder aus; gespeichert wird erst mit „Speichern“.'))));
 sec.append(el('div',{class:'card'},el('h2',{},'Neustart und Zurücksetzen'),el('div',{class:'acts'},mk('Gerät neu starten','',()=>{if(confirm('Gerät jetzt neu starten?'))restart()}),mk('Auf config.h zurücksetzen','dng',()=>{if(confirm('Alle hier gespeicherten Einstellungen löschen? Danach gelten wieder die Werte aus config.h und das Gerät startet neu.'))post('/config/factory').then(()=>wait())}))))}
function setv(k,v){const e=document.getElementById(k);if(!e)return false;if(e.type=='checkbox')e.checked=/^(1|true|on|ja)$/i.test(v);else if(e.type=='password'){e.value=v;if(v==='')CLR[k]=true}else e.value=v;return true}
function vals(){const o={};document.querySelectorAll('#main input[id],#main select[id]').forEach(e=>{o[e.id]=e.type=='checkbox'?(e.checked?'1':'0'):e.value});return o}
function fill(){const v=D.v;for(const k in v){const e=document.getElementById(k);if(!e)continue;if(e.type=='checkbox')e.checked=v[k]==1;else if(e.type!='password')e.value=v[k]}
 for(const k in D.set){const t=$('#'+k+'_t');if(t){t.textContent=D.set[k]?'gesetzt':'nicht gesetzt';t.className='tag'+(D.set[k]?'':' no')}}CLR={};document.querySelectorAll('#main input[type=password]').forEach(i=>i.value='');ORIG=vals();
 const i=D.info,c=$('#cap');c.className='chip '+(i.apOn?(i.fallback?'warn':'ok'):'');c.lastChild.textContent=i.apOn?(i.fallback?'Notfall-Zugangspunkt aktiv':'Zugangspunkt aktiv'):'Zugangspunkt aus';$('#cv').textContent='V'+i.version;
 const m=$('#main');if(i.fallback&&!$('#bn')){m.prepend(el('div',{class:'banner',id:'bn',html:'<div><b>Notfall-Zugangspunkt aktiv</b>'+(i.noWifi?'Es ist noch kein WLAN eingetragen. Trage unter „WLAN und Zeit“ ein bekanntes Netz ein.':'Es war kein bekanntes WLAN erreichbar. Prüfe die Zugangsdaten unter „WLAN und Zeit“.')+'</div>'}))}}
function dirtyKeys(){const n=vals(),o=[];for(const k in n){const e=document.getElementById(k);if(e.type=='password'){if(e.value!==''||CLR[k])o.push(k)}else if(n[k]!==ORIG[k])o.push(k)}return o}
function chk(){errs={};document.querySelectorAll('#main input,#main select').forEach(e=>{const f=FF[e.id];let m='';if(!f)return;const v=e.value;
 if(f.t=='n'){if(v===''){if(!f.z)m='Wert erforderlich'}else{const x=+v;if(isNaN(x))m='Keine Zahl';else if(f.z&&x===0){}else{const mx=e.id=='demo_max_kmh'?D.info.maxSpeed:f.max;if(f.min!=null&&x<f.min)m='Mindestens '+f.min;else if(mx!=null&&x>mx)m='Höchstens '+mx}}}
 else if(f.pat&&v!==''&&!new RegExp(f.pat).test(v))m='Ungültiges Format';
 else if(f.k=='ap_ssid'&&(v.length<1||v.length>32))m='1 bis 32 Zeichen';else if(f.max&&f.t=='s'&&v.length>f.max)m='Höchstens '+f.max+' Zeichen';
 else if(f.k=='ap_pass'&&v!==''&&(v.length<8||v.length>63))m='8 bis 63 Zeichen';else if(f.k=='ota_pass'&&v!==''&&(v.length<4||v.length>63))m='4 bis 63 Zeichen';
 if(m)errs[e.id]=m;e.classList.toggle('err',!!m);const em=$('#'+e.id+'_e');if(em){em.textContent=m;em.style.display=m?'block':'none'}})}
function upd(){const d=dirtyKeys(),n=d.length,bad=Object.keys(errs).length;$('#sav').classList.toggle('on',n>0);$('#st').textContent=bad?bad+' Eingabe(n) fehlerhaft':n+' ungespeicherte Änderung'+(n==1?'':'en');$('#bs').disabled=$('#br').disabled=!!bad;
 document.querySelectorAll('nav button').forEach(b=>{const s=S.find(x=>x.id==b.dataset.s);b.classList.toggle('dirty',!!s&&!!s.g&&s.g.some(g=>g.f.some(f=>d.includes(f.k))))});
 document.querySelectorAll('input[type=password]').forEach(i=>{const c=i._clr;if(c){c.textContent=CLR[i.id]?'Wird entfernt':'Entfernen';c.classList.toggle('dng',!!CLR[i.id])}})}
function go(id){cur=id;document.querySelectorAll('section').forEach(s=>s.classList.toggle('on',s.id=='s_'+id));document.querySelectorAll('nav button').forEach(b=>b.classList.toggle('on',b.dataset.s==id));history.replaceState(0,'','#'+id);scrollTo(0,0)}
function post(u,b){return fetch(u,{method:'POST',body:b||new URLSearchParams()})}
async function save(rs){chk();if(Object.keys(errs).length)return;const b=new URLSearchParams(),n=vals();dirtyKeys().forEach(k=>{const e=document.getElementById(k);let v=n[k];if(e.type=='password')v=CLR[k]?'':e.value;else if(FF[k]&&FF[k].t=='n'&&v==='')v='0';b.append(k,v)});
 try{const r=await post('/config/save',b);if(r.status==403){toast('Nur über den eigenen Zugangspunkt erreichbar, solange kein Passwort gesetzt ist','bad');return}const j=await r.json();
  if(j.failed&&j.failed.length)toast('Nicht übernommen: '+j.failed.join(', '),'bad');else toast(j.saved+' Einstellung(en) gespeichert'+(rs?'':(j.restart?' – für einige Änderungen ist ein Neustart nötig':'')+(j.wifi?' – WLAN-Daten werden geprüft, sobald kein Gerät mehr am Zugangspunkt hängt':'')),'ok');
  if(rs&&!(j.failed&&j.failed.length)){await restart();return}await load()}catch(e){toast('Speichern fehlgeschlagen: '+e,'bad')}}
async function restart(){try{await post('/config/restart')}catch(e){}wait()}
function wait(){$('#ov').classList.add('on');setTimeout(function p(){fetch('/config/get',{cache:'no-store'}).then(r=>{if(r.ok||r.status==401)location.reload();else setTimeout(p,1500)}).catch(()=>setTimeout(p,1500))},6000)}
let FF={};S.forEach(s=>s.g&&s.g.forEach(g=>g.f.forEach(f=>FF[f.k]=f)));
async function load(){const r=await fetch('/config/get',{cache:'no-store'});if(r.status==403){$('#main').innerHTML='<div class="banner"><div><b>Kein Zugriff</b>Ohne gesetztes Passwort sind die Einstellungen nur über den eigenen Zugangspunkt des Geräts erreichbar. Verbinde dich mit dessen WLAN, öffne http://192.168.4.1/config und setze unter „System“ ein Passwort - dann sind sie auch im bekannten WLAN erreichbar.</div></div>';return}
 D=await r.json();const keep=cur;build();fill();chk();upd();go(S.some(s=>s.id==location.hash.slice(1))?location.hash.slice(1):keep)}
$('#bd').onclick=()=>{fill();chk();upd()};$('#bs').onclick=()=>save(false);$('#br').onclick=()=>save(true);
load().catch(e=>toast('Laden fehlgeschlagen: '+e,'bad'));
</script></body></html>
)CFG";
