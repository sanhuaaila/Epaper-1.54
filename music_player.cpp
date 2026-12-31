#include "music_player.h"
#include "Reader.h"
#include "user_config.h"
#include <vector>

// MP3 解码器（内置 minimp3）
#define MINIMP3_IMPLEMENTATION
extern "C" {
#include "src/minimp3.h"
}

MusicPlayer::MusicPlayer() {}

MusicPlayer::~MusicPlayer() {
    stop();
}

bool MusicPlayer::init() {
    Serial.println("[MUSIC] init: calling audio_bsp_init");
    if (!audio_bsp_init()) {
        Serial.println("[MUSIC] init: audio_bsp_init failed");
        return false;
    }
    Serial.printf("[MUSIC] init: setting volume to %d\n", (int)volume.load());
    if (!audio_set_volume(volume.load())) {
        Serial.println("[MUSIC] FATAL: set volume failed");
        return false;
    }
    Serial.println("[MUSIC] init: done");
    return true;
}

// ========== 索引文件 API ==========

int MusicPlayer::getCount() const {
    File f = SD_MMC.open(MUSIC_INDEX_PATH, FILE_READ);
    if (!f || f.size() < 4) {
        if (f) f.close();
        return 0;
    }
    uint32_t count = 0;
    f.read((uint8_t*)&count, 4);
    size_t fsize = f.size();
    f.close();
    // 验证 count 合理性：索引文件必须能容纳 count 条记录
    // 损坏的 count（如 0xFFFFFFFF）会导致 UI 显示异常、索引越界
    if (count == 0 || count > 100000) return 0;
    if (4 + (size_t)count * MUSIC_INDEX_RECORD_SIZE > fsize) return 0;
    return (int)count;
}

bool MusicPlayer::getIndexEntry(int index, uint8_t& format,
                                 char* nameBuf, size_t bufSize) const {
    if (index < 0 || bufSize == 0) return false;

    File f = SD_MMC.open(MUSIC_INDEX_PATH, FILE_READ);
    if (!f) return false;

    uint32_t count = 0;
    if (f.read((uint8_t*)&count, 4) != 4) { f.close(); return false; }
    if (count == 0 || count > 100000 ||
        4 + (size_t)count * MUSIC_INDEX_RECORD_SIZE > f.size() ||
        index >= (int)count) { f.close(); return false; }

    uint32_t offset = 4 + (uint32_t)index * MUSIC_INDEX_RECORD_SIZE;
    if (offset + MUSIC_INDEX_RECORD_SIZE > f.size()) { f.close(); return false; }

    f.seek(offset);
    uint8_t record[MUSIC_INDEX_RECORD_SIZE];
    if (f.read(record, MUSIC_INDEX_RECORD_SIZE) != MUSIC_INDEX_RECORD_SIZE) {
        f.close();
        return false;
    }
    f.close();

    format = record[0];
    size_t copyLen = bufSize - 1;
    if (copyLen > MUSIC_INDEX_NAME_LEN) copyLen = MUSIC_INDEX_NAME_LEN;
    strncpy(nameBuf, (const char*)&record[1], copyLen);
    nameBuf[copyLen] = '\0';
    return true;
}

String MusicPlayer::getName(int index) const {
    char buf[MUSIC_INDEX_NAME_LEN + 1];
    uint8_t fmt;
    if (getIndexEntry(index, fmt, buf, sizeof(buf))) {
        return String(buf);
    }
    return String();
}

bool MusicPlayer::getFormat(int index) const {
    char buf[MUSIC_INDEX_NAME_LEN + 1];
    uint8_t fmt = MUSIC_INDEX_FMT_WAV;
    if (getIndexEntry(index, fmt, buf, sizeof(buf))) {
        return fmt == MUSIC_INDEX_FMT_MP3;
    }
    return false;
}

// ========== 索引重建 ==========

bool MusicPlayer::rebuildIndex(const String& dir) {
    Serial.printf("[MUSIC] rebuildIndex: '%s'\n", dir.c_str());

    if (!SD_MMC.exists(dir.c_str())) {
        Serial.println("[MUSIC] rebuildIndex: dir not exist, creating");
        SD_MMC.mkdir(dir.c_str());
    }

    File root = SD_MMC.open(dir.c_str());
    if (!root || !root.isDirectory()) {
        Serial.println("[MUSIC] rebuildIndex: open failed or not dir");
        if (root) root.close();
        return false;
    }

    // 先收集所有音乐文件名到临时 vector（仅在重建时使用）
    struct TmpEntry {
        char name[MUSIC_INDEX_NAME_LEN];
        uint8_t format;
    };
    std::vector<TmpEntry> entries;

    File entry = root.openNextFile();
    while (entry) {
        if (!entry.isDirectory()) {
            String name = entry.name();
            String lower = name;
            lower.toLowerCase();

            if (lower.endsWith(".wav") || lower.endsWith(".mp3")) {
                TmpEntry te;
                memset(&te, 0, sizeof(te));
                // UTF-8 安全截断：strncpy 按字节复制可能切断多字节字符
                String safeName = name;
                if (safeName.length() > MUSIC_INDEX_NAME_LEN - 1) {
                    safeName = Reader::utf8SafeSubstring(safeName, MUSIC_INDEX_NAME_LEN - 1);
                }
                strncpy(te.name, safeName.c_str(), MUSIC_INDEX_NAME_LEN - 1);
                te.format = lower.endsWith(".mp3") ? MUSIC_INDEX_FMT_MP3 : MUSIC_INDEX_FMT_WAV;
                entries.push_back(te);
                Serial.printf("[MUSIC] rebuildIndex: found '%s'\n", name.c_str());
            }
        }
        entry.close();
        entry = root.openNextFile();
    }
    root.close();

    // 索引写入上限与 getCount 一致，避免海量文件耗尽堆内存
    if (entries.size() > 100000) return false;

    // 原子替换索引文件：先写 .tmp 再替换，避免断电写一半导致索引损坏
    String tmpPath = String(MUSIC_INDEX_PATH) + ".tmp";
    File idx = SD_MMC.open(tmpPath.c_str(), FILE_WRITE);
    if (!idx) {
        Serial.println("[MUSIC] rebuildIndex: cannot create index file");
        return false;
    }

    uint32_t count = (uint32_t)entries.size();
    idx.write((uint8_t*)&count, 4);

    for (const auto& te : entries) {
        uint8_t record[MUSIC_INDEX_RECORD_SIZE];
        memset(record, 0, MUSIC_INDEX_RECORD_SIZE);
        record[0] = te.format;
        memcpy(&record[1], te.name, strlen(te.name));
        idx.write(record, MUSIC_INDEX_RECORD_SIZE);
    }

    idx.flush();
    idx.close();
    SD_MMC.remove(MUSIC_INDEX_PATH);
    if (!SD_MMC.rename(tmpPath.c_str(), MUSIC_INDEX_PATH)) {
        SD_MMC.remove(tmpPath.c_str());
        return false;
    }
    Serial.printf("[MUSIC] rebuildIndex: wrote %d entries to index\n", count);
    return true;
}

bool MusicPlayer::scanFolder(const String& dir) {
    if (!rebuildIndex(dir)) {
        Serial.printf("[MUSIC] FATAL: rebuildIndex failed for '%s'\n", dir.c_str());
        return false;
    }
    return true;
}

// ========== 播放控制 ==========

static void playbackTaskEntry(void* param) {
    MusicPlayer* player = (MusicPlayer*)param;
    player->playbackTask();
    vTaskDelete(NULL);
}

bool MusicPlayer::startPlaybackTask() {
    playing = true;
    paused = false;
    stopRequest = false;
    songFinished = false;
    // 进度显式清零：避免上一曲残留码率/时长导致 UI 显示跳动
    currentBytes = 0;
    totalBytes = 0;
    bytesPerSec = 0;

    // 创建播放任务，固定到 Core 0（主循环在 Core 1）
    BaseType_t ret = xTaskCreatePinnedToCore(
        playbackTaskEntry,
        "audio_play",
        32768,
        this,
        5,
        nullptr,
        0
    );
    if (ret != pdPASS) {
        Serial.println("[MUSIC] task creation FAILED");
        playing = false;
        taskFilePath = String();
        return false;
    }
    return true;
}

bool MusicPlayer::play(int index) {
    int count = getCount();
    Serial.printf("[MUSIC] play(%d), count=%d\n", index, count);
    if (index < 0 || index >= count) {
        Serial.println("[MUSIC] play: invalid index");
        return false;
    }

    stop();
    currentIndex = index;
    taskFilePath = String();   // 索引模式
    return startPlaybackTask();
}

bool MusicPlayer::playFile(const String& path, bool isMp3) {
    Serial.printf("[MUSIC] playFile: '%s' (mp3=%d)\n", path.c_str(), isMp3);
    stop();
    taskFilePath = path;
    taskIsMp3 = isMp3;
    currentIndex = -1;
    return startPlaybackTask();
}

void MusicPlayer::pause() {
    if (playing && !paused) paused = true;
}

void MusicPlayer::resume() {
    if (playing && paused) paused = false;
}

void MusicPlayer::stop() {
    if (!playing) return;
    stopRequest = true;
    // 只等待任务自然退出；文件、解码缓冲与 codec 均由任务自行释放（I4）。
    // audio_play_write 带超时，故等待有界，无需强杀与外部兜底 free。
    while (playing) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

void MusicPlayer::next() {
    int nextIdx = getNextIndex();
    if (nextIdx >= 0) {
        play(nextIdx);
    }
}

void MusicPlayer::prev() {
    int count = getCount();
    if (count == 0) return;
    int prevIdx = currentIndex - 1;
    if (prevIdx < 0) prevIdx = count - 1;
    play(prevIdx);
}

void MusicPlayer::setVolume(uint8_t vol) {
    // 钳位到 [VOLUME_MIN, VOLUME_MAX]，防止缓存损坏值导致 codec 异常
    if (vol > VOLUME_MAX) vol = VOLUME_MAX;
    volume = vol;
    audio_set_volume(vol);
}

void MusicPlayer::setPlayMode(PlayMode mode) {
    playMode = mode;
}

int MusicPlayer::getNextIndex() {
    int count = getCount();
    if (count == 0) return -1;

    switch (playMode) {
    case PLAY_REPEAT_ONE:
        return currentIndex;  // 单曲循环
    case PLAY_SHUFFLE:
        if (count == 1) return 0;
        {
            int next;
            do {
                next = random(0, count);
            } while (next == currentIndex);
            return next;
        }
    case PLAY_ORDER:
    default:
        int next = currentIndex + 1;
        if (next >= count) next = 0;
        return next;
    }
}

// ========== 播放任务 ==========

void MusicPlayer::playbackTask() {
    bool ok = false;

    if (taskFilePath.length() > 0) {
        // playFile 模式：直接播放指定路径，循环播放直到 stop()
        Serial.printf("[MUSIC] task (file mode): '%s' (mp3=%d)\n", taskFilePath.c_str(), taskIsMp3);
        while (!stopRequest) {
            File file = SD_MMC.open(taskFilePath.c_str(), FILE_READ);
            if (!file) {
                Serial.println("[MUSIC] task (file mode): file open FAILED");
                break;
            }
            totalBytes = file.size();
            currentBytes = 0;
            ok = taskIsMp3 ? playMP3(file) : playWAV(file);
            file.close();
            if (!ok) break;
            // 播放完毕后循环重播（闹钟持续响铃），直到 stop() 被调用
            Serial.println("[MUSIC] task (file mode): looping");
        }
        taskFilePath = String();
    } else {
        // 索引模式：单曲播放
        int count = getCount();
        Serial.printf("[MUSIC] task started, currentIndex=%d, count=%d\n", currentIndex, count);
        if (currentIndex >= 0 && currentIndex < count) {
            char nameBuf[MUSIC_INDEX_NAME_LEN + 1];
            uint8_t fmt = MUSIC_INDEX_FMT_WAV;
            if (getIndexEntry(currentIndex, fmt, nameBuf, sizeof(nameBuf))) {
                String path = String(SD_DIR_MUSIC) + "/" + String(nameBuf);
                bool isMp3 = (fmt == MUSIC_INDEX_FMT_MP3);
                Serial.printf("[MUSIC] task: opening '%s' (mp3=%d)\n", path.c_str(), isMp3);
                File file = SD_MMC.open(path.c_str(), FILE_READ);
                if (file) {
                    Serial.printf("[MUSIC] task: file opened, size=%d\n", file.size());
                    totalBytes = file.size();
                    currentBytes = 0;
                    ok = isMp3 ? playMP3(file) : playWAV(file);
                    Serial.printf("[MUSIC] task: playback finished, ok=%d\n", ok);
                    file.close();
                } else {
                    Serial.println("[MUSIC] task: file open FAILED");
                }
            } else {
                Serial.println("[MUSIC] task: getIndexEntry FAILED");
            }
        } else {
            Serial.println("[MUSIC] task: invalid index, abort");
        }
        // 仅正常播放完毕才通知 UI 自动跳下一曲（失败不置位，避免单曲循环死循环）
        if (!stopRequest && ok) songFinished = true;
    }

    // 单一出口：File 与解码缓冲已在各函数内局部释放，此处统一关闭 codec（I4）
    audio_play_stop();
    playing = false;
    paused = false;
}

// ========== WAV 播放 ==========

bool MusicPlayer::playWAV(File& file) {
    // 读取 WAV 头（RIFF + WAVE = 12 字节）
    uint8_t header[12];
    if (file.read(header, 12) != 12) {
        Serial.println("[MUSIC] WAV: header too short");
        return false;
    }
    if (header[0] != 'R' || header[1] != 'I' || header[2] != 'F' || header[3] != 'F' ||
        header[8] != 'W' || header[9] != 'A' || header[10] != 'V' || header[11] != 'E') {
        Serial.println("[MUSIC] WAV: not RIFF/WAVE");
        return false;
    }

    // 扫描 chunks：找到 fmt chunk 解析格式，找到 data chunk 定位 PCM 数据
    // 标准 WAV 可能在 fmt 之前有其他 chunk（如 LIST/INFO），fmt 之后也可能有 fact/bext 等
    uint16_t audioFormat = 0, numChannels = 0, bitsPerSample = 0;
    uint32_t sampleRate = 0;
    bool fmtFound = false;
    uint32_t dataOffset = 0;
    uint32_t dataSize = 0;

    while (true) {
        uint8_t chunkHeader[8];
        size_t n = file.read(chunkHeader, 8);
        if (n != 8) {
            Serial.println("[MUSIC] WAV: chunk scan EOF");
            return false;
        }
        uint32_t chunkSize = chunkHeader[4] | (chunkHeader[5] << 8) |
                             (chunkHeader[6] << 16) | (chunkHeader[7] << 24);
        uint32_t pos = file.position();
        if (pos > file.size() || chunkSize > file.size() - pos) {
            Serial.println("[MUSIC] WAV: chunk exceeds file size");
            return false;
        }

        if (chunkHeader[0] == 'f' && chunkHeader[1] == 'm' && chunkHeader[2] == 't' && chunkHeader[3] == ' ') {
            // fmt chunk：至少 16 字节（PCM）
            uint8_t fmt[16];
            if (chunkSize < 16 || file.read(fmt, 16) != 16) {
                Serial.println("[MUSIC] WAV: fmt chunk too short");
                return false;
            }
            audioFormat   = fmt[0] | (fmt[1] << 8);
            numChannels   = fmt[2] | (fmt[3] << 8);
            sampleRate    = fmt[4] | (fmt[5] << 8) | (fmt[6] << 16) | (fmt[7] << 24);
            bitsPerSample = fmt[14] | (fmt[15] << 8);
            fmtFound = true;
            // 跳过 fmt chunk 剩余字节（如 WAVE_FORMAT_EXTENSIBLE 的扩展字段）
            if (chunkSize > 16) file.seek(file.position() + (chunkSize - 16));
            // chunkSize 为奇数时需要 padding 对齐
            if (chunkSize & 1) file.seek(file.position() + 1);
        } else if (chunkHeader[0] == 'd' && chunkHeader[1] == 'a' && chunkHeader[2] == 't' && chunkHeader[3] == 'a') {
            dataOffset = file.position();
            dataSize = chunkSize;
            break;
        } else {
            // 跳过未知 chunk（LIST/INFO/fact/bext 等）
            file.seek(file.position() + chunkSize);
            if (chunkSize & 1) file.seek(file.position() + 1);  // 奇数对齐
        }
    }

    if (!fmtFound) {
        Serial.println("[MUSIC] WAV: fmt chunk not found");
        return false;
    }

    Serial.printf("[MUSIC] WAV: format=%d ch=%d sr=%d bits=%d dataOff=%lu dataSize=%lu\n",
                  audioFormat, numChannels, sampleRate, bitsPerSample, dataOffset, dataSize);

    if (audioFormat != 1) { Serial.println("[MUSIC] WAV: not PCM"); return false; }
    if (numChannels == 0 || numChannels > 2) { Serial.println("[MUSIC] WAV: bad channels"); return false; }
    if (bitsPerSample != 8 && bitsPerSample != 16) { Serial.println("[MUSIC] WAV: bad bits"); return false; }

    // 更新 totalBytes 为实际 PCM 数据大小（排除 metadata）
    // 流式 WAV 的 dataSize 可能为 0xFFFFFFFF，用文件大小估算
    uint32_t remainingFile = file.size() - dataOffset;
    if (dataSize == 0xFFFFFFFF || dataSize > remainingFile) {
        totalBytes = remainingFile;
    } else {
        totalBytes = dataSize;
    }

    if (!audio_set_volume(volume.load()) ||
        !audio_play_start(sampleRate, numChannels, bitsPerSample)) {
        Serial.println("[MUSIC] WAV: codec open failed, abort");
        return false;
    }
    bytesPerSec = (uint32_t)sampleRate * numChannels * (bitsPerSample / 8);
    Serial.printf("[MUSIC] WAV: I2S started, bytesPerSec=%lu\n", bytesPerSec.load());

    // 读取并播放 PCM 数据（使用 256 字节块，与官方示例一致）
    const size_t bufSize = 256;
    uint8_t* buf = (uint8_t*)malloc(bufSize);
    if (!buf) {
        Serial.println("[MUSIC] WAV: malloc failed");
        return false;
    }

    Serial.println("[MUSIC] WAV: starting playback loop");
    uint32_t totalWritten = 0;
    int loopCount = 0;
    while (!stopRequest) {
        if (paused) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        size_t bytesRead = file.read(buf, bufSize);
        if (bytesRead == 0) {
            Serial.println("[MUSIC] WAV: EOF reached");
            break;
        }

        if (!audio_play_write(buf, bytesRead)) {
            Serial.println("[MUSIC] WAV: FATAL I2S write failed");
            free(buf);
            return false;
        }
        totalWritten += bytesRead;
        currentBytes = totalWritten;
        loopCount++;

        if (loopCount % 100 == 0) {
            Serial.printf("[MUSIC] WAV: written %lu bytes\n", totalWritten);
        }

        vTaskDelay(pdMS_TO_TICKS(1));
    }

    Serial.printf("[MUSIC] WAV: done, totalWritten=%lu, stopRequest=%d\n", totalWritten, (int)stopRequest.load());
    free(buf);
    return true;
}

// ========== MP3 播放 ==========

bool MusicPlayer::playMP3(File& file) {
    // mp3dec_t 约 7KB，必须从堆分配避免栈溢出
    mp3dec_t* mp3d = (mp3dec_t*)malloc(sizeof(mp3dec_t));
    const size_t readBufSize = 4096;
    const size_t pcmBufSize = MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t);
    uint8_t* readBuf = (uint8_t*)malloc(readBufSize);
    int16_t* pcmBuf = (int16_t*)malloc(pcmBufSize);
    auto cleanup = [&]() {
        free(mp3d);
        free(readBuf);
        free(pcmBuf);
    };
    if (!mp3d || !readBuf || !pcmBuf) {
        cleanup();
        return false;
    }
    mp3dec_init(mp3d);

    size_t bytesLeft = 0;
    uint8_t* readPtr = readBuf;
    bool headerParsed = false;
    int decodedFrames = 0;

    if (!audio_set_volume(volume.load())) {
        Serial.println("[MUSIC] MP3: FATAL set volume failed");
        cleanup();
        return false;
    }

    while (!stopRequest) {
        if (paused) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        // 填充读取缓冲区
        if (bytesLeft < readBufSize / 2) {
            if (bytesLeft > 0 && readPtr != readBuf) {
                memmove(readBuf, readPtr, bytesLeft);
            }
            readPtr = readBuf;

            size_t toRead = readBufSize - bytesLeft;
            size_t bytesRead = file.read(readBuf + bytesLeft, toRead);
            bytesLeft += bytesRead;

            if (bytesRead == 0 && bytesLeft == 0) break;
            vTaskDelay(pdMS_TO_TICKS(1));  // 读取后让出 CPU
        }

        // 解码一帧
        mp3dec_frame_info_t info;
        int samples = mp3dec_decode_frame(mp3d, readPtr, bytesLeft, pcmBuf, &info);

        if (samples == 0) {
            if (info.frame_bytes > 0) {
                // 防止 unsigned 下溢：frame_bytes 可能大于 bytesLeft（残缺帧），
                // 若直接相减会得到 SIZE_MAX，下一轮解码会越界读取堆内存
                if (info.frame_bytes < 0 || (size_t)info.frame_bytes > bytesLeft) break;
                readPtr += info.frame_bytes;
                bytesLeft -= info.frame_bytes;
            } else {
                // frame_bytes==0 时逐字节推进，但必须确保还有数据可消耗
                if (bytesLeft == 0) break;
                readPtr++;
                bytesLeft--;
            }
            vTaskDelay(pdMS_TO_TICKS(1));
            continue;
        }

        // 第一帧时配置 I2S
        if (!headerParsed) {
            Serial.printf("[MUSIC] MP3: hz=%d channels=%d bitrate=%d\n", info.hz, info.channels, info.bitrate_kbps);
            if (!audio_play_start(info.hz, info.channels, 16)) {
                Serial.println("[MUSIC] MP3: codec open failed, abort");
                cleanup();
                return false;
            }
            if (info.bitrate_kbps > 0) {
                bytesPerSec = (uint32_t)info.bitrate_kbps * 1000 / 8;
            }
            headerParsed = true;
        }

        decodedFrames++;
        // 输出 PCM 数据
        size_t pcmBytes = samples * info.channels * sizeof(int16_t);
        if (!audio_play_write(pcmBuf, pcmBytes)) {
            Serial.println("[MUSIC] MP3: FATAL I2S write failed");
            cleanup();
            return false;
        }

        vTaskDelay(pdMS_TO_TICKS(2));  // 每帧解码后让出 CPU，确保按键响应

        // 防止 unsigned 下溢：正常情况下 frame_bytes <= bytesLeft，但残缺帧可能例外
        if (info.frame_bytes < 0 || (size_t)info.frame_bytes > bytesLeft) break;
        readPtr += info.frame_bytes;
        bytesLeft -= info.frame_bytes;

        // 更新进度（基于文件读取位置）
        currentBytes = file.position();

        vTaskDelay(pdMS_TO_TICKS(1));
    }

    cleanup();
    return decodedFrames > 0;
}
