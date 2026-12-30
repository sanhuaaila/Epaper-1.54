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

// ========== 单页缓存（按需排版，常驻仅当前页 + 相邻预取页） ==========
// 不变量：
//   [startOffset, endOffset) 为源文件字节区间；endOffset 为 UTF-8 字符边界。
//   text 中 '\n' 分隔各行（含排版注入的段首缩进与段间空行）。
//   lineLetterSpace[i] 为第 i 行在真实字体下实测求得的均匀 LVGL letter_space（px）；
//   lineExtraDots[i] 表示前 N 个字符间隙再各 +1px，用于整数字距无法精确填满版心时的
//   精确两端对齐（实测总宽 == maxLineWidth，绝不溢出）。
struct CachedPage {
    String   text;
    uint32_t startOffset = 0;
    uint32_t endOffset   = 0;
    uint32_t chapterIndex = 0;
    std::vector<int16_t, PSRAMAllocator<int16_t>> lineLetterSpace;
    std::vector<uint8_t, PSRAMAllocator<uint8_t>> lineExtraDots;
    uint8_t  lineCount   = 0;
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

    // ========== 翻页（确定性页边界 + 有界反向锚定，严格有界 I/O） ==========
    bool nextPage();
    bool prevPage();

    // ========== 跳转（O(1) 定长索引 + 单页排版） ==========
    bool jumpToOffset(uint32_t byteOffset);
    bool jumpToChapter(uint32_t chapterIndex);

    // ========== 路径工具 ==========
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
    void setLayoutOptimize(bool on);
    bool getLayoutOptimize() const { return layoutOptimize_; }

    uint32_t getCurrentChapterIndex() const { return currentChapter; }
    int32_t  getCurrentPageInChapter() const { return currentPageInChapter; }

    // ========== 章节索引 ==========
    ChapterManager chapterMgr;

private:
    struct PageLayoutResult {
        String text;
        uint32_t nextOffset = 0;
        std::vector<int16_t, PSRAMAllocator<int16_t>> lineLetterSpace;
        std::vector<uint8_t, PSRAMAllocator<uint8_t>> lineExtraDots;
        std::vector<uint32_t, PSRAMAllocator<uint32_t>> lineStartOffsets;
        uint8_t lineCount = 0;
    };

    // 实测行切分引擎：正向排版与反向锚定共用同一套行边界
    PageLayoutResult layoutLines(uint32_t startOffset, uint32_t chapterStartOff,
                                 uint32_t endOff, int maxLines,
                                 bool collectStarts, bool needLetterSpace);
    PageLayoutResult layoutPage(uint32_t startOffset, uint32_t chapterStartOff, uint32_t chapterEndOff);
    uint16_t getCharWidth(uint32_t charCode) const;

    static bool isLineStartProhibited(uint32_t charCode);
    static bool isLineEndProhibited(uint32_t charCode);
    static bool isCombiningChar(uint32_t charCode);
    int16_t calcMeasuredLetterSpace(const String& line, int maxWidth, uint8_t& extraDots) const;

    // ========== 单页缓存与预取 ==========
    bool preparePage(uint32_t chapterIdx, uint32_t startOffset,
                     uint32_t endOffset, CachedPage& out);
    bool loadPageAtChapter(uint32_t chapterIdx, uint32_t offset);
    void prefetchForward();
    uint32_t chapterStartOf(uint32_t chapterIdx) const;
    uint32_t chapterEndOf(uint32_t chapterIdx) const;
    void syncIndex();

    // ========== 页边界索引：SD 定长记录，O(1) 反向翻页，无章长上限 ==========
    String pageIndexPath() const;
    bool pageIndexReset(uint32_t startOffset, uint32_t chapter);
    bool pageIndexAppend(uint32_t startOffset, uint32_t chapter);
    bool pageIndexRead(uint32_t idx, uint32_t& startOffset, uint32_t& chapter);
    bool pageIndexLoad(uint32_t curStart, uint32_t curChapter);
    void pageIndexClose();

    CachedPage curPage;
    CachedPage nextPageCache;
    bool hasNextCache = false;

    // 页起点热栈（固定 64 项，约 512B）：SD 页边界索引的内存缓存，加速顺序正反翻页；
    // 真相在 SD 定长索引（16B 头 + 8B/页），栈空时直接 O(1) 读索引，不依赖章长上限或行网格假设。
    static constexpr int PAGE_HISTORY_CAP = 64;
    static constexpr uint32_t PAGE_INDEX_MAGIC  = 0x50494731u;  // "PIG1"
    static constexpr uint32_t PAGE_INDEX_HEADER = 16;
    static constexpr uint32_t PAGE_INDEX_REC    = 8;
    struct PageMark { uint32_t start; uint32_t chapter; };
    PageMark pageHistory[PAGE_HISTORY_CAP];
    int pageHistoryCount = 0;
    void pushPageHistory(uint32_t start, uint32_t chapter);

    File     pageIndexFile;
    uint32_t pageIndexCount = 0;
    uint32_t pageIndexPos   = 0;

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
    bool layoutOptimize_ = true;   // 排版优化开关：避头尾/两端对齐/缩进/空行折叠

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
