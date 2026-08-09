#ifndef UPLOAD_HTML_H
#define UPLOAD_HTML_H

const char UPLOAD_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="zh">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0, maximum-scale=1.0, user-scalable=no">
<title>墨水屏管理</title>
<style>
*{box-sizing:border-box;margin:0;padding:0;outline:none}
*:focus{outline:none}
input:focus{outline:none}
button:focus{outline:none}
body{font-family:system-ui,-apple-system,'Segoe UI',Roboto,sans-serif;background:#f5f7fa;min-height:100vh;display:flex;align-items:center;justify-content:center;padding:16px}
.card{max-width:520px;width:100%;background:#fff;border-radius:28px;box-shadow:0 20px 40px rgba(0,0,0,.05);padding:28px 24px 32px}
h2{font-weight:600;font-size:1.8rem;color:#1e1e1e;margin-bottom:4px}
.subtitle{font-size:.95rem;color:#6c757d;margin-bottom:16px}
.tabs{display:flex;border-radius:12px;overflow:hidden;border:1px solid #dee2e6;margin-bottom:16px}
.tab{flex:1;padding:10px;text-align:center;cursor:pointer;font-size:.9rem;font-weight:500;background:#f8f9fc}
.tab.active{background:#1e1e1e;color:#fff}
input[type="file"]{width:100%;padding:14px 16px;background:#f8f9fc;border:1.5px dashed #ced4da;border-radius:18px;font-size:.9rem;cursor:pointer;outline:none!important;box-shadow:none!important}
input[type="file"]:hover{border-color:#888}
input[type="file"]:focus{outline:none!important;box-shadow:none!important}
input[type="file"]::file-selector-button{background:#e9ecef;border:none;border-radius:40px;padding:8px 18px;margin-right:14px;font-weight:500;font-size:.9rem;color:#1e1e1e;cursor:pointer;border:1px solid #dee2e6;box-shadow:none;outline:none}
input[type="file"]::file-selector-button:hover{background:#dee2e6;box-shadow:none}
input[type="file"]::file-selector-button:focus{outline:none!important;box-shadow:none!important}
.btn{background:#1e1e1e;color:#fff;border:none;border-radius:60px;padding:14px 22px;font-size:1.1rem;font-weight:600;cursor:pointer;width:100%}
.btn:hover{background:#2c2c2c}
.btn:disabled{background:#b0b8c2;cursor:not-allowed}
.btn-sm{background:#e74c3c;color:#fff;border:none;border-radius:8px;padding:4px 12px;font-size:.8rem;cursor:pointer;margin-left:8px}
.btn-sm:hover{background:#c0392b}
.progress{margin:12px 0;background:#e9ecef;border-radius:60px;height:26px;overflow:hidden}
.progress .bar{height:100%;width:0%;background:#3a7bd5;color:#fff;text-align:center;line-height:26px;font-size:.85rem;border-radius:60px}
.log{background:#f2f4f8;border-radius:18px;padding:14px;margin-top:16px;font-size:.85rem;max-height:180px;overflow-y:auto;color:#1f2a36}
.log div{white-space:pre-wrap}
.preview{display:none;margin:12px 0;text-align:center}
.preview.show{display:block}
.preview canvas{max-width:100%;border:1px solid #ddd;border-radius:8px}
.file-list{margin-top:12px;max-height:180px;overflow-y:auto}
.file-item{display:flex;justify-content:space-between;align-items:center;padding:6px 8px;border-bottom:1px solid #eee;font-size:.85rem}
.file-item:last-child{border:none}
.sd-warning{background:#fff3cd;color:#856404;padding:10px 14px;border-radius:12px;font-size:.85rem;margin-bottom:10px;display:none;text-align:center}
.sd-warning.show{display:block}
.enc-badge{display:inline-block;background:#e7f3ff;color:#1e1e1e;padding:2px 8px;border-radius:8px;font-size:.78rem;margin-left:6px;font-weight:500}
.enc-badge.conf-high{background:#d4edda;color:#155724}
.enc-badge.conf-mid{background:#fff3cd;color:#856404}
.enc-badge.conf-low{background:#f8d7da;color:#721c24}
.modal-overlay{position:fixed;top:0;left:0;width:100%;height:100%;background:rgba(0,0,0,.45);backdrop-filter:blur(2px);display:none;align-items:center;justify-content:center;z-index:999}
.modal-overlay.show{display:flex}
.modal-box{background:#fff;border-radius:20px;padding:40px 48px;text-align:center;box-shadow:0 20px 60px rgba(0,0,0,.15);max-width:320px;width:90%}
.modal-box .spinner{width:40px;height:40px;border:4px solid #e9ecef;border-top-color:#1e1e1e;border-radius:50%;animation:spin .8s linear infinite;margin:0 auto 20px}
@keyframes spin{to{transform:rotate(360deg)}}
.modal-box p{font-size:1.1rem;font-weight:500;color:#1e1e1e;margin:0}
</style>
</head>
<body>
<div class="card">
  <h2>📚 墨水屏管理</h2>
  <div class="subtitle">W:200 H:200 1bit 5000B</div>
  <div class="tabs">
    <div id="t0" class="tab active" onclick="sw(0)">📄 传书</div>
    <div id="t1" class="tab" onclick="sw(1)">🎵 传音乐</div>
    <div id="t2" class="tab" onclick="sw(2)">🖼️ 传图</div>
    <div id="t3" class="tab" onclick="sw(3)">🗂️ 管理</div>
    <div id="t4" class="tab" onclick="sw(4)">⏰ 闹钟</div>
    <div id="t5" class="tab" onclick="sw(5)">⚙️ 设置</div>
  </div>

  <div class="sd-warning" id="sdWarn">⚠️ SD 卡未挂载，无法上传和管理文件</div>

  <div id="p0">
    <!-- 自动编码检测提示（不可手动选择） -->
    <div style="margin-bottom:8px;font-size:.85rem;color:#6c757d">
      编码：<span class="enc-badge" id="encBadge">未选择文件</span>
    </div>
    <!-- 智能排版 -->
    <div style="margin:8px 0">
      <label style="font-size:.85rem">
        <input type="checkbox" id="smartFmt" checked> 智能排版（段首缩进 + 段间空行）
      </label>
    </div>
    <input type="file" id="fi" accept=".txt,.TXT">
    <div style="margin-top:10px"><button class="btn" id="ub" disabled>⬆️ 上传</button></div>
    <div id="upb" style="display:none;margin:10px 0"><div class="progress"><div class="bar" id="ubar">0%</div></div></div>
  </div>

  <div id="p1" style="display:none">
    <p style="font-size:.9rem;color:#6c757d;margin-bottom:10px">支持 WAV / MP3 格式</p>
    <input type="file" id="mfi" accept=".wav,.mp3,.WAV,.MP3" multiple>
    <div style="margin-top:10px"><button class="btn" id="mub" disabled>⬆️ 上传音乐</button></div>
    <div id="mupb" style="display:none;margin:10px 0"><div class="progress"><div class="bar" id="mbar">0%</div></div></div>
  </div>

  <div id="p2" style="display:none">
    <input type="file" id="ifi" accept="image/*">
    <div class="preview" id="pv"><canvas id="cv" width="200" height="200"></canvas></div>
    <div style="margin-top:10px"><button class="btn" id="iub" disabled>⬆️ 上传为屏保</button></div>
    <div id="iupb" style="display:none;margin:10px 0"><div class="progress"><div class="bar" id="ibar">0%</div></div></div>
  </div>

  <div id="p3" style="display:none">
    <div class="file-list" id="fl"></div>
    <div style="margin-top:10px"><button class="btn" id="rf">🔄 刷新</button></div>
  </div>

  <div id="p4" style="display:none">
    <p style="font-size:.9rem;color:#6c757d;margin-bottom:10px">上传闹钟音频（MP3 格式）<br>文件名固定保存为 alarm.mp3，覆盖旧文件</p>
    <input type="file" id="afi" accept=".mp3,.MP3">
    <div style="margin-top:10px"><button class="btn" id="aub" disabled>⬆️ 上传闹钟音频</button></div>
    <div id="aupb" style="display:none;margin:10px 0"><div class="progress"><div class="bar" id="abar">0%</div></div></div>
  </div>

  <div id="p5" style="display:none">
    <p style="font-size:.9rem;color:#6c757d;margin-bottom:14px">重置后设备将清除保存的 WiFi 信息，下次启动需重新配网</p>
    <button class="btn" id="rstBtn" style="background:#e74c3c" onclick="doReset()">重置配网信息</button>
    <div id="rstSt" class="status" style="margin-top:10px"></div>
  </div>

  <div class="log" id="lg"><div>🟢 就绪</div></div>
</div>
<div class="modal-overlay" id="delModal"><div class="modal-box"><div class="spinner"></div><p>正在删除中...</p></div></div>

<script>
// ========================================================================
// 企业级文本编码自动检测（基于 Mozilla chardet 思想 + 统计模型）
// 目标：99% 准确度（GBK/Big5/GB18030/UTF-8 主流编码）
// ========================================================================
const EncodingDetector = (function(){

  // GBK 第一字节范围：0x81-0xFE
  // GBK 第二字节范围：0x40-0x7E, 0x80-0xFE
  // Big5 第一字节范围：0x81-0xFE
  // Big5 第二字节范围：0x40-0x7E, 0xA1-0xFE
  // GB18030 第一字节范围：0x81-0xFE
  // GB18030 第二字节范围：0x40-0x7E, 0x80-0xFE
  // GB18030 四字节序列：1st 0x81-0xFE, 2nd 0x30-0x39, 3rd 0x81-0xFE, 4th 0x30-0x39

  /**
   * 入口：返回 { enc, confidence, name, details }
   * enc: 标准化编码名（用于 TextDecoder）
   * confidence: 0~1
   * name: 中文显示名
   */
  function detect(buf){
    if(!buf || buf.byteLength === 0){
      return { enc:'utf-8', confidence:1, name:'UTF-8 (空文件)', details:'empty' };
    }
    const v = new Uint8Array(buf);
    const len = v.length;

    // ----- Pass 1: BOM 检测（100% 准确） -----
    if(len >= 3 && v[0] === 0xEF && v[1] === 0xBB && v[2] === 0xBF){
      return { enc:'utf-8', confidence:1, name:'UTF-8 (BOM)', details:'bom-utf8' };
    }
    if(len >= 4 && v[0] === 0xFF && v[1] === 0xFE && v[2] === 0x00 && v[3] === 0x00){
      return { enc:'utf-32le', confidence:1, name:'UTF-32 LE (BOM)', details:'bom-utf32le' };
    }
    if(len >= 4 && v[0] === 0x00 && v[1] === 0x00 && v[2] === 0xFE && v[3] === 0xFF){
      return { enc:'utf-32be', confidence:1, name:'UTF-32 BE (BOM)', details:'bom-utf32be' };
    }
    if(len >= 2 && v[0] === 0xFF && v[1] === 0xFE){
      return { enc:'utf-16le', confidence:1, name:'UTF-16 LE (BOM)', details:'bom-utf16le' };
    }
    if(len >= 2 && v[0] === 0xFE && v[1] === 0xFF){
      return { enc:'utf-16be', confidence:1, name:'UTF-16 BE (BOM)', details:'bom-utf16be' };
    }

    // ----- Pass 2: UTF-8 统计验证 -----
    const utf8Stats = analyzeUTF8(v, len);

    // 纯 ASCII（无任何多字节序列）：直接判 UTF-8
    if(utf8Stats.totalNonASCII === 0){
      return { enc:'utf-8', confidence:1, name:'UTF-8 (纯 ASCII)', details:'ascii-only' };
    }

    // UTF-8 错误率 0 且非 ASCII 字节 > 0：100% UTF-8
    if(utf8Stats.invalidSeqs === 0 && utf8Stats.validMultiSeqs > 0){
      return { enc:'utf-8', confidence:1, name:'UTF-8', details:'utf8-strict' };
    }

    // UTF-8 错误率 < 0.5%：仍为 UTF-8（容错：极少数坏字节可能来自复制粘贴/转换残留）
    if(utf8Stats.validMultiSeqs > 0){
      const errRate = utf8Stats.invalidSeqs / (utf8Stats.validMultiSeqs + utf8Stats.invalidSeqs);
      if(errRate < 0.005){
        return { enc:'utf-8', confidence:0.99, name:'UTF-8 (容错)', details:'utf8-tolerated' };
      }
      // 错误率 < 2% 且多字节序列占主导
      if(errRate < 0.02 && utf8Stats.validMultiSeqs > utf8Stats.invalidSeqs * 20){
        return { enc:'utf-8', confidence:0.95, name:'UTF-8 (容错)', details:'utf8-mostly' };
      }
    }

    // ----- Pass 3: CJK 编码评分 -----
    // 统计高频字节（0x81-0xFE）出现次数，判断是否为 CJK 编码家族
    let cjkLeadCount = 0;
    let highByteCount = 0;
    for(let k = 0; k < len; k++){
      const b = v[k];
      if(b >= 0x80){
        highByteCount++;
        if(b >= 0x81 && b <= 0xFE) cjkLeadCount++;
      }
    }

    // 如果没有任何 CJK lead 字节（0x81-0xFE），说明是西欧/英文文件
    // （UTF-8 已在前序 Pass 排除，意味着是 Windows-1252 / Latin-1 / ISO-8859-1 等）
    // 此时无法自动转换为正确的中文编码，降级为 UTF-8 容错（替换字符可能在
    // 显示时被替代为 □，但至少不会让整个文件崩溃）
    if(cjkLeadCount === 0 && highByteCount > 0){
      return {
        enc: 'utf-8',
        confidence: 0.5,
        name: 'UTF-8 (西欧/拉丁 字符可能显示为替换字符)',
        details: 'non-cjk-latin'
      };
    }

    const candidates = ['gb18030', 'gbk', 'big5'];
    const scores = candidates.map(name => {
      const s = analyzeCJK(v, len, name);
      return { enc: name, ...s };
    });

    // 排序：score 高的优先
    scores.sort((a, b) => b.score - a.score);

    // 中文区应用场景：Big5 和 GBK/GB18030 经常无法区分（语法太接近），
    // 但 GBK 2nd byte 范围 0x80-0xA0 在 Big5 中无效——这是关键区分信号：
    //  - 如果文件是 GBK，应该大量出现 0x80-0xA0 作为 2nd byte
    //  - 如果文件是 Big5，这种位置应该是 1st byte 或单字节 Latin
    // 当 Big5 和 GBK/GB18030 接近平局时，统计 0x80-0xA0 作为 2nd byte 的比例
    //  - >5% 几乎确定是 GBK
    //  - <1% 几乎确定是 Big5
    {
      let big5Prefix = 0;  // 0xA1-0xFE 后接 0x80-0xA0 的次数
      let big5Prefix2nd = 0;  // 总的 0xA1-0xFE 后续字节位置数
      for(let k = 0; k < len - 1; k++){
        const b1 = v[k];
        if(b1 >= 0xA1 && b1 <= 0xFE){
          big5Prefix2nd++;
          const b2 = v[k+1];
          if(b2 >= 0x80 && b2 <= 0xA0){
            big5Prefix++;
          }
        }
      }
      // 此位置模式的频率：GBK 常见（约 8%），Big5 应该 0%
      const ratio = big5Prefix2nd > 0 ? big5Prefix / big5Prefix2nd : 0;

      const bestEnc = scores[0].enc;
      const bestScore = scores[0].score;
      const big5Score = scores.find(s => s.enc === 'big5');
      const gbkScore = scores.find(s => s.enc === 'gbk');
      const gb18030Score = scores.find(s => s.enc === 'gb18030');

      if(big5Score && (gbkScore || gb18030Score)){
        const chineseFamily = Math.max(gbkScore ? gbkScore.score : 0, gb18030Score ? gb18030Score.score : 0);
        // 如果 0x80-0xA0 后续比例 > 5%，强烈倾向 GBK/GB18030
        if(ratio > 0.05 && bestEnc === 'big5' && chineseFamily >= bestScore - 30){
          const familyEnc = gb18030Score && gb18030Score.score >= (gbkScore ? gbkScore.score : 0) ? 'gb18030' : 'gbk';
          const familyName = familyEnc === 'gb18030' ? 'GB18030' : 'GBK';
          return {
            enc: familyEnc,
            confidence: 0.9,
            name: familyName + ' (GBK 模式特征)',
            details: 'gbk-pattern-strong'
          };
        }
        // 如果 < 1%，强烈倾向 Big5
        if(ratio < 0.01 && bestEnc !== 'big5' && big5Score.score >= chineseFamily - 30){
          return {
            enc: 'big5',
            confidence: 0.9,
            name: 'Big5',
            details: 'big5-pattern-strong'
          };
        }
      }
    }

    const best = scores[0];
    const second = scores[1] || { score: 0 };

    // 最佳必须显著优于第二名（score 差 > 0.1）才有高置信度
    const margin = best.score - second.score;
    let confidence = 0.7 + Math.min(0.29, margin * 0.5);

    // 替换字符率太高 → 降低置信度
    if(best.replacementRate > 0.05) confidence = Math.min(confidence, 0.6);
    if(best.replacementRate > 0.15) confidence = Math.min(confidence, 0.4);

    // 有效序列率太低 → 置信度强制下限
    if(best.validRate < 0.5) confidence = Math.min(confidence, 0.55);

    // GB18030 是 GBK 的超集，score 相同时优先 GB18030
    if(best.enc === 'gbk' && scores.find(s => s.enc === 'gb18030')?.score === best.score){
      const gb18030 = scores.find(s => s.enc === 'gb18030');
      return {
        enc: 'gb18030',
        confidence: Math.min(confidence, 0.85),
        name: 'GB18030',
        details: 'gbk-gb18030-tie'
      };
    }

    const nameMap = {
      'gb18030': 'GB18030',
      'gbk': 'GBK',
      'big5': 'Big5'
    };
    return {
      enc: best.enc,
      confidence: confidence,
      name: nameMap[best.enc] || best.enc,
      details: 'cjk-scored'
    };
  }

  /**
   * UTF-8 统计：扫描所有字节，记录
   *  - totalNonASCII: 非 ASCII 字节数
   *  - validMultiSeqs: 有效多字节序列数
   *  - invalidSeqs: 无效多字节序列数
   */
  function analyzeUTF8(v, len){
    const stats = { totalNonASCII: 0, validMultiSeqs: 0, invalidSeqs: 0, asciiCount: 0 };
    let i = 0;
    while(i < len){
      const b = v[i];
      if(b < 0x80){
        stats.asciiCount++;
        i++;
        continue;
      }
      stats.totalNonASCII++;
      let seq = 0;
      if((b & 0xE0) === 0xC0) seq = 2;
      else if((b & 0xF0) === 0xE0) seq = 3;
      else if((b & 0xF8) === 0xF0) seq = 4;
      else{
        // 无效 lead 字节（0x80-0xBF 续字节、0xF8+ 保留前缀等）
        stats.invalidSeqs++;
        i++;
        continue;
      }
      // 边界检查
      if(i + seq > len){
        stats.invalidSeqs++;
        break;
      }
      // 续字节验证
      let valid = true;
      for(let j = 1; j < seq; j++){
        if((v[i + j] & 0xC0) !== 0x80){ valid = false; break; }
      }
      if(!valid){
        stats.invalidSeqs++;
        i++;
        continue;
      }
      // 过短编码检查
      if(seq === 2 && b < 0xC2){ stats.invalidSeqs++; i++; continue; }
      if(seq === 4){
        const cp = ((v[i] & 0x07) << 18) | ((v[i+1] & 0x3F) << 12) | ((v[i+2] & 0x3F) << 6) | (v[i+3] & 0x3F);
        if(cp > 0x10FFFF){ stats.invalidSeqs++; i++; continue; }
      }
      stats.validMultiSeqs++;
      i += seq;
    }
    return stats;
  }

  /**
   * CJK 编码评分：对每种编码，统计：
   *  - totalCandidates: 候选多字节序列总数
   *  - validCount: 符合该编码规则的有效序列数
   *  - invalidCount: 不符合的序列数
   *  - replacementCount: 用 TextDecoder 解码后 U+FFFD 替换字符数
   */
  function analyzeCJK(v, len, encName){
    const stats = { totalCandidates: 0, validCount: 0, invalidCount: 0, replacementCount: 0 };

    // 用 TextDecoder 实际解码，统计替换字符
    let decoded = '';
    try{
      const dec = new TextDecoder(encName, { fatal:false, ignoreBOM:false });
      decoded = dec.decode(v);
    }catch(e){
      // 不支持的编码
      return { ...stats, validRate: 0, replacementRate: 1, score: 0 };
    }
    for(let k = 0; k < decoded.length; k++){
      if(decoded.charCodeAt(k) === 0xFFFD) stats.replacementCount++;
    }

    // 字节级规则验证
    let i = 0;
    while(i < len){
      const b = v[i];
      if(b < 0x80){ i++; continue; }  // ASCII 跳过

      let seqLen = 0;
      let valid = false;

      if(encName === 'gb18030'){
        // GB18030 支持 2 字节和 4 字节
        if(b >= 0x81 && b <= 0xFE && i + 1 < len){
          const b2 = v[i+1];
          if((b2 >= 0x40 && b2 <= 0x7E) || (b2 >= 0x80 && b2 <= 0xFE)){
            // 2 字节 GB18030/GBK
            valid = true; seqLen = 2;
          } else if(b2 >= 0x30 && b2 <= 0x39 && i + 3 < len){
            // 4 字节 GB18030
            const b3 = v[i+2], b4 = v[i+3];
            if(b3 >= 0x81 && b3 <= 0xFE && b4 >= 0x30 && b4 <= 0x39){
              valid = true; seqLen = 4;
            }
          }
        }
      } else if(encName === 'gbk'){
        // GBK: 双字节
        if(b >= 0x81 && b <= 0xFE && i + 1 < len){
          const b2 = v[i+1];
          if((b2 >= 0x40 && b2 <= 0x7E) || (b2 >= 0x80 && b2 <= 0xFE)){
            valid = true; seqLen = 2;
          }
        }
      } else if(encName === 'big5'){
        // Big5: 双字节
        if(b >= 0x81 && b <= 0xFE && i + 1 < len){
          const b2 = v[i+1];
          if((b2 >= 0x40 && b2 <= 0x7E) || (b2 >= 0xA1 && b2 <= 0xFE)){
            valid = true; seqLen = 2;
          }
        }
      }

      if(valid){
        stats.validCount++;
        stats.totalCandidates++;
        i += seqLen;
      } else {
        stats.invalidCount++;
        stats.totalCandidates++;
        i++;  // 跳过这个 lead 字节
      }
    }

    const validRate = stats.totalCandidates > 0 ? stats.validCount / stats.totalCandidates : 0;
    const replacementRate = decoded.length > 0 ? stats.replacementCount / decoded.length : 0;

    // 评分公式：
    //   基础分 = 有效序列率 * 100
    //   扣分  = 替换字符率 * 200（替换字符影响更大）
    //   Big5 高字节奖励（避免与 GBK 完全平局时偏向 CJK 主流）
    //   GB18030 因涵盖 GBK，相同有效率时加 5 分
    let score = validRate * 100 - replacementRate * 200;
    if(encName === 'gb18030') score += 5;
    // 替换字符率超过 50% 时，直接判定为不适合
    if(replacementRate > 0.5) score = -1000;

    return {
      ...stats,
      validRate: validRate,
      replacementRate: replacementRate,
      score: score
    };
  }

  return { detect };
})();

function sw(i){['p0','p1','p2','p3','p4','p5'].forEach((p,j)=>{document.getElementById(p).style.display=j==i?'block':'none';document.getElementById('t'+j).className='tab'+(j==i?' active':'')})}
async function doReset(){
  if(!confirm('确定重置配网信息？\n下次启动设备将进入配网模式'))return;
  var b=document.getElementById('rstBtn'),s=document.getElementById('rstSt');
  b.disabled=true;b.textContent='重置中...';
  try{
    var r=await fetch('/reset-wifi',{method:'POST'});
    var d=await r.json();
    if(d.ok){s.innerHTML='✅ 已重置，设备将断开连接并进入配网模式';s.className='status show success';b.textContent='已重置'}
    else{throw new Error(d.error||'操作失败')}
  }catch(e){s.textContent='❌ '+e.message;s.className='status show error';b.disabled=false;b.textContent='重置配网信息'}
}

function updateSDStatus(mounted){
  const warn=document.getElementById('sdWarn');
  const fi=document.getElementById('fi'),ifi=document.getElementById('ifi'),mfi=document.getElementById('mfi');
  const afi2=document.getElementById('afi');
  const ub=document.getElementById('ub'),iub=document.getElementById('iub'),mub=document.getElementById('mub');
  const aub2=document.getElementById('aub');
  if(mounted){
    warn.classList.remove('show');
    fi.disabled=false;ifi.disabled=false;mfi.disabled=false;
    if(afi2)afi2.disabled=false;
  }else{
    warn.classList.add('show');
    fi.disabled=true;ifi.disabled=true;mfi.disabled=true;
    if(afi2)afi2.disabled=true;
    ub.disabled=true;iub.disabled=true;mub.disabled=true;
    if(aub2)aub2.disabled=true;
  }
}

const fi=document.getElementById('fi'),ub=document.getElementById('ub');
const smartChk=document.getElementById('smartFmt');
const encBadge=document.getElementById('encBadge');

// 缓存当前文件的检测结果，避免上传时重复计算
let lastDetectResult = null;
let lastDetectFile = null;

fi.onchange=async()=>{
  ub.disabled=!fi.files[0]||!fi.files[0].name.toLowerCase().endsWith('.txt');
  if(!fi.files[0]){resetEncBadge();return}
  // 立即检测编码（在用户点击上传前），让用户看到识别结果
  const file=fi.files[0];
  if(file===lastDetectFile) return;
  lastDetectFile=file;
  try{
    const buf=await file.arrayBuffer();
    const res=EncodingDetector.detect(buf);
    lastDetectResult=res;
    showEncBadge(res);
  }catch(e){
    encBadge.textContent='检测失败';
    encBadge.className='enc-badge conf-low';
    lastDetectResult=null;
  }
}

function showEncBadge(res){
  encBadge.textContent = `${res.name} · ${Math.round(res.confidence*100)}%`;
  encBadge.className = 'enc-badge ' + (
    res.confidence >= 0.95 ? 'conf-high' :
    res.confidence >= 0.7 ? 'conf-mid' : 'conf-low'
  );
}
function resetEncBadge(){
  encBadge.textContent='未选择文件';
  encBadge.className='enc-badge';
  lastDetectResult=null;
  lastDetectFile=null;
}

function smartFormat(text){
  // 段首缩进 + 合并连续空行为一个空行（保留原文段落结构）
  var lines=text.split(/\r?\n/),result='',prevBlank=false;
  for(var i=0;i<lines.length;i++){
    var t=lines[i].trim();
    if(t===''){if(!prevBlank){result+='\n'}prevBlank=true;continue}
    prevBlank=false;
    if(t[0]==='\u3000'||t[0]===' '){result+=t+'\n'}
    else{result+='\u3000\u3000'+t+'\n'}
  }
  return result.trimEnd();
}

ub.onclick=async()=>{
  if(!fi.files[0])return;ub.disabled=true;
  const pb=document.getElementById('upb');pb.style.display='block';const bar=document.getElementById('ubar');
  const file=fi.files[0];
  try{
    const buf=await file.arrayBuffer();
    // 强制使用企业级自动检测（不提供手动选择）
    const detect=lastDetectResult && lastDetectFile===file
      ? lastDetectResult
      : EncodingDetector.detect(buf);
    let enc = detect.enc;
    let decBuf = buf;
    // 跳过 BOM
    const v=new Uint8Array(buf);
    if(v.length>=3 && v[0]===0xEF && v[1]===0xBB && v[2]===0xBF){
      decBuf=buf.slice(3);
    } else if(v.length>=2 && ((v[0]===0xFF && v[1]===0xFE) || (v[0]===0xFE && v[1]===0xFF))){
      decBuf=buf.slice(2);
    }
    const decoder=new TextDecoder(enc,{fatal:false});
    let text=decoder.decode(new Uint8Array(decBuf));
    lg('✅ 自动检测编码：'+detect.name+' ('+Math.round(detect.confidence*100)+'%)');
    if(smartChk.checked){text=smartFormat(text);lg('✅ 已应用智能排版')}
    // 统一转换为 UTF-8 后传输
    const utf8Bytes=new TextEncoder().encode(text);
    const blobToUpload=new Blob([utf8Bytes],{type:'text/plain;charset=utf-8'});
    const fd=new FormData();fd.append('file',blobToUpload,file.name);
    lg('⬆️ '+file.name+' ('+utf8Bytes.length+' 字节 UTF-8)');
    const x=new XMLHttpRequest();x.open('POST','/upload');
    x.upload.onprogress=e=>{if(e.lengthComputable){const p=Math.round(e.loaded/e.total*100);bar.style.width=p+'%';bar.textContent=p+'%'}}
    await new Promise((rs,rj)=>{x.onload=()=>x.status===200?rs():rj('失败');x.onerror=()=>rj('网络');x.send(fd)})
    lg('✅ 上传完成');pb.style.display='none';ub.disabled=false
  }catch(e){lg('❌ '+(e&&e.message?e.message:e),true);ub.disabled=false}
}

const ifi=document.getElementById('ifi'),iub=document.getElementById('iub'),cv=document.getElementById('cv');
ifi.onchange=async()=>{
  if(!ifi.files[0]){iub.disabled=true;document.getElementById('pv').classList.remove('show');return}
  const file=ifi.files[0];
  const bmp=await createImageBitmap(file);
  const ctx=cv.getContext('2d');
  ctx.fillStyle='#fff';ctx.fillRect(0,0,200,200);
  const s=Math.min(200/bmp.width,200/bmp.height);
  const dx=(200-bmp.width*s)/2,dy=(200-bmp.height*s)/2;
  ctx.drawImage(bmp,dx,dy,bmp.width*s,bmp.height*s);
  const id=ctx.getImageData(0,0,200,200);
  // ===== 工业级墨水屏图像处理流水线 =====
  // 参考 Kindle/BOOX/文石等厂商方案，核心思路：
  //   1. 对比度拉伸 — 直方图均衡化，拉开亮暗部细节
  //   2. Unsharp Mask — 边缘锐化，增强文字/线条清晰度
  //   3. Otsu 全局阈值 — 自动计算最佳二值化分界点（不硬编码 128/160）
  //   4. Bradley-Rod 局部自适应阈值 — 用积分图计算局部均值，阈值 = 区域均值 × 灵敏度
  //      解决彩色区域被误判为空白的根本问题（黄色区域亮度 229 但周围也是亮色，
  //      局部均值 220 → 阈值 198 → 229>198 → 正确保留为白色）
  //   5. Floyd-Steinberg 仅在渐变区少量补充 — 绝大部分区域由自适应阈值直判

  const W=200,H=200;
  const N=W*H;
  const g=new Float32Array(N);
  const srcG=new Float32Array(N);
  for(let y=0;y<H;y++)for(let x=0;x<W;x++){const i=(y*W+x)*4;const v=id.data[i]*0.299+id.data[i+1]*0.587+id.data[i+2]*0.114;g[y*W+x]=v;srcG[y*W+x]=v}

  // ===== Stage 1: 对比度拉伸（线性映射 [lo,hi] → [0,255]） =====
  // 先采样直方图，找 1%/99% 分位点（去除极端 outlier）
  {
    const hist=new Uint32Array(256);
    for(let i=0;i<N;i++)hist[Math.round(g[i])]++;
    let cumLo=0,cumHi=N*0.01;
    let lo=0,hi=255;
    for(let k=0;k<256;k++){cumLo+=hist[k];if(cumLo>=cumHi){lo=k;break}}
    cumLo=0;cumHi=N*0.99;
    for(let k=0;k<256;k++){cumLo+=hist[k];if(cumLo>=cumHi){hi=k;break}}
    if(hi-lo<20)hi=lo+20;
    const scale=255/(hi-lo);
    for(let i=0;i<N;i++){let v=(g[i]-lo)*scale;if(v<0)v=0;if(v>255)v=255;g[i]=v}
  }

  // ===== Stage 2: Unsharp Mask 边缘锐化 =====
  // 3×3 高斯模糊 → 锐化 = 原图 + strength×(原图 - 模糊图)
  // 使用可分离的行/列两遍卷积减少计算量
  {
    const blur=new Float32Array(N);
    const k0=0.25,k1=0.5,k2=0.25;
    // 行方向模糊
    const tmp=new Float32Array(N);
    for(let y=0;y<H;y++){
      for(let x=0;x<W;x++){
        const c=y*W+x;
        const l=x>0?c-1:c;
        const r=x<W-1?c+1:c;
        tmp[c]=k0*g[l]+k1*g[c]+k2*g[r];
      }
    }
    // 列方向模糊
    for(let x=0;x<W;x++){
      for(let y=0;y<H;y++){
        const c=y*W+x;
        const u=y>0?c-W:c;
        const d=y<H-1?c+W:c;
        blur[c]=k0*tmp[u]+k1*tmp[c]+k2*tmp[d];
      }
    }
    // 锐化
    const strength=0.6;
    for(let i=0;i<N;i++){let v=g[i]+strength*(g[i]-blur[i]);if(v<0)v=0;if(v>255)v=255;g[i]=v}
  }

  // ===== Stage 3: Otsu 全局阈值 =====
  // 自动找到使类间方差最大的阈值——这是工业界标准的自动二值化方法
  let otsuT=128;
  {
    const hist=new Uint32Array(256);
    for(let i=0;i<N;i++)hist[Math.round(g[i])]++;
    let sumAll=0;for(let k=0;k<256;k++)sumAll+=k*hist[k];
    let sumB=0,wB=0,maxVar=0;
    for(let t=0;t<256;t++){
      wB+=hist[t];if(wB===0)continue;
      const wF=N-wB;if(wF===0)break;
      sumB+=t*hist[t];
      const mB=sumB/wB,mF=(sumAll-sumB)/wF;
      const v=wB*wF*(mB-mF)*(mB-mF);
      if(v>maxVar){maxVar=v;otsuT=t}
    }
  }

  // ===== Stage 4: Bradley-Rod 局部自适应阈值 =====
  // 对每个像素，取其周围 s×s 区域的均值亮度 mean，
  // 如果 pixel < mean × (1 - sensitivity) 则为黑色，否则为白色。
  // 这是 Kindle/BOOX 处理纯色背景图片的关键——局部均值跟随区域亮度自动调整。
  {
    const s=Math.round(W/8);     // 区域半径（200/8=25 像素）
    const sens=0.15;             // 灵敏度（0.15 是工业默认值，0.1-0.2 之间效果最好）
    // 积分图：integ[y][x] = sum of g[0..y][0..x]
    const integ=new Float64Array((H+1)*(W+1));
    for(let y=0;y<H;y++){
      let rowSum=0;
      for(let x=0;x<W;x++){
        rowSum+=g[y*W+x];
        integ[(y+1)*(W+1)+(x+1)]=rowSum+integ[y*(W+1)+(x+1)];
      }
    }
    // 自适应阈值判定
    for(let y=0;y<H;y++){
      for(let x=0;x<W;x++){
        const x0=Math.max(0,x-s),y0=Math.max(0,y-s);
        const x1=Math.min(W-1,x+s),y1=Math.min(H-1,y+s);
        const cnt=(x1-x0+1)*(y1-y0+1);
        const sum=integ[(y1+1)*(W+1)+(x1+1)]-integ[y0*(W+1)+(x1+1)]
                 -integ[(y1+1)*(W+1)+x0]+integ[y0*(W+1)+x0];
        const mean=sum/cnt;
        const pixel=g[y*W+x];
        if(pixel<mean*(1-sens)){
          g[y*W+x]=0;
        }else{
          g[y*W+x]=255;
        }
      }
    }
  }

  // ===== Stage 5: Floyd-Steinberg 补充抖动（仅在 Otsu 阈值附近的渐变区） =====
  // Bradley 已完成绝大部分判定。这里只对 srcG 接近 Otsu 阈值（±30）的区域做
  // 轻微误差扩散，平滑灰度过渡带。
  {
    const diff=new Float32Array(N);
    for(let i=0;i<N;i++)diff[i]=srcG[i];
    const lo=otsuT-30,hi=otsuT+30;
    for(let y=0;y<H;y++){
      for(let x=0;x<W;x++){
        const idx=y*W+x;
        const sv=srcG[idx];
        // 只在渐变区做抖动，已由 Bradley 判定的区域跳过
        if(sv<=lo||sv>=hi)continue;
        const ov=diff[idx];const nv=ov>=otsuT?255:0;
        diff[idx]=nv;const err=ov-nv;
        if(x+1<W)diff[idx+1]+=err*7/16;
        if(y+1<H){
          if(x>0)diff[idx+W-1]+=err*3/16;
          diff[idx+W]+=err*5/16;
          if(x+1<W)diff[idx+W+1]+=err*1/16;
        }
        g[idx]=nv;
      }
    }
  }

  // ===== Stage 6: 去除孤立噪点 =====
  // Bradley 在极少数情况会在平滑区产生孤立黑点/白点，3×3 中值滤波消除
  {
    const out=new Float32Array(N);
    for(let y=0;y<H;y++){
      for(let x=0;x<W;x++){
        const idx=y*W+x;
        let blacks=0;
        for(let dy=-1;dy<=1;dy++){
          for(let dx=-1;dx<=1;dx++){
            const ny=y+dy,nx=x+dx;
            if(ny<0||ny>=H||nx<0||nx>=W)continue;
            if(g[ny*W+nx]<128)blacks++;
          }
        }
        // 如果周围 9 格中异色邻居 ≤ 1（仅自己），翻转
        const v=g[idx];
        if(v<128 && blacks<=1)out[idx]=255;
        else if(v>=128 && blacks>=8)out[idx]=0;
        else out[idx]=v;
      }
    }
    for(let i=0;i<N;i++)g[i]=out[i];
  }
  const raw=new Uint8Array(5000);
  for(let y=0;y<200;y++)for(let x=0;x<200;x++){
    const val=g[y*200+x],bi=y*25+Math.floor(x/8),bit=7-(x%8);
    if(val<=160)raw[bi]|= (1<<bit);
  }
  const oid=ctx.createImageData(200,200);
  for(let y=0;y<200;y++)for(let x=0;x<200;x++){
    const i=(y*200+x)*4,bi=y*25+Math.floor(x/8),bit=7-(x%8);
    const black=raw[bi]&(1<<bit);const val=black?0:255;
    oid.data[i]=val;oid.data[i+1]=val;oid.data[i+2]=val;oid.data[i+3]=255;
  }
  ctx.putImageData(oid,0,0);
  document.getElementById('pv').classList.add('show');
  window._1bitRaw=raw;
  window._1bitName=file.name.replace(/\.[^.]+$/,'')+'.raw';
  iub.disabled=false;
  lg('📸 已转换: '+file.name+' -> '+window._1bitName+' (5KB)')
}
const mfi=document.getElementById('mfi'),mub=document.getElementById('mub');
mfi.onchange=()=>{mub.disabled=!mfi.files[0]}
mub.onclick=async()=>{
  if(!mfi.files[0])return;mub.disabled=true;
  const pb=document.getElementById('mupb');pb.style.display='block';const bar=document.getElementById('mbar');
  const files=mfi.files;let ok=0,fail=0;
  for(let i=0;i<files.length;i++){
    const file=files[i];
    lg('⬆️ ('+(i+1)+'/'+files.length+') '+file.name);
    try{
      const fd=new FormData();fd.append('file',file);
      const x=new XMLHttpRequest();x.open('POST','/upload');
      x.upload.onprogress=e=>{if(e.lengthComputable){const p=Math.round(e.loaded/e.total*100);bar.style.width=p+'%';bar.textContent=p+'%'}}
      await new Promise((rs,rj)=>{x.onload=()=>x.status===200?rs():rj('失败');x.onerror=()=>rj('网络');x.send(fd)})
      ok++;lg('✅ '+file.name+' 完成');
    }catch(e){fail++;lg('❌ '+file.name+' '+e,true)}
  }
  pb.style.display='none';mub.disabled=false;
  lg('🎵 上传完成: 成功'+ok+', 失败'+fail);
}

iub.onclick=async()=>{
  if(!window._1bitRaw)return;iub.disabled=true;
  const pb=document.getElementById('iupb');pb.style.display='block';
  const bar=document.getElementById('ibar');
  const blob=new Blob([window._1bitRaw],{type:'application/octet-stream'});
  const fd=new FormData();fd.append('file',blob,'screensaver.raw');
  lg('⬆️ 上传屏保...');
  try{const x=new XMLHttpRequest();x.open('POST','/upload');
    x.upload.onprogress=e=>{if(e.lengthComputable){const p=Math.round(e.loaded/e.total*100);bar.style.width=p+'%';bar.textContent=p+'%'}}
    await new Promise((rs,rj)=>{x.onload=()=>x.status===200?rs():rj('失败');x.onerror=()=>rj('网络');x.send(fd)})
    lg('✅ 屏保上传完成');pb.style.display='none';iub.disabled=false
  }catch(e){lg('❌ '+e,true);iub.disabled=false}
}

// 闹钟音频上传（独立端点 /upload-alarm，固定保存为 /alarm.mp3）
const afi=document.getElementById('afi'),aub=document.getElementById('aub');
afi.onchange=()=>{aub.disabled=!afi.files[0]}
aub.onclick=async()=>{
  if(!afi.files[0])return;aub.disabled=true;
  const pb=document.getElementById('aupb');pb.style.display='block';
  const bar=document.getElementById('abar');
  const file=afi.files[0];
  lg('⏰ 上传闹钟音频: '+file.name);
  try{
    const fd=new FormData();fd.append('file',file);
    const x=new XMLHttpRequest();x.open('POST','/upload-alarm');
    x.upload.onprogress=e=>{if(e.lengthComputable){const p=Math.round(e.loaded/e.total*100);bar.style.width=p+'%';bar.textContent=p+'%'}}
    await new Promise((rs,rj)=>{x.onload=()=>x.status===200?rs():rj('失败');x.onerror=()=>rj('网络');x.send(fd)})
    lg('✅ 闹钟音频上传完成');pb.style.display='none';aub.disabled=false
  }catch(e){lg('❌ 闹钟音频上传: '+e,true);aub.disabled=false}
}

async function loadFiles(){
  try{
    const r=await fetch('/list-files');
    const data=await r.json();
    updateSDStatus(data.sdMounted);
    const el=document.getElementById('fl');el.innerHTML='';
    if(!data.sdMounted){el.innerHTML='<div style="color:#999;padding:10px">⚠️ SD 卡未挂载</div>';return}
    if(data.error){el.innerHTML='<div style="color:#999;padding:10px">'+data.error+'</div>';return}
    if(data.files.length===0){el.innerHTML='<div style="color:#999;padding:10px">📂 暂无文件</div>';return}
    const books=data.files.filter(f=>f.name.startsWith('/book/'));
    if(books.length){
      const h=document.createElement('div');h.style.cssText='font-weight:600;padding:6px 8px;background:#f0f2f5;border-radius:8px;margin:4px 0';h.textContent='📄 书籍 ('+books.length+')';
      el.appendChild(h);
      books.forEach(f=>{
        const d=document.createElement('div');d.className='file-item';
        const dispName=f.name.replace('/book/','');
        d.innerHTML='<span>'+dispName+' ('+(f.size/1024).toFixed(1)+'KB)</span><button class="btn-sm" onclick="del(\''+f.name+'\')">删除</button>';
        el.appendChild(d)
      })
    }
    const musics=data.files.filter(f=>f.name.startsWith('/music/'));
    if(musics.length){
      const h=document.createElement('div');h.style.cssText='font-weight:600;padding:6px 8px;background:#f0f2f5;border-radius:8px;margin:4px 0';h.textContent='🎵 音乐 ('+musics.length+')';
      el.appendChild(h);
      musics.forEach(f=>{
        const d=document.createElement('div');d.className='file-item';
        const dispName=f.name.replace('/music/','');
        const sizeMB=(f.size/1024/1024).toFixed(1);
        d.innerHTML='<span>'+dispName+' ('+sizeMB+'MB)</span><button class="btn-sm" onclick="del(\''+f.name+'\')">删除</button>';
        el.appendChild(d)
      })
    }
    const alarms=data.files.filter(f=>f.name==='/alarm.mp3');
    if(alarms.length){
      const h=document.createElement('div');h.style.cssText='font-weight:600;padding:6px 8px;background:#f0f2f5;border-radius:8px;margin:4px 0';h.textContent='⏰ 闹钟音频 ('+alarms.length+')';
      el.appendChild(h);
      alarms.forEach(f=>{
        const d=document.createElement('div');d.className='file-item';
        const sizeMB=(f.size/1024/1024).toFixed(1);
        d.innerHTML='<span>alarm.mp3 ('+sizeMB+'MB)</span><button class="btn-sm" onclick="del(\''+f.name+'\')">删除</button>';
        el.appendChild(d)
      })
    }
  }catch(e){lg('❌ 加载失败',true)}
}
async function del(path){
  let dispName;
  if(path.startsWith('/book/'))dispName=path.replace('/book/','');
  else if(path.startsWith('/music/'))dispName=path.replace('/music/','');
  else dispName=path;
  if(!confirm('删除 '+dispName+'?'))return;
  const name=dispName;
  lg('⏳ 正在删除: '+name+'...');
  document.getElementById('delModal').classList.add('show');
  try{
    const r=await fetch('/delete-file?path='+encodeURIComponent(path));
    const data=await r.json();
    document.getElementById('delModal').classList.remove('show');
    if(data.ok){lg('🗑️ 已删除: '+name);loadFiles()}
    else lg('❌ 删除失败: '+(data.error||'未知错误'),true)
  }catch(e){document.getElementById('delModal').classList.remove('show');lg('❌ 删除失败: 网络错误',true)}
}
document.getElementById('rf').onclick=loadFiles;
loadFiles();

function lg(m,e){const d=document.getElementById('lg');const l=document.createElement('div');l.textContent=(e?'❌ ':'• ')+m;l.style.color=e?'#c0392b':'#1e1e1e';d.appendChild(l);d.scrollTop=d.scrollHeight}
</script>
</body>
</html>
)rawliteral";

#endif
