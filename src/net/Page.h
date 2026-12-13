#pragma once
#include <pgmspace.h>

// The whole web UI: one page, no external resources, the status polled from
// /api/status every 2 s. The forms post form-encoded fields (WebServer::arg).
static const char PAGE_HTML[] PROGMEM = R"HTML(<!doctype html>
<html lang="uk"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>CanBridge</title>
<style>
body{font:15px/1.4 system-ui,sans-serif;margin:0;padding:12px;background:#f3f4f6;color:#111}
h1{font-size:20px;margin:0 0 10px}h2{font-size:15px;margin:0 0 8px}
section{background:#fff;border:1px solid #d1d5db;border-radius:8px;padding:12px;margin:0 auto 12px;max-width:760px}
table{border-collapse:collapse;width:100%}td{padding:2px 6px 2px 0;vertical-align:top}
td:first-child{color:#555;white-space:nowrap;width:1%}
input,select,button{font:inherit;padding:6px 8px;margin:3px 0;box-sizing:border-box}
input[type=text],input[type=password],select{width:100%;border:1px solid #9ca3af;border-radius:4px}
button{border:1px solid #1d4ed8;background:#2563eb;color:#fff;border-radius:4px}
button.d{background:#b91c1c;border-color:#991b1b}
pre{margin:4px 0;white-space:pre-wrap;word-break:break-all;font:12px/1.35 ui-monospace,monospace}
.w{color:#b45309}.e{color:#b91c1c}.g{color:#15803d}#msg{min-height:1.4em}
#mode{font-weight:700;font-size:17px;padding:8px 10px;border-radius:6px;margin:0 0 10px;color:#fff;background:#6b7280}
#mode.l{background:#15803d}#mode.b{background:#b91c1c}
label{display:block;margin:6px 0}hr{border:0;border-top:1px solid #d1d5db;margin:10px 0}
</style></head><body>
<section><h1>CanBridge <small id="ver"></small></h1><div id="mode">Режим: …</div><div id="msg"></div>
<table>
<tr><td>Плата</td><td id="dev"></td></tr>
<tr><td>Міст</td><td id="br"></td></tr>
<tr><td>CAN1→CAN2</td><td><pre id="d12"></pre></td></tr>
<tr><td>CAN2→CAN1</td><td><pre id="d21"></pre></td></tr>
<tr><td>Контролери</td><td id="hw"></td></tr>
<tr><td>Журнал</td><td id="log"></td></tr>
<tr><td>GitHub</td><td id="push"></td></tr>
<tr><td>WiFi</td><td id="wifi"></td></tr>
<tr><td>Пам'ять</td><td id="mem"></td></tr>
</table></section>

<section><h2>WiFi</h2>
<form data-api="/api/wifi">
<input type="text" name="ssid" id="ssid" placeholder="Назва мережі" maxlength="32">
<input type="password" name="pass" placeholder="Пароль" maxlength="64">
<button>Зберегти і під'єднатися</button></form></section>

<section><h2>Журнал у GitHub</h2>
<form data-api="/api/push">
<input type="text" name="repo" id="repo" placeholder="власник/репозиторій" maxlength="100">
<input type="password" name="token" placeholder="Токен (порожньо — залишити збережений)" maxlength="255" autocomplete="off">
<div id="tok"></div>
<button>Зберегти</button></form></section>

<section><h2>Режим</h2>
<p><b>Лише слухати</b> (типовий): обидва контролери в апаратному режимі listen-only. Плата не підтверджує
кадри (ACK), не надсилає кадрів помилки і нічого не передає; усе почуте лише записується в журнал.</p>
<button onclick="post('/api/mode','mode=listen')">Увімкнути «лише слухати» і перезапустити</button>
<hr>
<p class="e"><b>Міст</b>: плата стає активним вузлом на ОБОХ шинах — підтверджує кадри (ACK) і повторно
надсилає кожен почутий кадр на інший порт.</p>
<label><input type="checkbox" id="mbok"> Я розумію: плата підтверджуватиме (ACK) і повторно надсилатиме
кадри на обох портах</label>
<button class="d" onclick="bridgeOn()">Увімкнути міст: плата передаватиме в обидві шини, і перезапустити</button>
</section>

<section><h2>Швидкість CAN</h2>
<form data-api="/api/rate">
<select name="bps" id="bps">
<option value="0">Авто (пошук)</option>
<option value="500000">500 кбіт/с</option>
<option value="250000">250 кбіт/с</option>
<option value="125000">125 кбіт/с</option>
<option value="1000000">1 Мбіт/с</option>
</select>
<button>Застосувати</button></form></section>

<section><h2>Оновлення з GitHub</h2>
<div id="ota"></div>
<form data-api="/api/ota">
<input type="text" name="repo" id="orepo" placeholder="власник/репозиторій (порожньо — типове)" maxlength="100">
<input type="text" name="asset" id="oasset" placeholder="префікс файлу (порожньо — типовий)" maxlength="31">
<button>Зберегти джерело</button></form>
<button onclick="post('/api/ota','check=1')">Перевірити зараз</button>
<button onclick="post('/api/ota','install=1')">Встановити</button>
<button id="oauto" onclick="post('/api/ota','auto='+(S&&S.ota.auto?0:1))"></button>
</section>

<section><h2>Прошивка з файлу</h2>
<p class="w">Під час завантаження міст зупиняється: кадри між CAN1 і CAN2 не передаються.
Робіть це лише з вимкненою мультимедійною системою.</p>
<input type="file" id="fw" accept=".bin">
<button onclick="upload()">Завантажити і перезапустити</button>
<div id="up"></div></section>

<section><h2>Перезапуск</h2>
<button class="d" onclick="if(confirm('Перезапустити плату?'))post('/api/reboot','')">Перезапустити</button>
</section>

<script>
var S=null,filled=false;
function $(i){return document.getElementById(i)}
function t(i,s){$(i).textContent=s}
function kb(n){return n<1024?n+' Б':n<1048576?(n/1024).toFixed(1)+' кБ':(n/1048576).toFixed(2)+' МБ'}
function msg(s,c){var m=$('msg');m.textContent=s;m.className=c||''}
function post(u,b){
 return fetch(u,{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:b})
 .then(function(r){return r.text().then(function(x){msg(r.ok?'Збережено':'Помилка: '+x,r.ok?'g':'e')})})
 .catch(function(){msg('Немає зв\'язку з платою','e')})}
document.querySelectorAll('form[data-api]').forEach(function(f){
 f.addEventListener('submit',function(e){e.preventDefault();
  post(f.dataset.api,new URLSearchParams(new FormData(f)).toString())})});
function bridgeOn(){
 if(!$('mbok').checked){msg('Спершу поставте позначку підтвердження','e');return}
 post('/api/mode','mode=bridge&confirm=1');$('mbok').checked=false}
function upload(){
 var f=$('fw').files[0];if(!f){t('up','Виберіть файл .bin');return}
 var d=new FormData();d.append('firmware',f,f.name);
 var x=new XMLHttpRequest();x.open('POST','/update');
 x.upload.onprogress=function(e){if(e.lengthComputable)t('up',Math.round(100*e.loaded/e.total)+' %')};
 x.onload=function(){t('up',x.status==200?'Готово, плата перезапускається':'Помилка: '+x.responseText)};
 x.onerror=function(){t('up','Зв\'язок перервано')};x.send(d)}
var BR=['вимкнено','пошук швидкості','міст працює','збій','слухає'];
var PU=['вимкнено (немає репозиторію або токена)','чекає','надсилає','пауза після помилки','зупинено: перевірте токен і репозиторій'];
var OT=['очікування','перевірка','завантаження','перезапуск','помилка'];
function show(s){S=s;
 t('ver',s.ver);
 t('dev',s.dev+', запуск №'+s.boot+', працює '+s.up+' с');
 var b=s.bridge,md=$('mode');
 md.textContent=(s.mode=='bridge'?'Режим: МІСТ — плата підтверджує (ACK) і пересилає кадри на обох портах':
  'Режим: ЛИШЕ СЛУХАТИ — плата нічого не передає в шини')+
  (s.modeSaved!=s.mode?' · після перезапуску: '+(s.modeSaved=='bridge'?'міст':'лише слухати'):'');
 md.className=s.mode=='bridge'?'b':'l';
 t('br',BR[b.state]+', '+b.bps+' біт/с'+(b.locked?' (знайдено)':'')+(s.rate?' (задано вручну)':'')+
  (b.canUpMs?', CAN готовий за '+b.canUpMs+' мс':''));
 t('d12',b.d12.text);t('d21',b.d21.text);
 t('hw','MCP2518: REC '+(b.mcp.trec&255)+', TEC '+((b.mcp.trec>>8)&255)+((b.mcp.trec>>21)&1?', BUS-OFF':'')+
  ', перезапусків '+b.mcp.restarts+(b.mcp.beginErr?', помилка запуску 0x'+b.mcp.beginErr.toString(16):'')+
  ' · TWAI: стан '+b.twai.state+', TEC '+b.twai.tec+', REC '+b.twai.rec+', помилок шини '+b.twai.busErr+
  ', bus-off '+b.twai.busOff);
 var l=s.log;
 t('log',l.lines+' рядків, '+l.fps+' кадрів/с, втрачено '+(l.lostRing+l.lostRam)+
  ' · у пам\'яті '+l.ramChunks+' ('+kb(l.ramBytes)+') · на флеші '+l.flashFiles+' ('+kb(l.flashBytes)+
  '), вільно '+kb(l.flashFree)+(l.fsOk?'':' · ФАЙЛОВА СИСТЕМА НЕ ПРАЦЮЄ'));
 var p=s.push;
 t('push',PU[p.state]+' · надіслано '+p.sent+' ('+kb(p.sentBytes)+'), помилок '+p.failed+
  (p.lastHttp?', остання відповідь '+p.lastHttp:'')+(p.backoffMs?', пауза '+Math.round(p.backoffMs/1000)+' с':''));
 t('tok',p.hasToken?'Токен збережено':'Токена немає');
 var w=s.wifi;
 t('wifi',(w.up?w.ssid+', '+w.ip+', '+w.rssi+' дБм':'не під\'єднано'+(w.ssid?' ('+w.ssid+')':''))+
  (w.ap?' · точка доступу '+w.apName:''));
 t('mem','вільно '+kb(s.heap)+', PSRAM '+kb(s.psram));
 var o=s.ota;
 t('ota',o.repo+' / '+o.asset+(o.fromManifest?' (з ota.json)':'')+' · '+OT[o.state]+
  (o.state==2?' '+o.progress+' %':'')+(o.latest?' · остання версія '+o.latest+(o.available?' (можна встановити)':''):'')+
  (o.trial?' · ВИПРОБУВАННЯ нової прошивки':'')+(o.rolledBack?' · ВІДКАТ: останнє оновлення не підтвердилось':'')+
  (o.error?' · '+o.error:''));
 t('oauto','Автооновлення: '+(o.auto?'увімкнено':'вимкнено'));
 if(!filled){filled=true;$('ssid').value=w.ssid;$('repo').value=p.repo;$('bps').value=s.rate;}
}
function poll(){fetch('/api/status').then(function(r){return r.json()}).then(show).catch(function(){})}
poll();setInterval(poll,2000);
</script></body></html>
)HTML";
