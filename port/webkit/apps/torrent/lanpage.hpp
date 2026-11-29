/* lanpage.hpp: the torrent daemon's page for a phone or a computer on the
 * LAN (TORRENT-PLAN.md phase 5), served at GET /. Its requests carry the
 * link server's PIN (X-PS5-PIN), kept for the tab in sessionStorage. It
 * polls /api/torrents once a second while it is visible. No alert(),
 * confirm() or prompt(): removing asks for a second press. */
#pragma once

static const char kLanPage[] = R"PAGE(<!doctype html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Torrents · Parallax</title>
<style>
:root{color-scheme:light dark;--bg:#f7f5ff;--fg:#14113d;--muted:#5a5584;--card:#fff;--line:#dcd6f7;--accent:#6d0efd;--on:#fff;--warn:#a04b00;--ok:#0a7d4f;--focus:#d10aa6}
@media(prefers-color-scheme:dark){:root{--bg:#07061f;--fg:#f4f2ff;--muted:#b9b5e0;--card:#110f35;--line:#2b2766;--accent:#a77bff;--on:#01001a;--warn:#ffb648;--ok:#5be3a7;--focus:#ff5cd6}}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--fg);font:16px/1.45 -apple-system,system-ui,sans-serif}
main{max-width:56rem;margin:0 auto;padding:1.2rem 14px 4rem}
h1{font-size:1.6rem;margin:0 0 .6rem}h1 span{display:block;font-size:.8rem;font-weight:600;color:var(--muted);letter-spacing:.02em}
h2{font-size:1.1rem;margin:1.6rem 0 .4rem}
.card{background:var(--card);border:1px solid var(--line);border-radius:.8rem;padding:.8rem 1rem;margin:.6rem 0}
.name{font-weight:600;overflow-wrap:anywhere}
.sub,.help{color:var(--muted);font-size:.9rem;overflow-wrap:anywhere}
.help{margin:.3rem 0}
.row{display:flex;gap:.6rem;align-items:center;flex-wrap:wrap}
.grow{flex:1;min-width:12rem}
.state{font-weight:600;white-space:nowrap}.warn{color:var(--warn)}.ok{color:var(--ok)}
.seg{display:flex;flex-wrap:wrap;gap:.45rem;margin-top:.5rem}
button,input{font:inherit;color:inherit}
button{min-height:2.4rem;padding:.35rem .9rem;border-radius:.6rem;border:2px solid var(--line);background:transparent;cursor:pointer}
button.primary{background:var(--accent);border-color:var(--accent);color:var(--on);font-weight:600}
button.on{border-color:var(--accent);background:color-mix(in srgb,var(--accent) 22%,transparent)}
button.armed{border-color:var(--warn);color:var(--warn)}
button:focus-visible,input:focus-visible{outline:4px solid var(--focus);outline-offset:2px}
input[type=text],input[type=password]{min-height:2.4rem;padding:.35rem .7rem;border:2px solid var(--line);border-radius:.6rem;background:var(--bg)}
.bar{height:.55rem;border-radius:.3rem;background:var(--line);overflow:hidden;margin:.45rem 0}
.bar div{height:100%;background:linear-gradient(90deg,#6d0efd,#d10aa6)}
.files{margin:.4rem 0 0;padding:0;list-style:none;font-size:.9rem}
.files li{display:flex;gap:.6rem;padding:.2rem 0;border-top:1px solid var(--line)}
.files li span:first-child{flex:1;overflow-wrap:anywhere}
.empty{color:var(--muted)}
#notice{position:sticky;top:0;z-index:2;background:var(--accent);color:var(--on);padding:.5rem 1rem;border-radius:.6rem;margin:.4rem 0}
#lost{border:2px solid var(--warn)}
label.file{display:inline-flex;align-items:center;min-height:2.4rem;padding:.35rem .9rem;border-radius:.6rem;border:2px solid var(--line);cursor:pointer}
label.file input{display:none}
a{color:var(--accent)}
</style></head><body><main>
<h1><span>Parallax Browser on the PS5</span>Torrents</h1>
<div id="notice" hidden></div>
<div id="pinbox" class="card" hidden><p id="pinmsg">This PS5 asks for the link server’s PIN.</p>
<div class="seg"><input id="pin" type="password" inputmode="numeric" autocomplete="off" placeholder="PIN"><button id="pinok" class="primary">OK</button></div></div>
<div id="refused" class="card" hidden></div>
<div id="lost" class="card" hidden></div>
<section id="app" hidden>
<div class="card"><div class="name">Add a torrent</div>
<div class="seg"><input id="magnet" type="text" class="grow" autocapitalize="off" autocomplete="off" spellcheck="false" placeholder="magnet:?xt=urn:btih:…"><button id="addMagnet" class="primary">Add</button>
<label class="file"><input id="file" type="file" accept=".torrent,application/x-bittorrent">Add a .torrent file…</label></div>
<p class="help" id="saveTo"></p></div>
<div class="sub" id="summary"></div>
<div id="list"></div>
<h2>Settings</h2>
<div id="settings"></div>
<p class="help">Unpacking and installing what you downloaded are in the browser: Downloads in its menu (Options, then R1), or its download manager at <a id="dlm" href="#"></a>.</p>
</section>
</main><script>
var pin='',list=null,S=null,armed='',details={},openIds={},ok=false,lost=false,timer=0,waitPin=false,dlmURL='http://'+location.hostname+':9040/dlm';
try{pin=sessionStorage.getItem('ps5pin')||''}catch(e){}
var q=new URLSearchParams(location.search);if(q.get('pin')){pin=q.get('pin');history.replaceState(null,'',location.pathname)}
function $(id){return document.getElementById(id)}
function esc(t){return String(t==null?'':t).replace(/[&<>"']/g,function(c){return'&#'+c.charCodeAt(0)+';'})}
function size(n){if(n==null||n<0)return'?';if(n>=1073741824)return(n/1073741824).toFixed(2)+' GB';if(n>=104857600)return Math.round(n/1048576)+' MB';if(n>=1048576)return(n/1048576).toFixed(1)+' MB';if(n>=1024)return Math.round(n/1024)+' KB';return n+' B'}
function rate(n){return size(n)+'/s'}
function eta(s){if(s<60)return Math.max(1,Math.round(s))+' s left';if(s<3600)return Math.round(s/60)+' min left';return Math.floor(s/3600)+' h '+Math.floor(s/60)%60+' min left'}
var noticeTimer=0;function say(t){var n=$('notice');n.textContent=t;n.hidden=!t;clearTimeout(noticeTimer);if(t)noticeTimer=setTimeout(function(){n.hidden=true},6000)}
function api(method,path,body){var h={'Accept':'application/json'};if(pin)h['X-PS5-PIN']=pin;if(body!==undefined)h['Content-Type']='application/json';
  return fetch(path,{method:method,headers:h,cache:'no-store',body:body!==undefined?JSON.stringify(body):undefined}).then(function(r){return r.json().catch(function(){return{}}).then(function(j){j._status=r.status;return j})})}
function onPS5(){return location.hostname=='127.0.0.1'||location.hostname=='localhost'}
function refused(j){$('app').hidden=true;
  if(onPS5()){$('refused').hidden=false;$('refused').textContent='On the PS5 itself, torrents are in the browser’s Downloads (Options, then R1). This page is for a phone or a computer.';return}
  if(j.pin){/* no more requests with this PIN: each wrong one counts, and five lock this device out for a minute */
    waitPin=true;if(j.error=='wrong PIN'){pin='';try{sessionStorage.removeItem('ps5pin')}catch(e){}}
    $('pinbox').hidden=false;$('refused').hidden=true;$('pinmsg').textContent=j.error=='wrong PIN'?'That PIN isn’t right.':j.error=='PIN needed'?'This PS5 asks for the link server’s PIN.':j.error;if(document.activeElement!=$('pin'))$('pin').focus();return}
  $('pinbox').hidden=true;$('refused').hidden=false;
  $('refused').innerHTML=/no PIN/.test(j.error||'')?'<div class="name">This page needs a PIN</div><p class="help">Anyone on your network could add torrents and delete what they downloaded, so the PS5 asks for a PIN first: set one (4 digits or more) on the PS5: the browser’s Settings, <b>Phone and computer</b>, PIN for other devices. The page works once it’s set.</p>':'<div class="name">Refused</div><p class="help">'+esc(j.error||'')+'</p>'}
function load(){api('GET','/api/torrents').then(function(j){
    if(j._status==403){refused(j);return}
    if(j._status!=200){say(j.error||('The PS5 answered '+j._status));return}
    $('pinbox').hidden=$('refused').hidden=$('lost').hidden=true;$('app').hidden=false;lost=false;
    if(!ok){ok=true;loadSettings()}
    list=j.torrents||[];render();Object.keys(openIds).forEach(function(id){if(openIds[id])api('GET','/api/torrent/'+id).then(function(d){if(d._status==200){details[id]=d;render()}})})},
  function(){if(ok){lost=true;$('lost').hidden=false;
    $('lost').innerHTML='<div class="name">The torrent service isn’t answering</div><p class="help">It ends itself once nothing is left to do, and the PS5 may be in rest mode. To add a torrent now, use the browser’s download manager: <a href="'+esc(dlmURL)+'">'+esc(dlmURL)+'</a> (the browser starts the service). This page carries on when the service is back.</p>'}})
  .then(schedule,schedule)}
function schedule(){clearTimeout(timer);if(waitPin)return;timer=setTimeout(function(){if(document.hidden)schedule();else load()},lost||$('app').hidden?5000:1000)}
document.addEventListener('visibilitychange',function(){if(!document.hidden&&!waitPin)load()});
function loadSettings(){api('GET','/api/settings').then(function(j){if(j._status==200){S=j;renderSettings();$('saveTo').textContent='Saved on the PS5 in '+j.save_path+' (the browser’s download folder).'}})}
function act(id,what,body){return api('POST','/api/torrent/'+id+'/'+what,body||{}).then(function(j){if(j._status!=200)say(j.error||'That didn’t work');load()},function(){say('The PS5 didn’t answer')})}
function btn(k,text,cls){return'<button data-k="'+esc(k)+'" class="'+(cls||'')+(armed==k?' armed':'')+'">'+esc(armed==k?'Press again: '+text:text)+'</button>'}
function row(t){var st='',cls='',detail='',b=[],pc=t.size>0?t.progress*100:-1,k=t.id;
  var complete=t.progress>=1||t.state=='seeding'||t.state=='finished';
  var paused=t.state=='paused'||t.state=='finished'||t.state=='error'||!!t.error;
  if(t.error||t.state=='error'){st='Failed';cls='warn';detail=t.error||''}
  else if(complete){cls='ok';st=t.state=='seeding'?'Seeding':'Done';pc=-1;detail=size(t.size)+' · '+size(t.uploaded)+' sent · ratio '+t.ratio.toFixed(2)+(t.state=='seeding'?' · '+rate(t.up_rate)+' · '+t.peers+' peer'+(t.peers==1?'':'s'):'')}
  else if(t.state=='paused'){st='Paused';detail=size(t.done)+' of '+size(t.size)}
  else if(t.state=='metadata'){st='Getting its details…';pc=-1;detail='A magnet link · '+t.peers+' peer'+(t.peers==1?'':'s')}
  else if(t.state=='checking'){st='Checking '+Math.floor(t.progress*100)+'%';detail=size(t.done)+' of '+size(t.size)+' on disk'}
  else if(t.state=='queued'){st='Queued';detail=size(t.done)+' of '+size(t.size)+' · waits for one of the others'}
  else{st=Math.floor(t.progress*100)+'%';detail=size(t.done)+' of '+size(t.size)+(t.down_rate>1?' · '+rate(t.down_rate)+' down':'')+(t.up_rate>1?' · '+rate(t.up_rate)+' up':'')+' · '+t.peers+' peer'+(t.peers==1?'':'s')+(t.eta>0?' · '+eta(t.eta):'')}
  if(complete)b.push(paused?btn('seed:'+k,'Seed again'):btn('pause:'+k,'Stop seeding'));
  else b.push(paused?btn('resume:'+k,t.error?'Retry':'Resume','primary'):btn('pause:'+k,'Pause'));
  if(t.state=='paused'&&!complete)b.push(btn('recheck:'+k,'Check the files'));
  b.push(btn('details:'+k,openIds[k]?'Hide the files':'Files'));
  b.push(btn('remove:'+k,'Remove (keep the files)'));b.push(btn('delete:'+k,complete?'Delete the files':'Cancel and delete'));
  var h='<div class="card"><div class="row"><div class="grow"><div class="name">'+esc(t.name)+'</div><div class="sub">'+esc(t.path||t.save_path)+(t.files>1?' · '+t.files+' files':'')+'</div></div><div class="state '+cls+'">'+esc(st)+'</div></div>';
  if(pc>=0)h+='<div class="bar"><div style="width:'+Math.min(100,pc).toFixed(1)+'%"></div></div>';
  h+='<div class="sub '+(cls=='warn'?'warn':'')+'">'+esc(detail)+'</div><div class="seg">'+b.join('')+'</div>';
  if(openIds[k]){var d=details[k];if(!d)h+='<p class="help">Reading…</p>';else{h+='<ul class="files">'+(d.files||[]).map(function(f){return'<li><span>'+esc(f.path)+'</span><span>'+(f.size>0?Math.floor(f.done*100/f.size)+'% of ':'')+size(f.size)+'</span></li>'}).join('')+'</ul>';
    if(d.trackers&&d.trackers.length)h+='<p class="help">Trackers: '+d.trackers.map(function(x){return esc(x.url)+(x.message?' ('+esc(x.message)+')':'')}).join(', ')+'</p>';h+='<p class="help">Info hash '+esc(k)+'</p>'}}
  return h+'</div>'}
function render(){var down=0,up=0;(list||[]).forEach(function(t){down+=t.down_rate||0;up+=t.up_rate||0});
  $('summary').textContent=list&&list.length?list.length+' torrent'+(list.length==1?'':'s')+(down>1?' · down '+rate(down):'')+(up>1?' · up '+rate(up):''):'';
  $('list').innerHTML=list&&list.length?list.map(row).join(''):'<div class="card empty">No torrents. Add a magnet link or a .torrent file above, or open one in the browser on the PS5.</div>'}
$('list').onclick=function(e){var b=e.target.closest('button[data-k]');if(!b)return;var k=b.getAttribute('data-k'),i=k.indexOf(':'),what=k.slice(0,i),id=k.slice(i+1);
  if(what=='details'){openIds[id]=!openIds[id];if(openIds[id])api('GET','/api/torrent/'+id).then(function(j){if(j._status==200){details[id]=j;render()}});render();return}
  if(what=='remove'||what=='delete'){if(armed!=k){armed=k;render();return}armed='';act(id,'remove',{delete_files:what=='delete'});return}
  armed='';act(id,what=='seed'?'resume':what)};
function renderSettings(){if(!S)return;var h='';
  function seg(key,list,cur){return'<div class="seg">'+list.map(function(o){return'<button data-s="'+esc(key)+'" data-v="'+esc(JSON.stringify(o[0]))+'" class="'+(o[0]===cur?'on':'')+'">'+esc(o[1])+'</button>'}).join('')+'</div>'}
  function card(name,help,inner){return'<div class="card"><div class="name">'+name+'</div><p class="help">'+help+'</p>'+inner+'</div>'}
  var lim=[[0,'No limit'],[524288,'512 KB/s'],[1048576,'1 MB/s'],[2097152,'2 MB/s'],[5242880,'5 MB/s'],[10485760,'10 MB/s']];
  h+=card('Download speed','For all torrents together.',seg('download_limit',lim,S.download_limit));
  h+=card('Upload speed','What the PS5 sends to other people.',seg('upload_limit',[[0,'No limit'],[131072,'128 KB/s']].concat(lim.slice(1)),S.upload_limit));
  var ratio=S.seed?S.seed_ratio:-1;
  h+=card('Seeding','A finished torrent shares what it has until it has sent this much (1: as much as it downloaded), or for this long, whichever comes first.',
    '<div class="seg">'+[[-1,'Don’t seed'],[0.5,'0.5'],[1,'1'],[2,'2'],[0,'No limit']].map(function(o){return'<button data-r="'+o[0]+'" class="'+(o[0]===ratio?'on':'')+'">'+esc(o[1])+'</button>'}).join('')+'</div>'+
    seg('seed_minutes',[[60,'1 hour'],[360,'6 hours'],[1440,'1 day'],[10080,'1 week'],[0,'No time limit']],S.seed_minutes));
  h+=card('While a game is running','Torrents slow down (1 MB/s, sending 64 KB/s) or pause while a game or another app is in front of the browser.',seg('games',[['slow','Slow down'],['pause','Pause'],['on','Carry on']],S.games));
  h+=card('Tell me on the PS5 when one finishes','A notification on the TV when a torrent has finished downloading while the browser is closed or a game is in front.',seg('notify',[[true,'On'],[false,'Off']],S.notify));
  $('settings').innerHTML=h}
function setting(o){api('POST','/api/settings',o).then(function(j){if(j._status==200){S=j;renderSettings();say('Saved.')}else say(j.error||'Not saved')},function(){say('The PS5 didn’t answer')})}
$('settings').onclick=function(e){var b=e.target.closest('button');if(!b)return;
  if(b.hasAttribute('data-r')){var r=Number(b.getAttribute('data-r'));setting(r<0?{seed:false}:{seed:true,seed_ratio:r});return}
  var o={};o[b.getAttribute('data-s')]=JSON.parse(b.getAttribute('data-v'));setting(o)};
function added(j,what){if(j._status==200){say(j.existing?'That torrent is in the list already.':'Added '+(j.name||what)+'.');load()}else say(j.error||'Not added')}
$('addMagnet').onclick=function(){var m=$('magnet').value.trim();if(!/^magnet:\?/i.test(m)){say('That isn’t a magnet link.');return}
  api('POST','/api/add',{magnet:m}).then(function(j){if(j._status==200)$('magnet').value='';added(j,'the magnet link')},function(){say('The PS5 didn’t answer')})};
$('magnet').onkeydown=function(e){if(e.key=='Enter')$('addMagnet').onclick()};
$('file').onchange=function(){var f=this.files[0];this.value='';if(!f)return;if(f.size>12*1024*1024){say('That file is too big for a .torrent (12 MB at most).');return}
  var r=new FileReader();r.onload=function(){var bytes=new Uint8Array(r.result),bin='';for(var i=0;i<bytes.length;i+=32768)bin+=String.fromCharCode.apply(null,bytes.subarray(i,i+32768));
    api('POST','/api/add',{torrent:btoa(bin)}).then(function(j){added(j,f.name)},function(){say('The PS5 didn’t answer')})};r.readAsArrayBuffer(f)};
$('pinok').onclick=function(){pin=$('pin').value.trim();if(!pin)return;try{sessionStorage.setItem('ps5pin',pin)}catch(e){}waitPin=false;load()};
$('pin').onkeydown=function(e){if(e.key=='Enter')$('pinok').onclick()};
$('dlm').href=dlmURL;$('dlm').textContent=dlmURL;
load();
</script></body></html>
)PAGE";
