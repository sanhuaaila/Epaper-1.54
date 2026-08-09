#include "music_player.h"
#include "Reader.h"
#include "user_config.h"
#include <vector>

// MP3 解码器（条件编译）
#if __has_include("src/minimp3.h")
#define MINIMP3_IMPLEMENTATION
extern "C" {
#include "src/minimp3.h"
}
#define HAS_MINIMP3 1
#else
#define HAS_MINIMP3 0
#endif

MusicPlayer::MusicPlayer() {}

MusicPlayer::~MusicPlayer() {
    stop();
}

bool MusicPlayer::init() {
    Serial.println("[MUSIC] init: calling audio_bsp_init");
    audio_bsp_init();
    Serial.println("[MUSIC] init: calling audio_play_init");
    audio_play_init();
    Serial.printf("[MUSIC] init: setting volume to %d\n", volume);
    audio_set_volume(volume);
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
    f.read((uint8_t*)&count, 4);
    if (index >= (int)count) { f.close(); return false; }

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

    // 写入索引文件
    File idx = SD_MMC.open(MUSIC_INDEX_PATH, FILE_WRITE);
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

    idx.close();
    Serial.printf("[MUSIC] rebuildIndex: wrote %d entries to index\n", count);
    return true;
}

void MusicPlayer::scanFolder(const String& dir) {
    rebuildIndex(dir);
}

// ========== 播放控制 ==========

static void playbackTaskEntry(void* param) {
    MusicPlayer* player = (MusicPlayer*)param;
    player->playbackTask();
    vTaskDelete(NULL);
}

bool MusicPlayer::play(int index) {
    int count = getCount();
    Serial.printf("[MUSIC] play(%d), count=%d\n", index, count);
    if (index < 0 || index >= count) {
        Serial.println("[MUSIC] play: invalid index");
        return false;
    }

    // 如果正在播放，先停止
    if (playing) {
        Serial.println("[MUSIC] play: stopping current");
        stop();
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    currentIndex = index;
    playing = true;
    paused = false;
    stopRequest = false;
    songFinished = false;
    playTaskHandle = nullptr;

    // 重置进度字段：避免上一曲的 bytesPerSec/totalBytes 残留导致
    // 新曲目第一帧解析前 UI 用旧值算出错误的总时长（表现为总时长跳动）
    currentBytes = 0;
    totalBytes = 0;
    bytesPerSec = 0;

    Serial.printf("[MUSIC] play: creating task for index %d\n", index);

    // 创建播放任务，固定到 Core 0（主循环在 Core 1）
    BaseType_t ret = xTaskCreatePinnedToCore(
        playbackTaskEntry,
        "audio_play",
        32768,
        this,
        5,
        &playTaskHandle,
        0       // Core 0，避免与主循环竞争
    );

    if (ret != pdPASS) {
        Serial.println("[MUSIC] play: task creation FAILED");
        playing = false;
        playTaskHandle = nullptr;
        return false;
    }

    Serial.println("[MUSIC] play: task created OK");
    return true;
}

bool MusicPlayer::playFile(const String& path, bool isMp3) {
    Serial.printf("[MUSIC] playFile: '%s' (mp3=%d)\n", path.c_str(), isMp3);

    // 如果正在播放，先停止
    if (playing) {
        Serial.println("[MUSIC] playFile: stopping current");
        stop();
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    taskFilePath = path;
    taskIsMp3 = isMp3;
    currentIndex = -1;
    playing = true;
    paused = false;
    stopRequest = false;
    songFinished = false;
    playTaskHandle = nullptr;

    currentBytes = 0;
    totalBytes = 0;
    bytesPerSec = 0;

    BaseType_t ret = xTaskCreatePinnedToCore(
        playbackTaskEntry,
        "audio_play",
        32768,
        this,
        5,
        &playTaskHandle,
        0
    );

    if (ret != pdPASS) {
        Serial.println("[MUSIC] playFile: task creation FAILED");
        playing = false;
        playTaskHandle = nullptr;
        taskFilePath = String();
        return false;
    }

    Serial.println("[MUSIC] playFile: task created OK");
    return true;
}

void MusicPlayer::pause() {
    if (playing && !paused) {
        paused = true;
    }
}

void MusicPlayer::resume() {
    if (playing && paused) {
        paused = false;
    }
}

void MusicPlayer::stop() {
    if (playing) {
        stopRequest = true;
        // 等待任务自行退出
        int timeout = 50;
        while (playing && timeout > 0) {
            vTaskDelay(pdMS_TO_TICKS(20));
            timeout--;
        }
        // 超时后任务可能仍在运行（I2S DMA 阻塞），强制删除避免下次 play() 时双任务并发
        // 双任务并发会导致：stopRequest 被新 play() 重置为 false，旧任务永不退出，
        // 两个任务同时操作 I2S 和 SD 卡
        if (playing && playTaskHandle != nullptr) {
            Serial.println("[MUSIC] stop: timeout, force deleting task");
            TaskHandle_t h = playTaskHandle;
            playTaskHandle = nullptr;
            vTaskDelete(h);
            // vTaskDelete 不调用 C++ 析构/不执行 free，兜底释放任务持有的堆资源
            // 防止反复 stop 超时后耗尽 FATFS 文件句柄和堆内存
            if (taskMp3d)     { free(taskMp3d);     taskMp3d = nullptr; }
            if (taskReadBuf)  { free(taskReadBuf);  taskReadBuf = nullptr; }
            if (taskPcmBuf)   { free(taskPcmBuf);   taskPcmBuf = nullptr; }
            if (taskWavBuf)   { free(taskWavBuf);   taskWavBuf = nullptr; }
            // 注意：taskFile 指向任务栈上的 File 局部变量，vTaskDelete 后栈已释放，
            // 通过 taskFile->close() 解引用是 use-after-free。文件句柄无法安全回收，
            // 接受泄漏（仅强制删除路径，正常退出时任务自行 close）
            taskFile = nullptr;
            // 强制删除时任务没机会自行调用 audio_play_stop()，需要在此释放 codec
            audio_play_stop();
        }
        playing = false;
        paused = false;
        playTaskHandle = nullptr;
        // 正常退出路径：任务已自行调用 audio_play_stop()，无需重复调用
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
    // playFile 模式：直接播放指定路径，绕过音乐索引，循环播放直到 stop()
    if (taskFilePath.length() > 0) {
        Serial.printf("[MUSIC] task (file mode): '%s' (mp3=%d)\n", taskFilePath.c_str(), taskIsMp3);

        while (!stopRequest) {
            File file = SD_MMC.open(taskFilePath.c_str(), FILE_READ);
            if (!file) {
                Serial.println("[MUSIC] task (file mode): file open FAILED");
                audio_play_stop();
                playing = false;
                break;
            }

            totalBytes = file.size();
            currentBytes = 0;
            taskFile = &file;

            bool ok = false;
            if (taskIsMp3) {
                ok = playMP3(file);
            } else {
                ok = playWAV(file);
            }

            file.close();
            taskFile = nullptr;

            if (stopRequest || !ok) break;
            // 播放完毕后循环重播（闹钟持续响铃），直到 stop() 被调用
            Serial.println("[MUSIC] task (file mode): looping");
        }

        audio_play_stop();
        taskFilePath = String();  // 清除 playFile 模式
        playing = false;
        paused = false;
        return;
    }

    // 索引模式（正常音乐播放）
    int count = getCount();
    Serial.printf("[MUSIC] task started, currentIndex=%d, count=%d\n", currentIndex, count);

    if (currentIndex < 0 || currentIndex >= count) {
        Serial.println("[MUSIC] task: invalid index, abort");
        playing = false;
        return;
    }

    // 从索引文件读取文件名和格式
    char nameBuf[MUSIC_INDEX_NAME_LEN + 1];
    uint8_t fmt = MUSIC_INDEX_FMT_WAV;
    if (!getIndexEntry(currentIndex, fmt, nameBuf, sizeof(nameBuf))) {
        Serial.println("[MUSIC] task: getIndexEntry FAILED");
        // 失败时仍需调用 audio_play_stop 释放 codec
        // 不设置 songFinished：避免单曲循环模式下 next() 返回同一索引导致死循环
        audio_play_stop();
        playing = false;
        return;
    }

    String path = String("/music/") + String(nameBuf);
    bool isMp3 = (fmt == MUSIC_INDEX_FMT_MP3);

    Serial.printf("[MUSIC] task: opening '%s' (mp3=%d)\n", path.c_str(), isMp3);

    File file = SD_MMC.open(path.c_str(), FILE_READ);
    if (!file) {
        Serial.println("[MUSIC] task: file open FAILED");
        // 释放 codec，不设置 songFinished 避免单曲循环死循环
        audio_play_stop();
        playing = false;
        return;
    }

    Serial.printf("[MUSIC] task: file opened, size=%d\n", file.size());
    totalBytes = file.size();
    currentBytes = 0;
    taskFile = &file;  // 供 stop() 兜底关闭

    bool ok = false;
    if (isMp3) {
        Serial.println("[MUSIC] task: playing MP3");
        ok = playMP3(file);
    } else {
        Serial.println("[MUSIC] task: playing WAV");
        ok = playWAV(file);
    }

    Serial.printf("[MUSIC] task: playback finished, ok=%d\n", ok);
    file.close();
    taskFile = nullptr;  // 正常退出，清理标记
    audio_play_stop();

    if (!stopRequest && ok) {
        songFinished = true;  // 仅正常播放完毕才通知 UI 自动跳下一曲
    }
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

    audio_set_volume(volume);
    if (!audio_play_start(sampleRate, numChannels, bitsPerSample)) {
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
    taskWavBuf = buf;  // 供 stop() 兜底释放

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

        audio_play_write(buf, bytesRead);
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
    taskWavBuf = nullptr;  // 正常退出，清理标记
    // 正常退出（EOF 或 stop）均返回 true；codec 打开失败已在上方提前 return false
    return true;
}

// ========== MP3 播放 ==========

bool MusicPlayer::playMP3(File& file) {
#if HAS_MINIMP3
    // mp3dec_t 约 7KB，必须从堆分配避免栈溢出
    mp3dec_t* mp3d = (mp3dec_t*)malloc(sizeof(mp3dec_t));
    const size_t readBufSize = 4096;
    const size_t pcmBufSize = MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t);
    uint8_t* readBuf = (uint8_t*)malloc(readBufSize);
    int16_t* pcmBuf = (int16_t*)malloc(pcmBufSize);
    if (!mp3d || !readBuf || !pcmBuf) {
        if (mp3d) free(mp3d);
        if (readBuf) free(readBuf);
        if (pcmBuf) free(pcmBuf);
        return false;
    }
    // 供 stop() 兜底释放（vTaskDelete 不会执行下面的 free）
    taskMp3d = mp3d;
    taskReadBuf = readBuf;
    taskPcmBuf = pcmBuf;
    mp3dec_init(mp3d);

    size_t bytesLeft = 0;
    uint8_t* readPtr = readBuf;
    bool headerParsed = false;

    audio_set_volume(volume);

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
                if ((size_t)info.frame_bytes > bytesLeft) break;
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
                free(mp3d);
                free(readBuf);
                free(pcmBuf);
                taskMp3d = nullptr;
                taskReadBuf = nullptr;
                taskPcmBuf = nullptr;
                return false;
            }
            if (info.bitrate_kbps > 0) {
                bytesPerSec = (uint32_t)info.bitrate_kbps * 1000 / 8;
            }
            headerParsed = true;
        }

        // 输出 PCM 数据
        size_t pcmBytes = samples * info.channels * sizeof(int16_t);
        audio_play_write(pcmBuf, pcmBytes);

        vTaskDelay(pdMS_TO_TICKS(2));  // 每帧解码后让出 CPU，确保按键响应

        // 防止 unsigned 下溢：正常情况下 frame_bytes <= bytesLeft，但残缺帧可能例外
        if ((size_t)info.frame_bytes > bytesLeft) break;
        readPtr += info.frame_bytes;
        bytesLeft -= info.frame_bytes;

        // 更新进度（基于文件读取位置）
        currentBytes = file.position();

        vTaskDelay(pdMS_TO_TICKS(1));
    }

    free(mp3d);
    free(readBuf);
    free(pcmBuf);
    taskMp3d = nullptr;     // 正常退出，清理标记
    taskReadBuf = nullptr;
    taskPcmBuf = nullptr;
    // 正常退出（EOF 或 stop）均返回 true；codec 打开失败已在上方提前 return false
    return true;

#else
    // minimp3 未安装，跳过 MP3
    (void)file;
    return false;
#endif
}
