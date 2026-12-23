#include "ChapterManager.h"
#include "Reader.h"
#include "esp_task_wdt.h"

// ========== 调试宏 ==========
#define CH_DEBUG 0
#if CH_DEBUG
  #define CHLOG(fmt, ...) Serial.printf("[ChapterManager] " fmt "\n", ##__VA_ARGS__)
#else
  #define CHLOG(...)
#endif

// 打开书籍流程专用日志（独立开关，便于排查闪退）
#define BOOK_DEBUG 1
#if BOOK_DEBUG
  #define BKLOG(fmt, ...) Serial.printf("[BOOK] " fmt "\n", ##__VA_ARGS__)
#else
  #define BKLOG(...)
#endif

// ========== 构造/析构 ==========

ChapterManager::ChapterManager()
    : file(nullptr), fileSize(0), entriesLoaded(false), chapterCount(0) {
}

ChapterManager::~ChapterManager() {
    unbind();
}

// ========== 生命周期管理 ==========

void ChapterManager::bind(File* fileHandle, const String& path, uint32_t size) {
    BKLOG("CM.bind: path='%s' len=%d size=%lu", path.c_str(), path.length(), size);
    unbind();
    file = fileHandle;
    filePath = path;
    fileSize = size;
    bound = true;
}

void ChapterManager::unbind() {
    releasePSRAM();
    file = nullptr;
    filePath = "";
    fileSize = 0;
    bound = false;
    chapterCount = 0;
    hasPrologue = false;
    hasInfoCache = false;
    getInfoLastIndex = 0;
    getInfoLastPos = 0;
}

// ========== 缓存文件路径 ==========

String ChapterManager::cachePath() const {
    if (filePath.isEmpty()) return "";
    String p = "/cache/" + Reader::getBookBaseName(filePath) + "/chapters.idx";
    BKLOG("CM.cachePath='%s' len=%d", p.c_str(), p.length());
    return p;
}

String ChapterManager::deriveCachePath(const String& bookPath) {
    if (bookPath.isEmpty()) return "";
    String p = "/cache/" + Reader::getBookBaseName(bookPath) + "/chapters.idx";
    BKLOG("CM.deriveCachePath='%s' len=%d", p.c_str(), p.length());
    return p;
}

String ChapterManager::cacheVersionPath() const {
    if (filePath.isEmpty()) return "";
    String p = "/cache/" + Reader::getBookBaseName(filePath) + "/version.dat";
    return p;
}

void ChapterManager::writeCacheVersion() {
    String vPath = cacheVersionPath();
    if (vPath.isEmpty()) return;
    int lastSlash = vPath.lastIndexOf('/');
    if (lastSlash > 0) {
        String dir = vPath.substring(0, lastSlash + 1);
        if (!SD_MMC.exists(dir)) SD_MMC.mkdir(dir);
    }
    File f = SD_MMC.open(vPath, FILE_WRITE);
    if (f) {
        uint32_t ver = CACHE_VERSION;
        f.write((uint8_t*)&ver, 4);
        f.close();
    }
}

bool ChapterManager::cacheExists() const {
    if (filePath.isEmpty()) { BKLOG("CM.cacheExists: filePath empty -> false"); return false; }
    // 检查缓存文件存在且版本匹配
    String cp = cachePath();
    bool cpEx = SD_MMC.exists(cp);
    BKLOG("CM.cacheExists: chapters.idx exists=%d", cpEx);
    if (!cpEx) return false;
    // 直接检测版本文件，不依赖 const_cast
    String vPath = cacheVersionPath();
    bool vEx = SD_MMC.exists(vPath);
    BKLOG("CM.cacheExists: version.dat exists=%d", vEx);
    if (vPath.isEmpty() || !vEx) return false;
    File f = SD_MMC.open(vPath, FILE_READ);
    if (!f) { BKLOG("CM.cacheExists: version.dat open FAILED"); return false; }
    uint32_t ver = 0;
    bool ok = (f.read((uint8_t*)&ver, 4) == 4 && ver == CACHE_VERSION);
    f.close();
    BKLOG("CM.cacheExists: ver=%lu expected=%lu ok=%d", ver, CACHE_VERSION, ok);
    return ok;
}

// ==================================================================
// ========== 增强版章节识别引擎 ==========
// ==================================================================

namespace ChapterDetect {

// ---- 层级标记字表（"第X"格式） ----
// 注意：line.length() 返回的是 UTF-8 字节数，不是字符数
// 中文字符每字占3字节，因此 maxLen 按字节数设定（约等于字符数 * 3）
// 例如 maxLen=120 约可容纳 40 个中文字符
static const LevelMarker levelMarkers[] = {
    {"卷",   ChapterManager::ChapterLevel::VOLUME,     true,  3, 90},
    {"部",   ChapterManager::ChapterLevel::PART,       true,  3, 90},
    {"书",   ChapterManager::ChapterLevel::BOOK,       true,  3, 90},
    {"章",   ChapterManager::ChapterLevel::CHAPTER,    true,  3, 120},
    {"回",   ChapterManager::ChapterLevel::EPISODE,    true,  3, 120},
    {"节",   ChapterManager::ChapterLevel::SECTION,    true,  3, 120},
    {"话",   ChapterManager::ChapterLevel::ACT,        true,  3, 150},
    {"集",   ChapterManager::ChapterLevel::COLLECTION, true,  3, 120},
    {"篇",   ChapterManager::ChapterLevel::PIECE,      true,  3, 120},
    {"幕",   ChapterManager::ChapterLevel::MOVEMENT,   false, 2, 90},
    {"场",   ChapterManager::ChapterLevel::SCENE,      false, 2, 90},
};

// ---- 特殊章节标记（无"第"前缀） ----
// 注意：line.length() 返回 UTF-8 字节数，maxLen 按字节数设定
static const SpecialMarker specialMarkers[] = {
    {"序章",     ChapterManager::ChapterLevel::PROLOGUE,   2, 90},
    {"序言",     ChapterManager::ChapterLevel::PROLOGUE,   2, 90},
    {"楔子",     ChapterManager::ChapterLevel::PROLOGUE,   2, 90},
    {"引子",     ChapterManager::ChapterLevel::PROLOGUE,   2, 90},
    {"前言",     ChapterManager::ChapterLevel::PROLOGUE,   2, 90},
    {"导言",     ChapterManager::ChapterLevel::PROLOGUE,   2, 90},
    {"引言",     ChapterManager::ChapterLevel::PROLOGUE,   2, 90},
    {"开篇",     ChapterManager::ChapterLevel::PROLOGUE,   2, 90},
    {"序幕",     ChapterManager::ChapterLevel::PROLOGUE,   2, 90},
    {"尾声",     ChapterManager::ChapterLevel::EPILOGUE,   2, 90},
    {"后记",     ChapterManager::ChapterLevel::EPILOGUE,   2, 90},
    {"结语",     ChapterManager::ChapterLevel::EPILOGUE,   2, 90},
    {"终章",     ChapterManager::ChapterLevel::EPILOGUE,   2, 90},
    {"大结局",   ChapterManager::ChapterLevel::EPILOGUE,   2, 90},
    {"结局",     ChapterManager::ChapterLevel::EPILOGUE,   2, 90},
    {"番外",     ChapterManager::ChapterLevel::SIDE_STORY, 2, 90},
    {"外传",     ChapterManager::ChapterLevel::SIDE_STORY, 2, 90},
    {"特别篇",   ChapterManager::ChapterLevel::SIDE_STORY, 2, 90},
    {"特典",     ChapterManager::ChapterLevel::SIDE_STORY, 2, 90},
    {"IF线",     ChapterManager::ChapterLevel::SIDE_STORY, 2, 90},
    {"平行世界", ChapterManager::ChapterLevel::SIDE_STORY, 2, 90},
    {"间章",     ChapterManager::ChapterLevel::INTERLUDE,  2, 90},
    {"插曲",     ChapterManager::ChapterLevel::INTERLUDE,  2, 90},
    {"幕间",     ChapterManager::ChapterLevel::INTERLUDE,  2, 90},
    {"番外篇",   ChapterManager::ChapterLevel::SIDE_STORY, 2, 90},
    {"附录",     ChapterManager::ChapterLevel::APPENDIX,   2, 90},
    {"预告",     ChapterManager::ChapterLevel::PREVIEW,    2, 90},
    {"下集预告", ChapterManager::ChapterLevel::PREVIEW,    2, 90},
};

// ---- 中文数字集合 ----
static const char* chineseDigits[] = {
    "零", "一", "二", "三", "四", "五", "六", "七", "八", "九", "十",
    "十一", "十二", "十三", "十四", "十五", "十六", "十七", "十八", "十九", "二十",
    "廿", "卅", "百", "千", "万", "亿",
    "壹", "贰", "叁", "肆", "伍", "陆", "柒", "捌", "玖", "拾",
    "上", "中", "下", "前", "后",
};

// ---- 英文章节前缀 ----
static const char* chapterPrefixes[] = {
    "Chapter ", "CHAPTER ", "chapter ",
    "Ch ", "ch ", "CH ", "CH.",
    "Section ", "SECTION ", "section ",
    "Sec ", "SEC ",
    "Act ", "ACT ", "act ",
    "Scene ", "SCENE ", "scene ",
    "Part ", "PART ", "part ",
    "Volume ", "VOLUME ", "volume ",
    "Vol ", "VOL ", "vol ",
    "Episode ", "EPISODE ", "episode ",
    "Ep ", "EP ", "ep ",
    "Book ", "BOOK ", "book ",
    "Stage ", "STAGE ", "stage ",
    "Lesson ", "LESSON ", "lesson ",
    "Unit ", "UNIT ", "unit ",
    "Module ", "MODULE ", "module ",
};

// ---- 辅助函数 ----

static bool containsChineseDigit(const String& line) {
    for (auto d : chineseDigits) {
        if (line.indexOf(d) >= 0) return true;
    }
    return false;
}

static bool containsArabicDigit(const String& line) {
    for (unsigned int i = 0; i < line.length(); i++) {
        if (line[i] >= '0' && line[i] <= '9') return true;
    }
    return false;
}

bool hasValidChapterNumber(const String& line) {
    return containsChineseDigit(line) || containsArabicDigit(line);
}

// ---- 纯数字章节 ----
static bool isPureNumberChapter(const String& line) {
    String trimmed = line;
    trimmed.trim();
    if (trimmed.length() < 1 || trimmed.length() > 4) return false;
    for (unsigned int i = 0; i < trimmed.length(); i++) {
        if (trimmed[i] < '0' || trimmed[i] > '9') return false;
    }
    return true;
}

// ---- 分隔线检测 ----
static bool isDividerLine(const String& line) {
    String trimmed = line;
    trimmed.trim();
    if (trimmed.length() < 3) return false;

    // 检查纯重复 ASCII 字符（= - * ~ #）
    char first = trimmed[0];
    if (first == '=' || first == '-' || first == '*' || first == '~' || first == '#') {
        bool allSame = true;
        for (unsigned int i = 1; i < trimmed.length(); i++) {
            if (trimmed[i] != first) { allSame = false; break; }
        }
        if (allSame) return true;
    }

    // 检查纯星号行
    int starCount = 0;
    for (unsigned int i = 0; i < trimmed.length(); i++) {
        if (trimmed[i] == '*') starCount++;
    }
    if (starCount >= 3 && starCount == (int)trimmed.length()) return true;

    // 检查纯点号行（. 或 ·）
    int dotCount = 0;
    bool onlyDots = true;
    for (unsigned int i = 0; i < trimmed.length(); i++) {
        if (trimmed[i] == '.' || trimmed[i] == 0xB7) {
            dotCount++;
        } else {
            onlyDots = false;
        }
    }
    if (dotCount >= 3 && onlyDots) return true;

    // 检查纯中文装饰符号（◆◇■□●○▲△★☆♪♫—）
    const char* cnDecorChars = "◆◇■□●○▲△★☆♪♫—─＊・※～";
    bool allCnDecor = true;
    for (unsigned int i = 0; i < trimmed.length(); ) {
        unsigned char c = (unsigned char)trimmed[i];
        if (c >= 0x80) { // 非 ASCII
            // 计算 UTF-8 字符字节数
            int charLen;
            if (c >= 0xF0) charLen = 4;
            else if (c >= 0xE0) charLen = 3;
            else if (c >= 0xC0) charLen = 2;
            else { allCnDecor = false; break; }
            if (i + charLen > trimmed.length()) { allCnDecor = false; break; }
            // 检查是否在装饰字符集中
            bool found = false;
            for (const char* p = cnDecorChars; *p; ) {
                unsigned char pc = (unsigned char)*p;
                int pLen;
                if (pc >= 0xF0) pLen = 4;
                else if (pc >= 0xE0) pLen = 3;
                else if (pc >= 0xC0) pLen = 2;
                else pLen = 1;
                if (pLen == charLen && strncmp(trimmed.c_str() + i, p, charLen) == 0) {
                    found = true;
                    break;
                }
                p += pLen;
            }
            if (!found) { allCnDecor = false; break; }
            i += charLen; // 跳过整个 UTF-8 字符
        } else {
            allCnDecor = false;
            break;
        }
    }
    if (allCnDecor && trimmed.length() >= 3) return true;

    return false;
}

// ---- "第X章"格式检测 ----
// 检测逻辑：以"第"开头，包含层级标记字（如"章"/"节"/"书"等），
// 并且"第"与标记字之间的内容主要是数字（中文/阿拉伯），而非普通文字。
static bool isDiChapterLine(const String& line, ChapterManager::ChapterLevel& outLevel) {
    if (!line.startsWith("第")) return false;

    for (auto& marker : levelMarkers) {
        if (marker.requirePrefix) {
            int kwPos = line.indexOf(marker.keyword);
            if (kwPos >= 0) {
                if (line.length() < marker.minLen) continue;
                if (marker.maxLen > 0 && line.length() > marker.maxLen) continue;
                if (!hasValidChapterNumber(line)) continue;

                // ---- 检查"第"与标记字之间的内容是否合理 ----
                // "第"是 UTF-8 3字节字符（E7 AC AC），位于下标 0-2
                // 标记字位于 kwPos（字节索引）
                // 中间内容为 line[3..kwPos-1]（即"第"之后、标记字之前的部分）
                // 对于真正的章节标题（如"第一章"、"第一百二十章"），中间应该只有数字
                // 如果中间有非数字的普通汉字（如"第一次写下的情书"中"一次写下的"），则是误识别
                // 注意：substring 参数是 char 索引，UTF-8 中每个汉字占 3 个 char
                if (kwPos > 3) {
                    String between = line.substring(3, kwPos);  // "第"之后、标记字之前（跳过"第"的3字节）
                    between.trim();

                    bool allDigitLike = true;
                    for (unsigned int bi = 0; bi < between.length(); ) {
                        unsigned char bc = (unsigned char)between[bi];
                        if (bc >= '0' && bc <= '9') { bi++; continue; }
                        if (bc > 0x7F) {
                            // 非ASCII：检查是否中文数字
                            int clen;
                            if (bc >= 0xF0) clen = 4;
                            else if (bc >= 0xE0) clen = 3;
                            else if (bc >= 0xC0) clen = 2;
                            else { allDigitLike = false; break; }
                            if (bi + clen > between.length()) { allDigitLike = false; break; }
                            String ch = between.substring(bi, bi + clen);
                            bool isDigit = false;
                            for (auto d : chineseDigits) {
                                if (ch == d) { isDigit = true; break; }
                            }
                            if (!isDigit) { allDigitLike = false; break; }
                            bi += clen;
                        } else if (bc == ' ' || bc == '\t') {
                            bi++;
                        } else {
                            allDigitLike = false;
                            break;
                        }
                    }
                    if (!allDigitLike) continue;  // 中间有非数字内容，跳过
                }
                // ---- 检查结束 ----

                outLevel = marker.level;
                return true;
            }
        }
    }
    for (auto& marker : levelMarkers) {
        if (!marker.requirePrefix) {
            if (line.indexOf(marker.keyword) >= 0) {
                if (line.length() < marker.minLen) continue;
                if (marker.maxLen > 0 && line.length() > marker.maxLen) continue;
                if (!hasValidChapterNumber(line)) continue;
                outLevel = marker.level;
                return true;
            }
        }
    }
    return false;
}

// ---- 特殊章节标记检测 ----
static bool isSpecialChapterLine(const String& line, ChapterManager::ChapterLevel& outLevel) {
    for (auto& marker : specialMarkers) {
        if (line.startsWith(marker.keyword)) {
            if (line.length() < marker.minLen) continue;
            if (marker.maxLen > 0 && line.length() > marker.maxLen) continue;
            String rest = line.substring(strlen(marker.keyword));
            rest.trim();
            // 对"结局"等易误判的关键词：rest 包含句末标点 → 正文误识别
            if (rest.indexOf("。") >= 0 || rest.indexOf("！") >= 0 || rest.indexOf("？") >= 0) {
                continue;
            }
            outLevel = marker.level;
            return true;
        }
    }
    return false;
}

// ---- 英文章节检测 ----
static bool isEnglishChapterLine(const String& line) {
    for (auto prefix : chapterPrefixes) {
        if (line.startsWith(prefix)) {
            String rest = line.substring(strlen(prefix));
            rest.trim();
            if (rest.length() == 0) return false;
            if (rest[0] >= '0' && rest[0] <= '9') return true;
            // 检测单个大写字母（如 Chapter A, Section B）
            if (rest.length() == 1 && rest[0] >= 'A' && rest[0] <= 'Z') return true;
            String upper = rest;
            upper.toUpperCase();
            const char* romanNums[] = {"I", "II", "III", "IV", "V", "VI", "VII", "VIII", "IX", "X",
                                       "XI", "XII", "XIII", "XIV", "XV", "XVI", "XVII", "XVIII", "XIX", "XX"};
            for (auto r : romanNums) {
                if (upper.startsWith(r)) return true;
            }
            return false;
        }
    }
    if (line.length() >= 3 && line.length() <= 10) {
        if ((line.startsWith("CH") || line.startsWith("ch")) && line.length() >= 3) {
            int start = (line[2] == '.' || line[2] == ' ') ? 3 : 2;
            if ((unsigned int)start < line.length()) {
                String rest = line.substring(start);
                rest.trim();
                bool allDigits = true;
                for (unsigned int i = 0; i < rest.length(); i++) {
                    if (rest[i] < '0' || rest[i] > '9') { allDigits = false; break; }
                }
                if (allDigits && rest.length() > 0) return true;
            }
        }
    }
    return false;
}

// ---- 括号章节检测 ----
// 跳转提示关键词：括号内包含这些词时，是正文中的跳转指引而非章节标题
static const char* bracketJumpKeywords[] = {
    "点此", "跳转", "转至", "转接", "直通", "ps", "PS", "P.s",
};
static bool isBracketChapterLine(const String& line) {
    String trimmed = line;
    trimmed.trim();
    if (trimmed.length() < 3 || trimmed.length() > 30) return false;

    // 括号配对（使用 UTF-8 字符串，避免 char 无法容纳多字节字符）
    struct BracketPair { const char* open; const char* close; };
    const BracketPair pairs[] = {
        {"(", ")"}, {"（", "）"}, {"[", "]"}, {"【", "】"}, {"{", "}"},
    };

    for (auto& p : pairs) {
        if (trimmed.startsWith(p.open) && trimmed.endsWith(p.close)) {
            String inner = trimmed.substring(strlen(p.open), trimmed.length() - strlen(p.close));
            inner.trim();
            if (inner.length() == 0) return false;

            // 跳转提示过滤：括号内包含"点此/跳转/转至/直通/ps"等 → 不是章节
            for (auto jk : bracketJumpKeywords) {
                if (inner.indexOf(jk) >= 0) return false;
            }

            const char* innerMarkers[] = {"第", "章", "节", "回", "话", "卷", "部", "篇", "集"};
            for (auto m : innerMarkers) {
                if (inner.indexOf(m) >= 0) return true;
            }

            // 检查括号内是否包含合法的章节数字（阿拉伯数字或中文数字）
            // 注意：不能简单地将非ASCII字节视为"数字"，否则纯中文词（如"黑暗"）会被误识别
            bool hasRealDigit = containsArabicDigit(inner) || containsChineseDigit(inner);
            if (hasRealDigit && inner.length() <= 6) {
                // 纯阿拉伯数字且位数 ≤3（如【1】【002】【185】）→ 极可能是正文编号而非章节
                // 章节号通常 ≥4 位或包含中文数字才有意义
                bool pureArabic = true;
                for (unsigned int di = 0; di < inner.length(); di++) {
                    if (inner[di] < '0' || inner[di] > '9') { pureArabic = false; break; }
                }
                if (pureArabic && inner.length() <= 3) return false;

                // 确认除了数字和少量分隔符外没有多余内容
                // 注意：非ASCII字符必须逐个检查是否真的是中文数字，不能无条件跳过
                // 否则"【17岁】"中的"岁"会被误放行
                bool onlyDigitLike = true;
                for (unsigned int i = 0; i < inner.length(); i++) {
                    unsigned char c = (unsigned char)inner[i];
                    if (c >= '0' && c <= '9') continue;
                    if (c > 0x7F) {
                        // 非ASCII字符：必须检查它是否真的是中文数字
                        // 取当前字符的UTF-8完整序列，检查是否在 chineseDigits 中
                        int clen;
                        if (c >= 0xF0) clen = 4;
                        else if (c >= 0xE0) clen = 3;
                        else if (c >= 0xC0) clen = 2;
                        else { onlyDigitLike = false; break; }
                        if (i + clen > inner.length()) { onlyDigitLike = false; break; }
                        String ch = inner.substring(i, i + clen);
                        bool isChineseDigit = false;
                        for (auto d : chineseDigits) {
                            if (ch == d) { isChineseDigit = true; break; }
                        }
                        if (!isChineseDigit) { onlyDigitLike = false; break; }
                        i += clen - 1; // for 循环会自增1，所以这里减1
                        continue;
                    }
                    if (c != ' ' && c != '-' && c != '.') { onlyDigitLike = false; break; }
                }
                if (onlyDigitLike) return true;
            }

            String upper = inner;
            upper.toUpperCase();
            const char* romanNums[] = {"I", "II", "III", "IV", "V", "VI", "VII", "VIII", "IX", "X"};
            for (auto r : romanNums) {
                if (upper == r) return true;
            }
        }
    }
    return false;
}

// ---- 中文倒装章节（章一/节二/回三） ----
static bool isChineseReverseChapter(const String& line) {
    if (line.length() < 2 || line.length() > 20) return false;
    const char* revMarkers[] = {"章", "节", "回", "话", "卷", "部", "篇", "集", "幕", "场"};
    for (auto m : revMarkers) {
        if (line.startsWith(m)) {
            String rest = line.substring(strlen(m));
            rest.trim();
            if (rest.length() >= 1 && rest.length() <= 6) {
                if (containsChineseDigit(rest) || containsArabicDigit(rest)) {
                    int extraChars = 0;
                    for (unsigned int i = 0; i < rest.length(); i++) {
                        if (rest[i] >= '0' && rest[i] <= '9') continue;
                        if ((unsigned char)rest[i] > 0x7F) continue;
                        if (rest[i] == ' ' || rest[i] == '-' || rest[i] == '.') continue;
                        extraChars++;
                    }
                    return extraChars <= 2;
                }
            }
        }
    }
    return false;
}

// ---- 纯"第X"格式（第1/第一/第二单独成行） ----
// 注意："第"是 UTF-8 3字节字符，substring(3) 跳过"第"的3字节
// 过滤掉"第X日/天/次/枪/重/击/轮/层/年/个/台/根/位"等量词结尾的正文误识别
static const char* diOnlyFilterWords[] = {
    "日", "天", "次", "枪", "重", "击", "轮", "层", "年", "个", "台", "根", "位", "。",
};
static bool isDiOnlyChapter(const String& line) {
    if (!line.startsWith("第")) return false;
    if (line.length() < 3 || line.length() > 12) return false;  // 放宽长度限制以容纳3字节"第"
    String rest = line.substring(3);
    rest.trim();
    if (rest.length() == 0) return false;

    for (auto d : chineseDigits) {
        if (rest.startsWith(d)) {
            String after = rest.substring(strlen(d));
            after.trim();
            if (after.length() <= 2) {
                // 检查 after 是否包含量词 → 过滤
                for (auto fw : diOnlyFilterWords) {
                    if (after.indexOf(fw) >= 0) return false;
                }
                return true;
            }
        }
    }
    if (rest[0] >= '0' && rest[0] <= '9') {
        unsigned int i = 0;
        while (i < rest.length() && rest[i] >= '0' && rest[i] <= '9') i++;
        String afterNum = rest.substring(i);
        afterNum.trim();
        if (afterNum.length() <= 2) {
            // 检查 afterNum 是否包含量词 → 过滤
            for (auto fw : diOnlyFilterWords) {
                if (afterNum.indexOf(fw) >= 0) return false;
            }
            return true;
        }
    }
    return false;
}

// ---- 纯数字章节 ----
static bool isNumericChapter(const String& line) {
    if (!isPureNumberChapter(line)) return false;
    String trimmed = line;
    trimmed.trim();

    // 太短的数字行（1-2位）极可能是页码或列表编号，不是章节
    if (trimmed.length() <= 2) return false;

    int num = trimmed.toInt();

    // 限制有效范围：真正的章节号通常在 1-200 之间
    // 超过200的纯数字很可能是页码、年份或其他非章节内容
    if (num < 1 || num > 200) return false;

    return true;
}

// ---- 纯罗马数字章节检测（I, II, III, IV, V 等单独成行） ----
static bool isRomanNumeralChapter(const String& line) {
    String trimmed = line;
    trimmed.trim();
    if (trimmed.length() < 1 || trimmed.length() > 5) return false;

    String upper = trimmed;
    upper.toUpperCase();

    // 标准罗马数字 1-20
    const char* romanNums[] = {"I", "II", "III", "IV", "V", "VI", "VII", "VIII", "IX", "X",
                               "XI", "XII", "XIII", "XIV", "XV", "XVI", "XVII", "XVIII", "XIX", "XX"};
    for (auto r : romanNums) {
        if (upper == r) return true;
    }
    return false;
}

// ---- 误识别过滤 ----
// 注意：line 在 isChapterLineFiltered 入口处已经 trim 过，此处收到的也是 trim 后的行
bool isLikelyFalsePositive(const String& line) {
    if (line.startsWith("第") && line.length() > 60) return true;

    ChapterManager::ChapterLevel level;
    bool explicitTitle = line.startsWith("第") || isSpecialChapterLine(line, level);
    if (!explicitTitle) {
        if (line.indexOf("。") >= 0 || line.indexOf("！") >= 0 || line.indexOf("？") >= 0) return true;
        if (line.indexOf("「") >= 0 || line.indexOf("」") >= 0) return true;
    }
    if (line.indexOf('"') >= 0) return true;
    return false;
}

// ========== 主检测函数 ==========
// 所有子检测函数都基于 trim 后的行，确保缩进不影响识别

// ---- 分类：返回该行所属的模式分组 ----
static ChapterDetect::PatternGroup classifyLine(const String& trimmed) {
    ChapterManager::ChapterLevel level;
    if (isDividerLine(trimmed))         return ChapterDetect::PG_DIVIDER;
    if (isDiChapterLine(trimmed, level)) {
        // 区分卷级和章级
        switch (level) {
            case ChapterManager::ChapterLevel::VOLUME:
            case ChapterManager::ChapterLevel::PART:
            case ChapterManager::ChapterLevel::BOOK:
                return ChapterDetect::PG_DI_VOLUME;
            default:
                return ChapterDetect::PG_DI_CHAPTER;
        }
    }
    if (isSpecialChapterLine(trimmed, level))  return ChapterDetect::PG_SPECIAL;
    if (isEnglishChapterLine(trimmed))         return ChapterDetect::PG_ENGLISH;
    if (isBracketChapterLine(trimmed))         return ChapterDetect::PG_ENGLISH;
    if (isChineseReverseChapter(trimmed))      return ChapterDetect::PG_DI_CHAPTER;
    if (isDiOnlyChapter(trimmed))              return ChapterDetect::PG_NUMERIC;
    if (isNumericChapter(trimmed))             return ChapterDetect::PG_NUMERIC;
    if (isRomanNumeralChapter(trimmed))        return ChapterDetect::PG_NUMERIC;
    return ChapterDetect::PG_NONE;
}

// ---- 按主模式过滤的章节检测 ----
bool isChapterLineFiltered(const String& line, uint8_t allowedGroups) {
    if (line.isEmpty()) return false;

    String trimmed = line;
    trimmed.trim();
    if (trimmed.isEmpty()) return false;

    if (isLikelyFalsePositive(trimmed)) return false;

    // 分类并检查是否在允许的分组中
    ChapterDetect::PatternGroup grp = classifyLine(trimmed);
    if (grp == ChapterDetect::PG_NONE) return false;
    if (grp & allowedGroups) return true;

    return false;
}

// ---- 清理章节标题 ----
String cleanChapterTitle(const String& line) {
    String title = line;
    title.trim();
    // 剥离不可见字符：BOM(EF BB BF)、零宽空格(E2 80 8B)、零宽非连接符(E2 80 8C)、
    // 零宽连接符(E2 80 8D)、左到右标记(E2 80 8E)、右到左标记(E2 80 8F)
    // 全角空格(E3 80 80)、控制字符(0x00-0x08, 0x0B, 0x0C, 0x0E-0x1F)
    String cleaned;
    cleaned.reserve(title.length());
    const char* src = title.c_str();
    while (*src) {
        uint8_t c = (uint8_t)*src;
        // 跳过控制字符（保留 \t 由 trim 处理过，此处已无首尾空白）
        if (c < 0x20 && c != '\t') { src++; continue; }
        // 检查 3 字节 UTF-8 序列：BOM / 零宽空格 / 全角空格
        if (c == 0xEF && (uint8_t)src[1] == 0xBB && (uint8_t)src[2] == 0xBF) {
            src += 3; continue;  // 跳过 BOM
        }
        if (c == 0xE3 && (uint8_t)src[1] == 0x80 && (uint8_t)src[2] == 0x80) {
            src += 3; continue;  // 跳过全角空格 \u3000
        }
        if (c == 0xE2 && (uint8_t)src[1] == 0x80) {
            uint8_t b2 = (uint8_t)src[2];
            if (b2 == 0x8B || b2 == 0x8C || b2 == 0x8D || b2 == 0x8E || b2 == 0x8F) {
                src += 3; continue;  // 跳过零宽空格/连接符/标记
            }
        }
        cleaned += *src;
        src++;
    }
    title = cleaned;
    title.trim();  // 再次 trim，因为剥离不可见字符后可能暴露新的首尾空白
    if (title.length() > ChapterManager::MAX_TITLE_LEN) {
        // UTF-8 安全截断：保留 3 字节给 "..."，按字符边界回退
        title = Reader::utf8SafeSubstring(title, ChapterManager::MAX_TITLE_LEN - 3) + "...";
    }
    return title;
}

} // namespace ChapterDetect

// ========== 中文数字转换（支持任意 uint32_t，无上限） ==========
static String chineseNum4(uint16_t n) {
    // 转换 0~9999 为中文（不包含万/亿单位）
    if (n == 0) return "";
    const char* d[] = {"", "一", "二", "三", "四", "五", "六", "七", "八", "九"};
    const char* u[] = {"", "十", "百", "千"};

    String r;
    int pos = 0;
    bool pendingZero = false;
    uint16_t v = n;
    while (v > 0) {
        int digit = v % 10;
        v /= 10;
        if (digit > 0) {
            String seg = d[digit];
            if (pos > 0) seg += u[pos];
            if (pendingZero) { seg += "零"; pendingZero = false; }
            r = seg + r;
        } else if (r.length() > 0) {
            pendingZero = true;
        }
        pos++;
    }
    // "一十X" → "十X"
    if (r.startsWith("一十")) r = "十" + r.substring(3);
    return r;
}

static String toChineseNumber(uint32_t n) {
    if (n == 0) return "零";

    uint16_t lo  = n % 10000;          // 个位组
    uint16_t hi  = (n / 10000) % 10000; // 万位组
    uint16_t top = n / 100000000;       // 亿位组

    String r;
    if (top > 0) { r += chineseNum4(top) + "亿"; }
    if (hi > 0) {
        if (top > 0 && hi < 1000) r += "零";
        r += chineseNum4(hi) + "万";
    } else if (top > 0 && lo > 0) { r += "零"; }
    if (lo > 0) {
        if ((top > 0 || hi > 0) && lo < 1000) r += "零";
        r += chineseNum4(lo);
    }
    return r;
}

static String makeChapterTitle(uint32_t num) {
    return String("第") + toChineseNumber(num) + String("章");
}

uint32_t ChapterManager::writeFixedSegments(File &chFile, uint32_t fileSize) {
    const uint32_t SEG_SIZE = 32768;
    uint32_t numSegs = (fileSize + SEG_SIZE - 1) / SEG_SIZE;
    for (uint32_t seg = 0; seg < numSegs; seg++) {
        const uint32_t off = seg * SEG_SIZE;
        String title = makeChapterTitle(seg + 1);
        uint16_t tlen = title.length();
        const uint32_t pz = 0;
        chFile.write((uint8_t*)&pz, 4);
        chFile.write((uint8_t*)&off, 4);
        chFile.write((uint8_t*)&tlen, 2);
        chFile.write((const uint8_t*)title.c_str(), tlen);
    }
    return numSegs;
}

// ========== 预扫描：检测主模式 ==========

// 每组的统计信息
struct PatternStat {
    uint16_t count;     // 命中行数
    uint16_t uniqueNum; // 不同序号数
};

// 从章节标题行中提取序号（用于去重率计算）
// 简化实现：取行中出现的第一个连续数字（阿拉伯或中文数字哈希）
static uint32_t extractChapterNumber(const String& line) {
    // 尝试提取阿拉伯数字
    uint32_t num = 0;
    bool foundDigit = false;
    for (unsigned int i = 0; i < line.length(); i++) {
        if (line[i] >= '0' && line[i] <= '9') {
            num = num * 10 + (line[i] - '0');
            foundDigit = true;
        } else if (foundDigit) {
            break;
        }
    }
    if (foundDigit && num > 0) return num;

    // 无阿拉伯数字：用中文数字的简单哈希（字节累加）
    // 用于去重比较，不要求精确转换
    uint32_t hash = 0;
    for (unsigned int i = 0; i < line.length(); i++) {
        hash = hash * 31 + (uint8_t)line[i];
    }
    return hash | 0x80000000;  // 高位置1区分真实数字
}

// 权重表
static float getGroupWeight(ChapterDetect::PatternGroup pg) {
    switch (pg) {
        case ChapterDetect::PG_DI_CHAPTER: return 1.0f;
        case ChapterDetect::PG_DI_VOLUME:  return 1.0f;
        case ChapterDetect::PG_SPECIAL:    return 0.8f;
        case ChapterDetect::PG_ENGLISH:    return 0.9f;
        case ChapterDetect::PG_NUMERIC:    return 0.3f;
        case ChapterDetect::PG_DIVIDER:    return 0.5f;
        default: return 0.0f;
    }
}

// 每组独立的去重统计（单遍扫描）
static const int UNIQUE_TABLE_SIZE = 64;
static uint32_t uniqueTables[5][UNIQUE_TABLE_SIZE];
static int uniqueCounts[5] = {};

static void uniqueTableReset() { memset(uniqueCounts, 0, sizeof(uniqueCounts)); }

static void uniqueTableAdd(int gi, uint32_t val) {
    int &count = uniqueCounts[gi];
    if (count >= UNIQUE_TABLE_SIZE) return;
    for (int i = 0; i < count; i++) {
        if (uniqueTables[gi][i] == val) return;
    }
    uniqueTables[gi][count++] = val;
}

uint8_t ChapterManager::detectPrimaryPattern(std::function<void(int, int)> progressCb) {
    if (!file || !(*file) || fileSize == 0) return ChapterDetect::PG_ALL;

    // 预扫描范围：min(512KB, fileSize)
    const uint32_t PRESCAN_SIZE = 512 * 1024;
    uint32_t scanLimit = (fileSize < PRESCAN_SIZE) ? fileSize : PRESCAN_SIZE;

    // 分配预扫描缓冲区（分配失败则不过滤）
    uint8_t *buf = (uint8_t*)heap_caps_malloc(SCAN_BUF_SIZE, MALLOC_CAP_SPIRAM);
    if (!buf) return ChapterDetect::PG_ALL;
    size_t bufSize = SCAN_BUF_SIZE;
    uniqueTableReset();

    // 分组计数器
    PatternStat stats[6] = {};  // 索引 0-5 对应 PG_NONE 到 PG_DIVIDER
    uint16_t dividerCount = 0;  // 分隔线单独计数，不参与评分

    file->seek(0);
    uint32_t filePos = 0;
    String lineBuf;
    lineBuf.reserve(128);

    while (filePos < scanLimit) {
        size_t toRead = bufSize;
        if (toRead > scanLimit - filePos) toRead = scanLimit - filePos;
        size_t bytesRead = file->read(buf, toRead);
        if (bytesRead == 0) break;

        const uint8_t *p = buf;
        const uint8_t *end = buf + bytesRead;
        uint32_t localPos = filePos;

        while (p < end && localPos < scanLimit) {
            if (*p == '\n' || *p == '\r') {
                if (lineBuf.length() > 0) {
                    String cleanLine = ChapterDetect::cleanChapterTitle(lineBuf);
                    if (ChapterDetect::isLikelyFalsePositive(cleanLine)) {
                        lineBuf = "";
                        // 跳过换行
                        if (*p == '\r') { p++; localPos++; if (p < end && *p == '\n') { p++; localPos++; } }
                        else { p++; localPos++; }
                        continue;
                    }

                    ChapterDetect::PatternGroup grp = ChapterDetect::classifyLine(cleanLine);
                    if (grp == ChapterDetect::PG_DIVIDER) {
                        dividerCount++;
                    } else if (grp != ChapterDetect::PG_NONE) {
                        int gi = __builtin_ctz(grp);
                        stats[gi].count++;
                        uniqueTableAdd(gi, extractChapterNumber(cleanLine));
                    }
                }
                lineBuf = "";
                if (*p == '\r') {
                    p++; localPos++;
                    if (p < end && *p == '\n') { p++; localPos++; }
                } else {
                    p++; localPos++;
                }
                continue;
            }
            lineBuf += (char)(*p);
            p++; localPos++;
        }
        filePos = localPos;
        if (progressCb) progressCb((int)filePos, (int)scanLimit);
        vTaskDelay(0);
    }
    lineBuf = "";
    if (progressCb) progressCb((int)scanLimit, (int)scanLimit);

    free(buf);
    for (int gi = 0; gi < 5; gi++) {
        stats[gi].uniqueNum = uniqueCounts[gi];
    }

    // 计算评分
    struct ScoreEntry {
        int groupIndex;
        float score;
    };
    ScoreEntry entries[5];
    for (int i = 0; i < 5; i++) {
        ChapterDetect::PatternGroup pg = (ChapterDetect::PatternGroup)(1 << i);
        float weight = getGroupWeight(pg);
        float uniquenessBonus = 1.0f;
        if (stats[i].count >= 3) {
            float ratio = (float)stats[i].uniqueNum / stats[i].count;
            uniquenessBonus = (ratio >= 0.5f) ? 1.0f : 0.3f;
        }
        entries[i] = { i, stats[i].count * weight * uniquenessBonus };
    }

    // 按 score 降序排列
    for (int i = 0; i < 4; i++) {
        for (int j = i + 1; j < 5; j++) {
            if (entries[j].score > entries[i].score) {
                ScoreEntry tmp = entries[i];
                entries[i] = entries[j];
                entries[j] = tmp;
            }
        }
    }

    CHLOG("Pre-scan results:");
    for (int i = 0; i < 5; i++) {
        int gi = entries[i].groupIndex;
        CHLOG("  G%d: count=%u uniqueNum=%u score=%.1f",
              gi + 1, stats[gi].count, stats[gi].uniqueNum, entries[i].score);
    }

    // 选择主模式
    uint8_t allowed = ChapterDetect::PG_NONE;
    const float MIN_SCORE = 5.0f;

    if (entries[0].score < MIN_SCORE) {
        // 无真正章节标记 → 分隔线足够多时用分隔线，否则走无章节回退
        if (dividerCount >= 3) {
            CHLOG("No dominant pattern, but %u dividers found → PG_DIVIDER", dividerCount);
            return ChapterDetect::PG_DIVIDER;
        }
        CHLOG("No dominant pattern, using PG_NONE (no-chapter mode)");
        return ChapterDetect::PG_NONE;
    }

    allowed |= (1 << entries[0].groupIndex);
    CHLOG("Primary pattern: G%d", entries[0].groupIndex + 1);

    // 第二名 score >= 第一名的 30% → 也加入
    if (entries[1].score >= entries[0].score * 0.3f && entries[1].score >= MIN_SCORE) {
        allowed |= (1 << entries[1].groupIndex);
        CHLOG("Secondary pattern: G%d", entries[1].groupIndex + 1);
    }

    return allowed;
}

// ========== 缓存构建（核心算法） ==========

bool ChapterManager::buildCache(std::function<void(int, int, int)> progressCb) {
    BKLOG("CM.buildCache: START filePath='%s' fileSize=%lu", filePath.c_str(), fileSize);
    if (!file || !(*file) || filePath.isEmpty() || fileSize == 0) {
        BKLOG("CM.buildCache: invalid state (file=%d filePath.len=%d fileSize=%lu)",
              file ? 1 : 0, filePath.length(), fileSize);
        return false;
    }

    bool twdtSubscribed = (esp_task_wdt_status(NULL) == ESP_OK);
    if (twdtSubscribed) esp_task_wdt_delete(NULL);

    uint8_t *buf = (uint8_t*)heap_caps_malloc(SCAN_BUF_SIZE, MALLOC_CAP_SPIRAM);
    if (!buf) {
        BKLOG("CM.buildCache: buf alloc FAILED");
        if (twdtSubscribed) esp_task_wdt_add(NULL);
        return false;
    }
    const size_t bufSize = SCAN_BUF_SIZE;
    auto freeBuf = [&]() {
        if (buf) { heap_caps_free(buf); buf = nullptr; }
    };

    String chPath = cachePath();
    BKLOG("CM.buildCache: chPath='%s' len=%d", chPath.c_str(), chPath.length());
    int lastSlash = chPath.lastIndexOf('/');
    if (lastSlash > 0) {
        String dir = chPath.substring(0, lastSlash + 1);
        BKLOG("CM.buildCache: dir='%s' exists=%d", dir.c_str(), SD_MMC.exists(dir));
        if (!SD_MMC.exists(dir)) {
            bool mk = SD_MMC.mkdir(dir);
            BKLOG("CM.buildCache: mkdir=%d existsNow=%d", mk, SD_MMC.exists(dir));
        }
    }
    if (SD_MMC.exists(chPath)) SD_MMC.remove(chPath);

    File chFile = SD_MMC.open(chPath, FILE_WRITE);
    if (!chFile) {
        BKLOG("CM.buildCache: open chFile FAILED");
        freeBuf();
        if (twdtSubscribed) esp_task_wdt_add(NULL);
        return false;
    }
    BKLOG("CM.buildCache: chFile opened OK");

    uint32_t placeholder = 0;
    chFile.write((uint8_t*)&placeholder, 4);

    // pageIndex 字段保留（兼容格式），固定写入 0
    // 三章缓存策略不再依赖全局页索引
    const uint32_t pageIdxZero = 0;

    auto writeEntry = [&](uint32_t chIdx, uint32_t off, const String& title) {
        // UTF-8 安全截断到 MAX_TITLE_LEN 字节，避免切断多字节字符
        String safeTitle = title;
        if (safeTitle.length() > MAX_TITLE_LEN) {
            safeTitle = Reader::utf8SafeSubstring(safeTitle, MAX_TITLE_LEN);
        }
        uint16_t tlen = safeTitle.length();

        char fallback[16];
        const char *titlePtr = safeTitle.c_str();
        if (tlen == 0) {
            tlen = snprintf(fallback, sizeof(fallback), "第%lu章", (unsigned long)(chIdx + 1));
            titlePtr = fallback;
        }
        chFile.write((uint8_t*)&pageIdxZero, 4);
        chFile.write((uint8_t*)&off, 4);
        chFile.write((uint8_t*)&tlen, 2);
        chFile.write((const uint8_t*)titlePtr, tlen);
    };

    // ---- 统一进度尺度：prescan + full scan ----
    uint32_t prescanLimit = (fileSize > 32768)
        ? ((fileSize < 512u * 1024) ? fileSize : 512u * 1024)
        : 0;  // 小于 32KB 跳过预扫描
    uint32_t totalWork = prescanLimit + fileSize;

    // ---- 预扫描：检测主模式 ----
    uint8_t allowedGroups = ChapterDetect::PG_ALL;
    if (fileSize > 32768) {  // 小于 32KB 的文件不做预扫描
        if (progressCb) progressCb(0, (int)totalWork, 0);
        allowedGroups = detectPrimaryPattern([&](int done, int total) {
            if (progressCb) progressCb(done, (int)totalWork, 0);
        });
        if (allowedGroups == ChapterDetect::PG_NONE) {
            // 预扫描未发现有效模式 → 直接走无章节分段，不扫描全文
            uint32_t placeholder2 = 0;
            chFile.seek(0);
            chFile.write((uint8_t*)&placeholder2, 4);

            uint32_t numSegs = writeFixedSegments(chFile, fileSize);
            chFile.seek(0);
            chFile.write((uint8_t*)&numSegs, 4);
            chFile.close();
            writeCacheVersion();
            chapterCount = numSegs;
            hasPrologue = false;
            freeBuf();
            if (progressCb) progressCb((int)totalWork, (int)totalWork, 0);
            if (twdtSubscribed) esp_task_wdt_add(NULL);
            BKLOG("CM.buildCache: no-pattern mode numSegs=%lu", numSegs);
            return true;
        }
        CHLOG("Pre-scan done, allowedGroups=0x%02X", allowedGroups);
    }

    file->seek(0);
    uint32_t filePos = 0;
    uint32_t lastReported = 0;
    uint32_t lineStart = 0;
    String lineBuf;
    lineBuf.reserve(128);
    uint32_t chapterCountWritten = 0;
    uint32_t firstChapterOffset = 0xFFFFFFFF;  // 记录首个章节偏移，用于判断是否需要序章

    while (filePos < fileSize) {
        size_t toRead = bufSize;
        if (toRead > fileSize - filePos) toRead = fileSize - filePos;
        size_t bytesRead = file->read(buf, toRead);
        if (bytesRead == 0) {
            // SD 读取失败：删除半成品缓存文件，避免下次 cacheExists 误判为有效
            // 半成品缓存的 chapterCountWritten 与实际条目不匹配会导致读取越界
            BKLOG("CM.buildCache: SD read failed at pos=%lu, aborting", filePos);
            chFile.close();
            SD_MMC.remove(chPath);
            freeBuf();
            if (twdtSubscribed) esp_task_wdt_add(NULL);
            return false;
        }

        const uint8_t *p = buf;
        const uint8_t *end = buf + bytesRead;
        uint32_t localPos = filePos;

        while (p < end) {
            if (*p == '\n' || *p == '\r') {
                if (lineBuf.length() > 0) {
                    String cleanLine = ChapterDetect::cleanChapterTitle(lineBuf);
                    if (ChapterDetect::isChapterLineFiltered(cleanLine, allowedGroups)) {
                        if (firstChapterOffset == 0xFFFFFFFF)
                            firstChapterOffset = lineStart;
                        writeEntry(chapterCountWritten, lineStart, cleanLine);
                        chapterCountWritten++;
                    }
                }
                lineBuf = "";
                lineStart = localPos + 1;

                if (*p == '\r') {
                    p++; localPos++;
                    if (p < end && *p == '\n') { p++; localPos++; lineStart = localPos; }
                } else {
                    p++; localPos++;
                    lineStart = localPos;
                }
                continue;
            }

            lineBuf += (char)(*p);
            p++; localPos++;
        }

        filePos = localPos;

        if (progressCb) {
            if (filePos - lastReported >= fileSize / 50) {
                progressCb((int)(prescanLimit + filePos), (int)totalWork, 0);
                lastReported = filePos;
            }
        }

        vTaskDelay(0);
    }

    if (lineBuf.length() > 0) {
        String cleanLine = ChapterDetect::cleanChapterTitle(lineBuf);
        if (ChapterDetect::isChapterLineFiltered(cleanLine, allowedGroups)) {
            if (firstChapterOffset == 0xFFFFFFFF)
                firstChapterOffset = lineStart;
            writeEntry(chapterCountWritten, lineStart, cleanLine);
            chapterCountWritten++;
        }
    }
    lineBuf = "";

    // 触发无章节模式：0 章，或平均每章 > 512KB（章节密度过低，无导航价值）
    const uint32_t AVG_CHAPTER_THRESHOLD = 512 * 1024;
    bool noChapterMode = (chapterCountWritten == 0) ||
        (fileSize / chapterCountWritten > AVG_CHAPTER_THRESHOLD);

    if (noChapterMode) {
        chFile.seek(4);
        firstChapterOffset = 0;
        chapterCountWritten = writeFixedSegments(chFile, fileSize);
    }

    chFile.seek(0);
    chFile.write((uint8_t*)&chapterCountWritten, 4);
    chFile.close();

    writeCacheVersion();

    chapterCount = chapterCountWritten;
    hasPrologue = (firstChapterOffset != 0xFFFFFFFF && firstChapterOffset > 0);

    freeBuf();

    if (progressCb) progressCb((int)totalWork, (int)totalWork, 0);

    if (twdtSubscribed) esp_task_wdt_add(NULL);
    BKLOG("CM.buildCache: DONE chapterCount=%lu hasPrologue=%d", chapterCount, hasPrologue);
    return true;
}

// ========== 查询接口 ==========

// 外部章节索引 → 内部缓存索引（hasPrologue 时 index 0 为序章）
static uint32_t toInternal(uint32_t extIdx, bool hasPrologue) {
    if (!hasPrologue) return extIdx;
    return extIdx == 0 ? 0xFFFFFFFF : extIdx - 1;  // 0xFFFFFFFF = 序章标志
}

uint32_t ChapterManager::getCount() const {
    uint32_t raw = chapterCount;
    if (raw == 0) {
        String path = cachePath();
        if (path.isEmpty() || !SD_MMC.exists(path)) return 0;
        File f = SD_MMC.open(path, FILE_READ);
        if (!f) return 0;
        f.read((uint8_t*)&raw, 4);
        f.close();
    }
    return raw + (hasPrologue ? 1 : 0);
}

ChapterManager::ChapterInfo ChapterManager::getInfo(uint32_t chapterIndex) {
    ChapterInfo info;
    info.offset = 0;
    info.title = "";

    uint32_t cnt = getCount();
    if (chapterIndex >= cnt) return info;

    // 序章：合成条目
    if (hasPrologue && chapterIndex == 0) {
        info.offset = 0;
        info.title = "序章";
        return info;
    }

    uint32_t internalIdx = hasPrologue ? chapterIndex - 1 : chapterIndex;

    if (!entriesLoaded && cnt > 0) {
        loadToPSRAM();
    }

    if (entriesLoaded && internalIdx < entries.size()) {
        info.offset = entries[internalIdx].offset;
        info.title = String(entries[internalIdx].title);
        return info;
    }

    String path = cachePath();
    if (path.isEmpty()) return info;
    File chFile = SD_MMC.open(path, FILE_READ);
    if (!chFile) return info;

    // 利用位置缓存：如果连续读取且索引递增，直接从上次位置继续
    // 否则从头遍历
    // 新格式每条目：pageIndex(4B) + offset(4B) + titleLen(2B) + title(变长) = ENTRY_HEADER_SIZE + titleLen
    uint32_t pos;
    if (hasInfoCache && internalIdx == getInfoLastIndex + 1) {
        pos = getInfoLastPos;
    } else {
        pos = 4;
        for (uint32_t i = 0; i < internalIdx; i++) {
            if (pos + ENTRY_HEADER_SIZE > (uint32_t)chFile.size()) { chFile.close(); return info; }
            chFile.seek(pos);
            uint32_t pageIdx, off;
            uint16_t tLen;
            if (chFile.read((uint8_t*)&pageIdx, 4) != 4) { chFile.close(); return info; }
            if (chFile.read((uint8_t*)&off, 4) != 4) { chFile.close(); return info; }
            if (chFile.read((uint8_t*)&tLen, 2) != 2) { chFile.close(); return info; }
            // tLen 合理性检查：防止损坏文件导致 pos 溢出或越界
            // titleBuf 大小为 129 字节，因此 tLen 上限为 128
            if (tLen > 128 || (uint32_t)chFile.size() < pos + ENTRY_HEADER_SIZE + tLen) { chFile.close(); return info; }
            pos = pos + ENTRY_HEADER_SIZE + tLen;
        }
    }

    chFile.seek(pos);
    uint32_t pageIdx, off;
    uint16_t tLen;
    if (chFile.read((uint8_t*)&pageIdx, 4) != 4) { chFile.close(); return info; }
    if (chFile.read((uint8_t*)&off, 4) != 4) { chFile.close(); return info; }
    if (chFile.read((uint8_t*)&tLen, 2) != 2) { chFile.close(); return info; }
    info.offset = off;

    // 额外检查：确保文件剩余空间足够读取 tLen 字节
    if (tLen > 0 && tLen <= 128 && pos + ENTRY_HEADER_SIZE + tLen <= (uint32_t)chFile.size()) {
        char titleBuf[129];
        if (chFile.read((uint8_t*)titleBuf, tLen) == tLen) {
            titleBuf[tLen] = 0;
            info.title = String(titleBuf);
        }
    }

    // 更新位置缓存
    hasInfoCache = true;
    getInfoLastIndex = internalIdx;
    getInfoLastPos = pos + ENTRY_HEADER_SIZE + tLen;

    chFile.close();
    return info;
}

uint32_t ChapterManager::getInfoBatch(uint32_t startIndex, ChapterInfo* outInfos, uint32_t count) {
    if (!outInfos || count == 0) return 0;

    uint32_t cnt = getCount();
    if (startIndex >= cnt) return 0;
    if (startIndex + count > cnt) count = cnt - startIndex;

    uint32_t written = 0;

    // ---- 序章（合成条目） ----
    if (hasPrologue && startIndex == 0) {
        outInfos[0].offset = 0;
        outInfos[0].title = "序章";
        written = 1;
        if (count == 1) return 1;
        // 继续读取后续真实章节
        startIndex = 1;
        count--;
        outInfos++;
    }

    // ---- 真实章节 ----
    uint32_t internalStart = hasPrologue ? startIndex - 1 : startIndex;
    uint32_t internalCnt   = count;

    if (!entriesLoaded && chapterCount > 0) {
        loadToPSRAM();
    }

    // PSRAM 路径
    if (entriesLoaded && internalStart < entries.size()) {
        for (uint32_t i = 0; i < internalCnt; i++) {
            uint32_t idx = internalStart + i;
            if (idx >= entries.size()) { internalCnt = i; break; }
            outInfos[i].offset = entries[idx].offset;
            outInfos[i].title = String(entries[idx].title);
            written++;
        }
        return written;
    }

    // 文件读取路径
    String path = cachePath();
    if (path.isEmpty()) return written;
    File chFile = SD_MMC.open(path, FILE_READ);
    if (!chFile) return written;

    uint32_t pos = 4;
    if (internalStart > 0) {
        if (hasInfoCache && internalStart == getInfoLastIndex + 1) {
            pos = getInfoLastPos;
        } else {
            for (uint32_t i = 0; i < internalStart; i++) {
                if (pos + ENTRY_HEADER_SIZE > (uint32_t)chFile.size()) { chFile.close(); return written; }
                chFile.seek(pos);
                uint32_t pageIdx, off;
                uint16_t tLen;
                if (chFile.read((uint8_t*)&pageIdx, 4) != 4) { chFile.close(); return written; }
                if (chFile.read((uint8_t*)&off, 4) != 4) { chFile.close(); return written; }
                if (chFile.read((uint8_t*)&tLen, 2) != 2) { chFile.close(); return written; }
                if (tLen > 128 || (uint32_t)chFile.size() < pos + ENTRY_HEADER_SIZE + tLen) { chFile.close(); return written; }
                pos = pos + ENTRY_HEADER_SIZE + tLen;
            }
        }
    }

    for (uint32_t i = 0; i < internalCnt; i++) {
        chFile.seek(pos);
        uint32_t pageIdx, off;
        uint16_t tLen;
        if (chFile.read((uint8_t*)&pageIdx, 4) != 4) break;
        if (chFile.read((uint8_t*)&off, 4) != 4) break;
        if (chFile.read((uint8_t*)&tLen, 2) != 2) break;
        if (tLen > 128 || (uint32_t)chFile.size() < pos + ENTRY_HEADER_SIZE + tLen) break;

        outInfos[i].offset = off;
        if (tLen > 0 && tLen <= 128) {
            char titleBuf[129];
            if (chFile.read((uint8_t*)titleBuf, tLen) == tLen) {
                titleBuf[tLen] = 0;
                outInfos[i].title = String(titleBuf);
            } else {
                outInfos[i].title = "";
            }
        } else {
            outInfos[i].title = "";
        }

        pos = pos + ENTRY_HEADER_SIZE + tLen;
        written++;
    }

    if (internalCnt > 0) {
        hasInfoCache = true;
        getInfoLastIndex = internalStart + internalCnt - 1;
        getInfoLastPos = pos;
    }

    chFile.close();
    return written;
}

uint32_t ChapterManager::getCurrentIndex(uint32_t currentOffset) {
    uint32_t cnt = getCount();
    if (cnt == 0) return 0;

    // 在当前偏移落在序章范围（首章之前）
    if (hasPrologue) {
        uint32_t firstRealOff = getChapterOffset(1);  // 第一个真实章节的偏移
        if (currentOffset < firstRealOff) return 0;
    }

    uint32_t rawCnt = chapterCount > 0 ? chapterCount : cnt;
    if (!entriesLoaded && rawCnt > 0) {
        loadToPSRAM();
    }

    uint32_t lo = 0, hi = rawCnt;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        uint32_t chOff;
        if (entriesLoaded && mid < entries.size()) {
            chOff = entries[mid].offset;
        } else {
            ChapterInfo info = getInfo(hasPrologue ? mid + 1 : mid);
            chOff = info.offset;
        }
        if (chOff <= currentOffset) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    uint32_t rawIdx = (lo > 0) ? lo - 1 : 0;
    return hasPrologue ? rawIdx + 1 : rawIdx;
}

uint32_t ChapterManager::getChapterOffset(uint32_t chapterIndex) {
    if (hasPrologue && chapterIndex == 0) return 0;
    uint32_t internalIdx = hasPrologue ? chapterIndex - 1 : chapterIndex;
    if (entriesLoaded && internalIdx < entries.size()) {
        return entries[internalIdx].offset;
    }
    return getInfo(chapterIndex).offset;
}

// ========== PSRAM 管理 ==========

bool ChapterManager::loadToPSRAM() {
    BKLOG("CM.loadToPSRAM: entriesLoaded=%d", entriesLoaded);
    if (entriesLoaded) return true;

    String path = cachePath();
    if (path.isEmpty() || !SD_MMC.exists(path)) { BKLOG("CM.loadToPSRAM: path empty/missing"); return false; }

    File chFile = SD_MMC.open(path, FILE_READ);
    if (!chFile) { BKLOG("CM.loadToPSRAM: open FAILED"); return false; }

    uint32_t chCount = 0;
    if (chFile.read((uint8_t*)&chCount, 4) != 4 || chCount == 0) {
        BKLOG("CM.loadToPSRAM: read count FAILED chCount=%lu", chCount);
        chFile.close();
        return false;
    }
    BKLOG("CM.loadToPSRAM: chCount=%lu", chCount);

    size_t needed = chCount * sizeof(ChapterEntry);
    size_t psramFree = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    BKLOG("CM.loadToPSRAM: needed=%u psramFree=%u", (unsigned)needed, (unsigned)psramFree);

    if (psramFree < needed) {
        BKLOG("CM.loadToPSRAM: PSRAM insufficient (%u free, need %u)",
              (unsigned)psramFree, (unsigned)needed);
        chapterCount = chCount;
        chFile.close();
        return false;
    }

    entries.reserve(chCount);
    if (entries.capacity() < chCount) {
        CHLOG("loadToPSRAM: reserve FAILED for %u entries", chCount);
        BKLOG("CM.loadToPSRAM: reserve FAILED cap=%u", (unsigned)entries.capacity());
        chapterCount = chCount;
        chFile.close();
        return false;
    }

    bool readOk = true;
    for (uint32_t i = 0; i < chCount; i++) {
        uint32_t pageIdx, off;
        uint16_t tLen;
        if (chFile.read((uint8_t*)&pageIdx, 4) != 4 ||
            chFile.read((uint8_t*)&off, 4) != 4 ||
            chFile.read((uint8_t*)&tLen, 2) != 2) {
            BKLOG("CM.loadToPSRAM: read entry FAILED at i=%lu", i);
            readOk = false;
            break;
        }
        ChapterEntry entry;
        entry.pageIndex = pageIdx;
        entry.offset = off;
        entry.titleLen = tLen;
        if (tLen > 0) {
            size_t toRead = (tLen < 63) ? tLen : 63;
            size_t n = chFile.read((uint8_t*)entry.title, toRead);
            entry.title[n] = 0;
            // UTF-8 安全：若末尾落在多字节字符中间，截断到完整字符边界
            if (n > 0 && ((uint8_t)entry.title[n - 1] & 0xC0) == 0x80) {
                int cut = n;
                while (cut > 0 && ((uint8_t)entry.title[cut - 1] & 0xC0) == 0x80) cut--;
                // 回退到起始字节之前（排除整个不完整字符）
                if (cut > 0) cut--;
                entry.title[cut] = 0;
                entry.titleLen = cut;
            }
            if (toRead < tLen) chFile.seek(chFile.position() + (tLen - toRead));
        } else {
            entry.title[0] = 0;
        }
        entries.push_back(entry);
    }

    chFile.close();

    if (readOk) {
        entriesLoaded = true;
        chapterCount = chCount;
        // 检测是否需要序章：第一个章节偏移 > 0 表示前面有前言内容
        if (chCount > 0 && entries[0].offset > 0) hasPrologue = true;
        hasInfoCache = false;
        getInfoLastIndex = 0;
        getInfoLastPos = 0;
        CHLOG("loadToPSRAM: %lu chapters loaded (%u bytes)", chCount, (unsigned)needed);
        BKLOG("CM.loadToPSRAM: OK %lu chapters hasPrologue=%d", chCount, hasPrologue);
        return true;
    }

    entries.clear();
    chapterCount = chCount;
    BKLOG("CM.loadToPSRAM: readOk=false -> FAIL");
    return false;
}

void ChapterManager::releasePSRAM() {
    entries.clear();
    entries.shrink_to_fit();
    entriesLoaded = false;
    hasInfoCache = false;
    getInfoLastIndex = 0;
    getInfoLastPos = 0;
}

