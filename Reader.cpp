#include "Reader.h"
#include "user_config.h"
#include "esp_task_wdt.h"
#include <utility>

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
// MAX_PAGE_LINES_VAL 已移除：直接使用 Reader.h 中的 MAX_PAGE_LINES（自动计算）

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

    // 组合附加符号（U+0300-U+036F 等）不拉回：
    // 组合符号本身宽度为 0，会附加到前一字形渲染（如 e + U+0301 = é）。
    // 若拉回组合符号，下一行行首会孤立出现组合符号（无基字可附加，渲染为方块）。
    // 保持组合符号在当前行末，附加到前一字形是唯一正确的处理。
    auto isCombiningChar = [](uint32_t c) {
        return (c >= 0x0300 && c <= 0x036F) ||
               (c >= 0x1AB0 && c <= 0x1AFF) ||
               (c >= 0x1DC0 && c <= 0x1DFF) ||
               (c >= 0x20D0 && c <= 0x20FF) ||
               (c >= 0xFE20 && c <= 0xFE2F);
    };
    if (isCombiningChar(code)) {
        pulledByteLen = 0;
        return 0;
    }

    // 行尾禁则字符不拉回
    if (isLineEndProhibited(code)) {
        pulledByteLen = 0;
        return 0;
    }

    uint16_t cw = getCharWidth(code, font);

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
    int space = remaining / gaps;
    // uint8_t 溢出保护：remaining 很大且 gaps=1 时 space 可能 > 255，
    // 被截断后会导致两端对齐行宽超过 maxWidth（内容被 CLIP 裁剪）
    if (space > 255) space = 255;
    return (uint8_t)space;
}

// ========== 构造/析构 ==========

Reader::Reader()
    : font(nullptr), maxLineWidth(0), maxPageHeight(0),
      fileSize(0), currentOffset(0) {
}

Reader::~Reader() { close(); }

// ========== LVGL 字符宽度查询（uint16_t，含 box_w 回退） ==========

uint16_t Reader::getCharWidth(uint32_t code, const lv_font_t *f) const {
    // 字体无效时的回退：基于已知的 fontLineHeight 估算
    if (!f) {
        int est = (fontLineHeight > 0) ? (fontLineHeight / 2) : FONT_FALLBACK_CHAR_WIDTH;
        return (code < 0x80) ? (est / 2) : est;
    }

    // 一律查询字体获取真实 glyph 宽度，不做 ASCII 快速路径
    // 否则特殊字符（如 \ | ~ @ 等）可能宽度不同，导致行宽计算偏差、末字被裁
    lv_font_glyph_dsc_t dsc;
    if (lv_font_get_glyph_dsc(f, &dsc, code, 0)) {
        uint16_t adv  = dsc.adv_w;
        uint16_t boxW = dsc.box_w;
        uint16_t w = (adv > boxW) ? adv : boxW;
        if (w > 0) return w;
    }
    // 字体中缺失的字形回退值：基于字体行高估算（适配任意字体）
    // CJK 字符通常约为行高的一半，ASCII 约为行高的 1/4
    int est = (f->line_height > 0) ? (f->line_height / 2) : FONT_FALLBACK_CHAR_WIDTH;
    return (code < 0x80) ? (est / 2) : est;
}

// 缩进字符串（2 个 U+3000 全角空格）的实际像素宽度
// 运行时从字体测量，消除对 "14px × 2" 的硬编码假设，适配任意字体
int Reader::getIndentWidth() const {
    const uint32_t IDEOGRAPHIC_SPACE = 0x3000;
    int single = getCharWidth(IDEOGRAPHIC_SPACE, font);
    if (single <= 0) single = (font && font->line_height > 0) ? (font->line_height / 2) : FONT_FALLBACK_CHAR_WIDTH;
    return single * 2;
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

    const int effectiveMaxWidth = maxLineWidth - getSafetyMargin();
    // effectiveMaxWidth 下限保护：极端小屏幕或大安全余量时可能 ≤ 0，
    // 此时排版逻辑无法正常工作（所有字符都会"溢出"）。保证至少 1px 避免除零和逻辑死循环
    const int safeMaxWidth = (effectiveMaxWidth > 0) ? effectiveMaxWidth : 1;

    // 全角空格缩进（U+3000 × 2，UTF-8 编码）
    // INDENT_STR 固定，但宽度运行时从字体测量，消除对 "14px × 2" 的硬编码假设
    static const char INDENT_STR[] = "\xE3\x80\x80\xE3\x80\x80";
    static const int  INDENT_CHARS = 2;
    const int INDENT_WIDTH = getIndentWidth();  // 运行时测量，适配任意字体
    // 超大字体下 INDENT_WIDTH 可能超过 safeMaxWidth，此时缩进行会溢出 label。
    // 降级：当缩进宽度超过可用宽度的 2/3 时，减少为 1 个全角空格；超过可用宽度则不缩进。
    // 这保证缩进后仍留有空间容纳至少 1 个字符，避免整行被缩进占满后触发 LONG_DOT
    int actualIndentWidth = INDENT_WIDTH;
    int actualIndentChars = INDENT_CHARS;
    const char* actualIndentStr = INDENT_STR;
    static const char SINGLE_INDENT[] = "\xE3\x80\x80";
    if (INDENT_WIDTH > safeMaxWidth) {
        // 双空格缩进已超宽：尝试单空格
        int half = getCharWidth(0x3000, font);
        if (half > 0 && half <= safeMaxWidth) {
            actualIndentStr = SINGLE_INDENT;
            actualIndentWidth = half;
            actualIndentChars = 1;
        } else {
            // 单空格也超宽：完全跳过缩进（降级，保证内容可见优先于排版美观）
            actualIndentStr = "";
            actualIndentWidth = 0;
            actualIndentChars = 0;
        }
    }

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
                // 必须用 safeMaxWidth（与布局限宽一致），否则两端对齐后
                // 实际渲染宽度可能超过 label 宽度，导致 LVGL CLIP 截断内容
                result.lineLetterSpace[lineIdx] = calcLetterSpace(
                    linePixelWidth, lineCharCount, safeMaxWidth, true);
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

            // ---- 新段落首行缩进注入 ----
            if (paraState == AT_BLANK) {
                // 保存注入缩进前的状态：用于跨 buffer 边界回滚
                // 当 U+3000 全角空格的 0xE3 字节落在 buffer 末尾时（p + 2 >= end），
                // 跳过条件会失败退出 while 循环，但下一轮 layoutPage 调用时 paraState 已变为 IN_PARA，
                // 剩余的 0x80 0x80 续字节会被当作无效 UTF-8 替换为 U+FFFD（缩进丢失 + 字符损坏）
                // 修复方案：检测到边界场景时撤销已注入的缩进，退回段首位置，
                // 让外层 while 重新读 buffer（新 buffer 从段首开始，包含完整 U+3000）
                int outTextLenBeforeIndent = outText.length();   // 注入缩进前的 outText 长度
                uint32_t paraStartPos = localPos;                 // 段首字节位置

                if (actualIndentWidth > 0) {
                    outText += actualIndentStr;
                    linePixelWidth = actualIndentWidth;
                    lineCharCount  = actualIndentChars;
                } else {
                    linePixelWidth = 0;
                    lineCharCount = 0;
                }
                lineStartPos   = outText.length();
                paraState = IN_PARA;

                // 跳过源文件中已有的段首缩进（空格、全角空格），避免二次叠加
                while (p < end) {
                    if (*p == ' ' || *p == '\t') {
                        p++; localPos++;
                    } else if ((uint8_t)*p == 0xE3 && p + 2 < end &&
                               (uint8_t)p[1] == 0x80 && (uint8_t)p[2] == 0x80) {
                        p += 3; localPos += 3;  // U+3000 全角空格
                    } else {
                        break;
                    }
                }
                // 检测不完整的 U+3000（0xE3 落在 buffer 末尾，后续 0x80 0x80 未读入）
                // 实际 bug：p < end，p 指向 0xE3，p + 2 >= end → while 因 p+2<end 失败而 break
                //   原 if (p >= end) 检查不触发（p < end），0xE3 落入 UTF-8 解码
                //   pos = localPos → 下 buffer 从 0xE3 开始，但 paraState 已 = IN_PARA
                //   源 U+3000 被当作普通字符，行首多 1 个全角空格
                // 修复：检测 p < end && *p == 0xE3 && p + 2 >= end 时回滚
                // 注意：p == end 时不读 *p（越界），且不可能是 0xE3 边界
                //   （若是完整 U+3000，while 已跳过；p==end 说明全是 ASCII 空白）
                if (p < end && (uint8_t)*p == 0xE3 && p + 2 >= end &&
                    fileSize - paraStartPos >= 3) {
                    outText = outText.substring(0, outTextLenBeforeIndent);
                    linePixelWidth = 0;
                    lineCharCount = 0;
                    lineStartPos = outText.length();
                    paraState = AT_BLANK;
                    localPos = paraStartPos;
                    break;
                }
                if (p >= end) {
                    pos = localPos;
                    break;
                }
                // p < end 且非不完整 U+3000：落入下方 UTF-8 解码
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

            uint16_t cw = getCharWidth(charCode, font);

            // ---- 零宽字符处理 ----
            // 区分两类零宽字符：
            //   1. 组合附加符号（U+0300-U+036F 等）：必须附加到前一字形渲染，
            //      静默跳过会丢失重音/声调等视觉信息（如 é = e + U+0301）
            //   2. 真正的零宽字符（ZWJ/ZWNJ/BOM/零宽空格）：可安全跳过
            if (cw == 0) {
                bool isCombining =
                    (charCode >= 0x0300 && charCode <= 0x036F) ||  // Combining Diacritical Marks
                    (charCode >= 0x1AB0 && charCode <= 0x1AFF) ||  // Extended
                    (charCode >= 0x1DC0 && charCode <= 0x1DFF) ||  // Supplement
                    (charCode >= 0x20D0 && charCode <= 0x20FF) ||  // for Symbols
                    (charCode >= 0xFE20 && charCode <= 0xFE2F);    // Half Marks

                // 仅当当前行已有字符时才附加，避免组合字符出现在行首
                // （行首组合字符无前一字形可附加，丢弃是唯一合理降级）
                if (isCombining && lineCharCount > 0) {
                    // 追加到 outText 让 LVGL 附加到前一字形渲染，
                    // 不增加 linePixelWidth 和 lineCharCount（宽度为 0）
                    for (int i = 0; i < clen; i++) outText += (char)p[i];
                }
                // 其他零宽字符或行首组合字符：静默跳过
                p += clen;
                localPos += clen;
                continue;
            }

            // ---- 换行判定（含避头尾 pull-back） ----
            // 用 safeMaxWidth 保证极端小屏幕下也不会除零或死循环
            if (linePixelWidth + cw > safeMaxWidth && linePixelWidth > 0) {

                if (isLineStartProhibited(charCode)) {
                    // 若已是末行，跳过拉回；否则被拉回的字符会因 pageFull 而丢失
                    if (lineIdx + 1 >= pageLines) {
                        result.lineLetterSpace[lineIdx] = calcLetterSpace(
                            linePixelWidth, lineCharCount, safeMaxWidth, false);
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
                            linePixelWidth, lineCharCount, safeMaxWidth, false);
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
                            linePixelWidth, lineCharCount, safeMaxWidth, false);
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
                    linePixelWidth, lineCharCount, safeMaxWidth, false);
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
            // 末行：与布局限宽保持一致（safeMaxWidth），
            // 避免两端对齐后超出 label 宽度导致 CLIP 截断
            // lineIdx < pageLines 保护：pageFull break 路径中行已结算但 linePixelWidth
            // 未清零，此处避免重复结算 + lineLetterSpace[pageLines] 越界写入
            result.lineLetterSpace[lineIdx] = calcLetterSpace(
                linePixelWidth, lineCharCount, safeMaxWidth, true);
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

// ========== 三章内存缓存 ==========

void Reader::releaseChapterCache(int slot) {
    if (slot < 0 || slot > 2) return;
    chTextCache[slot].pages.clear();
    std::vector<CachedPage, PSRAMAllocator<CachedPage>>().swap(chTextCache[slot].pages);
    chTextCache[slot].valid = false;
    chTextCache[slot].chapterIndex = 0;
}

void Reader::releaseAllChapterCaches() {
    for (int i = 0; i < 3; i++) releaseChapterCache(i);
    preRenderBuf.pages.clear();
    std::vector<CachedPage, PSRAMAllocator<CachedPage>>().swap(preRenderBuf.pages);
    preRenderBuf.valid = false;
    cachedChapterCenter = -1;
    currentPageInChapter = 0;
}

int Reader::renderChapterToCache(int slot, uint32_t chapterIndex) {
    if (slot < 0 || slot > 2) return 0;
    releaseChapterCache(slot);

    // PSRAM 余量预检：pages.push_back 在 OOM 时是 UB（PSRAMAllocator 返回 nullptr，
    // std::vector::push_back 不处理 nullptr 分配器返回值）
    // 参考 ChapterManager::loadToPSRAM 的预检模式
    if (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < PSRAM_HEADROOM_BYTES) {
        BKLOG("renderChapterToCache: PSRAM low, skipping ch=%lu", chapterIndex);
        return 0;
    }

    uint32_t totalCh = chapterMgr.getCount();
    if (chapterIndex >= totalCh) { BKLOG("renderChapterToCache: ch=%lu >= totalCh=%lu", chapterIndex, totalCh); return 0; }

    ChapterManager::ChapterInfo info = chapterMgr.getInfo(chapterIndex);
    uint32_t startOff = info.offset;
    uint32_t endOff;
    if (chapterIndex + 1 < totalCh) {
        endOff = chapterMgr.getInfo(chapterIndex + 1).offset;
    } else {
        endOff = fileSize;
    }
    BKLOG("renderChapterToCache: slot=%d ch=%lu off[%lu,%lu) title='%s'",
          slot, chapterIndex, startOff, endOff, info.title.c_str());

    if (startOff >= endOff || startOff >= fileSize) {
        BKLOG("renderChapterToCache: INVALID range startOff=%lu endOff=%lu fileSize=%lu",
              startOff, endOff, fileSize);
        // 零长度章节（相邻标题无正文）：创建空占位页并标记 valid，
        // 让翻页能跳过此空章到达下一章，避免用户卡死在上一章末页
        chTextCache[slot].chapterIndex = chapterIndex;
        CachedPage emptyPage;
        emptyPage.text = "";
        emptyPage.startOffset = startOff;
        emptyPage.lineCount = 1;
        memset(emptyPage.lineLetterSpace, 0, sizeof(emptyPage.lineLetterSpace));
        chTextCache[slot].pages.push_back(std::move(emptyPage));
        chTextCache[slot].valid = true;
        return chTextCache[slot].pages.size();
    }

    chTextCache[slot].chapterIndex = chapterIndex;
    chTextCache[slot].pages.clear();

    // ===== SD 卡二级缓存查找 =====
    // 命中则跳过 layoutPage 直接反序列化，避免重复排版计算（切章速度提升 5-10x）
    // 未命中则正常 layoutPage 渲染，渲染完成后序列化写入 SD 缓存
    if (sdCacheReady && sdCacheBuf) {
        size_t dataLen = 0;
        if (sdCache.findChapter(bookHash, chapterIndex, sdCacheBuf,
                                ReaderCache::SLOT_SIZE, dataLen)) {
            BKLOG("renderChapterToCache: SD cache HIT ch=%lu len=%u",
                  chapterIndex, (unsigned)dataLen);
            if (deserializeChapter(chTextCache[slot], sdCacheBuf, dataLen)) {
                RDLOG("renderChapterToCache: SD cache loaded slot=%d ch=%u pages=%u",
                      slot, chapterIndex, (unsigned)chTextCache[slot].pages.size());
                return chTextCache[slot].pages.size();
            } else {
                BKLOG("renderChapterToCache: SD cache deserialize FAILED ch=%lu, fallback to layoutPage",
                      chapterIndex);
                chTextCache[slot].pages.clear();
            }
        }
    }

    uint32_t currentPos = startOff;
    bool needIndent = true;
    while (currentPos < endOff) {
        PageLayoutResult result = layoutPage(currentPos, needIndent, endOff);
        needIndent = result.nextPageIndent;
        // 空文本+未推进：layoutPage 失败（如 EOF），退出避免无限循环
        if (result.text.isEmpty() && result.nextOffset <= currentPos) break;
        // 布局未推进（如纯空白页且 nextOffset 未变）：强制推进 1 字节防止无限循环
        if (result.nextOffset <= currentPos) {
            currentPos = currentPos + 1;
            continue;
        }

        // 跳过纯空白页（只剩 \n），避免章间出现空白页
        bool hasContent = false;
        for (int i = 0; i < result.text.length(); i++) {
            if (result.text[i] != '\n') { hasContent = true; break; }
        }
        if (!hasContent) { currentPos = result.nextOffset; continue; }

        CachedPage page;
        page.text = std::move(result.text);
        page.startOffset = currentPos;
        page.lineCount = result.lineCount;
        memcpy(page.lineLetterSpace, result.lineLetterSpace, sizeof(page.lineLetterSpace));
        chTextCache[slot].pages.push_back(std::move(page));

        currentPos = result.nextOffset;
        if (currentPos >= endOff) break;

        vTaskDelay(0);
    }

    if (chTextCache[slot].pages.empty()) {
        CachedPage emptyPage;
        emptyPage.text = "";
        emptyPage.startOffset = startOff;
        emptyPage.lineCount = 1;
        memset(emptyPage.lineLetterSpace, 0, sizeof(emptyPage.lineLetterSpace));
        chTextCache[slot].pages.push_back(std::move(emptyPage));
    }

    chTextCache[slot].valid = true;

    // ---- 写入 SD 卡二级缓存（关键修复：原代码漏调 storeChapter，缓存永远不填充）----
    // 仅当本次为 layoutPage 实际渲染（非 SD 缓存命中）且非空占位页时才写入。
    // 缓存命中路径在上方已 return，不会到达此处。
    // 失败不致命：仅记录日志，不影响当前章节阅读。
    if (sdCacheReady && sdCacheBuf && !chTextCache[slot].pages.empty()) {
        size_t serLen = serializeChapter(chTextCache[slot], sdCacheBuf,
                                          ReaderCache::SLOT_SIZE);
        if (serLen > 0 && serLen <= ReaderCache::MAX_DATA_LEN) {
            if (!sdCache.storeChapter(bookHash, chapterIndex, sdCacheBuf, serLen)) {
                BKLOG("renderChapterToCache: SD storeChapter FAILED ch=%lu (non-critical)",
                      chapterIndex);
            } else {
                RDLOG("renderChapterToCache: SD stored ch=%u len=%u",
                      chapterIndex, (unsigned)serLen);
            }
        } else if (serLen == 0 && !chTextCache[slot].pages.empty()) {
            // 序列化失败：通常因章节过大超过 SLOT_SIZE（极端罕见）
            // 仅记录不报错，PSRAM 三章缓存仍正常工作
            BKLOG("renderChapterToCache: serialize failed/skip ch=%lu pages=%u (chapter too large?)",
                  chapterIndex, (unsigned)chTextCache[slot].pages.size());
        }
    }

    RDLOG("renderChapterToCache: slot=%d ch=%u pages=%u", slot, chapterIndex,
          (unsigned)chTextCache[slot].pages.size());
    return chTextCache[slot].pages.size();
}

// 渲染到预渲染暂存区
int Reader::renderToPreBuffer(uint32_t chapterIndex) {
    preRenderBuf.pages.clear();
    std::vector<CachedPage, PSRAMAllocator<CachedPage>>().swap(preRenderBuf.pages);
    preRenderBuf.valid = false;
    preRenderBuf.chapterIndex = chapterIndex;

    // PSRAM 余量预检（同 renderChapterToCache）
    if (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < PSRAM_HEADROOM_BYTES) {
        BKLOG("renderToPreBuffer: PSRAM low, skipping ch=%lu", chapterIndex);
        return 0;
    }

    uint32_t totalCh = chapterMgr.getCount();
    if (chapterIndex >= totalCh) return 0;

    ChapterManager::ChapterInfo info = chapterMgr.getInfo(chapterIndex);
    uint32_t startOff = info.offset;
    uint32_t endOff;
    if (chapterIndex + 1 < totalCh) {
        endOff = chapterMgr.getInfo(chapterIndex + 1).offset;
    } else {
        endOff = fileSize;
    }
    if (startOff >= endOff || startOff >= fileSize) {
        // 零长度章节：创建空占位页（同 renderChapterToCache 处理）
        CachedPage emptyPage;
        emptyPage.text = "";
        emptyPage.startOffset = startOff;
        emptyPage.lineCount = 1;
        memset(emptyPage.lineLetterSpace, 0, sizeof(emptyPage.lineLetterSpace));
        preRenderBuf.pages.push_back(std::move(emptyPage));
        preRenderBuf.valid = true;
        return preRenderBuf.pages.size();
    }

    uint32_t currentPos = startOff;
    bool needIndent = true;
    while (currentPos < endOff) {
        PageLayoutResult result = layoutPage(currentPos, needIndent, endOff);
        needIndent = result.nextPageIndent;
        if (result.text.isEmpty() && result.nextOffset <= currentPos) break;
        // 布局未推进（极少见但可能发生在空内容文件上）：强制推进 1 字节防止无限循环
        if (result.nextOffset <= currentPos) {
            currentPos = currentPos + 1;
            continue;
        }

        bool hasContent = false;
        for (int i = 0; i < result.text.length(); i++) {
            if (result.text[i] != '\n') { hasContent = true; break; }
        }
        if (!hasContent) { currentPos = result.nextOffset; continue; }

        CachedPage page;
        page.text = std::move(result.text);
        page.startOffset = currentPos;
        page.lineCount = result.lineCount;
        memcpy(page.lineLetterSpace, result.lineLetterSpace, sizeof(page.lineLetterSpace));
        preRenderBuf.pages.push_back(std::move(page));

        currentPos = result.nextOffset;
        if (currentPos >= endOff) break;
        vTaskDelay(0);
    }

    if (preRenderBuf.pages.empty()) {
        CachedPage emptyPage;
        emptyPage.text = "";
        emptyPage.startOffset = startOff;
        emptyPage.lineCount = 1;
        memset(emptyPage.lineLetterSpace, 0, sizeof(emptyPage.lineLetterSpace));
        preRenderBuf.pages.push_back(std::move(emptyPage));
    }

    preRenderBuf.valid = true;
    return preRenderBuf.pages.size();
}

void Reader::initChapterCache(uint32_t centerIdx) {
    BKLOG("initChapterCache: centerIdx=%lu", centerIdx);
    releaseAllChapterCaches();

    uint32_t totalCh = chapterMgr.getCount();
    BKLOG("initChapterCache: totalCh=%lu", totalCh);
    if (totalCh == 0) {
        chTextCache[1].chapterIndex = 0;
        chTextCache[1].pages.clear();
        CachedPage page;
        page.text = "";
        page.startOffset = 0;
        page.lineCount = 1;
        memset(page.lineLetterSpace, 0, sizeof(page.lineLetterSpace));
        chTextCache[1].pages.push_back(std::move(page));
        chTextCache[1].valid = true;
        cachedChapterCenter = 0;
        currentPageInChapter = 0;
        BKLOG("initChapterCache: totalCh=0 -> empty page");
        return;
    }

    if (centerIdx >= totalCh) centerIdx = totalCh - 1;

    // 三章缓存：[0]=前, [1]=当前, [2]=后
    int r1 = renderChapterToCache(1, centerIdx);
    BKLOG("initChapterCache: render[1] ch=%lu -> %d pages=%u",
          centerIdx, r1, chTextCache[1].pages.size());
    cachedChapterCenter = centerIdx;

    if (centerIdx > 0) {
        int r0 = renderChapterToCache(0, centerIdx - 1);
        BKLOG("initChapterCache: render[0] ch=%lu -> %d", centerIdx - 1, r0);
    }
    if (centerIdx + 1 < totalCh) {
        int r2 = renderChapterToCache(2, centerIdx + 1);
        BKLOG("initChapterCache: render[2] ch=%lu -> %d", centerIdx + 1, r2);
    }
}

void Reader::shiftCacheForward() {
    uint32_t totalCh = chapterMgr.getCount();

    releaseChapterCache(0);
    chTextCache[0] = std::move(chTextCache[1]);
    chTextCache[1] = std::move(chTextCache[2]);

    // 优先使用预渲染暂存区
    if (preRenderBuf.valid && preRenderBuf.chapterIndex == (uint32_t)(cachedChapterCenter + 2)) {
        chTextCache[2] = std::move(preRenderBuf);
        preRenderBuf.valid = false;
        preRenderBuf.pages.clear();
    } else {
        chTextCache[2].valid = false;
        chTextCache[2].pages.clear();
        if ((uint32_t)(cachedChapterCenter + 1) < totalCh) {
            renderChapterToCache(2, (uint32_t)(cachedChapterCenter + 1));
        }
    }

    cachedChapterCenter++;
}

void Reader::shiftCacheBackward() {
    releaseChapterCache(2);
    chTextCache[2] = std::move(chTextCache[1]);
    chTextCache[1] = std::move(chTextCache[0]);

    // 优先使用预渲染暂存区
    if (preRenderBuf.valid && preRenderBuf.chapterIndex == (uint32_t)(cachedChapterCenter - 2)) {
        chTextCache[0] = std::move(preRenderBuf);
        preRenderBuf.valid = false;
        preRenderBuf.pages.clear();
    } else {
        chTextCache[0].valid = false;
        chTextCache[0].pages.clear();
        if (cachedChapterCenter > 0) {
            renderChapterToCache(0, (uint32_t)(cachedChapterCenter - 1));
        }
    }

    cachedChapterCenter--;
}

int32_t Reader::findPageByOffset(int slot, uint32_t byteOffset) {
    if (slot < 0 || slot > 2 || !chTextCache[slot].valid) return -1;

    auto& pages = chTextCache[slot].pages;
    int32_t best = -1;
    for (size_t i = 0; i < pages.size(); i++) {
        if (pages[i].startOffset <= byteOffset) {
            best = (int32_t)i;
        } else {
            break;
        }
    }
    return best;
}

// ========== 获取当前页缓存数据 ==========

const CachedPage* Reader::getCurrentCachedPage() const {
    if (cachedChapterCenter < 0) { BKLOG("getCurrentCachedPage: cachedChapterCenter<0 -> NULL"); return nullptr; }
    int slot = 1;  // current chapter is always slot 1
    if (!chTextCache[slot].valid) { BKLOG("getCurrentCachedPage: slot1 invalid -> NULL"); return nullptr; }
    if (currentPageInChapter < 0 || (size_t)currentPageInChapter >= chTextCache[slot].pages.size()) {
        BKLOG("getCurrentCachedPage: out-of-range pageInCh=%d pages=%u -> NULL",
              currentPageInChapter, chTextCache[slot].pages.size());
        return nullptr;
    }
    return &chTextCache[slot].pages[currentPageInChapter];
}

// ========== 打开/关闭 ==========

bool Reader::open(const String &path, const lv_font_t *f,
                  int screenWidth, int screenHeight,
                  int leftMargin, int rightMargin, int topMargin, int bottomMargin,
                  std::function<void(int, int)> progressCb) {
    BKLOG("open: START path='%s' len=%d", path.c_str(), path.length());
    close();

    font = f;
    maxLineWidth = screenWidth - leftMargin - rightMargin;
    maxPageHeight = screenHeight - topMargin - bottomMargin;

    // ---- 运行时测量字体行高 + 计算可容纳行数 ----
    // 行高直接从 font->line_height 读取，无需手动配置
    // 字体无效时回退到 FONT_FALLBACK_LINE_HEIGHT（基于屏幕高度自动计算）
    if (font && font->line_height > 0) {
        fontLineHeight = font->line_height;
    } else {
        fontLineHeight = FONT_FALLBACK_LINE_HEIGHT;
    }
    // 除零保护：极端情况下保证至少为 1
    // 否则 maxPageHeight / fontLineHeight 会触发整数除零（UB，通常硬件异常）
    if (fontLineHeight < 1) fontLineHeight = 1;
    pageLines = maxPageHeight / fontLineHeight;
    if (pageLines < 1)  pageLines = 1;
    if (pageLines > MAX_PAGE_LINES) pageLines = MAX_PAGE_LINES;
    RDLOG("open: fontLineHeight=%d pageLines=%d (maxPageHeight=%d)",
          fontLineHeight, pageLines, maxPageHeight);

    BKLOG("open: SD_MMC.exists(path)=%d", SD_MMC.exists(path));
    file = SD_MMC.open(path, FILE_READ);
    if (!file) { BKLOG("open: SD open FAILED"); return false; }
    BKLOG("open: SD open OK");

    fileSize = file.size();
    filePath = path;
    BKLOG("open: fileSize=%lu", fileSize);

    String cacheDir = cacheDirPath();
    BKLOG("open: cacheDir='%s' exists=%d", cacheDir.c_str(), SD_MMC.exists(cacheDir));
    if (!SD_MMC.exists(cacheDir)) {
        bool mk = SD_MMC.mkdir(cacheDir);
        BKLOG("open: mkdir=%d existsNow=%d", mk, SD_MMC.exists(cacheDir));
    }

    chapterMgr.bind(&file, filePath, fileSize);

    bool twdtSubscribed = (esp_task_wdt_status(NULL) == ESP_OK);
    if (twdtSubscribed) esp_task_wdt_delete(NULL);

    bool cacheEx = chapterMgr.cacheExists();
    BKLOG("open: cacheExists=%d", cacheEx);
    if (!cacheEx) {
        RDLOG("open: building chapter cache...");
        if (progressCb) progressCb(0, 1);
        bool ok = chapterMgr.buildCache([&](int done, int total, int phase) {
            if (progressCb) progressCb(done, total);
        });
        BKLOG("open: buildCache=%d", ok);
        if (!ok) {
            RDLOG("open: chapter cache build FAILED");
            chapterMgr.unbind();
            file.close();
            filePath = "";
            fileSize = 0;
            if (twdtSubscribed) esp_task_wdt_add(NULL);
            return false;
        }
    }

    bool lps = chapterMgr.loadToPSRAM();
    BKLOG("open: loadToPSRAM=%d count=%u", lps, chapterMgr.getCount());
    if (!lps) {
        // PSRAM 加载失败：后续 initChapterCache 会反复读 SD（极慢）且可能再次失败，
        // 直接放弃打开，与 buildCache 失败路径一致
        RDLOG("open: loadToPSRAM failed, aborting");
        chapterMgr.unbind();
        file.close();
        filePath = "";
        fileSize = 0;
        if (twdtSubscribed) esp_task_wdt_add(NULL);
        return false;
    }

    if (twdtSubscribed) esp_task_wdt_add(NULL);

    uint32_t savedOffset = loadProgress();
    BKLOG("open: loadProgress offset=%lu", savedOffset);
    RDLOG("loaded progress offset=%lu (fileSize=%lu)", savedOffset, fileSize);
    if (savedOffset >= fileSize) savedOffset = 0;

    uint32_t totalCh = chapterMgr.getCount();
    uint32_t currentCh = 0;
    if (totalCh > 0) {
        currentCh = chapterMgr.getCurrentIndex(savedOffset);
        if (currentCh >= totalCh) currentCh = totalCh - 1;
    }
    BKLOG("open: totalCh=%u currentCh=%u", totalCh, currentCh);

    // 初始化 SD 卡二级缓存（单文件槽位 LRU，解决磨损/膨胀/碎片化）
    // 失败不致命：仅退化为 PSRAM 三章缓存（功能完整，仅切章稍慢）
    //
    // bookHash 混入屏幕/字体/边距配置指纹 + 文件大小：
    //   1. 固件升级换屏/换字体/换边距后，旧缓存页排版失效（行宽/页行数不同）。
    //      指纹变化 → hash 变化 → 旧 slot 不再匹配 → 缓存 miss → 重新排版。
    //   2. 用户删除书籍后上传同名新书（路径相同但内容不同），fileSize 变化 → 
    //      hash 变化 → 缓存 miss → 不会读到旧书的过期页面。
    //   避免"换屏/换书后看到错版排版"这种隐蔽 bug。
    {
        // 配置指纹：屏幕宽高/边距/字体行高/页行数/最大行宽 + 文件大小
        // 注意：不能用指针类型双关（uint16_t*/uint32_t* 指向 uint8_t[]），
        // 因为 uint32_t* 的索引计算可能超出 buffer 范围（如 p32[7] = offset 28 > 18）。
        // 用 memcpy 安全且无严格别名问题。
        uint8_t fp[18];
        uint16_t u16;
        u16 = (uint16_t)screenWidth;     memcpy(fp + 0,  &u16, 2);
        u16 = (uint16_t)screenHeight;    memcpy(fp + 2,  &u16, 2);
        fp[4] = (uint8_t)leftMargin;
        fp[5] = (uint8_t)rightMargin;
        fp[6] = (uint8_t)topMargin;
        fp[7] = (uint8_t)bottomMargin;
        u16 = (uint16_t)fontLineHeight; memcpy(fp + 8,  &u16, 2);
        u16 = (uint16_t)pageLines;       memcpy(fp + 10, &u16, 2);
        u16 = (uint16_t)maxLineWidth;    memcpy(fp + 12, &u16, 2);
        memcpy(fp + 14, &fileSize, 4);   // 14..17: file content fingerprint
        ReaderCache::computeBookHashEx(filePath, fp, sizeof(fp), bookHash);
    }
    if (!sdCacheReady) {
        if (sdCache.init()) {
            sdCacheReady = true;
            // 分配序列化/反序列化复用缓冲区（必须 >= SLOT_SIZE，否则缓存读写会溢出）
            // 优先 PSRAM（128KB），DRAM 回退仅在足够大时才使用
            sdCacheBuf = (uint8_t*)heap_caps_malloc(ReaderCache::SLOT_SIZE,
                                                     MALLOC_CAP_SPIRAM);
            if (!sdCacheBuf) {
                // PSRAM 不足：尝试从 DRAM 分配完整 128KB（罕见，但保证一致性）
                // 不再回退到 32KB 小缓冲区，否则 findChapter 传入 SLOT_SIZE 但实际只有 32KB
                // 会导致 buffer overflow（CVE 级安全问题）
                sdCacheBuf = (uint8_t*)malloc(ReaderCache::SLOT_SIZE);
            }
            if (!sdCacheBuf) {
                // 内存全失败：保留 sdCacheReady 但缓冲区为空，
                // findChapter/serializeChapter 会因 sdCacheBuf==nullptr 跳过
                BKLOG("open: sdCacheBuf alloc failed (%u bytes), SD cache degraded",
                      (unsigned)ReaderCache::SLOT_SIZE);
            }
            BKLOG("open: SD cache ready, buf=%p", sdCacheBuf);
        } else {
            BKLOG("open: SD cache init failed, fallback to PSRAM-only");
        }
    }

    initChapterCache(currentCh);

    if (!chTextCache[1].valid || chTextCache[1].pages.empty()) {
        // 章节缓存构建失败（通常 PSRAM 不足），无法阅读，中止打开
        BKLOG("open: chapter cache build FAILED (PSRAM low?), aborting");
        releaseAllChapterCaches();
        chapterMgr.unbind();
        file.close();
        filePath = "";
        fileSize = 0;
        return false;
    }

    {
        int32_t found = findPageByOffset(1, savedOffset);
        BKLOG("open: findPageByOffset=%d pages=%u", found, chTextCache[1].pages.size());
        if (found >= 0) {
            currentPageInChapter = found;
        } else {
            currentPageInChapter = 0;
        }
        currentOffset = chTextCache[1].pages[currentPageInChapter].startOffset;
    }

    RDLOG("open() done: ch=%u/%u pageInCh=%d offset=%lu",
          currentCh, totalCh, (int)currentPageInChapter, currentOffset);
    BKLOG("open: DONE offset=%lu", currentOffset);

    // 初始化定期自动保存状态（当前进度已从文件加载，无需立即写回）
    lastSaveTime = millis();
    lastSavedOffset = currentOffset;

    return true;
}

void Reader::close() {
    if (file) {
        file.close();       // 先关闭 txt 文件，避免 saveProgress 写 SD 时文件仍打开
        saveProgress();     // 再写进度文件（filePath / currentOffset 仍有效）
    }
    filePath = "";
    fileSize = 0;
    currentOffset = 0;
    lastSavedOffset = 0;   // 重置，避免跨书时 maybeAutoSave 误判"offset未变"
    font = nullptr;

    releaseAllChapterCaches();
    chapterMgr.unbind();

    // 关闭 SD 卡二级缓存：deinit 内部已调用 flush() 写入 LRU 计数器，
    // 关闭 "r+" 文件句柄（f_close 触发 f_sync 确保缓冲数据落盘）
    if (sdCacheReady) {
        sdCache.deinit();   // 内部：flush() + cacheFile.close() + initialized=false
        sdCacheReady = false;
    }
    if (sdCacheBuf) {
        free(sdCacheBuf);
        sdCacheBuf = nullptr;
    }
}

// ========== 翻页（内存缓存路径） ==========

bool Reader::nextPage() {
    if (!file || !chTextCache[1].valid || chTextCache[1].pages.empty()) return false;

    if (currentPageInChapter + 1 < (int32_t)chTextCache[1].pages.size()) {
        currentPageInChapter++;
        currentOffset = chTextCache[1].pages[currentPageInChapter].startOffset;

        // 距章尾 ≤ PRERENDER_THRESHOLD 页时，预渲染下下章到暂存区
        int remaining = (int32_t)chTextCache[1].pages.size() - currentPageInChapter - 1;
        if (remaining <= PRERENDER_THRESHOLD && !preRenderBuf.valid) {
            uint32_t totalCh = chapterMgr.getCount();
            if ((uint32_t)(cachedChapterCenter + 2) < totalCh) {
                renderToPreBuffer( (uint32_t)(cachedChapterCenter + 2));
            }
        }
        maybeAutoSave();
        return true;
    }

    if (!chTextCache[2].valid || chTextCache[2].pages.empty()) return false;

    shiftCacheForward();
    currentPageInChapter = 0;
    currentOffset = chTextCache[1].pages[0].startOffset;
    maybeAutoSave();
    return true;
}

bool Reader::prevPage() {
    if (!file || !chTextCache[1].valid || chTextCache[1].pages.empty()) return false;

    if (currentPageInChapter > 0) {
        currentPageInChapter--;
        currentOffset = chTextCache[1].pages[currentPageInChapter].startOffset;

        // 距章首 ≤ PRERENDER_THRESHOLD 页时，预渲染前前章到暂存区
        if (currentPageInChapter <= PRERENDER_THRESHOLD && !preRenderBuf.valid && cachedChapterCenter > 0) {
            if (cachedChapterCenter > 1) {
                renderToPreBuffer( (uint32_t)(cachedChapterCenter - 2));
            }
        }
        maybeAutoSave();
        return true;
    }

    if (!chTextCache[0].valid || chTextCache[0].pages.empty()) return false;

    shiftCacheBackward();
    currentPageInChapter = (int32_t)chTextCache[1].pages.size() - 1;
    currentOffset = chTextCache[1].pages[currentPageInChapter].startOffset;
    maybeAutoSave();
    return true;
}

// ========== 跳转 ==========

bool Reader::jumpToOffset(uint32_t byteOffset) {
    if (!file || byteOffset >= fileSize) return false;

    uint32_t totalCh = chapterMgr.getCount();
    if (totalCh == 0) return false;

    uint32_t targetCh = chapterMgr.getCurrentIndex(byteOffset);
    if (targetCh >= totalCh) targetCh = totalCh - 1;

    if (targetCh == (uint32_t)cachedChapterCenter) {
        int32_t found = findPageByOffset(1, byteOffset);
        if (found >= 0) {
            currentPageInChapter = found;
            currentOffset = chTextCache[1].pages[found].startOffset;
            maybeAutoSave();
            return true;
        }
    }

    initChapterCache(targetCh);
    if (!chTextCache[1].valid || chTextCache[1].pages.empty()) return false;

    int32_t found = findPageByOffset(1, byteOffset);
    currentPageInChapter = (found >= 0) ? found : 0;
    currentOffset = chTextCache[1].pages[currentPageInChapter].startOffset;
    maybeAutoSave();
    return true;
}

bool Reader::jumpToChapter(uint32_t chapterIndex) {
    if (!file) return false;

    uint32_t totalCh = chapterMgr.getCount();
    if (totalCh == 0 || chapterIndex >= totalCh) return false;

    if (chapterIndex == (uint32_t)cachedChapterCenter) {
        currentPageInChapter = 0;
        if (!chTextCache[1].pages.empty()) {
            currentOffset = chTextCache[1].pages[0].startOffset;
        }
        maybeAutoSave();
        return true;
    }

    // 相邻前章（slot 0）
    if (cachedChapterCenter >= 1 && chapterIndex == (uint32_t)(cachedChapterCenter - 1)
        && chTextCache[0].valid) {
        shiftCacheBackward();
        currentPageInChapter = 0;
        currentOffset = chTextCache[1].pages[0].startOffset;
        maybeAutoSave();
        return true;
    }

    // 相邻后章（slot 2）
    if (cachedChapterCenter >= 0 && chapterIndex == (uint32_t)(cachedChapterCenter + 1)
        && chTextCache[2].valid) {
        shiftCacheForward();
        currentPageInChapter = 0;
        currentOffset = chTextCache[1].pages[0].startOffset;
        maybeAutoSave();
        return true;
    }

    // 远跳：三章全重建
    initChapterCache(chapterIndex);
    if (!chTextCache[1].valid || chTextCache[1].pages.empty()) return false;

    currentPageInChapter = 0;
    currentOffset = chTextCache[1].pages[0].startOffset;
    maybeAutoSave();
    return true;
}

// ========== 进度持久化 ==========

void Reader::saveProgress() {
    if (filePath.isEmpty()) return;
    uint32_t off = currentOffset;
    File f = SD_MMC.open(offsetPath(), FILE_WRITE);
    if (f) {
        size_t written = f.write((uint8_t*)&off, 4);
        if (written == 4) {
            f.flush();
            f.close();
        } else {
            RDLOG("saveProgress: write incomplete, removing corrupted progress");
            f.close();
            SD_MMC.remove(offsetPath());
        }
    }
}

void Reader::maybeAutoSave() {
    if (currentOffset == lastSavedOffset) return;
    unsigned long now = millis();
    if (now - lastSaveTime >= AUTOSAVE_INTERVAL_MS) {  // 自动保存间隔由宏控制
        saveProgress();
        lastSavedOffset = currentOffset;
        lastSaveTime = now;
    }
}

uint32_t Reader::loadProgress() {
    if (filePath.isEmpty()) return 0;
    String op = offsetPath();
    BKLOG("loadProgress: offsetPath='%s' exists=%d", op.c_str(), SD_MMC.exists(op));
    File f = SD_MMC.open(op, FILE_READ);
    if (f) {
        uint32_t off = 0;
        if (f.read((uint8_t*)&off, 4) == 4) {
            f.close();
            BKLOG("loadProgress: read off=%lu fileSize=%lu", off, fileSize);
            if (off > 0 && off < fileSize) return off;
        } else {
            BKLOG("loadProgress: read FAILED");
            f.close();
        }
    } else {
        BKLOG("loadProgress: open FAILED");
    }
    return 0;
}

// ========== 缓存路径 ==========

String Reader::cacheDirPath() const {
    if (filePath.isEmpty()) return "";
    String p = "/cache/" + Reader::getBookBaseName(filePath) + "/";
    BKLOG("cacheDirPath='%s' len=%d", p.c_str(), p.length());
    return p;
}

String Reader::offsetPath() const {
    return cacheDirPath() + "progress.offset";
}

// ========== 缓存目录管理 ==========

void Reader::removeCacheDir() {
    String dir = cacheDirPath();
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

// ============================================================================
// SD 卡二级缓存：章节序列化/反序列化
// ----------------------------------------------------------------------------
// 格式（小端字节序，ESP32 原生）：
//   [4B magic 0x43504143 "CPAC"]
//   [4B chapterIndex]
//   [2B pageCount]
//   [2B version = 1]
//   [2B maxPageLines]   // 编译期常量，写入用于反序列化时校验一致性
//   [2B reserved=0]
//   For each page (pageCount 次):
//     [4B startOffset]
//     [1B lineCount]
//     [MAX_PAGE_LINES bytes lineLetterSpace]
//     [2B textLen]
//     [textLen bytes text]      // UTF-8 文本，\n 分隔
//
// 每页开销 = 4 + 1 + MAX_PAGE_LINES + 2 字节
// 200x200 屏 (MAX_PAGE_LINES=25): 32 字节/页 + 文本
// 100 页章节典型大小: ~20-30KB，远小于 SLOT_SIZE=256KB
// ============================================================================

namespace {
    constexpr uint32_t SER_MAGIC = 0x43504143;   // "CPAC" little-endian
    constexpr uint16_t SER_VERSION = 1;
    constexpr uint32_t SER_HEADER_SIZE = 16;
    // 每页固定开销：4B startOffset + 1B lineCount + MAX_PAGE_LINES B letterSpace + 2B textLen
    // 仅作文档说明，未使用（实际写入逻辑硬编码字段顺序）
    // constexpr uint32_t SER_PAGE_HEADER_SIZE = 4 + 1 + MAX_PAGE_LINES + 2;

    // 安全写入：检查 buffer 剩余空间，避免溢出
    inline bool writeBytes(uint8_t* buf, size_t bufSize, size_t& offset,
                           const void* data, size_t len) {
        if (offset + len > bufSize) return false;
        memcpy(buf + offset, data, len);
        offset += len;
        return true;
    }
    // 安全读取：检查 buffer 剩余空间
    inline bool readBytes(const uint8_t* buf, size_t bufSize, size_t& offset,
                          void* out, size_t len) {
        if (offset + len > bufSize) return false;
        memcpy(out, buf + offset, len);
        offset += len;
        return true;
    }
}

size_t Reader::serializeChapter(const ChapterTextCache& cache,
                                 uint8_t* buffer, size_t bufSize) const {
    if (!buffer || bufSize < SER_HEADER_SIZE) return 0;

    // 预估大小：如果可能超过 bufSize，提前返回 0，避免半写
    // 估算公式：header + pageCount * (page_header + avg_text)
    // 这里直接保守计算上限：所有页面都用 MAX_OUT_TEXT_LEN
    // 若估算已超限则放弃序列化（让上层跳过 storeChapter）
    // 实际中不会触发，因为 SLOT_SIZE=256KB >> 单章典型大小
    size_t pageCount = cache.pages.size();
    if (pageCount > 65535) return 0;  // uint16_t 范围限制

    // ---- 写 header ----
    size_t offset = 0;
    uint32_t magic = SER_MAGIC;
    uint16_t version = SER_VERSION;
    uint16_t mpLines = (uint16_t)MAX_PAGE_LINES;
    uint16_t reserved = 0;
    // chapterIndex 通过 cache.chapterIndex 读取
    uint32_t chapterIdx = cache.chapterIndex;
    uint16_t pc16 = (uint16_t)pageCount;

    if (!writeBytes(buffer, bufSize, offset, &magic,      4)) return 0;
    if (!writeBytes(buffer, bufSize, offset, &chapterIdx, 4)) return 0;
    if (!writeBytes(buffer, bufSize, offset, &pc16,       2)) return 0;
    if (!writeBytes(buffer, bufSize, offset, &version,     2)) return 0;
    if (!writeBytes(buffer, bufSize, offset, &mpLines,     2)) return 0;
    if (!writeBytes(buffer, bufSize, offset, &reserved,    2)) return 0;

    // ---- 写每页 ----
    for (size_t i = 0; i < pageCount; i++) {
        const CachedPage& pg = cache.pages[i];

        // textLen 用 uint16_t，限制单页文本最大 64KB（实际远小于）
        // 注意：MAX_OUT_TEXT_LEN=8192，单页文本不会超过 8KB
        uint32_t textLen = (uint32_t)pg.text.length();
        if (textLen > 65535) {
            // 文本过长（理论上不该发生，因 layoutPage 用 MAX_OUT_TEXT_LEN 截断）
            RDLOG("serializeChapter: page %u textLen=%u too long, abort",
                  (unsigned)i, textLen);
            return 0;
        }
        uint16_t tLen16 = (uint16_t)textLen;
        uint32_t startOff = pg.startOffset;
        uint8_t lineCnt = pg.lineCount;

        if (!writeBytes(buffer, bufSize, offset, &startOff, 4)) return 0;
        if (!writeBytes(buffer, bufSize, offset, &lineCnt,  1)) return 0;
        // lineLetterSpace 固定 MAX_PAGE_LINES 字节
        if (!writeBytes(buffer, bufSize, offset,
                        pg.lineLetterSpace, MAX_PAGE_LINES)) return 0;
        if (!writeBytes(buffer, bufSize, offset, &tLen16,    2)) return 0;
        if (textLen > 0) {
            if (!writeBytes(buffer, bufSize, offset,
                            pg.text.c_str(), textLen)) return 0;
        }
    }

    return offset;
}

bool Reader::deserializeChapter(ChapterTextCache& cache,
                                const uint8_t* buffer, size_t dataLen) const {
    if (!buffer || dataLen < SER_HEADER_SIZE) return false;

    size_t offset = 0;
    uint32_t magic = 0;
    uint32_t chapterIdx = 0;
    uint16_t pc16 = 0;
    uint16_t version = 0;
    uint16_t mpLines = 0;
    uint16_t reserved = 0;

    if (!readBytes(buffer, dataLen, offset, &magic,      4)) return false;
    if (!readBytes(buffer, dataLen, offset, &chapterIdx, 4)) return false;
    if (!readBytes(buffer, dataLen, offset, &pc16,       2)) return false;
    if (!readBytes(buffer, dataLen, offset, &version,    2)) return false;
    if (!readBytes(buffer, dataLen, offset, &mpLines,    2)) return false;
    if (!readBytes(buffer, dataLen, offset, &reserved,    2)) return false;

    if (magic != SER_MAGIC) {
        RDLOG("deserializeChapter: magic mismatch 0x%08X", magic);
        return false;
    }
    if (version != SER_VERSION) {
        RDLOG("deserializeChapter: version mismatch %u", version);
        return false;
    }
    // MAX_PAGE_LINES 必须与当前编译期一致
    // 否则 lineLetterSpace 数组大小不匹配，反序列化会读到错位数据
    if (mpLines != (uint16_t)MAX_PAGE_LINES) {
        RDLOG("deserializeChapter: MAX_PAGE_LINES mismatch file=%u cur=%u",
              mpLines, (uint16_t)MAX_PAGE_LINES);
        return false;
    }
    // reserved 必须为 0（向前兼容预留）
    if (reserved != 0) {
        RDLOG("deserializeChapter: reserved != 0 (%u), unknown format", reserved);
        return false;
    }

    // 合理性检查：pageCount 在合理范围（避免损坏数据导致分配超大 vector）
    // 单章页数理论上限：fileSize / (pageLines × 1) ≈ 100MB / 6 = 16M 页，但实际
    // 单章不会超过 10000 页（一本百万字小说约 5000-10000 页）
    if (pc16 > 2000) {
        RDLOG("deserializeChapter: pageCount %u too large, suspect corruption", pc16);
        return false;
    }

    // 清空目标，准备反序列化
    cache.pages.clear();
    cache.pages.reserve(pc16);
    cache.chapterIndex = chapterIdx;

    // ---- 逐页反序列化 ----
    for (uint16_t i = 0; i < pc16; i++) {
        uint32_t startOff = 0;
        uint8_t  lineCnt = 0;
        uint16_t tLen16 = 0;

        if (!readBytes(buffer, dataLen, offset, &startOff, 4)) {
            RDLOG("deserializeChapter: page %u read startOff failed", i);
            return false;
        }
        if (!readBytes(buffer, dataLen, offset, &lineCnt,  1)) {
            RDLOG("deserializeChapter: page %u read lineCnt failed", i);
            return false;
        }
        // lineLetterSpace: MAX_PAGE_LINES 字节
        uint8_t lineSpace[MAX_PAGE_LINES];
        if (!readBytes(buffer, dataLen, offset, lineSpace, MAX_PAGE_LINES)) {
            RDLOG("deserializeChapter: page %u read lineSpace failed", i);
            return false;
        }
        if (!readBytes(buffer, dataLen, offset, &tLen16, 2)) {
            RDLOG("deserializeChapter: page %u read textLen failed", i);
            return false;
        }

        // textLen 合理性检查：单页文本不应超过 MAX_OUT_TEXT_LEN
        if (tLen16 > MAX_OUT_TEXT_LEN) {
            RDLOG("deserializeChapter: page %u textLen %u > MAX %d",
                  i, tLen16, MAX_OUT_TEXT_LEN);
            return false;
        }

        // 读取文本（可能为空页）
        String text;
        if (tLen16 > 0) {
            // 检查 buffer 剩余空间足够
            if (offset + tLen16 > dataLen) {
                RDLOG("deserializeChapter: page %u text overflow", i);
                return false;
            }
            // 使用 String(const char*, size_t) 构造函数直接复制字节
            // 避免在栈上分配 MAX_OUT_TEXT_LEN+1=8KB 的临时缓冲区（会撑爆 ESP32 任务栈）
            // 该构造函数按长度精确复制，即使数据中含 \0 也安全
            text = String((const char*)(buffer + offset), (unsigned int)tLen16);
            offset += tLen16;
        }

        // 检查 startOffset 合理性（不应超过 fileSize）
        // 注意：cache 中可能跨章，但 startOffset 不应超过当前文件大小
        if (startOff > fileSize) {
            RDLOG("deserializeChapter: page %u startOff %lu > fileSize %lu",
                  i, startOff, fileSize);
            return false;
        }

        CachedPage page;
        page.text = std::move(text);
        page.startOffset = startOff;
        page.lineCount = lineCnt;
        memcpy(page.lineLetterSpace, lineSpace, MAX_PAGE_LINES);
        cache.pages.push_back(std::move(page));
    }

    cache.valid = true;
    return true;
}
