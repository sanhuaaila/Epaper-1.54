#ifndef CHAPTER_MANAGER_H
#define CHAPTER_MANAGER_H

#include <Arduino.h>
#include <FS.h>
#include <SD_MMC.h>

// ============================================================================
// ChapterManager v3 —— O(1) 定长章节索引 + 后台增量构建
// ----------------------------------------------------------------------------
// 设计要点（见 /workspace/Epaper-1.54_性能重构/00_架构设计.md）：
//   1. chapters.idx 采用 64B 头 + 80B 定长条目，getInfo(i) = 一次 seek + read = O(1)
//   2. 内容指纹 = fileSize ^ CRC32(首4KB) ^ CRC32(末4KB)，O(1) 校验换书
//   3. 索引未就绪时按 32KB 虚拟分段导航（纯计算、零 I/O），主链路始终 O(1)
//   4. 后台独立任务、独立 File 句柄、分片让出 CPU、原子提交，绝不碰 LVGL
// ============================================================================

class ChapterManager {
public:
    struct ChapterInfo {
        uint32_t offset;   // 章节标题在 txt 中的字节偏移
        String   title;    // 章节标题
    };

    struct IndexStatus {
        bool     running = false;  // 后台构建任务运行中
        bool     ready   = false;  // 真实章节索引可用
        uint32_t done    = 0;      // 已扫描字节
        uint32_t total   = 0;      // 文件总字节
    };

    static constexpr uint32_t CACHE_VERSION      = 7;
    static constexpr uint32_t SEGMENT_SIZE       = 32 * 1024;
    static constexpr uint32_t INDEX_HEADER_SIZE  = 64;
    static constexpr uint32_t RECORD_SIZE        = 80;
    static constexpr uint32_t MAX_TITLE_LEN      = 63;
    static constexpr uint32_t MAX_CHAPTER_COUNT  = 20000;   // 1.6MB 索引上限
    static constexpr uint32_t STATE_COMPLETE     = 1;
    static constexpr uint32_t MAGIC              = 0x58494843;  // "CHIX"

    ChapterManager();
    ~ChapterManager();

    // 绑定书籍（fileHandle 仅用于 O(1) 指纹采样， reads 不共用后台任务句柄）
    void bind(File* fileHandle, const String& path, uint32_t size);
    void unbind();
    bool isBound() const { return file_ != nullptr; }

    // 校验并挂载 O(1) 索引；无有效索引时进入虚拟分段模式并启动后台构建
    void attachOrStartIndex();

    // 取消后台构建（换书/关闭时调用，等待任务安全退出）
    static void cancelBackgroundIndex();

    // 供 UI 主循环低频轮询（零 LVGL 调用）；后台完成时自动热挂载真实索引
    IndexStatus getIndexStatus();
    uint32_t getIndexEpoch() const { return indexEpoch; }
    uint32_t getFingerprint() const { return fingerprint_; }

    // O(1) 查询
    uint32_t    getCount() const;
    ChapterInfo getInfo(uint32_t chapterIndex) const;
    uint32_t    getInfoBatch(uint32_t startIndex, ChapterInfo* outInfos, uint32_t count) const;
    uint32_t    getCurrentIndex(uint32_t byteOffset) const;  // O(log C)
    uint32_t    getChapterOffset(uint32_t chapterIndex) const;

    // 路径工具
    static String deriveCachePath(const String& bookPath);
    static String indexFilePath(const String& bookPath);

private:
    File*    file_ = nullptr;          // 借用 Reader 的文件句柄（仅指纹采样）
    String   filePath_;
    uint32_t fileSize_ = 0;
    uint32_t fingerprint_ = 0;

    mutable File indexFile_;           // 常驻只读索引句柄（O(1) 随机读）
    uint32_t indexCount_ = 0;
    bool     virtualMode_ = true;      // true = 虚拟 32KB 分段

    static uint32_t computeFingerprint(File& f, uint32_t fileSize);
    bool   tryLoadIndex();
    void   closeIndex();
    uint32_t indexEpoch = 0;           // 索引挂载/切换代数，供 Reader 同步章节编号空间
    void   startBackgroundBuild();
};

#endif // CHAPTER_MANAGER_H
