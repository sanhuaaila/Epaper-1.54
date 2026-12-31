#include "Reader.h"
#include "user_config.h"
#include <cassert>
#include <cstring>
#include <utility>

// ========== 调试宏 ==========
#define READER_DEBUG 0
#if READER_DEBUG
  #define RDLOG(fmt, ...) Serial.printf("[Reader::%s] " fmt "\n", __FUNCTION__, ##__VA_ARGS__)
#else
  #define RDLOG(...)
#endif

#define BOOK_DEBUG 0
#if BOOK_DEBUG
  #define BKLOG(fmt, ...) Serial.printf("[BOOK] " fmt "\n", ##__VA_ARGS__)
#else
  #define BKLOG(...)
#endif

namespace {

constexpr int    LINE_BUF_CAP = 1024;   // 单行 UTF-8 缓冲上限（190px 屏单行最多约 191 个 1px 字形）
constexpr size_t IO_BUF_SIZE  = 256;    // 流式读缓冲：有界且与书籍大小无关

inline int utf8SeqLen(uint8_t c) {
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

struct Utf8Char {
    uint8_t bytes[4] = {0, 0, 0, 0};
    uint8_t len      = 0;
    uint32_t cp      = 0xFFFD;
    bool    newline  = false;
};

// 严格 UTF-8 有状态解码；非法字节按单字节 U+FFFD 消费，保证游标严格单调
Utf8Char decodeAt(const uint8_t* p, size_t avail, bool& trailingCR) {
    Utf8Char c;
    if (avail == 0) return c;
    uint8_t b0 = p[0];
    if (b0 == '\r') {
        if (avail >= 2 && p[1] == '\n') {
            c.bytes[0] = '\r'; c.bytes[1] = '\n'; c.len = 2; c.cp = '\n'; c.newline = true;
            trailingCR = false;
        } else {
            c.bytes[0] = '\r'; c.len = 1; c.cp = '\n'; c.newline = true;
            trailingCR = true;   // \r 落在 buffer 末尾时，下一段开头的 \n 需要跳过
        }
        return c;
    }
    if (b0 == '\n') {
        if (trailingCR) { trailingCR = false; }
        c.bytes[0] = '\n'; c.len = 1; c.cp = '\n'; c.newline = true;
        return c;
    }
    trailingCR = false;

    int clen = utf8SeqLen(b0);
    if ((size_t)clen > avail) {
        c.bytes[0] = b0; c.len = 1; c.cp = 0xFFFD;
        return c;
    }
    uint32_t cp = 0;
    bool valid = true;
    if (clen == 1) {
        cp = b0;
    } else {
        for (int i = 1; i < clen; i++) {
            if ((p[i] & 0xC0) != 0x80) { valid = false; break; }
        }
        if (valid) {
            if (clen == 2)      cp = ((uint32_t)(b0 & 0x1F) << 6) | (p[1] & 0x3F);
            else if (clen == 3) cp = ((uint32_t)(b0 & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
            else                cp = ((uint32_t)(b0 & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12) |
                                     ((uint32_t)(p[2] & 0x3F) << 6) | (p[3] & 0x3F);
            if ((clen == 2 && cp < 0x80) || (clen == 3 && cp < 0x800) || (clen == 4 && cp < 0x10000) ||
                cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) valid = false;
        }
    }
    if (!valid) {
        c.bytes[0] = b0; c.len = 1; c.cp = 0xFFFD;
    } else {
        memcpy(c.bytes, p, clen); c.len = (uint8_t)clen; c.cp = cp;
    }
    return c;
}

// 512B 有界读缓冲；peek 保证 UTF-8 字符完整，tell() 精确对应源文件未消费字节偏移
class Utf8Stream {
public:
    Utf8Stream(File& f, uint32_t limit, uint32_t start)
        : f_(f), limit_(limit), bufStart_(start) {}

    bool peek(Utf8Char& out) {
        if (cached_) { out = cachedChar_; return true; }
        if (tell() >= limit_) return false;
        ensure(4);
        size_t avail = bufLen_ - bufPos_;
        if (avail == 0) return false;
        cachedChar_ = decodeAt(buf_ + bufPos_, avail, trailingCR_);
        cached_     = true;
        out         = cachedChar_;
        return true;
    }

    void consume() {
        if (!cached_) return;
        bufPos_ += cachedChar_.len;
        cached_ = false;
    }

    uint32_t tell() const { return bufStart_ + (uint32_t)bufPos_; }

private:
    void ensure(size_t need) {
        if (bufLen_ - bufPos_ >= need) return;
        if (bufPos_ > 0) {
            memmove(buf_, buf_ + bufPos_, bufLen_ - bufPos_);
            bufLen_ -= bufPos_;
            bufStart_ += bufPos_;
            bufPos_ = 0;
        }
        uint32_t remaining = limit_ - (bufStart_ + bufLen_);
        size_t want = sizeof(buf_) - bufLen_;
        if (want > remaining) want = (size_t)remaining;
        if (want > 0) {
            if (f_.position() != bufStart_ + bufLen_) f_.seek(bufStart_ + bufLen_);
            size_t got = f_.read(buf_ + bufLen_, want);
            bufLen_ += got;
        }
    }

    File&    f_;
    uint32_t limit_;
    uint32_t bufStart_;
    size_t   bufPos_ = 0, bufLen_ = 0;
    uint8_t  buf_[IO_BUF_SIZE];
    bool     cached_ = false;
    Utf8Char cachedChar_;
    bool     trailingCR_ = false;
};

inline void appendBytes(char* buf, int& len, const uint8_t* bytes, int n) {
    memcpy(buf + len, bytes, n);
    len += n;
    buf[len] = 0;
}

// 解析缓冲末尾最后一个完整 UTF-8 字符（返回字节长度，0 表示无字符）
inline int lastCharLen(const char* buf, int len, int minStart, uint32_t* cpOut) {
    if (len <= minStart) return 0;
    int s = len - 1;
    while (s > minStart && ((uint8_t)buf[s] & 0xC0) == 0x80) s--;
    int clen = len - s;
    if (clen < 1 || clen > 4) return 0;
    const uint8_t* p = (const uint8_t*)buf + s;
    uint32_t cp = 0;
    if (clen == 1)      cp = p[0];
    else if (clen == 2) cp = ((uint32_t)(p[0] & 0x1F) << 6) | (p[1] & 0x3F);
    else if (clen == 3) cp = ((uint32_t)(p[0] & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
    else                cp = ((uint32_t)(p[0] & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12) |
                             ((uint32_t)(p[2] & 0x3F) << 6) | (p[3] & 0x3F);
    if (cpOut) *cpOut = cp;
    return clen;
}

inline void putLE32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
inline uint32_t getLE32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

inline uint32_t readByteAt(File& f, uint32_t pos, bool& ok) {
    if (f.position() != pos) { ok = f.seek(pos); if (!ok) return 0; }
    int v = f.read();
    ok = (v >= 0);
    return ok ? (uint32_t)v : 0;
}

// 将任意位置向上对齐到 UTF-8 字符边界（仅用于损坏的进度偏移，最多回退 3 字节）
// 判据是 pos 处的字节是否为续字节：合法字符边界处 byte[pos] 必为前导字节，
// 而 byte[pos-1] 在中文文本中恰恰是上一个字符的续字节，不能作为判据。
uint32_t alignToCharBoundary(File& f, uint32_t lower, uint32_t pos) {
    if (pos <= lower) return lower;
    bool ok = false;
    uint32_t b = readByteAt(f, pos, ok);
    if (!ok || (b & 0xC0) != 0x80) return pos;
    for (int i = 0; i < 3 && pos > lower; i++) {
        pos--;
        b = readByteAt(f, pos, ok);
        if (!ok || (b & 0xC0) != 0x80) break;
    }
    return pos;
}

// 判断 startOffset 是否为一个自然段落起点（章首或紧跟物理换行之后）
bool isPhysicalLineStart(File& f, uint32_t chapterStart, uint32_t startOffset) {
    if (startOffset <= chapterStart) return true;
    bool ok = false;
    uint32_t prev = readByteAt(f, startOffset - 1, ok);
    return ok && (prev == '\n' || prev == '\r');
}

} // namespace

// ========== 辅助函数 ==========

String Reader::getBookBaseName(const String& fullPath) {
    BKLOG("getBookBaseName: in='%s' len=%d", fullPath.c_str(), fullPath.length());
    int slash = fullPath.lastIndexOf('/');
    String name = (slash != -1) ? fullPath.substring(slash + 1) : fullPath;
    int dot = name.lastIndexOf('.');
    if (dot != -1) name = name.substring(0, dot);
    name.replace("/", "_");
    name.replace("\\", "_");
    name.replace(":", "_");
    if (name.length() > 64) name = utf8SafeSubstring(name, 64);
    BKLOG("getBookBaseName: out='%s' len=%d", name.c_str(), name.length());
    return name;
}

String Reader::utf8SafeSubstring(const String& src, int maxBytes) {
    int len = src.length();
    if (len <= maxBytes) return src;
    int cut = maxBytes;
    while (cut > 0 && ((uint8_t)src[cut] & 0xC0) == 0x80) cut--;
    return src.substring(0, cut);
}

// ========== 禁则与组合字符 ==========

bool Reader::isCombiningChar(uint32_t code) {
    return (code >= 0x0300 && code <= 0x036F) ||
           (code >= 0x1AB0 && code <= 0x1AFF) ||
           (code >= 0x1DC0 && code <= 0x1DFF) ||
           (code >= 0x20D0 && code <= 0x20FF) ||
           (code >= 0xFE20 && code <= 0xFE2F);
}

bool Reader::isLineStartProhibited(uint32_t code) {
    // 行首禁则：句读、收尾括号/引号、省略号、破折号、间隔号、全角符号
    if (code == 0x3001 || code == 0x3002 || code == 0x30FB || code == 0x301C) return true;
    if (code >= 0xFF01 && code <= 0xFF0F) {
        if (code == 0xFF01 || code == 0xFF09 || code == 0xFF0C ||
            code == 0xFF0D || code == 0xFF0E) return true;
    }
    if (code >= 0xFF1A && code <= 0xFF1F) {
        if (code == 0xFF1A || code == 0xFF1B || code == 0xFF1F) return true;
    }
    if (code == 0xFF3D || code == 0xFF5D || code == 0xFF5E || code == 0xFFE5) return true;
    if (code == 0x300D || code == 0x300F || code == 0x3011 || code == 0x300B ||
        code == 0x3009 || code == 0x3015) return true;
    if (code == 0x2026 || code == 0x2025 || code == 0x2014) return true;
    if (code == 0x201D || code == 0x2019 || code == 0x2032 || code == 0x2033) return true;
    if (code == ',' || code == '.' || code == '!' || code == '?' || code == ';' ||
        code == ':' || code == ')' || code == ']' || code == '}') return true;
    return false;
}

bool Reader::isLineEndProhibited(uint32_t code) {
    // 行尾禁则：起始括号/引号，不可留在行末
    if (code == 0x300C || code == 0x300E || code == 0x3010 || code == 0x300A ||
        code == 0x3008 || code == 0x3014) return true;
    if (code == 0xFF08 || code == 0xFF3B || code == 0xFF5B) return true;
    if (code == 0x201C || code == 0x2018) return true;
    if (code == '(' || code == '[' || code == '{') return true;
    return false;
}

// ========== 构造/析构 ==========

Reader::Reader()
    : font(nullptr), maxLineWidth(0), maxPageHeight(0), pageLines(0), fontLineHeight(0),
      fileSize(0), currentOffset(0) {
}

Reader::~Reader() { close(); }

void Reader::setLayoutOptimize(bool on) {
    if (layoutOptimize_ == on) return;
    layoutOptimize_ = on;
    // 当前页与预取页可能按旧开关排版，立即按新开关重排以保证整本一致
    if (file && font) {
        loadPageAtChapter(currentChapter, currentOffset);
        pageIndexReset(currentOffset, currentChapter);
    }
}

uint16_t Reader::getCharWidth(uint32_t charCode) const {
    lv_font_glyph_dsc_t dsc;
    return (font && lv_font_get_glyph_dsc(font, &dsc, charCode, 0)) ? dsc.adv_w : 0;
}

int Reader::getIndentWidth() const {
    return (int)lv_txt_get_width("\xE3\x80\x80\xE3\x80\x80", 6, font, 0, LV_TEXT_FLAG_NONE);
}

// ========== 实测精确两端对齐：均匀字距 + 前 N 个间隙 +1px 补偿 ==========
// LVGL 逐字步进 adv_w + letter_space，整数字距无法对任意字号精确填满版心；
// 将 (maxWidth - baseW) 拆成 glyphs * ls + extraDots，使实测总宽精确等于 maxWidth。
int16_t Reader::calcMeasuredLetterSpace(const String& line, int maxWidth, uint8_t& extraDots) const {
    extraDots = 0;
    int n = line.length();
    if (n <= 1 || maxWidth <= 0 || !font) return 0;
    int baseW = lv_txt_get_width(line.c_str(), n, font, 0, LV_TEXT_FLAG_NONE);
    if (baseW <= 0 || baseW > maxWidth) return 0;
    // 段内短行不强行拉伸（填充率 < 55%），避免商业阅读器大间距观感缺陷
    if (baseW * 100 < maxWidth * 55) return 0;

    int glyphs = 0;
    for (int i = 0; i < n; ) {
        i += utf8SeqLen((uint8_t)line[i]);
        glyphs++;
    }
    if (glyphs < 2) return 0;
    int gaps = glyphs - 1;   // lv_txt_get_width 会减去末尾字距，故间隙数为 glyphs-1

    int cap = (int)getCharWidth(0x4E2D) / 2;   // 均匀字距上界不超过半个汉字宽
    if (cap < 1) cap = 1;
    int gap = maxWidth - baseW;
    int ls = gap / gaps;
    int rem = gap % gaps;
    if (ls > cap) { ls = cap; rem = 0; }
    int hi = 32760 / gaps;
    if (ls > hi) ls = hi;
    if (ls > maxWidth) ls = maxWidth;
    if (ls < 0) ls = 0;

    // 真实测量校核（含非均匀补偿），绝不溢出
    int finalW = lv_txt_get_width(line.c_str(), n, font, (lv_coord_t)ls, LV_TEXT_FLAG_NONE) + rem;
    if (finalW > maxWidth || finalW <= 0) return 0;
    extraDots = (uint8_t)(rem < 255 ? rem : 255);
    return (int16_t)ls;
}

// ========== 实测行切分引擎（正向翻页与反向锚定共用同一套行边界） ==========

Reader::PageLayoutResult Reader::layoutLines(uint32_t startOffset,
                                              uint32_t chapterStartOff,
                                              uint32_t endOff,
                                              int maxLines,
                                              bool collectStarts,
                                              bool needLetterSpace) {
    PageLayoutResult result;
    result.nextOffset = startOffset;
    if (!file || !font || maxLines < 1 || maxLineWidth < 1) return result;

    uint32_t limit = fileSize;
    if (endOff > 0 && endOff < limit) limit = endOff;
    if (chapterStartOff > limit) chapterStartOff = limit;
    startOffset = alignToCharBoundary(file, chapterStartOff, startOffset);
    if (startOffset >= limit) { result.nextOffset = startOffset; return result; }
    if (!file.seek(startOffset)) return result;

    Utf8Stream st(file, limit, startOffset);

    // 页首段落状态完全由源文件位置推导，不依赖调用历史 → 页边界确定性
    enum ParaSt { IN_PARA, AT_BLANK };
    ParaSt paraState = isPhysicalLineStart(file, chapterStartOff, startOffset) ? AT_BLANK : IN_PARA;

    const int maxWidth = maxLineWidth;
    static const char INDENT_STR[] = "\xE3\x80\x80\xE3\x80\x80";  // 两个全角空格
    const int INDENT_LEN = 6;
    const int INDENT_WIDTH = getIndentWidth();

    if (needLetterSpace) {
        result.lineLetterSpace.assign(maxLines, 0);
        result.lineExtraDots.assign(maxLines, 0);
    }
    result.text.reserve((maxLines * 64 < 8192) ? (maxLines * 64) : 8192);

    const bool opt = layoutOptimize_;
    char lineBuf[LINE_BUF_CAP];
    int  lineLen = 0;
    int  lineIdx = 0;
    uint32_t lineStartOff = startOffset;
    uint32_t nextLineStart = startOffset;
    int16_t forcedLS = 0;   // 本行因标点避头尾实测得到的负字距，结算时必须沿用

    auto emit = [&](bool paragraphEnd) -> bool {
        if (lineIdx >= maxLines) return false;
        if (needLetterSpace) {
            uint8_t ed = 0;
            if (forcedLS < 0) {
                result.lineLetterSpace[lineIdx] = forcedLS;
            } else if (opt && !paragraphEnd) {
                result.lineLetterSpace[lineIdx] =
                    calcMeasuredLetterSpace(String(lineBuf, lineLen), maxWidth, ed);
            } else {
                result.lineLetterSpace[lineIdx] = 0;
            }
            result.lineExtraDots[lineIdx] = ed;
        }
        if (collectStarts) result.lineStartOffsets.push_back(lineStartOff);
        lineIdx++;
        forcedLS = 0;
        result.text += lineBuf;
        result.text += '\n';
        lineStartOff = nextLineStart;
        lineLen = 0;
        lineBuf[0] = 0;
        return lineIdx < maxLines;
    };

    while (lineIdx < maxLines) {
        Utf8Char c;
        if (!st.peek(c)) break;

        // ---- 源换行：结束当前行；排版优化开启时折叠连续换行并注入段间空行 ----
        if (c.newline) {
            uint32_t after = st.tell() + c.len;
            st.consume();
            nextLineStart = after;
            if (opt && paraState == AT_BLANK) continue;
            if (!emit(true)) goto LINES_DONE;
            if (opt) {
                if (!emit(true)) goto LINES_DONE;  // 段间空行（letter_space = 0）
            }
            paraState = AT_BLANK;
            continue;
        }

        // ---- 新段落：跳过源缩进，注入统一段首缩进 ----
        if (opt && paraState == AT_BLANK) {
            Utf8Char skip;
            while (st.peek(skip)) {
                if (skip.cp == ' ' || skip.cp == '\t' || skip.cp == 0x3000) st.consume();
                else break;
            }
            if (!st.peek(c)) break;
            if (c.newline) continue;
            memcpy(lineBuf, INDENT_STR, INDENT_LEN);
            lineLen = INDENT_LEN;
            lineBuf[lineLen] = 0;
            paraState = IN_PARA;
        }

        // ---- 用真实 LVGL 文本测量判定当前字符是否溢出本行 ----
        {
            char cand[LINE_BUF_CAP];
            memcpy(cand, lineBuf, lineLen);
            memcpy(cand + lineLen, c.bytes, c.len);
            int candLen = lineLen + c.len;
            cand[candLen] = 0;
            int candW = lv_txt_get_width(cand, candLen, font, 0, LV_TEXT_FLAG_NONE);

            if (candW <= maxWidth || lineLen == 0) {
                // 行缓冲保护：绝不越界，也不跳过尚未消费的字符
                if (candLen >= LINE_BUF_CAP - 4) {
                    nextLineStart = st.tell();
                    if (!emit(true)) goto LINES_DONE;
                    memcpy(lineBuf, c.bytes, c.len);
                    lineLen = c.len;
                    lineBuf[lineLen] = 0;
                    st.consume();
                    continue;
                }
                memcpy(lineBuf, cand, candLen + 1);
                lineLen = candLen;
                st.consume();
                continue;
            }

            // ---- 溢出：标点挤压 / 行尾开括号回退 / 确定性换行 ----
            uint32_t lastCp = 0;
            int lastLen = lastCharLen(lineBuf, lineLen, 0, &lastCp);
            bool squeezed = false;
            if (opt) {
                bool kinsoku = isLineStartProhibited(c.cp) ||
                               (lastLen > 0 && isLineEndProhibited(lastCp));
                if (kinsoku) {
                    // 商业阅读器「标点挤压」：实测负 letter_space 让标点留在行内
                    int16_t squeezeMax = (int16_t)(getCharWidth(0x4E2D) / 4);
                    if (squeezeMax < (int16_t)(getCharWidth(0x20) / 2)) squeezeMax = (int16_t)(getCharWidth(0x20) / 2);
                    if (squeezeMax < 1) squeezeMax = 1;
                    int lo = -squeezeMax, hi = 0, best = -squeezeMax - 1;
                    while (lo <= hi) {
                        int mid = (lo + hi) / 2;
                        int w = lv_txt_get_width(cand, candLen, font, (lv_coord_t)mid, LV_TEXT_FLAG_NONE);
                        if (w <= maxWidth && w > 0) { best = mid; lo = mid + 1; }
                        else hi = mid - 1;
                    }
                    if (best >= -squeezeMax) { squeezed = true; forcedLS = (int16_t)best; }
                }
                if (squeezed) {
                    memcpy(lineBuf, cand, candLen + 1);
                    lineLen = candLen;
                    st.consume();
                    continue;
                }
                // 行尾禁则：将行尾开引号/开括号携带到下一行，逐字节保留
                if (lastLen > 0 && isLineEndProhibited(lastCp)) {
                    int back = 0;
                    while (back < lineLen) {
                        uint32_t cp = 0;
                        int cl = lastCharLen(lineBuf, lineLen - back, 0, &cp);
                        if (cl <= 0 || !isLineEndProhibited(cp)) break;
                        back += cl;
                    }
                    if (back > 0 && back < lineLen && back <= 16) {
                        char carry[16];
                        memcpy(carry, lineBuf + lineLen - back, back);
                        lineLen -= back;
                        lineBuf[lineLen] = 0;
                        nextLineStart = st.tell() - (uint32_t)back;
                        if (!emit(false)) goto LINES_DONE;
                        memcpy(lineBuf, carry, back);
                        lineLen = back;
                        lineBuf[lineLen] = 0;
                        continue;   // c 仍在 st.peek，下一轮追加到 carry 之后
                    }
                }
                // 行首禁则标点：挤压容量耗尽时，将行尾标点串连同其前的正文字符
                // 一并回退到下一行，使上一行以文字收尾、下一行以文字起首。
                if (isLineStartProhibited(c.cp)) {
                    int cut = lineLen;
                    while (cut > 0 && cut <= 64) {
                        uint32_t cp = 0;
                        int cl = lastCharLen(lineBuf, cut, 0, &cp);
                        if (cl <= 0) break;
                        cut -= cl;
                        if (!isLineStartProhibited(cp) && !isLineEndProhibited(cp)) break;
                    }
                    if (cut > 0 && cut < lineLen) {
                        int back = lineLen - cut;
                        char carry[64];
                        memcpy(carry, lineBuf + cut, back);
                        lineLen = cut;
                        lineBuf[lineLen] = 0;
                        nextLineStart = st.tell() - (uint32_t)back;
                        if (!emit(false)) goto LINES_DONE;
                        memcpy(lineBuf, carry, back);
                        lineLen = back;
                        lineBuf[lineLen] = 0;
                        continue;   // c 仍在 st.peek，下一轮追加到 carry 之后
                    }
                }
            }

            // 正常换行：结算本行，c 留作下一行首字符；不拉回、不丢字节
            nextLineStart = st.tell();
            if (!emit(false)) goto LINES_DONE;
            memcpy(lineBuf, c.bytes, c.len);
            lineLen = c.len;
            lineBuf[lineLen] = 0;
            st.consume();
        }
    }

    // ---- 文件/章节末尾：Flush 最后一行 ----
    if (lineIdx < maxLines && lineLen > 0) {
        nextLineStart = st.tell();
        emit(true);
    }

LINES_DONE:
    // 以「最后一个已输出行的起点」作为页结束偏移：emit 返回 false 时
    // lineBuf / carry 中已消费但未输出的字节必须完整留给下一页，绝不丢弃。
    // 若本页未输出任何行（仅消费段间换行），则推进到实际已消费位置避免原地打转。
    result.nextOffset = (lineIdx > 0) ? lineStartOff : st.tell();
    if (collectStarts) result.lineStartOffsets.push_back(result.nextOffset);
    result.lineCount = (uint8_t)(lineIdx > 255 ? 255 : lineIdx);
    if (needLetterSpace) {
        result.lineLetterSpace.resize(result.lineCount);
        result.lineExtraDots.resize(result.lineCount);
    }
    return result;
}

Reader::PageLayoutResult Reader::layoutPage(uint32_t startOffset,
                                              uint32_t chapterStartOff,
                                              uint32_t chapterEndOff) {
    return layoutLines(startOffset, chapterStartOff, chapterEndOff, pageLines, false, true);
}

// ========== 章节边界查询 ==========

uint32_t Reader::chapterStartOf(uint32_t chapterIdx) const {
    uint32_t cnt = chapterMgr.getCount();
    if (cnt == 0 || chapterIdx >= cnt) return 0;
    return chapterMgr.getChapterOffset(chapterIdx);
}

uint32_t Reader::chapterEndOf(uint32_t chapterIdx) const {
    uint32_t cnt = chapterMgr.getCount();
    if (cnt == 0) return fileSize;
    if (chapterIdx + 1 < cnt) return chapterMgr.getChapterOffset(chapterIdx + 1);
    return fileSize;
}

void Reader::syncIndex() {
    chapterMgr.getIndexStatus();
    uint32_t ep = chapterMgr.getIndexEpoch();
    if (ep == lastIndexEpoch) return;
    lastIndexEpoch = ep;
    if (chapterMgr.getCount() > 0) {
        currentChapter = chapterMgr.getCurrentIndex(currentOffset);
        currentOffset = chapterStartOf(currentChapter) <= currentOffset ? currentOffset : chapterStartOf(currentChapter);
    }
    pageHistoryCount = 0;
    hasNextCache = false;
    if (file) pageIndexReset(curPage.startOffset, currentChapter);
}

bool Reader::preparePage(uint32_t chapterIdx, uint32_t startOffset,
                         uint32_t endOffset, CachedPage& out) {
    out = CachedPage();
    if (startOffset >= fileSize) return false;
    uint32_t cStart = chapterStartOf(chapterIdx);
    startOffset = alignToCharBoundary(file, cStart, startOffset);
    if (startOffset >= fileSize) return false;
    if (endOffset > 0 && startOffset >= endOffset) {
        out.startOffset = startOffset;
        out.endOffset = startOffset;
        out.chapterIndex = chapterIdx;
        return true;
    }
    PageLayoutResult r = layoutPage(startOffset, cStart, endOffset);
    out.text = std::move(r.text);
    out.startOffset = startOffset;
    out.endOffset = r.nextOffset;
    out.chapterIndex = chapterIdx;
    out.lineCount = r.lineCount;
    out.lineLetterSpace = std::move(r.lineLetterSpace);
    out.lineExtraDots = std::move(r.lineExtraDots);
    return r.nextOffset > startOffset;
}

void Reader::prefetchForward() {
    hasNextCache = false;
    uint32_t nextOff = curPage.endOffset;
    uint32_t cnt = chapterMgr.getCount();
    uint32_t cEnd = chapterEndOf(currentChapter);
    if (nextOff >= cEnd) {
        if (currentChapter + 1 >= cnt) return;
        uint32_t nc = currentChapter + 1;
        uint32_t start = chapterStartOf(nc);
        if (start >= fileSize) return;
        if (preparePage(nc, start, chapterEndOf(nc), nextPageCache)) hasNextCache = true;
    } else {
        if (preparePage(currentChapter, nextOff, cEnd, nextPageCache)) hasNextCache = true;
    }
}

bool Reader::loadPageAtChapter(uint32_t chapterIdx, uint32_t offset) {
    uint32_t cnt = chapterMgr.getCount();
    if (cnt == 0 || chapterIdx >= cnt) return false;
    uint32_t cStart = chapterStartOf(chapterIdx);
    uint32_t cEnd = chapterEndOf(chapterIdx);
    if (offset < cStart || offset >= fileSize) offset = cStart;
    if (offset >= cEnd) {
        curPage = CachedPage();
        curPage.startOffset = cStart;
        curPage.endOffset = cEnd;
        curPage.chapterIndex = chapterIdx;
        currentChapter = chapterIdx;
        currentOffset = cStart;
        pageHistoryCount = 0;
        hasNextCache = false;
        prefetchForward();
        return true;
    }
    CachedPage page;
    if (!preparePage(chapterIdx, offset, cEnd, page)) return false;
    curPage = std::move(page);
    currentChapter = chapterIdx;
    currentOffset = curPage.startOffset;
    pageHistoryCount = 0;
    hasNextCache = false;
    prefetchForward();
    return true;
}

// ========== 有界页起点历史 ==========
void Reader::pushPageHistory(uint32_t start, uint32_t chapter) {
    if (pageHistoryCount < PAGE_HISTORY_CAP) {
        pageHistory[pageHistoryCount++] = {start, chapter};
    } else {
        memmove(pageHistory, pageHistory + 1,
                (size_t)(PAGE_HISTORY_CAP - 1) * sizeof(PageMark));
        pageHistory[PAGE_HISTORY_CAP - 1] = {start, chapter};
    }
}

// ========== 页边界索引：SD 定长记录，O(1) 反向翻页，无章长上限 ==========
// 正向每翻一页把真实页起点（startOffset + chapter）追加到 pages.idx；
// 反向翻页从索引定点读取上一页起点，并用同一个 preparePage() 真实重排。
// 内存仅常驻固定 64 项热栈，真相在 SD 上；不受章长/文件大小影响，
// 无行网格假设、无预测估算，从第一页到最后一页再逐页回翻到第一页全程连续。
String Reader::pageIndexPath() const {
    return cacheDirPath() + "pages.idx";
}

void Reader::pageIndexClose() {
    if (pageIndexFile) pageIndexFile.close();
    pageIndexFile = File();
    pageIndexCount = 0;
    pageIndexPos = 0;
}

bool Reader::pageIndexReset(uint32_t startOffset, uint32_t chapter) {
    pageIndexClose();
    if (filePath.isEmpty()) return false;
    String path = pageIndexPath();
    SD_MMC.remove(path.c_str());
    File f = SD_MMC.open(path.c_str(), FILE_WRITE);
    if (!f) return false;
    uint8_t hdr[PAGE_INDEX_HEADER];
    memset(hdr, 0, sizeof(hdr));
    putLE32(hdr + 0,  PAGE_INDEX_MAGIC);
    putLE32(hdr + 4,  ChapterManager::CACHE_VERSION);
    putLE32(hdr + 8,  fileSize);
    putLE32(hdr + 12, chapterMgr.getFingerprint());
    uint8_t rec[PAGE_INDEX_REC];
    putLE32(rec + 0, startOffset);
    putLE32(rec + 4, chapter);
    bool ok = f.write(hdr, sizeof(hdr)) == sizeof(hdr) &&
              f.write(rec, sizeof(rec)) == sizeof(rec);
    if (!ok) { f.close(); return false; }
    pageIndexFile = f;
    pageIndexCount = 1;
    pageIndexPos = 0;
    return true;
}

bool Reader::pageIndexAppend(uint32_t startOffset, uint32_t chapter) {
    if (!pageIndexFile) {
        Serial.printf("[Reader] FATAL: page index file not open\n");
        return false;
    }
    uint32_t pos = PAGE_INDEX_HEADER + pageIndexCount * PAGE_INDEX_REC;
    if (!pageIndexFile.seek(pos)) {
        Serial.printf("[Reader] FATAL: page index seek failed at %lu\n", (unsigned long)pos);
        return false;
    }
    uint8_t rec[PAGE_INDEX_REC];
    putLE32(rec + 0, startOffset);
    putLE32(rec + 4, chapter);
    if (pageIndexFile.write(rec, sizeof(rec)) != sizeof(rec)) {
        Serial.printf("[Reader] FATAL: page index write failed at %lu\n", (unsigned long)pos);
        return false;
    }
    pageIndexCount++;
    pageIndexPos = pageIndexCount - 1;
    return true;
}

bool Reader::pageIndexRead(uint32_t idx, uint32_t& startOffset, uint32_t& chapter) {
    if (!pageIndexFile || idx >= pageIndexCount) return false;
    if (!pageIndexFile.seek(PAGE_INDEX_HEADER + idx * PAGE_INDEX_REC)) return false;
    uint8_t rec[PAGE_INDEX_REC];
    if (pageIndexFile.read(rec, sizeof(rec)) != sizeof(rec)) return false;
    startOffset = getLE32(rec + 0);
    chapter     = getLE32(rec + 4);
    return true;
}

bool Reader::pageIndexLoad(uint32_t curStart, uint32_t curChapter) {
    (void)curChapter;
    pageIndexClose();
    if (filePath.isEmpty()) return false;
    File f = SD_MMC.open(pageIndexPath().c_str(), FILE_READ);
    uint8_t hdr[PAGE_INDEX_HEADER];
    bool valid = f && f.read(hdr, sizeof(hdr)) == sizeof(hdr) &&
                 getLE32(hdr + 0) == PAGE_INDEX_MAGIC &&
                 getLE32(hdr + 4) == ChapterManager::CACHE_VERSION &&
                 getLE32(hdr + 8) == fileSize &&
                 getLE32(hdr + 12) == chapterMgr.getFingerprint();
    size_t sz = valid ? f.size() : 0;
    bool aligned = valid && sz >= PAGE_INDEX_HEADER &&
                   (sz - PAGE_INDEX_HEADER) % PAGE_INDEX_REC == 0;
    uint32_t cnt = aligned ? (uint32_t)((sz - PAGE_INDEX_HEADER) / PAGE_INDEX_REC) : 0;
    if (!aligned || cnt == 0) {
        if (f) f.close();
        return pageIndexReset(curStart, curChapter);
    }

    // 页起点严格递增，二分定位当前页在链中的下标
    uint32_t lo = 0, hi = cnt - 1, found = 0xFFFFFFFF;
    while (lo <= hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (!f.seek(PAGE_INDEX_HEADER + mid * PAGE_INDEX_REC) ||
            f.read(hdr, PAGE_INDEX_REC) != PAGE_INDEX_REC) break;
        uint32_t off = getLE32(hdr);
        if (off == curStart) { found = mid; break; }
        if (off < curStart) lo = mid + 1;
        else { if (mid == 0) break; hi = mid - 1; }
    }
    if (found == 0xFFFFFFFF) {
        f.close();
        return pageIndexReset(curStart, curChapter);
    }
    pageIndexFile = f;
    pageIndexCount = cnt;
    pageIndexPos = found;
    uint32_t begin = (found > PAGE_HISTORY_CAP) ? (found - PAGE_HISTORY_CAP) : 0;
    for (uint32_t i = begin; i < found; i++) {
        uint32_t off = 0, ch = 0;
        if (!pageIndexRead(i, off, ch)) break;
        pushPageHistory(off, ch);
    }
    return true;
}

// ========== 打开/关闭（O(1)） ==========

bool Reader::open(const String &path, const lv_font_t *f,
                  int screenWidth, int screenHeight,
                  int leftMargin, int rightMargin, int topMargin, int bottomMargin,
                  std::function<void(int, int)> progressCb) {
    close();
    font = f;
    assert(f != nullptr);
    maxLineWidth = screenWidth - leftMargin - rightMargin;
    maxPageHeight = screenHeight - topMargin - bottomMargin;
    fontLineHeight = font->line_height;
    if (fontLineHeight < 1) fontLineHeight = 1;
    pageLines = maxPageHeight / fontLineHeight;
    if (pageLines < 1) pageLines = 1;
    BKLOG("open: START '%s' pageLines=%d fontLH=%d width=%d", path.c_str(), pageLines, fontLineHeight, maxLineWidth);

    file = SD_MMC.open(path.c_str(), FILE_READ);
    if (!file) { BKLOG("open: SD open FAILED"); font = nullptr; return false; }
    fileSize = file.size();
    filePath = path;
    BKLOG("open: fileSize=%lu", fileSize);

    if (!SD_MMC.exists(SD_DIR_CACHE)) SD_MMC.mkdir(SD_DIR_CACHE);
    String bookCache = cacheDirPath();
    if (!SD_MMC.exists(bookCache)) SD_MMC.mkdir(bookCache);
    chapterMgr.bind(&file, filePath, fileSize);
    chapterMgr.attachOrStartIndex();
    if (progressCb) progressCb(1, 1);

    uint32_t savedOffset = loadProgress();
    if (savedOffset >= fileSize) savedOffset = 0;
    uint32_t ch = chapterMgr.getCurrentIndex(savedOffset);
    if (!loadPageAtChapter(ch, savedOffset)) {
        BKLOG("open: loadPageAtChapter FAILED");
        chapterMgr.unbind();
        file.close();
        filePath = "";
        fileSize = 0;
        font = nullptr;
        return false;
    }
    currentPageInChapter = 0;
    lastSaveTime = millis();
    lastSavedOffset = currentOffset;
    lastIndexEpoch = chapterMgr.getIndexEpoch();
    pageIndexLoad(currentOffset, currentChapter);
    BKLOG("open: DONE ch=%u/%u offset=%lu", ch, chapterMgr.getCount(), currentOffset);
    return true;
}

void Reader::close() {
    if (file) {
        file.close();
        saveProgress();
    }
    pageIndexClose();
    chapterMgr.unbind();
    curPage = CachedPage();
    nextPageCache = CachedPage();
    hasNextCache = false;
    pageHistoryCount = 0;
    filePath = "";
    fileSize = 0;
    currentOffset = 0;
    currentChapter = 0;
    currentPageInChapter = 0;
    lastSavedOffset = 0;
    font = nullptr;
}

// ========== 翻页 ==========

bool Reader::nextPage() {
    if (!file) return false;
    syncIndex();
    PageMark oldMark{curPage.startOffset, currentChapter};
    bool advanced = false, crossed = false, needPrefetch = false;
    if (hasNextCache) {
        curPage = std::move(nextPageCache);
        hasNextCache = false;
        advanced = true;
        needPrefetch = true;
    } else {
        uint32_t cEnd = chapterEndOf(currentChapter);
        uint32_t nextOff = curPage.endOffset;
        if (nextOff >= cEnd) {
            uint32_t nextCh = currentChapter + 1;
            if (nextCh >= chapterMgr.getCount()) return false;
            advanced = loadPageAtChapter(nextCh, chapterStartOf(nextCh));
            crossed = advanced;
        } else {
            CachedPage page;
            if (preparePage(currentChapter, nextOff, cEnd, page)) {
                curPage = std::move(page);
                advanced = true;
                needPrefetch = true;
            }
        }
    }
    if (!advanced) return false;
    pushPageHistory(oldMark.start, oldMark.chapter);
    if (pageIndexPos + 1 < pageIndexCount) pageIndexPos++;
    else pageIndexAppend(curPage.startOffset, currentChapter);
    currentChapter = curPage.chapterIndex;
    currentOffset = curPage.startOffset;
    if (crossed) currentPageInChapter = 0;
    else currentPageInChapter++;
    if (needPrefetch) prefetchForward();
    maybeAutoSave();
    return true;
}

bool Reader::prevPage() {
    if (!file) return false;
    syncIndex();
    PageMark mark;
    bool fromHotStack = (pageHistoryCount > 0);
    if (fromHotStack) {
        mark = pageHistory[pageHistoryCount - 1];
    } else if (pageIndexPos > 0) {
        uint32_t off = 0, ch = 0;
        if (!pageIndexRead(pageIndexPos - 1, off, ch)) return false;
        mark.start = off;
        mark.chapter = ch;
    } else {
        return false;
    }
    CachedPage page;
    if (!preparePage(mark.chapter, mark.start, chapterEndOf(mark.chapter), page)) return false;
    if (fromHotStack) pageHistoryCount--;
    if (pageIndexPos > 0) pageIndexPos--;
    nextPageCache = std::move(curPage);
    hasNextCache = true;
    curPage = std::move(page);
    currentChapter = curPage.chapterIndex;
    currentOffset = curPage.startOffset;
    if (currentPageInChapter > 0) currentPageInChapter--;
    maybeAutoSave();
    return true;
}

// ========== 跳转 ==========

bool Reader::jumpToOffset(uint32_t byteOffset) {
    if (!file || byteOffset >= fileSize) return false;
    syncIndex();
    uint32_t ch = chapterMgr.getCurrentIndex(byteOffset);
    if (!loadPageAtChapter(ch, byteOffset)) return false;
    pageIndexReset(currentOffset, currentChapter);
    currentPageInChapter = 0;
    maybeAutoSave();
    return true;
}

bool Reader::jumpToChapter(uint32_t chapterIndex) {
    if (!file) return false;
    syncIndex();
    if (chapterIndex >= chapterMgr.getCount()) return false;
    if (!loadPageAtChapter(chapterIndex, chapterStartOf(chapterIndex))) return false;
    pageIndexReset(currentOffset, currentChapter);
    currentPageInChapter = 0;
    maybeAutoSave();
    return true;
}

// ========== 进度持久化：原子替换 + 定长校验记录 ==========
// 记录固定 12B：magic(4) + offset(4) + checksum(4)
// 写 .tmp 并刷盘后再替换目标；断电最多留下未替换的 .tmp 或完整旧文件。
namespace {
constexpr uint32_t PROG_MAGIC = 0x50524731u;  // "PRG1"
inline uint32_t progChecksum(uint32_t off) {
    return PROG_MAGIC ^ off ^ ~off ^ 0x9E3779B9u;
}
bool readProgressRecord(const String& path, uint32_t& off) {
    File f = SD_MMC.open(path.c_str(), FILE_READ);
    if (!f) return false;
    uint8_t rec[12];
    bool ok = f.read(rec, 12) == 12 &&
              getLE32(rec) == PROG_MAGIC &&
              getLE32(rec + 8) == progChecksum(getLE32(rec + 4));
    if (ok) off = getLE32(rec + 4);
    f.close();
    return ok;
}
} // namespace

void Reader::saveProgress() {
    if (filePath.isEmpty()) return;
    uint8_t rec[12];
    putLE32(rec, PROG_MAGIC);
    putLE32(rec + 4, currentOffset);
    putLE32(rec + 8, progChecksum(currentOffset));

    String tmp = cacheDirPath() + "progress.tmp";
    String dst = offsetPath();
    File f = SD_MMC.open(tmp.c_str(), FILE_WRITE);
    if (!f) return;
    bool ok = f.write(rec, 12) == 12;
    f.flush();
    f.close();
    if (!ok) { SD_MMC.remove(tmp.c_str()); return; }
    SD_MMC.remove(dst.c_str());
    if (!SD_MMC.rename(tmp.c_str(), dst.c_str())) SD_MMC.remove(tmp.c_str());
}

void Reader::maybeAutoSave() {
    if (currentOffset == lastSavedOffset) return;
    unsigned long now = millis();
    if (now - lastSaveTime >= AUTOSAVE_INTERVAL_MS) {
        saveProgress();
        lastSavedOffset = currentOffset;
        lastSaveTime = now;
    }
}

uint32_t Reader::loadProgress() {
    if (filePath.isEmpty()) return 0;
    uint32_t off = 0;
    if (!readProgressRecord(offsetPath(), off)) {
        if (!readProgressRecord(cacheDirPath() + "progress.tmp", off)) return 0;
    }
    return (off < fileSize) ? off : 0;
}

String Reader::cacheDirPath() const {
    if (filePath.isEmpty()) return "";
    return String(SD_DIR_CACHE) + "/" + Reader::getBookBaseName(filePath) + "/";
}

String Reader::offsetPath() const {
    return cacheDirPath() + "progress.offset";
}

void Reader::removeCacheByBookPath(const String& bookPath) {
    String dir = String(SD_DIR_CACHE) + "/" + Reader::getBookBaseName(bookPath) + "/";
    if (!SD_MMC.exists(dir)) return;
    File d = SD_MMC.open(dir);
    if (d && d.isDirectory()) {
        File f = d.openNextFile();
        while (f) {
            String path = dir + String(f.name());
            f.close();
            SD_MMC.remove(path);
            f = d.openNextFile();
        }
        d.close();
    }
    SD_MMC.rmdir(dir);
}
