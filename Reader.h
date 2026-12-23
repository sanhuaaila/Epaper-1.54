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

// ========== 排版常量 ==========
#define MAX_PAGE_LINES       ((SCREEN_HEIGHT - TOP_MARGIN - BOTTOM_MARGIN) / 8 + 1)

// ========== 自定义 PSRAM 分配器（强制从 SPI PSRAM 分配） ==========
template <typename T>
struct PSRAMAllocator {
    using value_type = T;
    PSRAMAllocator() = default;
    template <typename U>
    constexpr PSRAMAllocator(const PSRAMAllocator<U>&) noexcept {}
    T* allocate(std::size_t n) {
        if (n > static_cast<std::size_t>(-1) / sizeof(T)) return nullptr;
        void* p = heap_caps_malloc(n * sizeof(T), MALLOC_CAP_SPIRAM);
        return static_cast<T*>(p);
    }
    void deallocate(T* p, std::size_t) noexcept { heap_caps_free(p); }
};
template <typename T, typename U>
bool operator==(const PSRAMAllocator<T>&, const PSRAMAllocator<U>&) { return true; }
template <typename T, typename U>
bool operator!=(const PSRAMAllocator<T>&, const PSRAMAllocator<U>&) { return false; }

// ========== 单页缓存（按需排版，页面常驻内存仅 3 页窗口） ==========
struct CachedPage {
    String   text;                              // 整页文本（\n 分隔各行）
    uint32_t startOffset = 0;                   // 此页在文件中的起始字节偏移
    uint32_t endOffset   = 0;                   // 下一页起始字节偏移
    uint32_t chapterIndex = 0;                  // 所属章节索引
    uint8_t  lineLetterSpace[MAX_PAGE_LINES];   // 每行两端对齐的 letter_space (px)
    uint8_t  lineCount   = 0;                   // 实际行数
    bool     nextPageIndent = false;            // 下一页是否需要段首缩进
};

class Reader {
public:
    Reader();
    ~Reader();

    // ========== 打开/关闭（O(1)，与文件大小无关） ==========
    bool open(const String &path, const lv_font_t *font,
              int screenWidth, int screenHeight,
              int leftMargin, int rightMargin, int topMargin, int bottomMargin,
              std::function<void(int, int)> progressCb = nullptr);
    void close();

    // ========== 翻页（单页窗口 + 有界前探，严格 O(1)） ==========
    bool nextPage();
    bool prevPage();

    // ========== 跳转（O(1) 定长索引 + 单页排版） ==========
    bool jumpToOffset(uint32_t byteOffset);
    bool jumpToChapter(uint32_t chapterIndex);

    // ========== 缓存管理 ==========
    static void removeCacheByBookPath(const String& bookPath);
    static String getBookBaseName(const String& fullPath);
    static String utf8SafeSubstring(const String& src, int maxBytes);

    // ========== 状态查询 ==========
    uint32_t getCurrentOffset() const { return currentOffset; }
    uint32_t getFileSize() const { return fileSize; }
    bool isOpen() const { return (bool)file; }
    const String& getCurrentPath() const { return filePath; }
    const CachedPage* getCurrentCachedPage() const { return &curPage; }

    int getPageLines()     const { return pageLines; }
    int getFontLineHeight() const { return fontLineHeight; }
    int getIndentWidth() const;

    uint32_t getCurrentChapterIndex() const { return currentChapter; }
    int32_t  getCurrentPageInChapter() const { return currentPageInChapter; }

    // ========== 章节索引 ==========
    ChapterManager chapterMgr;

private:
    struct PageLayoutResult {
        String text;
        uint32_t nextOffset;
        uint8_t  lineLetterSpace[MAX_PAGE_LINES];
        uint8_t  lineCount;
        bool     nextPageIndent;
    };

    PageLayoutResult layoutPage(uint32_t startOffset, bool startWithIndent = false,
                                  uint32_t chapterEndOff = 0);
    uint16_t getCharWidth(uint32_t charCode) const;

    static bool isLineStartProhibited(uint32_t charCode);
    static bool isLineEndProhibited(uint32_t charCode);
    uint16_t pullBackLastChar(String& outText, int lineStartPos,
                               char* pulledBytes, int& pulledByteLen);
    uint8_t calcLetterSpace(int linePixelWidth, int lineCharCount,
                             int maxWidth, bool isParagraphEnd) const;

    // ========== 单页排版与预取 ==========
    bool preparePage(uint32_t chapterIdx, uint32_t startOffset, bool indent,
                     uint32_t endOffset, CachedPage& out);
    bool loadPageAtChapter(uint32_t chapterIdx, uint32_t offset, bool indent);
    void prefetchForward();
    bool fillPrevBatch();
    uint32_t chapterStartOf(uint32_t chapterIdx) const;
    uint32_t chapterEndOf(uint32_t chapterIdx) const;
    void syncIndex();

    CachedPage curPage;
    CachedPage nextPageCache;
    bool hasNextCache = false;
    std::vector<CachedPage, PSRAMAllocator<CachedPage>> prevBatch;

    // ========== 路径与进度 ==========
    String cacheDirPath() const;
    String offsetPath() const;
    void saveProgress();
    uint32_t loadProgress();
    void maybeAutoSave();

    // ========== 排版参数 ==========
    const lv_font_t *font = nullptr;
    int maxLineWidth = 0;
    int maxPageHeight = 0;
    int pageLines = 0;
    int fontLineHeight = 0;

    // ========== 文件与位置 ==========
    File file;
    String filePath;
    uint32_t fileSize = 0;
    uint32_t currentOffset = 0;
    uint32_t currentChapter = 0;
    int32_t currentPageInChapter = 0;

    unsigned long lastSaveTime = 0;
    uint32_t lastSavedOffset = 0;
    uint32_t lastIndexEpoch = 0;
};

#endif
