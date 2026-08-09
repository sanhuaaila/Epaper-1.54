#ifndef READER_H
#define READER_H

#include <Arduino.h>
#include <FS.h>
#include <SD_MMC.h>
#include <functional>
#include <vector>
#include <esp_heap_caps.h>
#include "lvgl.h"
#include "user_config.h"
#include "ChapterManager.h"
#include "ReaderCache.h"

// ========== 排版常量 ==========
// 最大页行数：基于屏幕高度和最小合理字体行高(8px)自动计算
// 200px 屏幕：(190-10)/8+1=24 行，400px 屏幕：(400-10)/8+1=50 行
// 确保任何合理字体配置下 pageLines 都不会被 clamp 到此上限
#define MAX_PAGE_LINES       ((SCREEN_HEIGHT - TOP_MARGIN - BOTTOM_MARGIN) / 8 + 1)
#define SAFETY_MARGIN_RATIO  0.02f   // 安全余量比例（maxLineWidth 的 2.0%，约 4px）

// ========== 自定义 PSRAM 分配器（强制从 SPI PSRAM 分配） ==========
template <typename T>
struct PSRAMAllocator {
    using value_type = T;

    PSRAMAllocator() = default;
    template <typename U>
    constexpr PSRAMAllocator(const PSRAMAllocator<U>&) noexcept {}

    T* allocate(std::size_t n) {
        if (n > static_cast<std::size_t>(-1) / sizeof(T))
            return nullptr;
        void* p = heap_caps_malloc(n * sizeof(T), MALLOC_CAP_SPIRAM);
        if (!p) return nullptr;
        return static_cast<T*>(p);
    }

    void deallocate(T* p, std::size_t) noexcept { heap_caps_free(p); }
};

template <typename T, typename U>
bool operator==(const PSRAMAllocator<T>&, const PSRAMAllocator<U>&) { return true; }
template <typename T, typename U>
bool operator!=(const PSRAMAllocator<T>&, const PSRAMAllocator<U>&) { return false; }

// ========== 缓存页面 ==========
struct CachedPage {
    String text;                             // 整页文本（\n 分隔各行）
    uint32_t startOffset;                    // 此页在文件中的起始字节偏移
    uint8_t  lineLetterSpace[MAX_PAGE_LINES]; // 每行两端对齐的 letter_space (px)
    uint8_t  lineCount;                      // 实际行数
};

// ========== 章节文本缓存 ==========
struct ChapterTextCache {
    uint32_t chapterIndex = 0;
    std::vector<CachedPage, PSRAMAllocator<CachedPage>> pages;
    bool valid = false;
};

class Reader {
public:
    Reader();
    ~Reader();

    // ========== 打开/关闭 ==========
    // font 行高自动从 font->line_height 读取，无需手动传入回退值
    bool open(const String &path, const lv_font_t *font,
              int screenWidth, int screenHeight,
              int leftMargin, int rightMargin, int topMargin, int bottomMargin,
              std::function<void(int, int)> progressCb = nullptr);
    void close();

    // ========== 翻页（直接从内存缓存取页） ==========
    bool nextPage();
    bool prevPage();

    // ========== 跳转 ==========
    bool jumpToOffset(uint32_t byteOffset);

    // ========== 缓存管理 ==========
    void removeCacheDir();
    static void removeCacheByBookPath(const String& bookPath);

    // 从完整路径提取干净书名（去除目录前缀和扩展名，转义特殊字符）
    static String getBookBaseName(const String& fullPath);

    // UTF-8 安全按字节截断：从 start 起取 maxBytes 字节，若末尾落在多字节字符中间则回退到完整字符边界
    // 与 String::substring(0, maxBytes) 不同，本函数保证不产生无效 UTF-8 序列
    static String utf8SafeSubstring(const String& src, int maxBytes);

    // ========== 状态查询 ==========
    uint32_t getCurrentOffset() const { return currentOffset; }
    uint32_t getFileSize() const { return fileSize; }
    bool isOpen() const { return (bool)file; }
    const String& getCurrentPath() const { return filePath; }

    const CachedPage* getCurrentCachedPage() const;

    // 运行时测量的排版参数（供显示层使用，open() 之前返回回退值）
    // 字体无效时回退到 FONT_FALLBACK_LINE_HEIGHT（基于屏幕高度自动计算）
    int getPageLines()     const { return pageLines > 0 ? pageLines : maxPageHeight / FONT_FALLBACK_LINE_HEIGHT; }
    int getFontLineHeight() const { return fontLineHeight > 0 ? fontLineHeight : FONT_FALLBACK_LINE_HEIGHT; }

    // 查询缩进字符串的实际像素宽度（运行时从字体测量，消除硬编码）
    int getIndentWidth() const;

    // 章节级进度
    uint32_t getCurrentChapterIndex() const {
        return (cachedChapterCenter >= 0) ? (uint32_t)cachedChapterCenter : 0;
    }
    int32_t  getCurrentPageInChapter() const { return currentPageInChapter; }

    // ========== 章节跳转 ==========
    ChapterManager chapterMgr;
    bool jumpToChapter(uint32_t chapterIndex);

private:
    // ========== 排版原语 ==========
    struct PageLayoutResult {
        String text;
        uint32_t nextOffset;
        uint8_t  lineLetterSpace[MAX_PAGE_LINES];
        uint8_t  lineCount;
        bool     nextPageIndent;   // 下一页是否需要行首缩进
    };
    PageLayoutResult layoutPage(uint32_t startOffset, bool startWithIndent = false,
                                  uint32_t chapterEndOff = 0);
    uint16_t getCharWidth(uint32_t charCode, const lv_font_t *f) const;
    int getSafetyMargin() const {
        // 保证至少 1px：小屏幕（maxLineWidth < 25）时 2% 不足 1px，
        // 无安全余量时 getCharWidth 的微小偏差会导致渲染超出 labelW
        int m = (int)(maxLineWidth * SAFETY_MARGIN_RATIO + 0.5f);
        return (m < 1) ? 1 : m;
    }

    // ========== 行首/行尾禁则 ==========
    static bool isLineStartProhibited(uint32_t charCode);
    static bool isLineEndProhibited(uint32_t charCode);

    // 从 outText 的 [lineStartPos, end) 范围内移除最后一个字符
    // 拉回规则：
    //   - ASCII 字符不拉回（避免拆散英文单词）
    //   - 组合附加符号（U+0300-U+036F 等）不拉回（附加到前一字形渲染，避免孤立）
    //   - 行尾禁则字符不拉回
    //   - 其他字符正常拉回
    // pulledBytes: 输出被拉回字符的 UTF-8 字节（调用方提供至少 5 字节 buffer）
    // pulledByteLen: 输出字节长度
    // 返回该字符的像素宽度，0 表示无法拉回
    uint16_t pullBackLastChar(String& outText, int lineStartPos,
                               char* pulledBytes, int& pulledByteLen);

    uint8_t calcLetterSpace(int linePixelWidth, int lineCharCount,
                             int maxWidth, bool isParagraphEnd) const;

    // ========== 缓存路径 ==========
    String cacheDirPath() const;
    String offsetPath() const;

    // ========== 进度持久化 ==========
    void saveProgress();
    uint32_t loadProgress();

    // ========== 三章内存缓存 ==========
    // 槽位: [0]=前章, [1]=当前章, [2]=后章
    ChapterTextCache chTextCache[3];
    ChapterTextCache preRenderBuf;   // 预渲染暂存区（非缓存，跨章时交换入槽）
    int32_t cachedChapterCenter = -1;
    int32_t currentPageInChapter = 0;

    void initChapterCache(uint32_t centerIdx);
    int  renderChapterToCache(int slot, uint32_t chapterIndex);
    int  renderToPreBuffer(uint32_t chapterIndex);
    void shiftCacheForward();
    void shiftCacheBackward();
    void releaseChapterCache(int slot);
    void releaseAllChapterCaches();
    int32_t findPageByOffset(int slot, uint32_t byteOffset);

    // ========== SD 卡二级缓存（解决 PSRAM 不足 + 持久化加速） ==========
    // 单文件槽位 LRU：避免 SD 卡磨损、存储膨胀、碎片化
    // 工作流程：
    //   renderChapterToCache 开始时先查 SD 缓存命中？→ 命中则反序列化跳过 layoutPage
    //   未命中 → 正常 layoutPage 渲染 → 渲染完成后序列化写入 SD 缓存
    ReaderCache sdCache;
    uint8_t bookHash[8] = {0};        // 当前书的 8 字节唯一标识
    bool     sdCacheReady = false;    // SD 缓存是否初始化成功
    uint8_t* sdCacheBuf = nullptr;    // 序列化/反序列化复用缓冲区（PSRAM 分配）

    // 序列化 ChapterTextCache 到字节流（用于 SD 缓存写入）
    // 返回实际写入的字节数，0 表示失败或超限
    size_t serializeChapter(const ChapterTextCache& cache,
                            uint8_t* buffer, size_t bufSize) const;
    // 反序列化字节流到 ChapterTextCache（用于 SD 缓存读取）
    // 返回 true 表示成功（cache 已填充），false 表示数据损坏或格式错误
    bool deserializeChapter(ChapterTextCache& cache,
                            const uint8_t* buffer, size_t dataLen) const;

    // ========== 排版参数（运行时测量） ==========
    const lv_font_t *font = nullptr;
    int maxLineWidth = 0;
    int maxPageHeight = 0;
    // lineHeight 成员已移除：行高直接从 font->line_height 读取，回退值 24 硬编码在 getFontLineHeight() 中
    int pageLines = 0;         // 实际可容纳行数，open() 中根据字体测量
    int fontLineHeight = 0;    // 字体行高，open() 中从 font->line_height 读取

    // ========== 文件句柄 ==========
    File file;
    String filePath;
    uint32_t fileSize = 0;

    // ========== 当前页状态 ==========
    uint32_t currentOffset = 0;

    // ========== 定期自动保存 ==========
    unsigned long lastSaveTime = 0;
    uint32_t lastSavedOffset = 0;
    void maybeAutoSave();
};

#endif
