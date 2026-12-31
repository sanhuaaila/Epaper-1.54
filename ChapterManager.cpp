#include "ChapterManager.h"
#include "Reader.h"
#include "esp_task_wdt.h"
#include <atomic>
#include <cstring>
#include <cstdio>

// ============================================================================
// ChapterManager v3 实现
//   - 64B 头 + 80B 定长条目 → getInfo(i) 一次 seek + read，严格 O(1)
//   - 内容指纹 O(1) 校验；虚拟 32KB 分段保证首开与文件大小无关
//   - 后台独立任务：独立 File 句柄、8KB 分片、让出 CPU、原子提交、零 LVGL
// ============================================================================

#define CH_DEBUG 0
#if CH_DEBUG
  #define CHLOG(fmt, ...) Serial.printf("[CHIDX] " fmt "\n", ##__VA_ARGS__)
#else
  #define CHLOG(...)
#endif

namespace {

// 编译期内存能力决策：真机固定 PSRAM，失败即明确报错，不做运行时内部堆回退
#if BOARD_HAS_PSRAM
constexpr uint32_t BULK_BUF_CAPS = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
#else
constexpr uint32_t BULK_BUF_CAPS = MALLOC_CAP_8BIT;
#endif

// ---------- 后台构建器全局状态（单一任务所有权） ----------
struct BuilderState {
    std::atomic<bool>     running{false};
    std::atomic<bool>     cancel{false};
    std::atomic<uint32_t> done{0};
    std::atomic<uint32_t> total{0};
    String                bookPath;
    uint32_t              fileSize = 0;
    uint32_t              fingerprint = 0;
    TaskHandle_t          handle = nullptr;
};
BuilderState g_builder;

// ---------- 模式分组 ----------
enum Group : uint8_t {
    G_DI    = 1,   // 第X章/回/节/卷/部/书/话/集/篇/幕/场
    G_SPEC  = 2,   // 序章/番外/尾声等特殊标题
    G_EN    = 3,   // Chapter 1 / Part III
    G_BRACK = 4,   // 【第1章】
    G_COUNT = 5
};
constexpr uint8_t NO_GROUP = 0;

const uint8_t GROUP_MASK = (1 << G_DI) | (1 << G_SPEC) | (1 << G_EN) | (1 << G_BRACK);

// ---------- CRC32（IEEE，用于 O(1) 内容指纹） ----------
uint32_t crc32_buf(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
        }
    }
    return ~crc;
}

// ---------- UTF-8 工具 ----------
inline int utf8SeqLen(uint8_t c) {
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

uint32_t utf8Codepoint(const uint8_t* p, int& used) {
    used = utf8SeqLen(p[0]);
    if (used == 1) return (p[0] < 0x80) ? p[0] : 0xFFFD;
    uint32_t cp = 0;
    if (used == 2)      cp = ((p[0] & 0x1F) << 6) | (p[1] & 0x3F);
    else if (used == 3) cp = ((p[0] & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
    else                cp = ((p[0] & 0x07) << 18) | ((p[1] & 0x3F) << 12) | (p[2] & 0x3F) << 6 | (p[3] & 0x3F);
    return cp;
}

// 中文数字 → 数值（显式码位表，避免 CJK 码位非连续导致区间判断错误）
uint32_t chineseNumber(const uint8_t* p, int len, int& usedBytes) {
    struct { uint32_t cp; uint32_t val; } const DIGITS[] = {
        {0x96F6, 0}, {0x3007, 0},                             // 零 〇
        {0x4E00, 1}, {0x4E8C, 2}, {0x4E09, 3},               // 一 二 三
        {0x56DB, 4}, {0x4E94, 5}, {0x516D, 6},               // 四 五 六
        {0x4E03, 7}, {0x516B, 8}, {0x4E5D, 9},               // 七 八 九
        {0x4E24, 2}, {0x4FE9, 2},                             // 两 俩
        {0x58F9, 1}, {0x8D30, 2}, {0x53C1, 3}, {0x56DB, 4}, // 壹 贰 叁 肆
        {0x4F0D, 5}, {0x9646, 6}, {0x67D2, 7}, {0x634C, 8}, {0x7396, 9}  // 伍 陆 柒 捌 玖
    };
    uint32_t total = 0, cur = 0;
    int i = 0;
    while (i < len) {
        int ulen = utf8SeqLen(p[i]);
        if (ulen > len - i) break;
        uint32_t cp = utf8Codepoint(p + i, ulen);
        uint32_t d = 0, unit = 0;
        bool isDigit = false;
        for (auto &e : DIGITS) {
            if (e.cp == cp) { d = e.val; isDigit = true; break; }
        }
        if (!isDigit) {
            if (cp == 0x5341 || cp == 0x62FE) unit = 10;        // 十 拾
            else if (cp == 0x767E || cp == 0x4F70) unit = 100;  // 百 佰
            else if (cp == 0x5343 || cp == 0x4EDF) unit = 1000; // 千 仟
            else break;
        }
        if (unit) { total += (cur ? cur : 1) * unit; cur = 0; }
        else      { cur = cur * 10 + d; }
        i += ulen;
    }
    usedBytes = i;
    return total + cur;
}

uint32_t parseArabic(const uint8_t* p, int len, int& usedBytes) {
    uint32_t v = 0;
    int i = 0;
    while (i < len && p[i] >= '0' && p[i] <= '9' && i < 8) {
        v = v * 10 + (p[i] - '0');
        i++;
    }
    usedBytes = i;
    return v;
}

bool asciiStartsWith(const uint8_t* p, int len, const char* kw) {
    int klen = (int)strlen(kw);
    if (len < klen) return false;
    for (int i = 0; i < klen; i++) {
        char c = (char)p[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != kw[i]) return false;
    }
    return true;
}

// 罗马数字（仅用于 Chapter III 这类英文标题的章号提取）
uint32_t romanNumber(const uint8_t* p, int len, int& usedBytes) {
    static const struct { char c; uint32_t v; } T[] = {
        {'M',1000},{'D',500},{'C',100},{'L',50},{'X',10},{'V',5},{'I',1}
    };
    uint32_t total = 0;
    int i = 0;
    while (i < len) {
        char c = (char)p[i];
        uint32_t v = 0;
        for (auto &e : T) if (e.c == c || e.c + 32 == c) { v = e.v; break; }
        if (!v) break;
        uint32_t next = 0;
        if (i + 1 < len) {
            char nc = (char)p[i+1];
            for (auto &e : T) if (e.c == nc || e.c + 32 == nc) { next = e.v; break; }
        }
        total += (next > v) ? (uint32_t)-v : v;
        i++;
    }
    usedBytes = i;
    return total;
}

// 标题中禁止出现的标点（正文叙述句特征）
bool hasForbiddenPunct(const uint8_t* p, int len) {
    for (int i = 0; i < len; ) {
        uint8_t c = p[i];
        int ulen = utf8SeqLen(c);
        if (ulen > len - i) return true;  // 截断的 UTF-8 视为非法
        if (ulen == 1) {
            // 冒号在 "Chapter 1: ..." 与 "第1章：..." 中常见，不作为标题排除条件
            if (c == '.' || c == ',' || c == '!' || c == '?' || c == ';' ||
                c == '"' || c == '\'' || c == '~') return true;
        } else if (ulen == 3) {
            uint32_t cp = utf8Codepoint(p + i, ulen);
            if (cp == 0x3002 || cp == 0xFF0C || cp == 0xFF01 || cp == 0xFF1F ||
                cp == 0xFF1B || cp == 0x3001 || cp == 0x201C ||
                cp == 0x201D || cp == 0x2018 || cp == 0x2019 || cp == 0x300C ||
                cp == 0x300D || cp == 0x300E || cp == 0x300F || cp == 0x2014) {
                return true;
            }
        }
        i += ulen;
    }
    return false;
}

struct TitleMatch {
    uint8_t  group = NO_GROUP;  // NO_GROUP = 非标题
    uint32_t number = 0;        // 提取的章号（特殊章节为 0）
};

TitleMatch classifyTitle(const uint8_t* p, int len, uint8_t mask) {
    TitleMatch noMatch;
    if (len <= 0 || len > (int)ChapterManager::MAX_TITLE_LEN) return noMatch;
    // 字符数上限 32（避免 63 字节 ASCII 长句误判）
    int chars = 0;
    for (int i = 0; i < len; ) {
        int ulen = utf8SeqLen(p[i]);
        if (ulen > len - i) return noMatch;
        i += ulen; chars++;
    }
    if (chars > 32) return noMatch;

    // trim 前后空白（ASCII 空格/Tab + U+3000 全角空格）
    int s = 0, e = len;
    while (s < e && (p[s] == ' ' || p[s] == '\t' ||
                     (e - s >= 3 && p[s] == 0xE3 && p[s+1] == 0x80 && p[s+2] == 0x80))) s += (p[s] == 0xE3 ? 3 : 1);
    while (e > s && (p[e-1] == ' ' || p[e-1] == '\t' ||
                     (e - s >= 3 && p[e-3] == 0xE3 && p[e-2] == 0x80 && p[e-1] == 0x80))) e -= (p[e-3] == 0xE3 ? 3 : 1);
    len = e - s;
    p += s;
    if (len <= 0) return noMatch;

    if (hasForbiddenPunct(p, len)) return noMatch;

    // G4: 【第X章】/ [Chapter N]
    if (mask & (1 << G_BRACK)) {
        int open = 0;
        if (p[0] == 0xE3 && len >= 6 && p[1] == 0x80 && p[2] == 0x90) open = 3;  // 【
        else if (p[0] == '[') open = 1;
        if (open) {
            // 右括号后允许跟副标题（如 "【第1章】风起"），在行内查找配对右括号
            int close = -1;
            for (int i = open; i + 2 < len; i++) {
                if (p[i] == 0xE3 && p[i+1] == 0x80 && p[i+2] == 0x91) { close = i; break; }
                if (p[i] == ']') { close = i; break; }
            }
            if (close > open) {
                TitleMatch inner = classifyTitle(p + open, close - open, (uint8_t)((1 << G_DI) | (1 << G_EN) | (1 << G_SPEC)));
                if (inner.group) {
                    // 括号标题是独立格式：采样锁定 G_BRACK 后，全量只用括号格式判定，
                    // 不会把正文或裸「第N章」误判为章节。
                    TitleMatch m;
                    m.group = G_BRACK;
                    m.number = inner.number;
                    return m;
                }
            }
        }
    }

    // G1: 第[数字][章回节卷部书话集篇幕场]
    if (mask & (1 << G_DI)) {
        if (len >= 6 && p[0] == 0xE7 && p[1] == 0xAC && p[2] == 0xAC) {  // "第"
            int npos = 3;
            uint32_t num = 0;
            int used = 0;
            if (p[npos] >= '0' && p[npos] <= '9') num = parseArabic(p + npos, len - npos, used);
            else num = chineseNumber(p + npos, len - npos, used);
            if (used > 0 && npos + used < len) {
                const uint8_t* q = p + npos + used;
                int qLen = len - npos - used;
                // 关键字：章(E7 AB A0) 回(E5 9B 9E) 节(E8 8A 82) 卷(E5 8D B7)
                //         部(E9 83 A8) 书(E4 B9 A6) 话(E8 AF 9D) 集(E9 9B 86)
                //         篇(E7 AF 87) 幕(E5 B9 95) 场(E5 9C BA)
                static const uint8_t KEYS[11][3] = {
                    {0xE7,0xAB,0xA0},{0xE5,0x9B,0x9E},{0xE8,0x8A,0x82},
                    {0xE5,0x8D,0xB7},{0xE9,0x83,0xA8},{0xE4,0xB9,0xA6},
                    {0xE8,0xAF,0x9D},{0xE9,0x9B,0x86},{0xE7,0xAF,0x87},
                    {0xE5,0xB9,0x95},{0xE5,0x9C,0xBA}
                };
                for (auto &k : KEYS) {
                    if (qLen >= 3 && q[0] == k[0] && q[1] == k[1] && q[2] == k[2]) {
                        TitleMatch m; m.group = G_DI; m.number = num;
                        return m;
                    }
                }
            }
        }
    }

    // G2: 特殊章节前缀（序章/番外/尾声/楔子…）
    if (mask & (1 << G_SPEC)) {
        static const char* SPECIAL[] = {
            "序章","序言","楔子","引子","前言","导言","引言","开篇","序幕",
            "尾声","后记","结语","终章","大结局","结局","番外","外传",
            "特别篇","特典","间章","插曲","幕间","番外篇","附录","预告","下集预告"
        };
        for (auto kw : SPECIAL) {
            int klen = (int)strlen(kw);
            if (len >= klen && memcmp(p, kw, klen) == 0) {
                // 前缀后必须是结尾、空白或常见分隔符
                if (len == klen || p[klen] == ' ' || p[klen] == '\t' ||
                    p[klen] == ':' || (len - klen >= 3 && p[klen] == 0xE3 && p[klen+1] == 0x80 && p[klen+2] == 0x80)) {
                    TitleMatch m; m.group = G_SPEC; m.number = 0;
                    return m;
                }
            }
        }
    }

    // G3: Chapter 1 / Part III / Episode 12
    if (mask & (1 << G_EN)) {
        static const char* EN_KW[] = {"chapter", "chap", "part", "episode", "vol"};
        for (auto kw : EN_KW) {
            int klen = (int)strlen(kw);
            if (!asciiStartsWith(p, len, kw)) continue;
            int i = klen;
            while (i < len && p[i] == '.') i++;
            while (i < len && (p[i] == ' ' || p[i] == '\t')) i++;
            if (i >= len) break;
            int used = 0;
            uint32_t num = 0;
            if (p[i] >= '0' && p[i] <= '9') num = parseArabic(p + i, len - i, used);
            else num = romanNumber(p + i, len - i, used);
            if (used > 0) {
                TitleMatch m; m.group = G_EN; m.number = num;
                return m;
            }
        }
    }
    return noMatch;
}

// 目录行：含连续点线/省略号且以数字页码结尾
bool isTocLine(const uint8_t* p, int len) {
    int dots = 0;
    for (int i = 0; i < len; ) {
        if (p[i] == '.' || p[i] == 0xC2 ||
            (len - i >= 3 && p[i] == 0xE2 && p[i+1] == 0x80 && p[i+2] == 0xA6) ||
            (len - i >= 3 && p[i] == 0xEF && p[i+1] == 0xBC && p[i+2] == 0x8E)) {
            dots++;
            i += (p[i] == 0xE2 || p[i] == 0xEF) ? 3 : 1;
        } else {
            dots = 0;
            i++;
        }
        if (dots >= 3) break;
    }
    if (dots < 3) return false;
    int e = len - 1;
    while (e >= 0 && (p[e] == ' ' || p[e] == '\t')) e--;
    if (e < 0 || p[e] < '0' || p[e] > '9') return false;
    return true;
}

// ---------- 流式行扫描器（固定 8KB 缓冲 + 192B 行缓冲） ----------
struct LineScanner {
    File&     src;
    uint32_t  fileSize;
    uint8_t*  buf;           // 8192B，调用方从 PSRAM 分配
    size_t    bufLen = 0;
    size_t    bufPos = 0;
    uint32_t  filePos = 0;     // 已累计读取字节数
    uint32_t  chunkStart = 0;  // 当前 buf 起点在文件中的偏移
    bool      pendingCR = false;
    bool      readFailed = false;

    char      line[192];
    int       len = 0;
    bool      overflow = false;
    uint32_t  lineStart = 0;

    LineScanner(File& f, uint32_t size, uint8_t* b)
        : src(f), fileSize(size), buf(b), lineStart(0) {}

    bool fill() {
        if (filePos >= fileSize) return false;
        size_t want = 8192;
        if (want > fileSize - filePos) want = fileSize - filePos;
        chunkStart = filePos;
        bufLen = src.read(buf, want);
        if (bufLen == 0) { readFailed = true; return false; }
        filePos += bufLen;
        bufPos = 0;
        return true;
    }

    // 读取下一行；返回 false 表示到达 EOF 或读错误
    bool next() {
        len = 0;
        overflow = false;
        while (true) {
            if (bufPos >= bufLen) {
                if (!fill()) {
                    if (len > 0) { line[len] = 0; return true; }
                    return false;
                }
            }
            uint8_t c = buf[bufPos];
            uint32_t absPos = chunkStart + bufPos;
            bufPos++;

            if (pendingCR) {
                pendingCR = false;
                if (c == '\n') continue;  // \r\n 配对消费
            }
            if (len == 0 && !overflow) lineStart = absPos;

            if (c == '\r') {
                pendingCR = true;
                line[len] = 0;
                return true;
            }
            if (c == '\n') {
                line[len] = 0;
                return true;
            }
            if (!overflow) {
                if (len < (int)sizeof(line) - 1) line[len++] = (char)c;
                else overflow = true;
            }
        }
    }

    uint32_t consumedBytes() const { return chunkStart + bufPos; }
};

// ---------- 采样：确定主模式 ----------
struct SampleResult {
    uint8_t mask = 0;
    bool    found = false;
};

SampleResult samplePattern(File& src, uint32_t fileSize, uint8_t* buf) {
    SampleResult res;
    uint32_t limits[2] = { 256 * 1024, 1024 * 1024 };
    for (int pass = 0; pass < 2; pass++) {
        uint32_t limit = (fileSize < limits[pass]) ? fileSize : limits[pass];
        if (limit < 1024) break;

        uint32_t count[5] = {};
        uint32_t uniqueNums[5][32] = {};
        uint32_t uniqueCnt[5] = {};
        uint32_t tocStreak = 0, nonTocStreak = 0;
        bool     inToc = false;

        if (!src.seek(0)) break;
        LineScanner ls(src, limit, buf);
        while (ls.next()) {
            if (g_builder.cancel.load()) return res;
            if (ls.overflow) continue;
            bool toc = isTocLine((const uint8_t*)ls.line, ls.len);
            tocStreak = toc ? (tocStreak + 1) : 0;
            nonTocStreak = toc ? 0 : (nonTocStreak + 1);
            if (tocStreak >= 3) inToc = true;
            const uint8_t* lp = (const uint8_t*)ls.line;
            TitleMatch m = classifyTitle(lp, ls.len, GROUP_MASK);
            if (inToc) {
                // 目录之后的第一个正文标题立即结束目录状态，不吞掉第一章
                if (!toc && m.group) inToc = false;
                else if (nonTocStreak >= 2) inToc = false;
                if (inToc) continue;
            }
            if (!m.group) continue;
            int gi = m.group;
            count[gi]++;
            if (m.number > 0) {
                bool seen = false;
                for (uint32_t k = 0; k < uniqueCnt[gi] && k < 32; k++) {
                    if (uniqueNums[gi][k] == m.number) { seen = true; break; }
                }
                if (!seen && uniqueCnt[gi] < 32) uniqueNums[gi][uniqueCnt[gi]++] = m.number;
            }
        }
        if (ls.readFailed || g_builder.cancel.load()) break;

        // 评分：count × 组权重 × 唯一率；只锁定得分最高的单一标题格式
        static const float WEIGHT[5] = { 0.0f, 1.5f, 2.0f, 1.2f, 2.0f };
        float best = 0;
        int bestGi = -1;
        for (int gi = 1; gi < 5; gi++) {
            if (count[gi] == 0) continue;
            float uniq = 1.0f;
            if (count[gi] >= 3 && uniqueCnt[gi] > 0) {
                float r = (float)uniqueCnt[gi] / count[gi];
                uniq = (r >= 0.5f) ? 1.0f : 0.3f;
            }
            float score = count[gi] * WEIGHT[gi] * uniq;
            CHLOG("pass%d G%d count=%u unique=%u score=%.1f", pass, gi, count[gi], uniqueCnt[gi], score);
            if (score > best) { best = score; bestGi = gi; }
        }
        if (bestGi >= 0 && best >= 2.0f) {
            // 全书只用这一种格式判定，避免正文里偶发的其他形式被误判为章节
            res.mask = (uint8_t)(1 << bestGi);
            res.found = true;
            CHLOG("pattern locked single group=G%d mask=0x%02X", bestGi, res.mask);
            return res;
        }
        if (fileSize <= 256 * 1024) break;
    }
    CHLOG("no chapter pattern -> virtual segments");
    return res;
}

// ---------- 后台任务：独立 File 句柄，分片构建 ----------
void indexBuilderTask(void*) {
    const String bookPath = g_builder.bookPath;
    const uint32_t fileSize = g_builder.fileSize;
    const uint32_t fingerprint = g_builder.fingerprint;
    const String finalPath = ChapterManager::indexFilePath(bookPath);
    const String tmpPath = finalPath + ".tmp";

    CHLOG("build START '%s' size=%lu fp=%08X", bookPath.c_str(), fileSize, fingerprint);

    uint8_t* buf = (uint8_t*)heap_caps_malloc(8192, BULK_BUF_CAPS);
    if (!buf) {
        Serial.printf("[CHIDX] FATAL: cannot allocate 8KB builder buffer\n");
        g_builder.running = false;
        vTaskDelete(NULL);
        return;
    }

    File src = SD_MMC.open(bookPath.c_str(), FILE_READ);
    if (!src) {
        CHLOG("build: source open FAILED");
        heap_caps_free(buf);
        g_builder.running = false;
        vTaskDelete(NULL);
        return;
    }

    SampleResult sample = samplePattern(src, fileSize, buf);
    if (!sample.found) {
        // 无可信章节模式：保持虚拟 32KB 分段，不写索引文件
        src.close();
        heap_caps_free(buf);
        CHLOG("build: no pattern, stay virtual");
        g_builder.running = false;
        vTaskDelete(NULL);
        return;
    }

    if (SD_MMC.exists(tmpPath)) SD_MMC.remove(tmpPath);
    File out = SD_MMC.open(tmpPath.c_str(), FILE_WRITE);
    if (!out) {
        CHLOG("build: tmp open FAILED");
        src.close();
        heap_caps_free(buf);
        g_builder.running = false;
        vTaskDelete(NULL);
        return;
    }
    uint8_t header[ChapterManager::INDEX_HEADER_SIZE];
    memset(header, 0, sizeof(header));
    out.write(header, sizeof(header));

    src.seek(0);
    LineScanner ls(src, fileSize, buf);
    uint32_t written = 0;
    uint32_t lastNumber = 0;
    uint32_t lastReportPos = 0;
    uint32_t tocStreak = 0, nonTocStreak = 0;
    bool inToc = false;

    while (ls.next()) {
        if ((ls.consumedBytes() - lastReportPos) >= 8192) {
            lastReportPos = ls.consumedBytes();
            g_builder.done = lastReportPos;
            g_builder.total = fileSize;
            if (g_builder.cancel.load()) break;
            if (esp_task_wdt_status(NULL) == ESP_OK) esp_task_wdt_reset();
            vTaskDelay(pdMS_TO_TICKS(8));   // 每片让出 CPU 与 SD 总线
        }
        if (ls.overflow || written >= ChapterManager::MAX_CHAPTER_COUNT) continue;

        bool toc = isTocLine((const uint8_t*)ls.line, ls.len);
        tocStreak = toc ? (tocStreak + 1) : 0;
        nonTocStreak = toc ? 0 : (nonTocStreak + 1);
        if (tocStreak >= 3) inToc = true;
        TitleMatch m = classifyTitle((const uint8_t*)ls.line, ls.len, sample.mask);
        if (inToc) {
            if (!toc && m.group) inToc = false;
            else if (nonTocStreak >= 2) inToc = false;
            if (inToc) continue;
        }
        if (!m.group) continue;

        // 章号连续性：抑制正文叙述中偶发的"第X章"
        if (m.number > 0 && lastNumber > 0) {
            int64_t diff = (int64_t)m.number - (int64_t)lastNumber;
            if (diff <= 0 || diff > 20) continue;
        }

        uint8_t rec[ChapterManager::RECORD_SIZE];
        memset(rec, 0, sizeof(rec));
        uint32_t off = ls.lineStart;
        uint32_t num = m.number;
        uint16_t flags = (uint16_t)(1 << m.group);
        int tlen = ls.len;
        if (tlen > (int)ChapterManager::MAX_TITLE_LEN) tlen = ChapterManager::MAX_TITLE_LEN;
        // UTF-8 安全截断：若截断点落在多字节序列中间，回退到完整字符边界
        while (tlen > 0 && ((uint8_t)ls.line[tlen - 1] & 0xC0) == 0x80) tlen--;
        if (tlen > 0 && ((uint8_t)ls.line[tlen - 1] & 0x80) != 0) {
            int start = tlen - 1;
            while (start > 0 && ((uint8_t)ls.line[start] & 0xC0) == 0x80) start--;
            if (start + utf8SeqLen((uint8_t)ls.line[start]) > tlen) tlen = start;
        }
        uint16_t titleLen = (uint16_t)(tlen > 0 ? tlen : 0);
        memcpy(rec + 0,  &off, 4);
        memcpy(rec + 4,  &num, 4);
        memcpy(rec + 8,  &flags, 2);
        memcpy(rec + 10, &titleLen, 2);
        if (titleLen > 0) memcpy(rec + 12, ls.line, titleLen);
        out.write(rec, sizeof(rec));
        written++;
        if (m.number > 0) lastNumber = m.number;
    }

    bool cancelled = g_builder.cancel.load() || ls.readFailed;
    if (!cancelled && written > 0) {
        memset(header, 0, sizeof(header));
        uint32_t magic = ChapterManager::MAGIC;
        uint32_t ver = ChapterManager::CACHE_VERSION;
        uint32_t state = ChapterManager::STATE_COMPLETE;
        memcpy(header + 0,  &magic, 4);
        memcpy(header + 4,  &ver, 4);
        memcpy(header + 8,  &fileSize, 4);
        memcpy(header + 12, &fingerprint, 4);
        memcpy(header + 16, &written, 4);
        memcpy(header + 20, &state, 4);
        out.seek(0);
        out.write(header, sizeof(header));
        out.close();
        if (SD_MMC.exists(finalPath)) SD_MMC.remove(finalPath);
        bool renamed = SD_MMC.rename(tmpPath.c_str(), finalPath.c_str());
        CHLOG("build COMMIT chapters=%lu rename=%d", written, renamed ? 1 : 0);
    } else {
        out.close();
        SD_MMC.remove(tmpPath);
        CHLOG("build ABORT cancelled=%d readFailed=%d chapters=%lu",
              g_builder.cancel.load() ? 1 : 0, ls.readFailed ? 1 : 0, written);
    }
    src.close();
    heap_caps_free(buf);
    g_builder.done = fileSize;
    g_builder.running = false;
    vTaskDelete(NULL);
}

} // namespace

// ============================================================================
// ChapterManager 成员实现
// ============================================================================

ChapterManager::ChapterManager() = default;
ChapterManager::~ChapterManager() { unbind(); }

void ChapterManager::bind(File* fileHandle, const String& path, uint32_t size) {
    unbind();
    file_ = fileHandle;
    filePath_ = path;
    fileSize_ = size;
}

void ChapterManager::unbind() {
    cancelBackgroundIndex();
    closeIndex();
    file_ = nullptr;
    filePath_ = "";
    fileSize_ = 0;
    fingerprint_ = 0;
    indexCount_ = 0;
    virtualMode_ = true;
    indexEpoch++;
}

void ChapterManager::closeIndex() {
    if (indexFile_) { indexFile_.close(); indexFile_ = File(); }
}

String ChapterManager::deriveCachePath(const String& bookPath) {
    if (bookPath.isEmpty()) return "";
    return String(SD_DIR_CACHE) + "/" + Reader::getBookBaseName(bookPath) + "/";
}

String ChapterManager::indexFilePath(const String& bookPath) {
    return deriveCachePath(bookPath) + "chapters.idx";
}

uint32_t ChapterManager::computeFingerprint(File& f, uint32_t size) {
    uint8_t* buf = (uint8_t*)heap_caps_malloc(4096, BULK_BUF_CAPS);
    if (!buf) {
        Serial.printf("[CHIDX] FATAL: cannot allocate 4KB fingerprint buffer\n");
        return 0;
    }
    size_t headWant = (size < 4096) ? size : 4096;
    uint32_t tail = (size > 4096) ? (size - 4096) : 0;
    size_t tailWant = size - tail;
    uint32_t c1 = 0, c2 = 0;
    bool ok = f.seek(0) && f.read(buf, headWant) == headWant;
    if (ok) c1 = crc32_buf(buf, headWant);
    if (ok) ok = f.seek(tail) && f.read(buf, tailWant) == tailWant;
    if (ok) c2 = crc32_buf(buf, tailWant);
    heap_caps_free(buf);
    f.seek(0);
    if (!ok) {
        Serial.printf("[CHIDX] FATAL: fingerprint read failed size=%lu\n", (unsigned long)size);
        return 0;
    }
    return size ^ c1 ^ c2;
}

bool ChapterManager::tryLoadIndex() {
    closeIndex();
    String path = indexFilePath(filePath_);
    if (path.isEmpty() || !SD_MMC.exists(path)) return false;
    File f = SD_MMC.open(path.c_str(), FILE_READ);
    if (!f) return false;
    uint8_t h[INDEX_HEADER_SIZE];
    if (f.read(h, sizeof(h)) != sizeof(h)) { f.close(); return false; }
    uint32_t magic, ver, size, fp, count, state;
    memcpy(&magic, h + 0, 4);
    memcpy(&ver,   h + 4, 4);
    memcpy(&size,  h + 8, 4);
    memcpy(&fp,    h + 12, 4);
    memcpy(&count, h + 16, 4);
    memcpy(&state, h + 20, 4);
    if (magic != MAGIC || ver != CACHE_VERSION || size != fileSize_ ||
        fp != fingerprint_ || state != STATE_COMPLETE ||
        count == 0 || count > MAX_CHAPTER_COUNT) {
        CHLOG("index rejected magic=%08X ver=%lu size=%lu/%lu fp=%08X/%08X state=%lu count=%lu",
              magic, ver, size, fileSize_, fp, fingerprint_, state, count);
        f.close();
        return false;
    }
    indexFile_ = f;
    indexCount_ = count;
    virtualMode_ = false;
    indexEpoch++;
    CHLOG("index mounted chapters=%lu fp=%08X epoch=%lu", count, fingerprint_, indexEpoch);
    return true;
}

void ChapterManager::cancelBackgroundIndex() {
    if (!g_builder.running.load()) return;
    g_builder.cancel.store(true);
    // 后台任务在每 8KB / 采样循环内检查 cancel，正常数十毫秒内退出；
    // 5s 内未退出说明 SD 总线卡死，此时绝不能卸载 FATFS（会损坏内存卡），显式重启
    for (int waited = 0; g_builder.running.load() && waited < 5000; waited += 5) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    if (g_builder.running.load()) {
        Serial.printf("[CHIDX] FATAL: builder did not exit within 5s, restarting to protect SD\n");
        esp_restart();
    }
}

void ChapterManager::startBackgroundBuild() {
    if (g_builder.running.load()) {
        CHLOG("builder already running for '%s'", g_builder.bookPath.c_str());
        return;
    }
    g_builder.bookPath = filePath_;
    g_builder.fileSize = fileSize_;
    g_builder.fingerprint = fingerprint_;
    g_builder.done = 0;
    g_builder.total = fileSize_;
    g_builder.cancel.store(false);
    g_builder.running.store(true);
    BaseType_t ret = xTaskCreatePinnedToCore(indexBuilderTask, "chidx", 8192,
                                             nullptr, 1, &g_builder.handle, 0);
    if (ret != pdPASS) {
        g_builder.running.store(false);
        CHLOG("builder xTaskCreate FAILED");
    } else {
        CHLOG("builder started");
    }
}

void ChapterManager::attachOrStartIndex() {
    closeIndex();
    virtualMode_ = true;
    indexCount_ = 0;
    if (!file_ || !(*file_) || filePath_.isEmpty() || fileSize_ == 0) return;

    String dir = deriveCachePath(filePath_);
    if (!SD_MMC.exists(dir)) SD_MMC.mkdir(dir);
    fingerprint_ = computeFingerprint(*file_, fileSize_);
    if (fingerprint_ == 0) {
        Serial.printf("[CHIDX] FATAL: fingerprint unavailable for '%s'\n", filePath_.c_str());
        return;
    }

    if (tryLoadIndex()) return;

    // 无有效索引：使用 O(1) 虚拟分段，后台增量构建真实目录
    uint32_t segs = (fileSize_ + SEGMENT_SIZE - 1) / SEGMENT_SIZE;
    indexCount_ = segs;
    if (g_builder.running.load() && g_builder.bookPath.equals(filePath_) &&
        g_builder.fingerprint == fingerprint_) {
        CHLOG("builder already active for this book");
    } else {
        cancelBackgroundIndex();
        startBackgroundBuild();
    }
}

ChapterManager::IndexStatus ChapterManager::getIndexStatus() {
    // 后台完成后热挂载真实索引；虚拟分段与真实章节编号空间由 Reader::syncIndex() 同步
    if (virtualMode_ && !g_builder.running.load() && !filePath_.isEmpty() &&
        g_builder.bookPath.equals(filePath_) && g_builder.fingerprint == fingerprint_) {
        if (tryLoadIndex()) CHLOG("hot-swap to real index, chapters=%lu", indexCount_);
    }
    IndexStatus st;
    st.running = g_builder.running.load();
    st.ready = !virtualMode_;
    st.done = g_builder.done.load();
    st.total = g_builder.total.load();
    return st;
}

uint32_t ChapterManager::getCount() const {
    if (!virtualMode_) return indexCount_;
    return (fileSize_ + SEGMENT_SIZE - 1) / SEGMENT_SIZE;
}

ChapterManager::ChapterInfo ChapterManager::getInfo(uint32_t chapterIndex) const {
    ChapterInfo info;
    info.offset = 0;
    uint32_t cnt = getCount();
    if (chapterIndex >= cnt) return info;

    if (virtualMode_) {
        info.offset = chapterIndex * SEGMENT_SIZE;
        info.title = "第" + String(chapterIndex + 1) + "段";
        return info;
    }
    if (!indexFile_) return info;
    uint32_t pos = INDEX_HEADER_SIZE + chapterIndex * RECORD_SIZE;
    if (!indexFile_.seek(pos)) return info;
    uint8_t rec[RECORD_SIZE];
    if (indexFile_.read(rec, sizeof(rec)) != sizeof(rec)) return info;
    uint16_t tlen = 0;
    memcpy(&info.offset, rec + 0, 4);
    memcpy(&tlen, rec + 10, 2);
    if (tlen > MAX_TITLE_LEN) tlen = MAX_TITLE_LEN;
    if (tlen > 0) {
        char title[MAX_TITLE_LEN + 1];
        memcpy(title, rec + 12, tlen);
        title[tlen] = 0;
        info.title = String(title);
    }
    return info;
}

uint32_t ChapterManager::getInfoBatch(uint32_t startIndex, ChapterInfo* outInfos, uint32_t count) const {
    if (!outInfos || count == 0) return 0;
    uint32_t cnt = getCount();
    if (startIndex >= cnt) return 0;
    if (startIndex + count > cnt) count = cnt - startIndex;
    for (uint32_t i = 0; i < count; i++) outInfos[i] = getInfo(startIndex + i);
    return count;
}

uint32_t ChapterManager::getCurrentIndex(uint32_t byteOffset) const {
    uint32_t cnt = getCount();
    if (cnt == 0) return 0;
    if (virtualMode_) {
        uint32_t idx = byteOffset / SEGMENT_SIZE;
        return (idx < cnt) ? idx : cnt - 1;
    }
    uint32_t lo = 0, hi = cnt;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        uint32_t off = getInfo(mid).offset;
        if (off <= byteOffset) lo = mid + 1;
        else hi = mid;
    }
    return (lo > 0) ? (lo - 1) : 0;
}

uint32_t ChapterManager::getChapterOffset(uint32_t chapterIndex) const {
    return getInfo(chapterIndex).offset;
}
