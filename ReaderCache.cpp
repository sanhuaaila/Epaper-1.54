#include "ReaderCache.h"
#include <esp_log.h>

static const char* RC_TAG = "ReaderCache";

// ============================================================================
// 设计要点（相对旧实现的修复）
// ----------------------------------------------------------------------------
// 旧实现的致命问题：
//   1. storeChapter/writeSlotEntry/writeHeader 每次都 close+reopen(FILE_WRITE)
//      FILE_WRITE = "w" 在 Arduino-ESP32 上会 *截断文件*（已确认），
//      每次 storeChapter 都把缓存文件截断到 0，破坏整个缓存结构！
//   2. 即使不截断，close+reopen 也会触发 FAT 目录项更新（mtime/size），
//      每次 storeChapter 产生 3-4 次额外 FAT 写入，加速 SD 磨损。
//
// 新实现：
//   1. init() 完成后保持单个 "r+" 文件句柄常驻，整个 Reader 会话不关闭。
//      "r+" 模式 = O_RDWR，不截断、不追加，seek 后 read/write 共享文件指针。
//   2. 所有 read/write 直接 seek 后通过该句柄操作，零 close/reopen。
//   3. 单次 storeChapter 仅产生：1 次数据写入（128KB 定长 slot）+ 1 次 slot 表
//      写入（32B 定长）。文件大小固定，零 FAT 表增长，零碎片化。
//   4. 文件预分配固定大小（header + slot 表 + 8 × 128KB 数据区 = ~1MB），
//      所有写入均为 in-place 覆盖，零目录项大小变更。
// ============================================================================

// ============================================================================
// 构造/析构
// ============================================================================

ReaderCache::ReaderCache() {
    memset(slots, 0, sizeof(slots));
}

ReaderCache::~ReaderCache() {
    deinit();
}

// ============================================================================
// 内部工具：用 FILE_WRITE 创建文件并写入 header + slot 表 + 预分配数据区
// 调用方负责之后用 "r+" 重新打开
// ============================================================================

static bool createAndPreallocate() {
    // FILE_WRITE = "w" 在 Arduino-ESP32 上是 O_CREAT | O_TRUNC | O_WRONLY
    // 这里我们要的就是"从头创建"，截断旧文件是预期行为
    File f = SD_MMC.open(ReaderCache::CACHE_FILE, FILE_WRITE);
    if (!f) {
        ESP_LOGE(RC_TAG, "createAndPreallocate: open(FILE_WRITE) failed");
        return false;
    }

    // ---- 写 header（128B）----
    uint8_t hdr[ReaderCache::HEADER_SIZE];
    memset(hdr, 0, sizeof(hdr));
    uint32_t magic = ReaderCache::MAGIC;
    uint16_t cacheVer = (uint16_t)ChapterManager::CACHE_VERSION;
    uint16_t fmtVer = ReaderCache::FORMAT_VERSION;
    uint16_t slotCnt = ReaderCache::SLOT_COUNT;
    uint32_t slotSz = ReaderCache::SLOT_SIZE;
    uint64_t lru = 1;
    memcpy(hdr + 0,  &magic,   4);
    memcpy(hdr + 4,  &cacheVer, 2);
    memcpy(hdr + 6,  &fmtVer,   2);
    memcpy(hdr + 8,  &slotCnt,  2);
    memcpy(hdr + 10, &slotSz,   4);
    memcpy(hdr + 14, &lru,      8);

    if (f.write(hdr, ReaderCache::HEADER_SIZE) != ReaderCache::HEADER_SIZE) {
        ESP_LOGE(RC_TAG, "createAndPreallocate: write header failed");
        f.close();
        return false;
    }

    // ---- 写 slot 表（SLOT_COUNT × 32B = 256B 全零）----
    uint8_t zeroBuf[256];
    memset(zeroBuf, 0, sizeof(zeroBuf));
    uint32_t slotTableSize = ReaderCache::SLOT_COUNT * ReaderCache::SLOT_ENTRY_SIZE;
    if (f.write(zeroBuf, slotTableSize) != slotTableSize) {
        ESP_LOGE(RC_TAG, "createAndPreallocate: write slot table failed");
        f.close();
        return false;
    }

    // ---- 预分配数据区：seek 到文件末尾位置并写 1 字节 ----
    // FatFS 在 seek 超过 EOF 后写入会自动扩展文件大小，并将 gap 填充为零
    // （分配对应的 cluster，零填充）。这样一次性预分配所有数据区 cluster，
    // 后续 storeChapter 全部是 in-place 覆盖写，不会产生文件大小变更或 FAT 表更新。
    uint32_t dataEnd = ReaderCache::TOTAL_FILE_SIZE;
    if (!f.seek(dataEnd - 1)) {
        ESP_LOGE(RC_TAG, "createAndPreallocate: seek to data end failed");
        f.close();
        return false;
    }
    uint8_t zeroByte = 0;
    if (f.write(&zeroByte, 1) != 1) {
        ESP_LOGE(RC_TAG, "createAndPreallocate: extend file failed");
        f.close();
        return false;
    }

    // 显式 flush：确保所有预分配数据落盘（f_close 会触发 f_sync）
    f.close();
    ESP_LOGI(RC_TAG, "createAndPreallocate: file created, size=%u",
             ReaderCache::TOTAL_FILE_SIZE);
    return true;
}

// ============================================================================
// 初始化
// ============================================================================

bool ReaderCache::init() {
    if (initialized) return true;

    // 检查 SD 卡是否挂载
    if (!SD_MMC.exists("/")) {
        ESP_LOGE(RC_TAG, "init: SD not mounted");
        return false;
    }

    bool needsRebuild = false;

    // 文件不存在则创建
    if (!SD_MMC.exists(CACHE_FILE)) {
        ESP_LOGI(RC_TAG, "init: cache file not found, creating");
        needsRebuild = true;
    } else {
        // 文件存在：校验 magic + version（只读打开检查）
        File f = SD_MMC.open(CACHE_FILE, FILE_READ);
        if (!f) {
            ESP_LOGE(RC_TAG, "init: open existing file failed, recreating");
            needsRebuild = true;
        } else {
            uint8_t hdr[HEADER_SIZE];
            size_t rd = f.read(hdr, HEADER_SIZE);
            f.close();

            if (rd != HEADER_SIZE) {
                ESP_LOGE(RC_TAG, "init: header short read %u/%u, rebuilding",
                         (unsigned)rd, HEADER_SIZE);
                needsRebuild = true;
            } else {
                uint32_t magic = 0;
                uint16_t cacheVer = 0, fmtVer = 0;
                memcpy(&magic, hdr, 4);
                memcpy(&cacheVer, hdr + 4, 2);
                memcpy(&fmtVer, hdr + 6, 2);

                if (magic != MAGIC) {
                    ESP_LOGE(RC_TAG, "init: magic mismatch 0x%08X, rebuilding", magic);
                    needsRebuild = true;
                } else if (cacheVer != (uint16_t)ChapterManager::CACHE_VERSION) {
                    ESP_LOGI(RC_TAG, "init: cacheVersion %u != %u, rebuilding",
                             cacheVer, (uint16_t)ChapterManager::CACHE_VERSION);
                    needsRebuild = true;
                } else if (fmtVer != FORMAT_VERSION) {
                    ESP_LOGI(RC_TAG, "init: formatVersion %u != %u, rebuilding",
                             fmtVer, (uint16_t)FORMAT_VERSION);
                    needsRebuild = true;
                }
            }
        }
    }

    // 需要重建：删除旧文件并预分配新文件
    if (needsRebuild) {
        if (SD_MMC.exists(CACHE_FILE)) {
            SD_MMC.remove(CACHE_FILE);
        }
        if (!createAndPreallocate()) {
            return false;
        }
    }

    // ---- 关键：以 "r+" 模式打开，单句柄常驻整个会话 ----
    // "r+" = O_RDWR，不截断、不追加，seek 后 read/write 共享文件指针。
    // 之后所有 findChapter（读）和 storeChapter（写）都通过此句柄操作，
    // 不再有任何 close/reopen 操作。
    cacheFile = SD_MMC.open(CACHE_FILE, "r+");
    if (!cacheFile) {
        ESP_LOGE(RC_TAG, "init: open(\"r+\") failed");
        return false;
    }

    // 读 header + slot 表到内存
    if (!readHeader()) {
        ESP_LOGE(RC_TAG, "init: readHeader failed");
        cacheFile.close();
        return false;
    }
    if (!readSlotTable()) {
        ESP_LOGE(RC_TAG, "init: readSlotTable failed");
        cacheFile.close();
        return false;
    }

    initialized = true;
    ESP_LOGI(RC_TAG, "init: ready (r+ handle), lruCounter=%llu",
             (unsigned long long)lruCounter);
    return true;
}

void ReaderCache::deinit() {
    if (initialized) {
        // flush LRU 计数器到 header（仅 8B 写入）
        flush();
        // 关闭文件句柄（f_close 触发 f_sync，确保缓冲数据落盘）
        cacheFile.close();
        initialized = false;
    }
    memset(slots, 0, sizeof(slots));
    lruCounter = 1;
}

// ============================================================================
// 查找/写入章节
// ============================================================================

bool ReaderCache::findChapter(const uint8_t bookHash[8], uint32_t chapterIdx,
                               uint8_t* buffer, size_t bufSize, size_t& dataLen) {
    dataLen = 0;
    if (!initialized) return false;

    int16_t slotIdx = findMatchingSlot(bookHash, chapterIdx);
    if (slotIdx < 0) {
        stats.misses++;
        return false;
    }

    SlotEntry& s = slots[slotIdx];
    if (s.dataLen == 0 || s.dataLen > MAX_DATA_LEN || s.dataLen > bufSize) {
        ESP_LOGE(RC_TAG, "findChapter: invalid dataLen=%u in slot %d",
                 s.dataLen, slotIdx);
        stats.readErrors++;
        return false;
    }

    // 读 slot 数据：通过常驻 "r+" 句柄 seek+read，零 close/reopen
    if (!cacheFile.seek(slotDataOffset(slotIdx))) {
        ESP_LOGE(RC_TAG, "findChapter: seek failed for slot %d", slotIdx);
        stats.readErrors++;
        return false;
    }
    if (cacheFile.read(buffer, s.dataLen) != (int)s.dataLen) {
        ESP_LOGE(RC_TAG, "findChapter: read failed for slot %d", slotIdx);
        stats.readErrors++;
        return false;
    }

    // CRC 校验
    uint16_t actualCrc = crc16_ccitt(buffer, s.dataLen);
    if (actualCrc != s.crc16) {
        ESP_LOGE(RC_TAG, "findChapter: CRC mismatch slot %d: expected=0x%04X actual=0x%04X",
                 slotIdx, s.crc16, actualCrc);
        // CRC 错误：标记 slot 为 invalid 并写入文件，避免再次命中错误数据
        s.valid = 0;
        writeSlotEntry(slotIdx);
        stats.crcErrors++;
        return false;
    }

    // 命中：更新内存 LRU（不写 SD，退出时 flush）
    s.lastUsed = ++lruCounter;
    dataLen = s.dataLen;
    stats.hits++;
    return true;
}

bool ReaderCache::storeChapter(const uint8_t bookHash[8], uint32_t chapterIdx,
                                const uint8_t* data, size_t dataLen) {
    if (!initialized) return false;
    if (dataLen == 0 || dataLen > MAX_DATA_LEN) {
        ESP_LOGE(RC_TAG, "storeChapter: dataLen %u out of range", dataLen);
        stats.writeErrors++;
        return false;
    }

    // 先查找是否已有该章节的 slot（命中则覆盖写，避免占新 slot）
    int16_t existing = findMatchingSlot(bookHash, chapterIdx);
    uint16_t slotIdx;
    if (existing >= 0) {
        slotIdx = (uint16_t)existing;
    } else {
        slotIdx = pickLRUSlot();
        if (slots[slotIdx].valid) {
            stats.evictions++;
            ESP_LOGD(RC_TAG, "storeChapter: evict slot %d (ch=%u)",
                     slotIdx, slots[slotIdx].chapterIndex);
        }
    }

    // ---- 写 slot 数据区：seek + write，零 close/reopen ----
    // 注意：通过常驻 "r+" 句柄操作，文件大小不变（已预分配），零 FAT 表更新
    if (!cacheFile.seek(slotDataOffset(slotIdx))) {
        ESP_LOGE(RC_TAG, "storeChapter: seek data failed slot %d", slotIdx);
        stats.writeErrors++;
        return false;
    }
    if (cacheFile.write(data, dataLen) != (int)dataLen) {
        ESP_LOGE(RC_TAG, "storeChapter: write data failed slot %d", slotIdx);
        stats.writeErrors++;
        return false;
    }

    // ---- 更新内存 slot 状态 ----
    SlotEntry& s = slots[slotIdx];
    s.valid = 1;
    memcpy(s.bookHash, bookHash, 8);
    s.chapterIndex = chapterIdx;
    s.lastUsed = ++lruCounter;
    s.dataLen = (uint32_t)dataLen;
    s.crc16 = crc16_ccitt(data, dataLen);

    // ---- 写 slot 状态表（32B 覆盖写）----
    if (!writeSlotEntry(slotIdx)) {
        // slot 状态写入失败：标记内存中为 invalid，避免后续读到旧数据
        s.valid = 0;
        stats.writeErrors++;
        return false;
    }

    ESP_LOGD(RC_TAG, "storeChapter: slot %d ch=%u len=%u crc=0x%04X",
             slotIdx, chapterIdx, (unsigned)dataLen, s.crc16);
    return true;
}

void ReaderCache::invalidateBook(const uint8_t bookHash[8]) {
    if (!initialized) return;
    uint32_t cleared = 0;
    for (uint16_t i = 0; i < SLOT_COUNT; i++) {
        if (slots[i].valid && bookHashEqual(slots[i].bookHash, bookHash)) {
            slots[i].valid = 0;
            writeSlotEntry(i);
            cleared++;
        }
    }
    if (cleared > 0) {
        ESP_LOGI(RC_TAG, "invalidateBook: cleared %u slots", cleared);
    }
}

void ReaderCache::flush() {
    if (!initialized) return;
    // 仅写 header 的 lruCounter（8B），slot 状态表已在 storeChapter 时同步写入
    if (!writeHeader()) {
        ESP_LOGW(RC_TAG, "flush: writeHeader failed (non-critical)");
    }
}

// ============================================================================
// 内部方法
// ============================================================================

bool ReaderCache::readHeader() {
    if (!cacheFile.seek(0)) return false;
    uint8_t hdr[HEADER_SIZE];
    if (cacheFile.read(hdr, HEADER_SIZE) != HEADER_SIZE) return false;

    uint32_t magic = 0;
    uint16_t cacheVer = 0, fmtVer = 0, slotCnt = 0;
    uint32_t slotSz = 0;
    uint64_t lru = 0;

    memcpy(&magic,    hdr + 0,  4);
    memcpy(&cacheVer, hdr + 4,  2);
    memcpy(&fmtVer,   hdr + 6,  2);
    memcpy(&slotCnt,  hdr + 8,  2);
    memcpy(&slotSz,   hdr + 10, 4);
    memcpy(&lru,      hdr + 14, 8);

    if (magic != MAGIC) return false;
    if (cacheVer != (uint16_t)ChapterManager::CACHE_VERSION) return false;
    if (fmtVer != FORMAT_VERSION) return false;
    if (slotCnt != SLOT_COUNT) return false;
    if (slotSz != SLOT_SIZE) return false;

    lruCounter = lru;
    if (lruCounter == 0) lruCounter = 1;  // 0 保留给"未使用"
    return true;
}

bool ReaderCache::writeHeader() {
    // 通过常驻 "r+" 句柄直接 seek+write，零 close/reopen
    uint8_t hdr[HEADER_SIZE];
    memset(hdr, 0, sizeof(hdr));
    uint32_t magic = MAGIC;
    uint16_t cacheVer = (uint16_t)ChapterManager::CACHE_VERSION;
    uint16_t fmtVer = FORMAT_VERSION;
    uint16_t slotCnt = SLOT_COUNT;
    uint32_t slotSz = SLOT_SIZE;
    memcpy(hdr + 0,  &magic,   4);
    memcpy(hdr + 4,  &cacheVer, 2);
    memcpy(hdr + 6,  &fmtVer,   2);
    memcpy(hdr + 8,  &slotCnt,  2);
    memcpy(hdr + 10, &slotSz,   4);
    memcpy(hdr + 14, &lruCounter, 8);

    if (!cacheFile.seek(0)) return false;
    return cacheFile.write(hdr, HEADER_SIZE) == HEADER_SIZE;
}

bool ReaderCache::readSlotTable() {
    if (!cacheFile.seek(slotTableOffset())) return false;
    for (uint16_t i = 0; i < SLOT_COUNT; i++) {
        uint8_t buf[SLOT_ENTRY_SIZE];
        if (cacheFile.read(buf, SLOT_ENTRY_SIZE) != SLOT_ENTRY_SIZE) return false;
        SlotEntry& s = slots[i];
        s.valid = buf[0];
        memcpy(s.bookHash, buf + 1, 8);
        memcpy(&s.chapterIndex, buf + 9, 4);
        memcpy(&s.lastUsed, buf + 13, 8);
        memcpy(&s.dataLen, buf + 21, 4);
        memcpy(&s.crc16, buf + 25, 2);
        // reserved 5 字节忽略
    }
    return true;
}

bool ReaderCache::writeSlotEntry(uint16_t slotIdx) {
    if (slotIdx >= SLOT_COUNT) return false;

    // 通过常驻 "r+" 句柄直接 seek+write，零 close/reopen
    uint8_t buf[SLOT_ENTRY_SIZE];
    memset(buf, 0, sizeof(buf));
    SlotEntry& s = slots[slotIdx];
    buf[0] = s.valid;
    memcpy(buf + 1, s.bookHash, 8);
    memcpy(buf + 9, &s.chapterIndex, 4);
    memcpy(buf + 13, &s.lastUsed, 8);
    memcpy(buf + 21, &s.dataLen, 4);
    memcpy(buf + 25, &s.crc16, 2);

    if (!cacheFile.seek(slotEntryOffset(slotIdx))) return false;
    return cacheFile.write(buf, SLOT_ENTRY_SIZE) == SLOT_ENTRY_SIZE;
}

int16_t ReaderCache::findMatchingSlot(const uint8_t bookHash[8], uint32_t chapterIdx) {
    for (uint16_t i = 0; i < SLOT_COUNT; i++) {
        if (slots[i].valid
            && slots[i].chapterIndex == chapterIdx
            && bookHashEqual(slots[i].bookHash, bookHash)) {
            return (int16_t)i;
        }
    }
    return -1;
}

uint16_t ReaderCache::pickLRUSlot() {
    // 优先选 invalid slot
    for (uint16_t i = 0; i < SLOT_COUNT; i++) {
        if (!slots[i].valid) return i;
    }
    // 全部有效：选 lastUsed 最小的
    uint16_t victim = 0;
    uint64_t minUsed = slots[0].lastUsed;
    for (uint16_t i = 1; i < SLOT_COUNT; i++) {
        if (slots[i].lastUsed < minUsed) {
            minUsed = slots[i].lastUsed;
            victim = i;
        }
    }
    return victim;
}

bool ReaderCache::bookHashEqual(const uint8_t a[8], const uint8_t b[8]) {
    return memcmp(a, b, 8) == 0;
}

// FNV-1a 64-bit hash：路径 + CACHE_VERSION
void ReaderCache::computeBookHash(const String& path, uint8_t outHash[8]) {
    uint64_t h = 0xcbf29ce484222325ULL;
    const uint64_t prime = 0x100000001b3ULL;
    for (int i = 0; i < path.length(); i++) {
        h ^= (uint8_t)path[i];
        h *= prime;
    }
    // 混入 CACHE_VERSION 防止版本变化后 hash 撞车
    h ^= (uint64_t)ChapterManager::CACHE_VERSION * prime;
    memcpy(outHash, &h, 8);
}

// FNV-1a 64-bit hash：路径 + 配置指纹 + CACHE_VERSION
// 配置变更（换屏/换字体/换边距）会改变 hash，强制失效旧缓存
void ReaderCache::computeBookHashEx(const String& path,
                                     const uint8_t* extra, size_t extraLen,
                                     uint8_t outHash[8]) {
    uint64_t h = 0xcbf29ce484222325ULL;
    const uint64_t prime = 0x100000001b3ULL;
    for (int i = 0; i < path.length(); i++) {
        h ^= (uint8_t)path[i];
        h *= prime;
    }
    // 混入配置指纹（屏幕宽高/字体行高/边距等）
    if (extra && extraLen > 0) {
        for (size_t i = 0; i < extraLen; i++) {
            h ^= extra[i];
            h *= prime;
        }
    }
    // 混入 CACHE_VERSION
    h ^= (uint64_t)ChapterManager::CACHE_VERSION * prime;
    memcpy(outHash, &h, 8);
}

// CRC16-CCITT (poly 0x1021, init 0xFFFF, no final XOR)
uint16_t ReaderCache::crc16_ccitt(const uint8_t* data, size_t len) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (int b = 0; b < 8; b++) {
            if (crc & 0x8000) {
                crc = (crc << 1) ^ 0x1021;
            } else {
                crc <<= 1;
            }
        }
    }
    return crc;
}
