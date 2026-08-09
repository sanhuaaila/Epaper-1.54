#ifndef CHAPTER_MANAGER_H
#define CHAPTER_MANAGER_H

#include <Arduino.h>
#include <FS.h>
#include <SD_MMC.h>
#include <vector>
#include <functional>
#include <esp_heap_caps.h>

// ========== 自定义 PSRAM 分配器（强制从 SPI PSRAM 分配） ==========
template <typename T>
struct ChPSRAMAllocator {
    using value_type = T;

    ChPSRAMAllocator() = default;
    template <typename U>
    constexpr ChPSRAMAllocator(const ChPSRAMAllocator<U>&) noexcept {}

    T* allocate(std::size_t n) {
        if (n > static_cast<std::size_t>(-1) / sizeof(T))
            return nullptr;
        void* p = heap_caps_malloc(n * sizeof(T), MALLOC_CAP_SPIRAM);
        if (!p) return nullptr;
        return static_cast<T*>(p);
    }

    void deallocate(T* p, std::size_t) noexcept {
        heap_caps_free(p);
    }
};

template <typename T, typename U>
bool operator==(const ChPSRAMAllocator<T>&, const ChPSRAMAllocator<U>&) { return true; }
template <typename T, typename U>
bool operator!=(const ChPSRAMAllocator<T>&, const ChPSRAMAllocator<U>&) { return false; }

// ========== ChapterManager 类 ==========
// 职责：独立的章节缓存构建、识别、查询、PSRAM 管理
// 不依赖 Reader 内部状态，通过文件句柄和路径工作
class ChapterManager {
public:
    ChapterManager();
    ~ChapterManager();

    // ========== 结构体定义 ==========

    // 章节信息（对外接口）
    struct ChapterInfo {
        uint32_t offset;    // 文件偏移
        String   title;     // 章节标题
    };

    // 章节条目（紧凑存储，用于 PSRAM 缓存）
    struct ChapterEntry {
        uint32_t pageIndex; // 对应 .cidx 中的页面索引（用于秒跳转）
        uint32_t offset;    // 文件偏移
        uint16_t titleLen;  // 标题字节长度（UTF-8）
        char     title[64]; // 标题文本缓存（PSRAM 加载时填充，最大63字符+null）
    };

    // 章节层级类型
    enum class ChapterLevel : uint8_t {
        UNKNOWN = 0,
        VOLUME,       // 卷
        PART,         // 部
        CHAPTER,      // 章
        SECTION,      // 节
        EPISODE,      // 回
        ACT,          // 话
        COLLECTION,   // 集
        PIECE,        // 篇
        SPECIAL,      // 序章/楔子/尾声等特殊章节
        SUBCHAPTER,   // 子章节（如 1.1、一、等）
        BOOK,         // 书（如 第X书）
        STORY,        // 故事
        MOVEMENT,     // 幕
        SCENE,        // 场
        CHAPTER_RAW,  // 纯数字/英文章节（如 Chapter 1、CH001）
        SIDE_STORY,   // 番外/外传/特别篇
        APPENDIX,     // 附录
        PROLOGUE,     // 序言/引子
        EPILOGUE,     // 尾声/后记
        INTERLUDE,    // 间章/插曲
        PREVIEW,      // 预告
        DIVIDER       // 分割线/分隔符
    };

    // ========== 生命周期管理 ==========

    // 绑定到书籍文件（传入文件句柄和路径，用于后续操作）
    void bind(File* fileHandle, const String& filePath, uint32_t fileSize);

    // 解绑（释放 PSRAM，重置状态）
    void unbind();

    // 检查是否已绑定
    bool isBound() const { return bound; }

    // ========== 缓存构建 ==========

    // 预扫描前 512KB，检测主模式（返回 PatternGroup 位掩码）
    uint8_t detectPrimaryPattern(std::function<void(int done, int total)> progressCb = nullptr);

    // 扫描并构建章节缓存（流式解析，固定 PSRAM 缓冲区）
    // 需要外部传入已打开的文件句柄
    // phase=0: 第一遍扫描（找章节偏移），phase=1: 第二遍处理（读标题+写缓存）
    bool buildCache(std::function<void(int done, int total, int phase)> progressCb = nullptr);

    // 检查章节缓存文件是否存在
    bool cacheExists() const;

    // 获取章节缓存文件路径
    String cachePath() const;

    // ========== 查询接口 ==========

    // 获取章节总数（优先 PSRAM，回退文件读取）
    uint32_t getCount() const;

    // 获取指定章节信息
    ChapterInfo getInfo(uint32_t chapterIndex);

    // 批量获取连续章节信息（比多次调 getInfo() 更快，减少文件 I/O）
    // 返回实际获取到的数量（可能小于 count，如果索引越界）
    uint32_t getInfoBatch(uint32_t startIndex, ChapterInfo* outInfos, uint32_t count);

    // 获取当前所在章节索引（二分查找）
    uint32_t getCurrentIndex(uint32_t currentOffset);

    // ========== 跳转辅助 ==========

    // 获取指定章节的文件偏移
    uint32_t getChapterOffset(uint32_t chapterIndex);

    // 获取指定章节对应的页面索引（用于秒跳转）
    uint32_t getChapterPageIndex(uint32_t chapterIndex);

    // ========== 增强查询接口 ==========

    // 获取指定章节的层级类型
    ChapterLevel getChapterLevel(uint32_t chapterIndex);

    // 获取指定层级的章节索引范围（如获取所有"章"级别的章节）
    // 返回该层级章节在总列表中的起始索引和数量
    bool getLevelRange(ChapterLevel level, uint32_t& outStartIndex, uint32_t& outCount);

    // 获取章节的层级深度（0=顶层，越大越深）
    uint8_t getChapterDepth(uint32_t chapterIndex);

    // ========== PSRAM 管理 ==========

    // 尝试从缓存文件加载章节条目到 PSRAM
    bool loadToPSRAM();

    // 释放 PSRAM 中的章节条目
    void releasePSRAM();

    // 检查 PSRAM 是否已加载
    bool isPSRAMLoaded() const { return entriesLoaded; }

    // ========== 静态工具 ==========

    // 根据书籍路径推导章节缓存路径（不依赖实例状态）
    static String deriveCachePath(const String& bookPath);

    // 流式扫描时使用的固定缓冲区大小（128KB）
    static constexpr size_t SCAN_BUF_SIZE = 128 * 1024;

    // 章节标题最大长度
    static constexpr uint8_t MAX_TITLE_LEN = 63;

    // 缓存格式版本（用于兼容性检测）
    static constexpr uint32_t CACHE_VERSION = 2;

    // 每条缓存条目头部大小：pageIndex(4B) + offset(4B) + titleLen(2B) = 10B
    static constexpr uint32_t ENTRY_HEADER_SIZE = 10;

private:
    // ========== 内部方法 ==========

    // 从文件中读取章节标题文本
    String readTitleFromFile(uint32_t offset, uint16_t titleLen);

    // 从缓存文件中读取指定章节的原始数据（含 pageIndex）
    bool readEntryFromFile(uint32_t chapterIndex, ChapterEntry& entry);

    // 从缓存文件中读取指定章节的原始数据（不含 pageIndex，旧格式兼容）
    bool readEntryFromFileOld(uint32_t chapterIndex, ChapterEntry& entry);

    // 缓存版本标记文件路径
    String cacheVersionPath() const;

    // 检查缓存版本是否匹配
    bool checkCacheVersion();

    // 写入当前缓存版本标记
    void writeCacheVersion();

    // 删除旧缓存并标记需要重建
    void invalidateCache();

    // ========== 状态 ==========

    bool bound = false;
    File* file = nullptr;       // 外部文件句柄（不拥有所有权）
    String filePath;            // 书籍文件路径
    uint32_t fileSize = 0;

    // PSRAM 缓存
    std::vector<ChapterEntry, ChPSRAMAllocator<ChapterEntry>> entries;
    bool entriesLoaded = false;
    uint32_t chapterCount = 0;
    bool hasPrologue = false;   // 首章前有内容时，自动插入序章（索引0）

    // getInfo() 位置缓存：记录上次读取的索引和文件位置
    // 用于连续读取时避免从头遍历缓存文件
    // 注意：不能用 0xFFFFFFFF，因为 getInfo(0) 时 internalIdx==0，
    // 0xFFFFFFFF + 1 == 0（uint32_t 溢出）会误命中连续读取分支
    uint32_t getInfoLastIndex = 0xFFFFFFFE;
    uint32_t getInfoLastPos = 0;
};

// ========== 章节识别引擎（独立静态函数） ==========

namespace ChapterDetect {

    // 章节层级标记字
    struct LevelMarker {
        const char* keyword;        // 标记字（如"章"）
        ChapterManager::ChapterLevel level;  // 对应的层级
        bool requirePrefix;         // 是否需要"第"前缀
        uint8_t minLen;             // 最小有效行长度
        uint8_t maxLen;             // 最大有效行长度（0=不限制）
    };

    // 特殊章节标记（无"第"前缀）
    struct SpecialMarker {
        const char* keyword;        // 标记字（如"序章"）
        ChapterManager::ChapterLevel level;  // 对应的层级
        uint8_t minLen;             // 最小有效行长度
        uint8_t maxLen;             // 最大有效行长度（0=不限制）
    };

    // ---- 模式分组（位掩码） ----
    enum PatternGroup : uint8_t {
        PG_NONE         = 0,
        PG_DI_CHAPTER   = 1 << 0,   // G1: 第X章/回/节/话/集/篇/幕/场
        PG_DI_VOLUME    = 1 << 1,   // G2: 第X卷/部/书
        PG_SPECIAL      = 1 << 2,   // G3: 序章/番外/尾声等
        PG_ENGLISH      = 1 << 3,   // G4: Chapter 1 / 【第1章】
        PG_NUMERIC      = 1 << 4,   // G5: 纯数字/罗马数字/纯"第X"
        PG_DIVIDER      = 1 << 5,   // G6: 分隔线
        PG_ALL          = 0x3F,
    };

    // 判断一行文本是否为章节标题行（不过滤）
    bool isChapterLine(const String& line);

    // 判断一行文本是否为章节标题行（按主模式过滤）
    bool isChapterLineFiltered(const String& line, uint8_t allowedGroups);

    // 识别章节层级类型
    ChapterManager::ChapterLevel detectLevel(const String& line);

    // 获取章节层级深度（基于层级类型）
    uint8_t getLevelDepth(ChapterManager::ChapterLevel level);

    // 检查是否可能是误识别
    bool isLikelyFalsePositive(const String& line);

    // 检查是否包含合法的章节数字（中文数字/阿拉伯数字）
    bool hasValidChapterNumber(const String& line);

    // 检查是否在黑名单中
    bool isInBlacklist(const String& line);

    // 清理章节标题
    String cleanChapterTitle(const String& line);

} // namespace ChapterDetect

#endif // CHAPTER_MANAGER_H
