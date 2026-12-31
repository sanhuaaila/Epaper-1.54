#include "TextImport.h"
#include "Reader.h"
#include "text_encoding_tables.h"
#include <atomic>
#include <cstring>
#include <esp_heap_caps.h>
#include <esp_task_wdt.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

// ============================================================================
// TextImport 实现：流式、有界缓冲、单一后台所有权、原子替换
// ============================================================================

#define IMPORT_DEBUG 0
#if IMPORT_DEBUG
  #define IMPLOG(fmt, ...) Serial.printf("[IMPORT] " fmt "\n", ##__VA_ARGS__)
#else
  #define IMPLOG(...)
#endif

namespace {

// 编译期内存能力决策：真机固定 PSRAM，失败即明确报错，不做运行时内部堆回退
#if BOARD_HAS_PSRAM
constexpr uint32_t BULK_BUF_CAPS = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
#else
constexpr uint32_t BULK_BUF_CAPS = MALLOC_CAP_8BIT;
#endif

constexpr size_t   SAMPLE_LIMIT = 64 * 1024;   // 编码采样上限（O(1)）
constexpr size_t   READ_CHUNK   = 8 * 1024;
constexpr size_t   WRITE_FLUSH  = 8 * 1024;

struct ImportState {
    std::atomic<bool> running{false};
    std::atomic<bool> cancel{false};
    std::atomic<bool> done{false};
    std::atomic<bool> converted{false};
    std::atomic<bool> failed{false};
    std::atomic<TextImport::Encoding> encoding{TextImport::Encoding::UTF8};
    std::atomic<uint32_t> processed{0};
    String path;
    TaskHandle_t handle = nullptr;
};
ImportState g_imp;

inline bool isValidUtf8(const uint8_t* p, size_t len, size_t& used) {
    uint8_t b0 = p[0];
    if (b0 < 0x80) { used = 1; return true; }
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        if (len < 2 || (p[1] & 0xC0) != 0x80) return false;
        used = 2; return true;
    }
    if (b0 >= 0xE0 && b0 <= 0xEF) {
        if (len < 3 || (p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80) return false;
        if (b0 == 0xE0 && p[1] < 0xA0) return false;              // overlong
        if (b0 == 0xED && p[1] >= 0xA0) return false;             // surrogate
        used = 3; return true;
    }
    if (b0 >= 0xF0 && b0 <= 0xF4) {
        if (len < 4 || (p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80 || (p[3] & 0xC0) != 0x80) return false;
        if (b0 == 0xF0 && p[1] < 0x90) return false;              // overlong
        if (b0 == 0xF4 && p[1] >= 0x90) return false;             // > U+10FFFF
        used = 4; return true;
    }
    return false;
}

uint32_t gbk4Lookup(uint32_t lin) {
    using TextEncodingTables::Range;
    const Range* r = TextEncodingTables::GB18030_4B;
    int n = TextEncodingTables::GB18030_4B_COUNT;
    int lo = 0, hi = n - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (lin < r[mid].start) hi = mid - 1;
        else if (lin >= r[mid].start + r[mid].len) lo = mid + 1;
        else return lin + r[mid].delta;
    }
    return 0xFFFD;
}

// 高频汉字（简繁合并）实测评分表：用候选编码真实解码采样字节并统计命中数
static const char* COMMON_HANZI_UTF8 =
    "的一是不了在人有我他这个们中来上大为和国地到以说时要就出会可也你对生能而子那得于着下自之年过发后作里用道行所然家种事成方多经么去法学如都同现当没动面起看定天分还进好小部其些主样理心她本前开但因只从想实日军者与意无力它长把机十民第公此已工使情明性知全三又关点正业外将两高间由问很最重并物手应战向头文体政美相见被利什二等"
    "這個們來國說時會對於著過發裡經麼學現當動還進樣開從實軍與長機點業將間問很並應戰頭體檢見被利點繁體測試內容包含標點你好嗎";
inline bool isCommonHanzi(uint32_t cp) {
    if (cp < 0x4E00 || cp > 0x9FFF) return false;
    const uint8_t* p = (const uint8_t*)COMMON_HANZI_UTF8;
    while (*p) {
        uint32_t u = 0;
        int step = 1;
        if ((*p & 0xF0) == 0xE0) { u = ((uint32_t)(p[0] & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F); step = 3; }
        else if ((*p & 0xE0) == 0xC0) { u = ((uint32_t)(p[0] & 0x1F) << 6) | (p[1] & 0x3F); step = 2; }
        else u = *p;
        if (u == cp) return true;
        p += step;
    }
    return false;
}

// 单任务后台转换：独立 File 句柄，分片让出 CPU 并喂狗，零 LVGL 调用
void importTask(void* arg) {
    // 只读引用：路径在任务启动前写入且运行期间不变，避免跨核 String 引用计数竞争
    const String& path = g_imp.path;
    TextImport::Encoding enc = g_imp.encoding.load();
    IMPLOG("start '%s' enc=%s", path.c_str(), TextImport::encodingName(enc));

    // UTF-8 无 BOM：原文件即标准文本，零改写、零拷贝
    if (enc == TextImport::Encoding::UTF8) {
        g_imp.processed.store(1);
        g_imp.done.store(true);
        g_imp.running.store(false);
        g_imp.handle = nullptr;
        IMPLOG("UTF-8 原文件无需转换");
        vTaskDelete(nullptr);
        return;
    }

    String tmpPath = path + ".conv";
    String bakPath = path + ".orig";
    SD_MMC.remove(tmpPath.c_str());
    SD_MMC.remove(bakPath.c_str());

    File in = SD_MMC.open(path.c_str(), FILE_READ);
    File out = SD_MMC.open(tmpPath.c_str(), FILE_WRITE);
    if (!in || !out) {
        Serial.printf("[IMPORT] FATAL: open failed in=%d out=%d path=%s\n",
                      (int)(bool)in, (int)(bool)out, path.c_str());
        if (in) in.close();
        if (out) out.close();
        SD_MMC.remove(tmpPath.c_str());
        g_imp.failed.store(true);
        g_imp.done.store(true);
        g_imp.running.store(false);
        g_imp.handle = nullptr;
        vTaskDelete(nullptr);
        return;
    }

    uint8_t* rbuf = (uint8_t*)heap_caps_malloc(READ_CHUNK + 8, BULK_BUF_CAPS);
    uint8_t* wbuf = (uint8_t*)heap_caps_malloc(WRITE_FLUSH + 16, BULK_BUF_CAPS);
    if (!rbuf || !wbuf) {
        Serial.printf("[IMPORT] FATAL: buffer alloc failed rbuf=%p wbuf=%p\n",
                      (void*)rbuf, (void*)wbuf);
        if (rbuf) heap_caps_free(rbuf);
        if (wbuf) heap_caps_free(wbuf);
        in.close(); out.close();
        SD_MMC.remove(tmpPath.c_str());
        g_imp.failed.store(true);
        g_imp.done.store(true);
        g_imp.running.store(false);
        g_imp.handle = nullptr;
        vTaskDelete(nullptr);
        return;
    }

    size_t wlen = 0;
    auto flushOut = [&]() -> bool {
        if (wlen == 0) return true;
        bool ok = (out.write(wbuf, wlen) == wlen);
        wlen = 0;
        return ok;
    };
    auto emitCp = [&](uint32_t cp) -> bool {
        if (wlen >= WRITE_FLUSH && !flushOut()) return false;
        wlen += TextImport::encodeUtf8(cp, wbuf + wlen);
        return true;
    };
    uint8_t carry[8];
    size_t carryLen = 0;       // 跨分片未消费字节数（rbuf[0..carryLen) 已预置）
    uint16_t utf16High = 0;
    uint8_t gbk4[4];
    uint32_t gbk4Pos = 0;
    uint32_t total = 0;
    bool bomSkipped = false;
    bool aborted = false;
    bool writeFailed = false;

    while (!g_imp.cancel.load()) {
        size_t got = in.read(rbuf + carryLen, READ_CHUNK);
        size_t len = got + carryLen;
        bool eof = (got == 0);
        if (len == 0) break;
        total += (uint32_t)got;
        g_imp.processed.store(total);

        size_t i = 0;
        size_t nextCarry = 0;  // 本片结束后需带入下一片的字节数；每片重新计算，绝不残留

        while (i < len) {
            // UTF-16 代理对跨分片状态
            if (enc == TextImport::Encoding::UTF16LE || enc == TextImport::Encoding::UTF16BE) {
                if (len - i < 2) {
                    if (eof) { aborted = !emitCp(0xFFFD); i = len; }
                    break;
                }
                uint16_t u = (enc == TextImport::Encoding::UTF16LE)
                    ? (uint16_t)(rbuf[i] | (rbuf[i+1] << 8))
                    : (uint16_t)((rbuf[i] << 8) | rbuf[i+1]);
                i += 2;
                uint32_t cp = u;
                if (u >= 0xD800 && u <= 0xDBFF) { utf16High = u; continue; }
                if (u >= 0xDC00 && u <= 0xDFFF) {
                    if (utf16High) cp = 0x10000 + ((uint32_t)(utf16High - 0xD800) << 10) + (u - 0xDC00);
                    else cp = 0xFFFD;
                }
                utf16High = 0;
                if (!bomSkipped && cp == 0xFEFF) { bomSkipped = true; continue; }
                bomSkipped = true;
                if (!emitCp(cp)) { aborted = true; break; }
                continue;
            }

            // GB18030 四字节序列跨分片状态
            if (gbk4Pos > 0) {
                while (gbk4Pos < 4 && i < len) gbk4[gbk4Pos++] = rbuf[i++];
                if (gbk4Pos < 4) {
                    if (eof) { aborted = !emitCp(0xFFFD); gbk4Pos = 0; }
                    break;
                }
                uint32_t lin = (((uint32_t)(gbk4[0] - 0x81) * 10 + (gbk4[1] - 0x30)) * 126 +
                                (gbk4[2] - 0x81)) * 10 + (gbk4[3] - 0x30);
                if (!emitCp(gbk4Lookup(lin))) { aborted = true; break; }
                gbk4Pos = 0;
                continue;
            }

            // GB18030 四字节：第二字节 0x30..0x39，跨分片时暂存首字节
            if (enc == TextImport::Encoding::GBK && (rbuf[i] >= 0x81 && rbuf[i] <= 0xFE) &&
                i + 1 < len && rbuf[i + 1] >= 0x30 && rbuf[i + 1] <= 0x39) {
                if (len - i < 4) {
                    gbk4[0] = rbuf[i]; gbk4Pos = 1;
                    i++;
                    continue;
                }
                uint32_t lin = (((uint32_t)(rbuf[i] - 0x81) * 10 + (rbuf[i+1] - 0x30)) * 126 +
                                (rbuf[i+2] - 0x81)) * 10 + (rbuf[i+3] - 0x30);
                if (!emitCp(gbk4Lookup(lin))) { aborted = true; break; }
                i += 4;
                continue;
            }

            // 双字节编码在分片末尾只剩首字节：留待下一片配对；EOF 则输出替换字符
            if ((enc == TextImport::Encoding::GBK || enc == TextImport::Encoding::BIG5) &&
                len - i == 1 && rbuf[i] >= 0x81 && rbuf[i] <= 0xFE) {
                if (eof) { aborted = !emitCp(0xFFFD); i++; }
                break;
            }
            size_t used = 0;
            uint32_t cp = TextImport::decodeCodepoint(rbuf + i, len - i, used, enc);
            if (used == 0) {   // 尾部 UTF-8 序列不完整
                if (eof) { aborted = !emitCp(0xFFFD); i = len; }
                break;
            }
            if (!bomSkipped && enc == TextImport::Encoding::UTF8_BOM && cp == 0xFEFF) {
                bomSkipped = true;
                i += used;
                continue;
            }
            bomSkipped = true;
            if (!emitCp(cp)) { aborted = true; break; }
            i += used;
        }

        // 统一计算下一片 carry：消费完毕则为 0，避免旧 carry 在 EOF 后无限循环
        if (!aborted && i < len) {
            nextCarry = len - i;
            if (nextCarry <= sizeof(carry)) memcpy(carry, rbuf + i, nextCarry);
            else { aborted = true; nextCarry = 0; }
        }
        carryLen = nextCarry;
        memcpy(rbuf, carry, carryLen);

        if (aborted || eof) break;
        esp_task_wdt_reset();
        vTaskDelay(pdMS_TO_TICKS(8));
    }

    // EOF 时仍处于跨分片中间态的序列（GB18030 四字节 / UTF-16 未配对高代理）
    if (!aborted && !g_imp.cancel.load() && (gbk4Pos > 0 || utf16High != 0)) {
        aborted = !emitCp(0xFFFD);
    }
    if (!aborted && !g_imp.cancel.load() && !flushOut()) writeFailed = true;
    out.close();
    in.close();
    heap_caps_free(rbuf);
    heap_caps_free(wbuf);

    if (aborted || writeFailed || g_imp.cancel.load()) {
        SD_MMC.remove(tmpPath.c_str());
        if (writeFailed) {
            Serial.printf("[IMPORT] FATAL: SD write failed, original kept: %s\n", path.c_str());
            g_imp.failed.store(true);
        } else {
            IMPLOG("aborted/cancelled, 保留原文件");
        }
    } else {
        // 原子替换：备份原文件 → 新文件就位 → 删除备份；失败时回滚
        bool ok = SD_MMC.rename(path.c_str(), bakPath.c_str());
        if (ok) {
            ok = SD_MMC.rename(tmpPath.c_str(), path.c_str());
            if (!ok) SD_MMC.rename(bakPath.c_str(), path.c_str());
        }
        if (ok) {
            SD_MMC.remove(bakPath.c_str());
            Reader::removeCacheByBookPath(path);
            g_imp.converted.store(true);
            IMPLOG("转换完成: %lu 字节 -> UTF-8, 已原子替换", (unsigned long)total);
        } else {
            SD_MMC.remove(tmpPath.c_str());
            Serial.printf("[IMPORT] FATAL: atomic replace failed, original kept: %s\n", path.c_str());
            g_imp.failed.store(true);
        }
    }

    g_imp.done.store(true);
    g_imp.running.store(false);
    g_imp.handle = nullptr;
    vTaskDelete(nullptr);
}

} // namespace

TextImport::Encoding TextImport::detect(const String& path) {
    File f = SD_MMC.open(path.c_str(), FILE_READ);
    if (!f) return Encoding::UNKNOWN;
    // 采样缓冲 64KB 固定从 PSRAM 分配，失败即报 UNKNOWN，绝不猜测编码
    struct SampleBuffer {
        uint8_t* data = nullptr;
        SampleBuffer() { data = (uint8_t*)heap_caps_malloc(SAMPLE_LIMIT, BULK_BUF_CAPS); }
        ~SampleBuffer() { if (data) heap_caps_free(data); }
    } sb;
    if (!sb.data) {
        Serial.printf("[IMPORT] FATAL: cannot allocate 64KB sample buffer, detect aborted\n");
        return Encoding::UNKNOWN;
    }
    uint8_t* buf = sb.data;
    size_t n = f.read(buf, SAMPLE_LIMIT);
    f.close();
    if (n == 0) {
        Serial.printf("[IMPORT] FATAL: sample read failed: %s\n", path.c_str());
        return Encoding::UNKNOWN;
    }

    // Pass 1: BOM（100% 确定）
    if (n >= 3 && buf[0] == 0xEF && buf[1] == 0xBB && buf[2] == 0xBF) return Encoding::UTF8_BOM;
    if (n >= 2 && buf[0] == 0xFF && buf[1] == 0xFE) return Encoding::UTF16LE;
    if (n >= 2 && buf[0] == 0xFE && buf[1] == 0xFF) return Encoding::UTF16BE;
    // Pass 2: UTF-16 无 BOM（NUL 字节奇偶分布，绝对计数对小文件同样有效）
    if (n >= 4) {
        size_t nulEven = 0, nulOdd = 0;
        for (size_t i = 0; i + 1 < n; i += 2) {
            if (buf[i] == 0) nulEven++;
            if (buf[i + 1] == 0) nulOdd++;
        }
        // ASCII 码点在高字节：低字节在前(偶位 NUL) = LE；高字节在前(奇位 NUL) = BE
        if (nulEven >= 4 && nulOdd == 0) return Encoding::UTF16BE;
        if (nulOdd >= 4 && nulEven == 0) return Encoding::UTF16LE;
    }

    // Pass 3: 严格 UTF-8 逐字符验证；仅采样末尾合法的 UTF-8 不完整前缀允许忽略
    {
        size_t i = 0, lastComplete = 0;
        bool valid = true;
        while (i < n) {
            size_t used = 0;
            if (!isValidUtf8(buf + i, n - i, used)) {
                uint8_t b0 = buf[i];
                size_t need = (b0 >= 0xF0 && b0 <= 0xF4) ? 4 :
                              (b0 >= 0xE0 && b0 <= 0xEF) ? 3 :
                              (b0 >= 0xC2 && b0 <= 0xDF) ? 2 : 0;
                bool partial = (need > 0 && n - i < need);
                if (partial) {
                    for (size_t k = 1; k < n - i; k++) {
                        if ((buf[i + k] & 0xC0) != 0x80) { partial = false; break; }
                    }
                }
                if (!partial) valid = false;
                break;
            }
            i += used;
            lastComplete = i;
        }
        if (valid && lastComplete >= 4) return Encoding::UTF8;
    }

    // Pass 4: 用 GBK / Big5 各自真实解码采样字节，比较高频字命中数
    size_t gbkHits = 0, big5Hits = 0, gbkOnlyTrail = 0;
    for (size_t i = 0; i + 1 < n; ) {
        uint8_t b0 = buf[i];
        if (b0 < 0x81 || b0 > 0xFE) { i++; continue; }
        uint8_t b1 = buf[i + 1];
        if (b1 >= 0x80 && b1 <= 0xA0) gbkOnlyTrail++;   // Big5 第二字节绝不包含此区间
        size_t gi = (size_t)(b0 - 0x81) * 190 + (size_t)(b1 - 0x40 - (b1 > 0x7F ? 1 : 0));
        if (b1 >= 0x40 && b1 <= 0xFE && b1 != 0x7F &&
            gi < sizeof(TextEncodingTables::GBK) / sizeof(TextEncodingTables::GBK[0]) &&
            isCommonHanzi(TextEncodingTables::GBK[gi])) gbkHits++;
        size_t bi = (size_t)(b0 - 0x81) * 157 +
                    (b1 <= 0x7E ? (size_t)(b1 - 0x40) : (b1 >= 0xA1 ? 63 + (size_t)(b1 - 0xA1) : 9999));
        if (bi < sizeof(TextEncodingTables::BIG5) / sizeof(TextEncodingTables::BIG5[0]) &&
            isCommonHanzi(TextEncodingTables::BIG5[bi])) big5Hits++;
        i += 2;
    }
    IMPLOG("编码评分: gbkHits=%zu big5Hits=%zu gbkOnlyTrail=%zu", gbkHits, big5Hits, gbkOnlyTrail);
    if (gbkOnlyTrail > 0) return Encoding::GBK;
    return (big5Hits > gbkHits) ? Encoding::BIG5 : Encoding::GBK;
}

uint32_t TextImport::decodeCodepoint(const uint8_t* p, size_t avail, size_t& used, Encoding enc) {
    used = 1;
    if (avail == 0) return 0xFFFD;
    uint8_t b0 = p[0];

    if (enc == Encoding::UTF8 || enc == TextImport::Encoding::UTF8_BOM) {
        size_t u = 0;
        if (!isValidUtf8(p, avail, u)) {
            uint8_t b = p[0];
            size_t need = (b >= 0xF0 && b <= 0xF4) ? 4 :
                          (b >= 0xE0 && b <= 0xEF) ? 3 :
                          (b >= 0xC2 && b <= 0xDF) ? 2 : 1;
            if (need > avail) { used = 0; return 0; }
            return 0xFFFD;
        }
        used = u;
        if (u == 1) return b0;
        if (u == 2) return ((uint32_t)(b0 & 0x1F) << 6) | (p[1] & 0x3F);
        if (u == 3) return ((uint32_t)(b0 & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
        return ((uint32_t)(b0 & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12) |
               ((uint32_t)(p[2] & 0x3F) << 6) | (p[3] & 0x3F);
    }
    if (b0 < 0x80) return b0;
    if (avail < 2) return 0xFFFD;
    uint8_t b1 = p[1];

    if (enc == Encoding::GBK) {
        if (b0 >= 0x81 && b0 <= 0xFE && b1 >= 0x40 && b1 <= 0xFE && b1 != 0x7F) {
            size_t gi = (size_t)(b0 - 0x81) * 190 + (size_t)(b1 - 0x40 - (b1 > 0x7F ? 1 : 0));
            if (gi < sizeof(TextEncodingTables::GBK) / sizeof(TextEncodingTables::GBK[0])) {
                uint16_t u = TextEncodingTables::GBK[gi];
                if (u != 0) { used = 2; return u; }
            }
        }
        return 0xFFFD;
    }
    if (enc == Encoding::BIG5) {
        if (b0 >= 0x81 && b0 <= 0xFE && (b1 >= 0x40 && b1 <= 0x7E || b1 >= 0xA1 && b1 <= 0xFE)) {
            size_t bi = (size_t)(b0 - 0x81) * 157 +
                        (b1 <= 0x7E ? (size_t)(b1 - 0x40) : 63 + (size_t)(b1 - 0xA1));
            if (bi < sizeof(TextEncodingTables::BIG5) / sizeof(TextEncodingTables::BIG5[0])) {
                uint16_t u = TextEncodingTables::BIG5[bi];
                if (u != 0) { used = 2; return u; }
            }
        }
        return 0xFFFD;
    }
    return 0xFFFD;
}

size_t TextImport::encodeUtf8(uint32_t cp, uint8_t* out) {
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
    if (cp < 0x80) { out[0] = (uint8_t)cp; return 1; }
    if (cp < 0x800) {
        out[0] = (uint8_t)(0xC0 | (cp >> 6));
        out[1] = (uint8_t)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (uint8_t)(0xE0 | (cp >> 12));
        out[1] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (uint8_t)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (uint8_t)(0xF0 | (cp >> 18));
    out[1] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (uint8_t)(0x80 | (cp & 0x3F));
    return 4;
}

const char* TextImport::encodingName(Encoding enc) {
    switch (enc) {
        case Encoding::UTF8:     return "UTF-8";
        case Encoding::UTF8_BOM: return "UTF-8 BOM";
        case Encoding::UTF16LE:  return "UTF-16 LE";
        case Encoding::UTF16BE:  return "UTF-16 BE";
        case Encoding::GBK:      return "GBK/GB18030";
        case Encoding::BIG5:     return "Big5";
        default:                 return "Unknown";
    }
}

void TextImport::startImport(const String& path) {
    g_imp.cancel.store(true);
    // 单任务所有权：等待上一次任务自然退出
    for (int i = 0; i < 1000 && g_imp.running.load(); i++) vTaskDelay(pdMS_TO_TICKS(5));
    if (g_imp.running.load()) {
        // 旧任务仍未退出（SD 阻塞等异常）：绝不再创建第二个任务覆盖共享状态
        Serial.printf("[IMPORT] FATAL: previous task stuck, import skipped: %s\n", path.c_str());
        g_imp.failed.store(true);
        g_imp.done.store(true);
        return;
    }
    Encoding enc = detect(path);
    if (enc == Encoding::UNKNOWN) {
        Serial.printf("[IMPORT] FATAL: encoding detection unavailable, original kept: %s\n", path.c_str());
        g_imp.failed.store(true);
        g_imp.done.store(true);
        g_imp.converted.store(false);
        return;
    }
    g_imp.cancel.store(false);
    g_imp.done.store(false);
    g_imp.converted.store(false);
    g_imp.failed.store(false);
    g_imp.processed.store(0);
    g_imp.path = path;
    g_imp.encoding.store(enc);

    g_imp.running.store(true);
    BaseType_t rc = xTaskCreatePinnedToCore(importTask, "txt_import", 6144, nullptr, 1, &g_imp.handle, 0);
    if (rc != pdPASS) {
        Serial.printf("[IMPORT] FATAL: task create failed: %s\n", path.c_str());
        g_imp.running.store(false);
        g_imp.failed.store(true);
        g_imp.done.store(true);
    }
}

void TextImport::cancelImport() {
    if (!g_imp.running.load()) return;
    g_imp.cancel.store(true);
    // 5s 内未退出说明 SD 总线卡死，重启以避免卸载 FATFS 时后台任务仍在写卡
    for (int i = 0; i < 1000 && g_imp.running.load(); i++) vTaskDelay(pdMS_TO_TICKS(5));
    if (g_imp.running.load()) {
        Serial.printf("[IMPORT] FATAL: import task did not exit within 5s, restarting to protect SD\n");
        esp_restart();
    }
    g_imp.cancel.store(false);
}

bool TextImport::isRunning() {
    return g_imp.running.load();
}

String TextImport::currentPath() {
    if (!g_imp.running.load()) return String();
    return g_imp.path;
}

TextImport::Status TextImport::getStatus() {
    Status s;
    s.running   = g_imp.running.load();
    s.done      = g_imp.done.load();
    s.converted = g_imp.converted.load();
    s.failed    = g_imp.failed.load();
    s.encoding  = g_imp.encoding.load();
    s.processed = g_imp.processed.load();
    return s;
}
