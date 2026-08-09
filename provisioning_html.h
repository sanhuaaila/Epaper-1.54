#ifndef PROVISIONING_HTML_H
#define PROVISIONING_HTML_H

const char PROVISIONING_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="zh">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0, maximum-scale=1.0, user-scalable=no">
<title>WiFi 配网</title>
<style>
*{box-sizing:border-box;margin:0;padding:0;outline:none}
*:focus{outline:none}
input:focus{outline:none;box-shadow:none}
button:focus{outline:none}
body{font-family:system-ui,-apple-system,'Segoe UI',Roboto,sans-serif;background:#f5f7fa;min-height:100vh;display:flex;align-items:center;justify-content:center;padding:16px}
.card{max-width:420px;width:100%;background:#fff;border-radius:28px;box-shadow:0 20px 40px rgba(0,0,0,.05);padding:28px 24px 32px}
h2{font-weight:600;font-size:1.6rem;color:#1e1e1e;margin-bottom:4px}
.sub{font-size:.9rem;color:#6c757d;margin-bottom:20px}
.field{margin-bottom:14px}
.field label{display:block;font-size:.85rem;font-weight:500;color:#495057;margin-bottom:6px}
.field input{width:100%;padding:12px 14px;border:1.5px solid #dee2e6;border-radius:12px;font-size:.95rem;background:#f8f9fc;transition:border-color .2s}
.field input:focus{border-color:#3a7bd5;background:#fff}
.row{display:flex;gap:8px;align-items:center}
.row input{flex:1}
.btn-scan{background:#e9ecef;color:#1e1e1e;border:none;border-radius:12px;padding:12px 16px;font-size:.85rem;font-weight:500;cursor:pointer;white-space:nowrap;min-width:64px}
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
  <h2>WiFi 配网</h2>
  <p class="sub">连接到您的家庭 WiFi 网络</p>
  <div class="sd-warn" id="sdW">SD 卡未挂载，配置无法保存（重启后需重新配网）</div>
  <div class="field">
    <label>WiFi 名称</label>
    <div class="row">
      <input type="text" id="ssid" placeholder="输入或点击扫描选择" autocomplete="off" autocapitalize="off" spellcheck="false">
      <button class="btn-scan" id="scanBtn" onclick="doScan()">扫描</button>
    </div>
  </div>
  <div class="net-list" id="netList"></div>
  <div class="field" style="margin-top:10px">
    <label>密码</label>
    <input type="password" id="pass" placeholder="开放网络可留空" autocomplete="off">
  </div>
  <button class="btn" id="connBtn" onclick="doConnect()">连接</button>
  <div class="status" id="st"></div>
</div>
<script>
function escHtml(s){var d=document.createElement('div');d.textContent=s;return d.innerHTML}
function setStatus(m,c){var e=document.getElementById('st');e.innerHTML=m;e.className='status show '+c}
var scanLock=false;
async function doScan(){
  if(scanLock)return;scanLock=true;
  var b=document.getElementById('scanBtn');
  b.disabled=true;b.textContent='扫描中';
  setStatus('正在扫描附近网络...','info');
  try{
    var r=await fetch('/scan-wifi');
    if(!r.ok)throw new Error('HTTP '+r.status);
    var nets=await r.json();
    var list=document.getElementById('netList');
    list.innerHTML='';
    if(!nets||nets.length===0){
      setStatus('未发现可用网络，请手动输入名称','error');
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
        setStatus('发现 '+list.children.length+' 个网络','info');
      }else{
        setStatus('未发现可用网络','error');
      }
    }
  }catch(e){
    setStatus('扫描失败: '+escHtml(e.message),'error');
  }
  b.disabled=false;b.textContent='扫描';
  scanLock=false;
}
async function doConnect(){
  var ssid=document.getElementById('ssid').value.trim();
  var pwd=document.getElementById('pass').value;
  if(!ssid){setStatus('请输入 WiFi 名称','error');return}
  var b=document.getElementById('connBtn');
  b.disabled=true;b.textContent='连接中...';
  document.getElementById('netList').classList.remove('show');
  setStatus('正在连接 '+escHtml(ssid)+' ...','info');
  try{
    var r=await fetch('/configure-wifi',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'ssid='+encodeURIComponent(ssid)+'&password='+encodeURIComponent(pwd)});
    if(!r.ok){var e=await r.json();throw new Error(e.error||'请求失败')}
    var d=await r.json();
    if(!d.ok){throw new Error(d.error||'请求被拒绝')}
    for(var t=0;t<30;t++){
      await new Promise(function(ok){setTimeout(ok,1000)});
      try{
        var sr=await fetch('/wifi-status');
        var sd=await sr.json();
        if(sd.status==='connected'){
          setStatus('<b>配网成功！</b><br><br>请将手机连接到 WiFi:<br><b>'+escHtml(ssid)+'</b><br><br>然后在浏览器中访问:<br><b>http://'+escHtml(sd.ip)+'</b><br><br>设备屏幕已更新为目标地址','success');
          b.textContent='已完成';
          return;
        }
        if(sd.status==='failed'){
          var reason=sd.reason||'';
          if(reason==='password'){
            throw new Error('密码错误！请检查 WiFi 密码后重试');
          }else{
            throw new Error('连接超时，请确认 WiFi 名称正确且信号良好');
          }
        }
      }catch(pe){
        if(pe.message.indexOf('密码')>=0||pe.message.indexOf('超时')>=0||pe.message.indexOf('连接失败')>=0)throw pe;
      }
    }
    throw new Error('连接超时，请检查网络后重试');
  }catch(e){
    setStatus(escHtml(e.message),'error');
  }
  b.disabled=false;b.textContent='连接';
}
</script>
</body>
</html>
)rawliteral";

#endif
