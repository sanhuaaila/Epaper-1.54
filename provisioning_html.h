#ifndef PROVISIONING_HTML_H
#define PROVISIONING_HTML_H

const char PROVISIONING_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0, maximum-scale=1.0, user-scalable=no">
<title>WiFi Setup</title>
<style>
*{box-sizing:border-box;margin:0;padding:0;outline:none}
*:focus{outline:none}
input:focus{outline:none;box-shadow:none}
button:focus{outline:none}
body{font-family:system-ui,-apple-system,'Segoe UI',Roboto,sans-serif;background:#f5f7fa;min-height:100vh;display:flex;align-items:center;justify-content:center;padding:16px}
.card{max-width:420px;width:100%;background:#fff;border-radius:28px;box-shadow:0 20px 40px rgba(0,0,0,.05);padding:28px 24px 32px}
h2{font-weight:600;font-size:1.6rem;color:#1e1e1e;margin-bottom:4px}
.sub{font-size:.9rem;color:#6c757d;margin-bottom:20px}
.step{display:inline-block;background:#e7f3ff;color:#1e1e1e;font-size:.75rem;font-weight:600;padding:4px 10px;border-radius:20px;margin-bottom:10px}
.field{margin-bottom:14px}
.field label{display:block;font-size:.85rem;font-weight:500;color:#495057;margin-bottom:6px}
.field input{width:100%;padding:12px 14px;border:1.5px solid #dee2e6;border-radius:12px;font-size:.95rem;background:#f8f9fc;transition:border-color .2s}
.field input:focus{border-color:#3a7bd5;background:#fff}
.row{display:flex;gap:8px;align-items:center}
.row input{flex:1}
.btn-scan{background:#e9ecef;color:#1e1e1e;border:none;border-radius:12px;padding:12px 16px;font-size:.85rem;font-weight:500;cursor:pointer;white-space:nowrap;min-width:76px}
.btn-scan:hover{background:#dee2e6}
.btn-scan:disabled{background:#f0f0f0;color:#999;cursor:not-allowed}
.btn{background:#1e1e1e;color:#fff;border:none;border-radius:60px;padding:14px 22px;font-size:1.05rem;font-weight:600;cursor:pointer;width:100%;margin-top:6px}
.btn:hover{background:#2c2c2c}
.btn:disabled{background:#b0b8c2;cursor:not-allowed}
.status{margin-top:14px;padding:12px 14px;border-radius:12px;font-size:.9rem;display:none;line-height:1.5}
.status.show{display:block}
.status.info{background:#e7f3ff;color:#1e1e1e}
.status.success{background:#d4edda;color:#155724}
.status.error{background:#f8d7da;color:#721c24}
.net-list{max-height:200px;overflow-y:auto;margin:4px 0 0;border:1px solid #dee2e6;border-radius:12px;display:none}
.net-list.show{display:block}
.net-item{padding:10px 14px;border-bottom:1px solid #eee;cursor:pointer;font-size:.9rem;display:flex;justify-content:space-between;align-items:center}
.net-item:last-child{border:none}
.net-item:hover{background:#f8f9fc}
.net-item:active{background:#e9ecef}
.rssi{color:#999;font-size:.8rem}
.lock::before{content:'\01F512 ';font-size:.8rem}
.sd-warn{background:#fff3cd;color:#856404;padding:10px 14px;border-radius:12px;font-size:.85rem;margin-bottom:14px;display:none;text-align:center}
.sd-warn.show{display:block}
</style>
</head>
<body>
<div class="card">
  <span class="step">STEP 1 / 2 &middot; WIFI</span>
  <h2>WiFi Setup</h2>
  <p class="sub">Connect your e-reader to your home WiFi network</p>
  <div class="sd-warn" id="sdW">SD card not detected: settings cannot be saved</div>
  <div class="field">
    <label>Network name (SSID)</label>
    <div class="row">
      <input type="text" id="ssid" placeholder="Enter or scan to select" autocomplete="off" autocapitalize="off" spellcheck="false">
      <button class="btn-scan" id="scanBtn" onclick="doScan()">Scan</button>
    </div>
  </div>
  <div class="net-list" id="netList"></div>
  <div class="field" style="margin-top:10px">
    <label>Password</label>
    <input type="password" id="pass" placeholder="Leave empty for open networks" autocomplete="off">
  </div>
  <button class="btn" id="connBtn" onclick="doConnect()">Connect</button>
  <div class="status" id="st"></div>
</div>
<script>
function escHtml(s){var d=document.createElement('div');d.textContent=s;return d.innerHTML}
function setStatus(m,c){var e=document.getElementById('st');e.innerHTML=m;e.className='status show '+c}
var scanLock=false;
async function doScan(){
  if(scanLock)return;scanLock=true;
  var b=document.getElementById('scanBtn');
  b.disabled=true;b.textContent='Scanning';
  setStatus('Scanning nearby networks...','info');
  try{
    var r=await fetch('/scan-wifi');
    if(!r.ok)throw new Error('HTTP '+r.status);
    var nets=await r.json();
    var list=document.getElementById('netList');
    list.innerHTML='';
    if(!nets||nets.length===0){
      setStatus('No networks found. Please enter the SSID manually.','error');
      list.classList.remove('show');
    }else{
      nets.sort(function(a,b){return b.rssi-a.rssi});
      for(var i=0;i<nets.length;i++){
        var n=nets[i];
        if(!n.ssid||n.ssid.length===0)continue;
        var div=document.createElement('div');
        div.className='net-item';
        var lockHtml=n.enc?'<span class="lock"></span>':'';
        div.innerHTML='<span>'+lockHtml+escHtml(n.ssid)+'</span><span class="rssi">'+n.rssi+'dBm</span>';
        div.onclick=(function(ssid){return function(){
          document.getElementById('ssid').value=ssid;
          document.getElementById('netList').classList.remove('show');
          document.getElementById('pass').focus();
        }})(n.ssid);
        list.appendChild(div);
      }
      if(list.children.length>0){
        list.classList.add('show');
        setStatus('Found '+list.children.length+' networks','info');
      }else{
        setStatus('No usable networks found','error');
      }
    }
  }catch(e){
    setStatus('Scan failed: '+escHtml(e.message),'error');
  }
  b.disabled=false;b.textContent='Scan';
  scanLock=false;
}
async function doConnect(){
  var ssid=document.getElementById('ssid').value.trim();
  var pwd=document.getElementById('pass').value;
  if(!ssid){setStatus('Please enter the WiFi network name','error');return}
  var b=document.getElementById('connBtn');
  b.disabled=true;b.textContent='Connecting...';
  document.getElementById('netList').classList.remove('show');
  setStatus('Connecting to '+escHtml(ssid)+' ...','info');
  try{
    var r=await fetch('/configure-wifi',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'ssid='+encodeURIComponent(ssid)+'&password='+encodeURIComponent(pwd)});
    if(!r.ok){var e=await r.json();throw new Error(e.error||'Request failed')}
    var d=await r.json();
    if(!d.ok){throw new Error(d.error||'Request rejected')}
    for(var t=0;t<30;t++){
      await new Promise(function(ok){setTimeout(ok,1000)});
      try{
        var sr=await fetch('/wifi-status');
        var sd=await sr.json();
        if(sd.status==='connected'){
          setStatus('<b>Connected!</b><br><br>Join WiFi <b>'+escHtml(ssid)+'</b> on your phone,<br>then open:<br><b>http://'+escHtml(sd.ip)+'</b><br><br>Next step: upload a standard .ttf font file','success');
          b.textContent='Done';
          return;
        }
        if(sd.status==='failed'){
          var reason=sd.reason||'';
          if(reason==='password'){
            throw new Error('Wrong password. Please check and try again.');
          }else{
            throw new Error('Connection timed out. Check the SSID and signal strength.');
          }
        }
      }catch(pe){
        if(pe.message.indexOf('Wrong password')>=0||pe.message.indexOf('timed out')>=0||pe.message.indexOf('Connection failed')>=0)throw pe;
      }
    }
    throw new Error('Connection timed out. Please check your network and retry.');
  }catch(e){
    setStatus(escHtml(e.message),'error');
  }
  b.disabled=false;b.textContent='Connect';
}
</script>
</body>
</html>
)rawliteral";

// 首次启动字体上传引导页（设备尚未加载中文字体，全部英文显示）
const char FONT_SETUP_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0, maximum-scale=1.0, user-scalable=no">
<title>Font Setup</title>
<style>
*{box-sizing:border-box;margin:0;padding:0;outline:none}
body{font-family:system-ui,-apple-system,'Segoe UI',Roboto,sans-serif;background:#f5f7fa;min-height:100vh;display:flex;align-items:center;justify-content:center;padding:16px}
.card{max-width:420px;width:100%;background:#fff;border-radius:28px;box-shadow:0 20px 40px rgba(0,0,0,.05);padding:28px 24px 32px}
.step{display:inline-block;background:#e7f3ff;color:#1e1e1e;font-size:.75rem;font-weight:600;padding:4px 10px;border-radius:20px;margin-bottom:10px}
h2{font-weight:600;font-size:1.6rem;color:#1e1e1e;margin-bottom:6px}
.sub{font-size:.9rem;color:#6c757d;line-height:1.5;margin-bottom:18px}
.note{background:#fff8e6;color:#856404;border-radius:12px;padding:12px 14px;font-size:.85rem;line-height:1.5;margin-bottom:16px}
input[type="file"]{width:100%;padding:14px 16px;background:#f8f9fc;border:1.5px dashed #ced4da;border-radius:18px;font-size:.9rem;cursor:pointer;outline:none}
input[type="file"]::file-selector-button{background:#e9ecef;border:none;border-radius:40px;padding:8px 18px;margin-right:14px;font-weight:500;font-size:.9rem;color:#1e1e1e;cursor:pointer}
.btn{background:#1e1e1e;color:#fff;border:none;border-radius:60px;padding:14px 22px;font-size:1.05rem;font-weight:600;cursor:pointer;width:100%;margin-top:14px}
.btn:disabled{background:#b0b8c2;cursor:not-allowed}
.progress{height:26px;background:#e9ecef;border-radius:60px;overflow:hidden;margin-top:14px;display:none}
.progress.show{display:block}
.progress .bar{height:100%;width:0%;background:#3a7bd5;color:#fff;text-align:center;line-height:26px;font-size:.85rem;border-radius:60px;transition:width .15s}
.status{margin-top:14px;padding:12px 14px;border-radius:12px;font-size:.9rem;display:none;line-height:1.5}
.status.show{display:block}
.status.info{background:#e7f3ff;color:#1e1e1e}
.status.success{background:#d4edda;color:#155724}
.status.error{background:#f8d7da;color:#721c24}
</style>
</head>
<body>
<div class="card">
  <span class="step">STEP 2 / 2 &middot; FONT</span>
  <h2>Install a Font</h2>
  <p class="sub">No font is installed on the SD card yet. Choose a standard TrueType font (.ttf) from your phone to enable the screen.</p>
  <div class="note">Recommended: <b>NotoSansSC-Regular.ttf</b> (or any Chinese TrueType .ttf with TrueType outlines). Font size can be changed later in Settings.</div>
  <input type="file" id="fontFile" accept=".ttf,.TTF,.otf,.OTF,.ttc,.TTC">
  <button class="btn" id="upBtn" onclick="uploadFont()">Upload &amp; Load Font</button>
  <div class="progress" id="prog"><div class="bar" id="bar">0%</div></div>
  <div class="status" id="st"></div>
</div>
<script>
function setStatus(m,c){var e=document.getElementById('st');e.innerHTML=m;e.className='status show '+c}
function escHtml(s){var d=document.createElement('div');d.textContent=s;return d.innerHTML}
async function uploadFont(){
  var inp=document.getElementById('fontFile');
  if(!inp.files||!inp.files.length){setStatus('Please choose a .ttf font file first','error');return}
  var file=inp.files[0];
  if(!/\.(ttf|otf|ttc)$/i.test(file.name)){setStatus('Only .ttf / .otf / .ttc files are supported','error');return}
  var b=document.getElementById('upBtn');
  var prog=document.getElementById('prog');
  var bar=document.getElementById('bar');
  b.disabled=true;b.textContent='Uploading...';prog.classList.add('show');
  setStatus('Uploading '+escHtml(file.name)+' ('+(file.size/1048576).toFixed(1)+' MB)...','info');
  try{
    var fd=new FormData();
    fd.append('file',file,file.name);
    var xhr=new XMLHttpRequest();
    xhr.open('POST','/upload');
    xhr.upload.onprogress=function(e){
      if(e.lengthComputable){var p=Math.round(e.loaded*100/e.total);bar.style.width=p+'%';bar.textContent=p+'%'}
    };
    var resp=await new Promise(function(resolve,reject){
      xhr.onload=function(){resolve(xhr)};
      xhr.onerror=function(){reject(new Error('Network error'))};
      xhr.send(fd);
    });
    if(resp.status!==200)throw new Error(resp.responseText||'Upload failed');
    bar.style.width='100%';bar.textContent='100%';
    setStatus('<b>Font loaded!</b><br>The e-reader screen is now active. You can upload books next.','success');
    b.textContent='Done';
  }catch(e){
    setStatus('Upload failed: '+escHtml(e.message),'error');
    b.disabled=false;b.textContent='Upload & Load Font';
  }
}
</script>
</body>
</html>
)rawliteral";

#endif
