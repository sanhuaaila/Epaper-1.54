#ifndef READER_CACHE_H
#define READER_CACHE_H

#include <Arduino.h>
#include <SD_MMC.h>
#include <FS.h>
#include "ChapterManager.h"
// 注意：不要 #include "Reader.h"，会导致循环依赖（Reader.h 反向包含 ReaderCache.h）。
// ReaderCache 不使用任何 Reader 类型，仅依赖 ChapterManager::CACHE_VERSION。

// ============================================================================
// 企业级 SD 卡章节缓存
// ----------------------------------------------------------------------------
// 设计目标：解决传统"每章一文件"方案的三大问题
//   1. 写入磨损：单文件覆盖写 + LRU 内存维护，访问时不写 SD
//   2. 存储膨胀：预分配固定大小单文件，永不增长
//   3. 碎片化：单文件、永不创建/删除，无 FAT 表碎片化
//
// 文件格式（固定大小 ≈ 1MB + 384B）:
//   [Header 128B]
//     magic[4]              = "ECRC"
//     cacheVersion[2]       = ChapterManager::CACHE_VERSION
//     formatVersion[2]       = FORMAT_VERSION
//     slotCount[2]          = SLOT_COUNT
//     slotSize[4]           = SLOT_SIZE
//     lruCounter[8]         = 全局 LRU 计数器
//     reserved[108]
//   [Slot 状态表 SLOT_COUNT × 32B = 256B]
//     valid[1] + bookHash[8] + chapterIndex[4] + lastUsed[8] + dataLen[4] + crc16[2] + reserved[5]
//   [Slot 数据区 SLOT_COUNT × SLOT_SIZE = 2MB]
//     每个 slot 存一章序列化数据（变长，仅写 dataLen 字节）
// ============================================================================

class ReaderCache {
public:
    static constexpr const char* CACHE_FILE = "/reader_cache.bin";
    static constexpr uint32_t HEADER_SIZE = 128;
    static constexpr uint32_t SLOT_ENTRY_SIZE = 32;
    static constexpr uint16_t SLOT_COUNT = 8;
    static constexpr uint32_t SLOT_SIZE = 256 * 1024;   // 256KB（覆盖 200×200 屏 8万字超长章 / 400×300 屏 12万字章）
    static constexpr uint32_t FORMAT_VERSION = 2;        // v1→v2: SLOT_SIZE 128K→256K,文件大小变化,强制重建
    static constexpr uint32_t MAGIC = 0x43524345;        // "ECRC" little-endian

    // 文件总大小
    static constexpr uint32_t TOTAL_FILE_SIZE =
        HEADER_SIZE + SLOT_COUNT * SLOT_ENTRY_SIZE + SLOT_COUNT * SLOT_SIZE;

    // 单个 slot 最大有效数据长度（必须 ≤ SLOT_SIZE）
    static constexpr uint32_t MAX_DATA_LEN = SLOT_SIZE;

    ReaderCache();
    ~ReaderCache();

    // 初始化：打开/创建缓存文件，校验 magic/version，加载 slot 状态表到内存
    // 返回 true 表示可用（即使文件被重建也算成功）
    bool init();

    // 关闭文件，释放资源（不删除文件）
    void deinit();

    // 查找章节缓存
    // bookHash: 8 字节书籍标识
    // chapterIdx: 章节索引
    // buffer: 调用方提供的反序列化缓冲区（至少 MAX_DATA_LEN 字节）
    // dataLen: 输出实际数据长度
    // 返回 true 表示命中（buffer 已填充），false 表示未命中
    bool findChapter(const uint8_t bookHash[8], uint32_t chapterIdx,
                     uint8_t* buffer, size_t bufSize, size_t& dataLen);

    // 写入章节缓存
    // bookHash: 8 字节书籍标识
    // chapterIdx: 章节索引
    // data: 序列化后的章节数据
    // dataLen: 数据长度（必须 ≤ MAX_DATA_LEN）
    // 返回 true 表示成功
    bool storeChapter(const uint8_t bookHash[8], uint32_t chapterIdx,
                      const uint8_t* data, size_t dataLen);

    // 切换书籍时调用：清空所有该书的 slot（标记 invalid，不删除文件）
    void invalidateBook(const uint8_t bookHash[8]);

    // 退出阅读时调用：flush LRU 计数器到文件（仅 8 字节写入）
    void flush();

    // 是否已初始化
    bool isReady() const { return initialized; }

    // 统计信息（用于调试）
    struct Stats {
        uint32_t hits = 0;
        uint32_t misses = 0;
        uint32_t evictions = 0;
        uint32_t writeErrors = 0;
        uint32_t readErrors = 0;
        uint32_t crcErrors = 0;
    };
    const Stats& getStats() const { return stats; }

    // 计算书籍唯一标识（基于文件路径的 FNV-1a 64bit hash）
    // 注意：未混入屏幕/字体配置，仅适合"单一硬件配置"场景
    static void computeBookHash(const String& path, uint8_t outHash[8]);

    // 扩展版本：在 hash 中混入额外配置指纹（屏幕宽高/字体行高/边距等字节）
    // 用于跨配置（固件升级换屏/换字体）时强制失效旧缓存，避免命中错版数据
    // extra/extraLen: 任意附加字节，建议为屏幕+字体+边距的紧凑编码
    static void computeBookHashEx(const String& path,
                                  const uint8_t* extra, size_t extraLen,
                                  uint8_t outHash[8]);

private:
    File cacheFile;
    bool initialized = false;
    uint64_t lruCounter = 1;   // 从 1 开始，0 表示"未使用"

    // 内存中的 slot 状态表（避免每次访问都读 SD）
    struct SlotEntry {
        uint8_t  valid;          // 0=空, 1=有效
        uint8_t  bookHash[8];    // 书籍标识
        uint32_t chapterIndex;   // 章节索引
        uint64_t lastUsed;       // LRU 时序
        uint32_t dataLen;        // 实际数据长度
        uint16_t crc16;          // 数据 CRC 校验
    };
    SlotEntry slots[SLOT_COUNT];

    Stats stats;

    // 文件偏移计算
    uint32_t slotTableOffset() const { return HEADER_SIZE; }
    uint32_t slotEntryOffset(uint16_t slotIdx) const {
        return HEADER_SIZE + (uint32_t)slotIdx * SLOT_ENTRY_SIZE;
    }
    uint32_t slotDataOffset(uint16_t slotIdx) const {
        return HEADER_SIZE + SLOT_COUNT * SLOT_ENTRY_SIZE
               + (uint32_t)slotIdx * SLOT_SIZE;
    }

    // 内部方法
    bool readHeader();
    bool writeHeader();
    bool readSlotTable();
    bool writeSlotEntry(uint16_t slotIdx);
    int16_t findMatchingSlot(const uint8_t bookHash[8], uint32_t chapterIdx);
    uint16_t pickLRUSlot();
    static uint16_t crc16_ccitt(const uint8_t* data, size_t len);
    static bool bookHashEqual(const uint8_t a[8], const uint8_t b[8]);
};

#endif // READER_CACHE_H
