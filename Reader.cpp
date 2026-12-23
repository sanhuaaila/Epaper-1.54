#include "Reader.h"
#include "user_config.h"
#include "esp_task_wdt.h"
#include <utility>
#include <cassert>

// ========== 调试宏 ==========
#define READER_DEBUG 0
#if READER_DEBUG
  #define RDLOG(fmt, ...) Serial.printf("[Reader::%s] " fmt "\n", __FUNCTION__, ##__VA_ARGS__)
#else
  #define RDLOG(...)
#endif

// 打开书籍流程专用日志（独立开关，便于排查闪退）
#define BOOK_DEBUG 1
#if BOOK_DEBUG
  #define BKLOG(fmt, ...) Serial.printf("[BOOK] " fmt "\n", ##__VA_ARGS__)
#else
  #define BKLOG(...)
#endif

// ========== 常量 ==========
#define BUILD_BUF_SIZE      (128 * 1024)
#define MAX_OUT_TEXT_LEN    8192
#define JUSTIFY_MIN_RATIO   0.6f    // 行宽低于此比例不参与两端对齐

namespace {
    // 组合附加符号：附加到前一字形渲染（如 e + U+0301 = é），不单独占宽
    inline bool isCombiningChar(uint32_t code) {
        return (code >= 0x0300 && code <= 0x036F) ||
               (code >= 0x1AB0 && code <= 0x1AFF) ||
               (code >= 0x1DC0 && code <= 0x1DFF) ||
               (code >= 0x20D0 && code <= 0x20FF) ||
               (code >= 0xFE20 && code <= 0xFE2F);
    }
}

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
    // 按 UTF-8 字符边界安全截断到 64 字节
    if (name.length() > 64) {
        name = utf8SafeSubstring(name, 64);
        BKLOG("getBookBaseName: truncate -> len=%d", name.length());
    }
    BKLOG("getBookBaseName: out='%s' len=%d", name.c_str(), name.length());
    return name;
}

// UTF-8 安全按字节截断：取 src 前 maxBytes 字节，若末尾落在多字节字符中间则回退
String Reader::utf8SafeSubstring(const String& src, int maxBytes) {
    int len = src.length();
    if (len <= maxBytes) return src;
    int cut = maxBytes;
    // 若 name[cut] 是续字节(10xxxxxx)，说明 cut 落在多字节字符中间，往前回退
    while (cut > 0 && ((uint8_t)src[cut] & 0xC0) == 0x80) {
        cut--;
    }
    return src.substring(0, cut);
}

// ========== 行首/行尾禁则字符检测 ==========

bool Reader::isLineStartProhibited(uint32_t code) {
    // 中文句读点（不能出现在行首）
    if (code == 0x3001 || code == 0x3002) return true;  // 、 。
    if (code >= 0xFF01 && code <= 0xFF0F) {  // ！＂＃＄％＆＇（）＊＋，－．／
        if (code == 0xFF01 ||  // ！
            code == 0xFF09 ||  // ）
            code == 0xFF0C ||  // ，
            code == 0xFF0E) return true;  // ．
    }
    if (code >= 0xFF1A && code <= 0xFF1F) {  // ：；＜＝＞？  (FF1A-FF1B used below)
        if (code == 0xFF1A ||  // ：
            code == 0xFF1B ||  // ；
            code == 0xFF1F) return true;  // ？
    }
    if (code == 0xFF3D || code == 0xFF5D) return true;  // ］ ｝
    // 中文右引号/右括号
    if (code == 0x300D || code == 0x300F) return true;  // 」 』
    if (code == 0x3011 || code == 0x300B) return true;  // 】 》
    if (code == 0x3009 || code == 0x3015) return true;  // 〉 〕
    if (code == 0xFF09) return true;  // ）fullwidth
    // 省略号/破折号后半
    if (code == 0x2026 || code == 0x2025) return true;  // … ‥
    if (code == 0x201D || code == 0x2019) return true;  // " '
    if (code == 0x2032 || code == 0x2033) return true;  // ′ ″
    // 中文间隔号/连接号不出现在行首
    if (code == 0x30FB) return true;   // ・
    if (code == 0xFF0D) return true;   // －
    return false;
}

bool Reader::isLineEndProhibited(uint32_t code) {
    // 中文左引号/左括号（不能出现在行尾）
    if (code == 0x300C || code == 0x300E) return true;  // 「 『
    if (code == 0x3010 || code == 0x300A) return true;  // 【 《
    if (code == 0x3008 || code == 0x3014) return true;  // 〈 〔
    if (code == 0xFF08) return true;   // （ fullwidth
    if (code == 0xFF3B || code == 0xFF5B) return true;  // ［ ｛
    if (code == 0x201C || code == 0x2018) return true;  // " '
    return false;
}

// ========== 从行尾拉回一个 CJK 字符 ==========
// 从 outText 的 [lineStartPos, end) 范围内移除最后一个字符
// pulledBytes: 输出被拉回字符的 UTF-8 字节（调用方提供至少 5 字节 buffer）
// pulledByteLen: 输出字节长度
// 返回该字符的像素宽度，0 表示无法拉回
uint16_t Reader::pullBackLastChar(String& outText, int lineStartPos,
                                   char* pulledBytes, int& pulledByteLen) {
    pulledByteLen = 0;
    int len = outText.length();
    if (len <= lineStartPos) return 0;

    // 从末尾反向解析 UTF-8：找最后一个字符的起始字节
    int charStart = len - 1;
    while (charStart > lineStartPos && ((uint8_t)outText[charStart] & 0xC0) == 0x80) {
        charStart--;
    }

    int charLen = len - charStart;
    if (charLen < 1 || charLen > 4) return 0;

    // 解码最后一个字符的码点
    uint32_t code = 0;
    const uint8_t* b = (const uint8_t*)outText.c_str() + charStart;
    if (charLen == 1) {
        code = b[0];
    } else if (charLen == 2) {
        code = ((b[0] & 0x1F) << 6) | (b[1] & 0x3F);
    } else if (charLen == 3) {
        code = ((b[0] & 0x0F) << 12) | ((b[1] & 0x3F) << 6) | (b[2] & 0x3F);
    } else {
        code = ((b[0] & 0x07) << 18) | ((b[1] & 0x3F) << 12) | ((b[2] & 0x3F) << 6) | (b[3] & 0x3F);
    }

    // ASCII 不拉回
    if (charLen == 1 && code < 0x80) return 0;

    // 组合附加符号不拉回：下一行行首无基字可附加，会渲染为孤立符号
    if (isCombiningChar(code)) return 0;

    // 行尾禁则字符不拉回
    if (isLineEndProhibited(code)) return 0;

    uint16_t cw = getCharWidth(code);

    // 拷贝字符字节
    memcpy(pulledBytes, outText.c_str() + charStart, charLen);
    pulledBytes[charLen] = 0;
    pulledByteLen = charLen;

    // 从 outText 中移除该字符
    outText = outText.substring(0, charStart);

    return cw;
}

// ========== 计算单行两端对齐的 letter_space ==========
uint8_t Reader::calcLetterSpace(int linePixelWidth, int lineCharCount,
                                 int maxWidth, bool isParagraphEnd) const {
    if (isParagraphEnd) return 0;
    if (lineCharCount <= 1) return 0;
    if (linePixelWidth < (int)(maxWidth * JUSTIFY_MIN_RATIO)) return 0;

    int remaining = maxWidth - linePixelWidth;
    if (remaining <= 0) return 0;

    int gaps = lineCharCount - 1;
    // maxLineWidth 为屏幕可用宽度（200px 屏约 176px），remaining < maxLineWidth < 255
    return (uint8_t)(remaining / gaps);
}

// ========== 构造/析构 ==========

Reader::Reader()
    : font(nullptr), maxLineWidth(0), maxPageHeight(0),
      fileSize(0), currentOffset(0) {
}

Reader::~Reader() { close(); }

// ========== LVGL 字符宽度查询（与显示层 lv_txt_get_size 同源：adv_w） ==========

uint16_t Reader::getCharWidth(uint32_t code) const {
    lv_font_glyph_dsc_t dsc;
    return lv_font_get_glyph_dsc(font, &dsc, code, 0) ? dsc.adv_w : 0;
}

// 缩进字符串（2 个 U+3000 全角空格）的实际像素宽度
int Reader::getIndentWidth() const {
    return getCharWidth(0x3000) * 2;
}

// ========== 排版一页（含避头尾 + 两端对齐计算） ==========

Reader::PageLayoutResult Reader::layoutPage(uint32_t startOffset, bool startWithIndent,
                                              uint32_t chapterEndOff) {
    PageLayoutResult result;
    result.text = "";
    result.nextOffset = startOffset;
    result.lineCount = 0;
    result.nextPageIndent = false;
    memset(result.lineLetterSpace, 0, sizeof(result.lineLetterSpace));

    if (!file || startOffset >= fileSize) return result;

    if (!file.seek(startOffset)) return result;

    // 排版限宽与显示层 labelW 同源（I2 字宽单一真源）
    const int maxWidth = maxLineWidth;

    // 全角空格缩进（U+3000 × 2，UTF-8 编码），宽度运行时从字体测量
    static const char INDENT_STR[] = "\xE3\x80\x80\xE3\x80\x80";
    const int INDENT_CHARS = 2;
    const int INDENT_WIDTH = getIndentWidth();

    String outText;
    // 估算每行平均字符数：基于字体行高估算平均字符宽度（ASCII 约为行高/4，CJK 约为行高/2）
    // 用 ASCII 密度估算（最坏情况字节数），+128 字节余量
    int estCharWidth = (fontLineHeight > 0) ? (fontLineHeight / 4 + 1) : 7;
    int estimatedChars = (maxLineWidth / estCharWidth + 1) * pageLines + 128;
    outText.reserve(estimatedChars);

    // ---- 段落状态机 ----
    enum ParaSt { IN_PARA, AT_BLANK };
    ParaSt paraState = startWithIndent ? AT_BLANK : IN_PARA;
    // AT_BLANK: 已注入段间空行，等待下一段内容（需要先注入缩进再开始排字）

    // ---- 逐行状态 ----
    int  lineIdx        = 0;
    int  linePixelWidth = 0;
    int  lineCharCount  = 0;
    int  lineStartPos   = 0;
    bool lastWasCR      = false;

    uint32_t pos = startOffset;
    uint8_t  buf[512];
    bool pageFull = false;

    while (!pageFull && pos < fileSize) {
        // 章节边界：到达下一章起始位置则停止，当前页剩余区域留白
        if (chapterEndOff > 0 && pos >= chapterEndOff) break;

        if (file.position() != pos) file.seek(pos);
        size_t bytesRead = file.read(buf, sizeof(buf));
        if (bytesRead == 0) break;
        const uint8_t *p = buf;
        const uint8_t *end = buf + bytesRead;
        uint32_t localPos = pos;

        while (p < end && !pageFull) {
            // 内层也检查章节边界（buffer 可能跨章节）
            if (chapterEndOff > 0 && localPos >= chapterEndOff) {
                pageFull = true; pos = localPos; break;
            }
            if (outText.length() >= MAX_OUT_TEXT_LEN) {
                pageFull = true;
                pos = localPos;
                break;
            }

            // ---- 处理源文件换行（含段间空行注入 + 连续 \n 折叠） ----
            bool isSrcNewline = false;
            if (*p == '\r') {
                p++; localPos++;
                if (p < end && *p == '\n') {
                    p++; localPos++;
                    lastWasCR = false;  // \r\n 已完整消费，无需跳过下一个 \n
                } else {
                    lastWasCR = true;   // \r 单独出现（可能在 buffer 末尾），下一轮消费配对的 \n
                }
                isSrcNewline = true;
            } else if (*p == '\n') {
                if (lastWasCR) {
                    lastWasCR = false;
                    p++; localPos++;
                    continue;
                }
                p++; localPos++;
                isSrcNewline = true;
            }

            if (isSrcNewline) {
                // AT_BLANK 状态：完全跳过此换行（折叠连续 \n，不产生任何输出）
                if (paraState == AT_BLANK) {
                    continue;
                }

                // IN_PARA 状态：完成当前行 + 注入段间空行
                // 必须用 maxWidth（与布局限宽一致），否则两端对齐后
                // 实际渲染宽度可能超过 label 宽度，导致 LVGL CLIP 截断内容
                result.lineLetterSpace[lineIdx] = calcLetterSpace(
                    linePixelWidth, lineCharCount, maxWidth, true);
                lineIdx++;
                outText += '\n';
                if (lineIdx >= pageLines) {
                    pageFull = true;
                    pos = localPos;
                    result.nextPageIndent = true;
                    break;
                }

                // 注入段间空行
                result.lineLetterSpace[lineIdx] = 0;
                lineIdx++;
                outText += '\n';
                if (lineIdx >= pageLines) {
                    pageFull = true;
                    pos = localPos;
                    result.nextPageIndent = true;
                    break;
                }
                paraState = AT_BLANK;

                linePixelWidth = 0;
                lineCharCount = 0;
                lineStartPos = outText.length();
                continue;
            }

            lastWasCR = false;

            // ---- 新段落首行：先流式跳过源文件已有缩进，再注入统一缩进 ----
            if (paraState == AT_BLANK) {
                bool needReread = false;
                while (p < end) {
                    if (*p == ' ' || *p == '\t') {
                        p++; localPos++;
                    } else if ((uint8_t)*p == 0xE3) {
                        // U+3000 跨 buffer 边界：不消费，保持 AT_BLANK 并从本字节重读
                        if (p + 2 >= end) { needReread = true; break; }
                        if ((uint8_t)p[1] == 0x80 && (uint8_t)p[2] == 0x80) {
                            p += 3; localPos += 3;
                            continue;
                        }
                        break;
                    } else {
                        break;
                    }
                }
                if (needReread || p >= end) {
                    pos = localPos;
                    break;
                }

                outText += INDENT_STR;
                linePixelWidth = INDENT_WIDTH;
                lineCharCount  = INDENT_CHARS;
                lineStartPos   = outText.length();
                paraState = IN_PARA;
            }

            // ---- UTF-8 解码 ----
            int clen = 1;
            if ((*p & 0x80) != 0) {
                if ((*p & 0xE0) == 0xC0) clen = 2;
                else if ((*p & 0xF0) == 0xE0) clen = 3;
                else if ((*p & 0xF8) == 0xF0) clen = 4;
                // 注：0x80-0xBF（孤立的续字节）或 0xF8+（保留前缀）clen 保持 1，
                // 后续会用 U+FFFD 替换显示，避免宽度计算错误
            }
            if (p + clen > end) {
                pos = localPos;
                break;
            }

            uint32_t charCode = 0;
            if (clen == 1) {
                // ASCII 或非法字节：用 U+FFFD 替换，避免把孤立的 0xE3 等
                // 当作 1 字符的 ASCII 渲染（实际是无效 UTF-8 lead）
                charCode = (*p < 0x80) ? *p : 0xFFFD;
            }
            else if (clen == 2) charCode = ((p[0] & 0x1F) << 6) | (p[1] & 0x3F);
            else if (clen == 3) charCode = ((p[0] & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
            else charCode = ((p[0] & 0x07) << 18) | ((p[1] & 0x3F) << 12) | ((p[2] & 0x3F) << 6) | (p[3] & 0x3F);

            uint16_t cw = getCharWidth(charCode);

            // ---- 零宽字符处理 ----
            // 组合附加符号附加到前一字形渲染（仅当当前行已有字符）；
            // 其他零宽字符（ZWJ/ZWNJ/BOM/零宽空格）及行首组合字符跳过
            if (cw == 0) {
                if (isCombiningChar(charCode) && lineCharCount > 0) {
                    for (int i = 0; i < clen; i++) outText += (char)p[i];
                }
                p += clen;
                localPos += clen;
                continue;
            }

            // ---- 换行判定（含避头尾 pull-back） ----
            // 用 maxWidth 保证极端小屏幕下也不会除零或死循环
            if (linePixelWidth + cw > maxWidth && linePixelWidth > 0) {

                if (isLineStartProhibited(charCode)) {
                    // 若已是末行，跳过拉回；否则被拉回的字符会因 pageFull 而丢失
                    if (lineIdx + 1 >= pageLines) {
                        result.lineLetterSpace[lineIdx] = calcLetterSpace(
                            linePixelWidth, lineCharCount, maxWidth, false);
                        lineIdx++;
                        outText += '\n';
                        pageFull = true;
                        pos = localPos;
                        break;
                    }

                    // 暂存当前溢出字符的 UTF-8 字节
                    char curCharBytes[5];
                    memcpy(curCharBytes, p, clen);
                    curCharBytes[clen] = 0;

                    // 尝试从上一行拉回一个字符
                    char pulledBytes[5];
                    int  pulledLen = 0;
                    uint16_t pulledW = pullBackLastChar(outText, lineStartPos, pulledBytes, pulledLen);

                    if (pulledW > 0 && pulledLen > 0) {
                        // 拉回成功：当前行缩短了 pulledW
                        linePixelWidth -= pulledW;
                        lineCharCount--;

                        // 结算缩短后的行
                        result.lineLetterSpace[lineIdx] = calcLetterSpace(
                            linePixelWidth, lineCharCount, maxWidth, false);
                        lineIdx++;
                        outText += '\n';

                        if (lineIdx >= pageLines) {
                            pageFull = true;
                            pos = localPos;
                            break;
                        }

                        // 新行：拉回字符 + 禁则字符
                        outText += pulledBytes;
                        for (int i = 0; i < clen; i++) outText += (char)curCharBytes[i];
                        linePixelWidth = pulledW + cw;
                        lineCharCount = 2;
                        lineStartPos = outText.length() - pulledLen - clen;
                    } else {
                        // 无法拉回，正常换行（禁则字符在行首，可接受的降级）
                        result.lineLetterSpace[lineIdx] = calcLetterSpace(
                            linePixelWidth, lineCharCount, maxWidth, false);
                        lineIdx++;
                        outText += '\n';

                        if (lineIdx >= pageLines) {
                            pageFull = true;
                            pos = localPos;
                            break;
                        }

                        for (int i = 0; i < clen; i++) outText += (char)curCharBytes[i];
                        linePixelWidth = cw;
                        lineCharCount = 1;
                        lineStartPos = outText.length() - clen;
                    }
                    p += clen;
                    localPos += clen;
                    continue;
                }

                // ---- 正常换行（非禁则字符） ----
                result.lineLetterSpace[lineIdx] = calcLetterSpace(
                    linePixelWidth, lineCharCount, maxWidth, false);
                lineIdx++;
                outText += '\n';
                linePixelWidth = 0;
                lineCharCount = 0;
                lineStartPos = outText.length();

                if (lineIdx >= pageLines) {
                    pageFull = true;
                    pos = localPos;
                    break;
                }
            }

            // ---- 追加字符到当前行 ----
            for (int i = 0; i < clen; i++) outText += (char)p[i];
            linePixelWidth += cw;
            lineCharCount++;
            p += clen;
            localPos += clen;
        }
        pos = localPos;
    }

    // ---- 处理最后一行 ----
    if (linePixelWidth > 0 || (outText.length() > 0 && outText[outText.length() - 1] == '\n')) {
        if (linePixelWidth > 0 && lineIdx < pageLines) {
            // 末行：与布局限宽保持一致（maxWidth），
            // 避免两端对齐后超出 label 宽度导致 CLIP 截断
            // lineIdx < pageLines 保护：pageFull break 路径中行已结算但 linePixelWidth
            // 未清零，此处避免重复结算 + lineLetterSpace[pageLines] 越界写入
            result.lineLetterSpace[lineIdx] = calcLetterSpace(
                linePixelWidth, lineCharCount, maxWidth, true);
            lineIdx++;
        }
    } else if (lineIdx == 0 && outText.length() > 0 && outText[outText.length() - 1] != '\n') {
        // 极短内容也被视为一行
        result.lineLetterSpace[0] = 0;
        lineIdx = 1;
    }

    // 如果完全无内容，至少返回空行
    if (outText.isEmpty()) {
        result.text = "";
        result.nextOffset = pos;
        result.lineCount = 0;
        return result;
    }

    result.text = outText;
    result.nextOffset = pos;
    result.lineCount = (uint8_t)((lineIdx > pageLines) ? pageLines : lineIdx);
    // 若页面在段间空行后结束，下一页需要缩进
    if (paraState == AT_BLANK) result.nextPageIndent = true;
    // 多余行清零 letterSpace
    for (int i = result.lineCount; i < MAX_PAGE_LINES; i++) {
        result.lineLetterSpace[i] = 0;
    }

    return result;
}

// ============================================================================
// 单页缓存与预取（严格 O(1)，与文件大小/章长无关）
// ============================================================================
namespace {
    constexpr uint32_t BACK_PROBE_WINDOW = 12288;  // > MAX_OUT_TEXT_LEN(8192)，保证有界前探

    // 将 probe 向上对齐到行首（'\n' 之后），且不低于 lower
    uint32_t alignToLineStart(File& f, uint32_t probe, uint32_t lower) {
        if (probe <= lower) return lower;
        uint8_t tmp[512];
        uint32_t hi = probe;
        while (hi > lower) {
            uint32_t start = (hi - lower > sizeof(tmp)) ? (hi - sizeof(tmp)) : lower;
            if (!f.seek(start)) return lower;
            size_t n = f.read(tmp, hi - start);
            if (n == 0) return lower;
            for (size_t i = n; i > 0; i--) {
                if (tmp[i - 1] == '\n') return start + (uint32_t)i;
            }
            hi = start;
        }
        return lower;
    }
}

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

// 索引热挂载后同步章节编号空间（虚拟分段 → 真实章节）
void Reader::syncIndex() {
    chapterMgr.getIndexStatus();
    uint32_t ep = chapterMgr.getIndexEpoch();
    if (ep == lastIndexEpoch) return;
    lastIndexEpoch = ep;
    if (chapterMgr.getCount() > 0) {
        currentChapter = chapterMgr.getCurrentIndex(currentOffset);
    }
    prevBatch.clear();
    hasNextCache = false;
}

bool Reader::preparePage(uint32_t chapterIdx, uint32_t startOffset, bool indent,
                         uint32_t endOffset, CachedPage& out) {
    out = CachedPage();
    if (startOffset >= fileSize) return false;
    if (endOffset > 0 && startOffset >= endOffset) {
        out.startOffset = startOffset;
        out.endOffset = startOffset;
        out.chapterIndex = chapterIdx;
        return true;
    }
    PageLayoutResult r = layoutPage(startOffset, indent, endOffset);
    out.text = std::move(r.text);
    out.startOffset = startOffset;
    out.endOffset = r.nextOffset;
    out.chapterIndex = chapterIdx;
    out.lineCount = r.lineCount;
    out.nextPageIndent = r.nextPageIndent;
    memcpy(out.lineLetterSpace, r.lineLetterSpace, sizeof(out.lineLetterSpace));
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
        if (preparePage(nc, start, true, chapterEndOf(nc), nextPageCache)) hasNextCache = true;
    } else {
        if (preparePage(currentChapter, nextOff, curPage.nextPageIndent,
                        cEnd, nextPageCache)) hasNextCache = true;
    }
}

bool Reader::loadPageAtChapter(uint32_t chapterIdx, uint32_t offset, bool indent) {
    uint32_t cnt = chapterMgr.getCount();
    if (cnt == 0 || chapterIdx >= cnt) return false;
    uint32_t cStart = chapterStartOf(chapterIdx);
    uint32_t cEnd = chapterEndOf(chapterIdx);
    if (offset < cStart || offset >= fileSize) offset = cStart;
    if (offset >= cEnd) {
        // 零长度章节：空占位页，下一页直接跨到下一章
        curPage = CachedPage();
        curPage.startOffset = cStart;
        curPage.endOffset = cEnd;
        curPage.chapterIndex = chapterIdx;
        currentChapter = chapterIdx;
        currentOffset = cStart;
        prevBatch.clear();
        hasNextCache = false;
        prefetchForward();
        return true;
    }
    CachedPage page;
    if (!preparePage(chapterIdx, offset, indent, cEnd, page)) return false;
    curPage = std::move(page);
    currentChapter = chapterIdx;
    currentOffset = curPage.startOffset;
    prevBatch.clear();
    hasNextCache = false;
    prefetchForward();
    return true;
}

// 有界反向探测：从当前页起点往前最多 BACK_PROBE_WINDOW 字节对齐到行首，
// 正向重排至当前页起点，把沿途所有页压入 prevBatch（最多数页，读取量恒定）。
bool Reader::fillPrevBatch() {
    prevBatch.clear();
    uint32_t cStart = chapterStartOf(currentChapter);
    uint32_t target = curPage.startOffset;
    uint32_t chIdx = currentChapter;
    uint32_t endLimit = target;
    uint32_t startLimit = cStart;
    if (target <= cStart) {
        if (currentChapter == 0) return false;
        chIdx = currentChapter - 1;
        endLimit = cStart;
        startLimit = chapterStartOf(chIdx);
    }
    uint32_t probe = (endLimit > BACK_PROBE_WINDOW) ? (endLimit - BACK_PROBE_WINDOW) : startLimit;
    if (probe < startLimit) probe = startLimit;
    probe = alignToLineStart(file, probe, startLimit);
    if (probe >= endLimit) return false;

    uint32_t pos = probe;
    while (pos < endLimit) {
        CachedPage tmp;
        if (!preparePage(chIdx, pos, pos == startLimit, endLimit, tmp)) break;
        if (tmp.endOffset <= pos) break;
        if (tmp.endOffset <= target) prevBatch.push_back(std::move(tmp));
        if (tmp.endOffset >= target) break;
        pos = tmp.endOffset;
    }
    return !prevBatch.empty();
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
    if (pageLines > MAX_PAGE_LINES) pageLines = MAX_PAGE_LINES;
    BKLOG("open: START '%s' pageLines=%d fontLH=%d", path.c_str(), pageLines, fontLineHeight);

    file = SD_MMC.open(path.c_str(), FILE_READ);
    if (!file) { BKLOG("open: SD open FAILED"); return false; }
    fileSize = file.size();
    filePath = path;
    BKLOG("open: fileSize=%lu", fileSize);

    if (!SD_MMC.exists("/cache")) SD_MMC.mkdir("/cache");
    chapterMgr.bind(&file, filePath, fileSize);
    chapterMgr.attachOrStartIndex();   // O(1) 指纹 + 挂载索引或启动后台 + 虚拟分段
    if (progressCb) progressCb(1, 1);

    uint32_t savedOffset = loadProgress();
    if (savedOffset >= fileSize) savedOffset = 0;
    uint32_t ch = chapterMgr.getCurrentIndex(savedOffset);
    uint32_t chStart = chapterStartOf(ch);
    if (!loadPageAtChapter(ch, savedOffset, savedOffset == chStart)) {
        BKLOG("open: loadPageAtChapter FAILED");
        chapterMgr.unbind();
        file.close();
        filePath = "";
        fileSize = 0;
        return false;
    }
    currentPageInChapter = 0;
    lastSaveTime = millis();
    lastSavedOffset = currentOffset;
    lastIndexEpoch = chapterMgr.getIndexEpoch();
    BKLOG("open: DONE ch=%u/%u offset=%lu", ch, chapterMgr.getCount(), currentOffset);
    return true;
}

void Reader::close() {
    if (file) {
        file.close();
        saveProgress();
    }
    chapterMgr.unbind();
    curPage = CachedPage();
    nextPageCache = CachedPage();
    hasNextCache = false;
    prevBatch.clear();
    filePath = "";
    fileSize = 0;
    currentOffset = 0;
    currentChapter = 0;
    currentPageInChapter = 0;
    lastSavedOffset = 0;
    font = nullptr;
}

// ========== 翻页（单页窗口 + 有界前探） ==========

bool Reader::nextPage() {
    if (!file) return false;
    syncIndex();
    if (hasNextCache) {
        if (prevBatch.size() >= 16) prevBatch.erase(prevBatch.begin());
        prevBatch.push_back(std::move(curPage));
        curPage = std::move(nextPageCache);
        hasNextCache = false;
    } else {
        uint32_t nextOff = curPage.endOffset;
        if (nextOff >= chapterEndOf(currentChapter)) {
            uint32_t nextCh = currentChapter + 1;
            if (nextCh >= chapterMgr.getCount()) return false;
            if (!loadPageAtChapter(nextCh, chapterStartOf(nextCh), true)) return false;
            currentPageInChapter = 0;
            maybeAutoSave();
            return true;
        }
        CachedPage page;
        if (!preparePage(currentChapter, nextOff, curPage.nextPageIndent,
                         chapterEndOf(currentChapter), page)) return false;
        if (prevBatch.size() >= 16) prevBatch.erase(prevBatch.begin());
        prevBatch.push_back(std::move(curPage));
        curPage = std::move(page);
        prefetchForward();
    }
    currentChapter = curPage.chapterIndex;
    currentOffset = curPage.startOffset;
    currentPageInChapter++;
    maybeAutoSave();
    return true;
}

bool Reader::prevPage() {
    if (!file) return false;
    syncIndex();
    if (prevBatch.empty() && !fillPrevBatch()) return false;
    nextPageCache = std::move(curPage);
    hasNextCache = true;
    curPage = std::move(prevBatch.back());
    prevBatch.pop_back();
    currentChapter = curPage.chapterIndex;
    currentOffset = curPage.startOffset;
    if (currentPageInChapter > 0) currentPageInChapter--;
    maybeAutoSave();
    return true;
}

// ========== 跳转（O(1) 定长索引 + 单页排版） ==========

bool Reader::jumpToOffset(uint32_t byteOffset) {
    if (!file || byteOffset >= fileSize) return false;
    syncIndex();
    uint32_t ch = chapterMgr.getCurrentIndex(byteOffset);
    uint32_t chStart = chapterStartOf(ch);
    if (!loadPageAtChapter(ch, byteOffset, byteOffset == chStart)) return false;
    currentPageInChapter = 0;
    maybeAutoSave();
    return true;
}

bool Reader::jumpToChapter(uint32_t chapterIndex) {
    if (!file) return false;
    syncIndex();
    if (chapterIndex >= chapterMgr.getCount()) return false;
    if (!loadPageAtChapter(chapterIndex, chapterStartOf(chapterIndex), true)) return false;
    currentPageInChapter = 0;
    maybeAutoSave();
    return true;
}

// ========== 进度持久化 ==========

void Reader::saveProgress() {
    if (filePath.isEmpty()) return;
    uint32_t off = currentOffset;
    File f = SD_MMC.open(offsetPath(), FILE_WRITE);
    if (f) {
        if (f.write((uint8_t*)&off, 4) == 4) {
            f.flush();
            f.close();
        } else {
            f.close();
            SD_MMC.remove(offsetPath());
        }
    }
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
    File f = SD_MMC.open(offsetPath(), FILE_READ);
    if (!f) return 0;
    uint32_t off = 0;
    if (f.read((uint8_t*)&off, 4) != 4) off = 0;
    f.close();
    return (off < fileSize) ? off : 0;
}

String Reader::cacheDirPath() const {
    if (filePath.isEmpty()) return "";
    return "/cache/" + Reader::getBookBaseName(filePath) + "/";
}

String Reader::offsetPath() const {
    return cacheDirPath() + "progress.offset";
}

void Reader::removeCacheByBookPath(const String& bookPath) {
    String dir = "/cache/" + Reader::getBookBaseName(bookPath) + "/";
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
