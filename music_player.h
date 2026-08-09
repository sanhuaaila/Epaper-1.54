#ifndef MUSIC_PLAYER_H
#define MUSIC_PLAYER_H

#include <Arduino.h>
#include <SD_MMC.h>
#include <atomic>
#include "audio_bsp.h"

// 索引文件：二进制格式，固定记录长度，支持 O(1) 随机访问
// [4 bytes: uint32_t count] [每条 RECORD_SIZE=128 bytes: 1B format + 127B filename]
#define MUSIC_INDEX_PATH "/music/.index"
#define MUSIC_INDEX_RECORD_SIZE 128
#define MUSIC_INDEX_NAME_LEN   127
#define MUSIC_INDEX_FMT_WAV    0
#define MUSIC_INDEX_FMT_MP3    1

enum PlayMode {
    PLAY_ORDER,       // 顺序播放
    PLAY_REPEAT_ONE,  // 单曲循环
    PLAY_SHUFFLE      // 随机播放
};

class MusicPlayer {
public:
    MusicPlayer();
    ~MusicPlayer();

    bool init();
    void scanFolder(const String& dir);  // 扫描并重建索引文件
    bool play(int index);
    bool playFile(const String& path, bool isMp3);  // 播放指定路径文件（绕过索引，用于闹钟等独立音频）
    void pause();
    void resume();
    void stop();
    void next();
    void prev();

    void setVolume(uint8_t vol);
    void setPlayMode(PlayMode mode);

    bool isPlaying() const { return playing; }
    bool isPaused() const { return paused; }
    int getCurrentIndex() const { return currentIndex; }
    void setCurrentIndex(int idx) { currentIndex = idx; }
    uint8_t getVolume() const { return volume; }
    PlayMode getPlayMode() const { return playMode; }

    // 索引文件 API（替代旧 getPlaylist()）
    int getCount() const;                                // 读索引文件头获取歌曲数
    bool getIndexEntry(int index, uint8_t& format,       // 读第 index 条记录
                       char* nameBuf, size_t bufSize) const;
    String getName(int index) const;                      // 便捷：获取文件名
    bool getFormat(int index) const;                      // 便捷：true=mp3, false=wav

    std::atomic<bool> songFinished{false};  // 曲目自然播放完毕（由 loop() 检测）

    // 播放进度（由播放任务更新，UI 读取）
    std::atomic<uint32_t> currentBytes{0};   // 已播放字节数
    std::atomic<uint32_t> totalBytes{0};     // 总字节数
    std::atomic<uint32_t> bytesPerSec{16000}; // 每秒字节数（用于计算时间）

    // FreeRTOS task 入口（内部调用，不要直接调用）
    void playbackTask();

private:
    int currentIndex = -1;
    std::atomic<bool> playing{false};
    std::atomic<bool> paused{false};
    std::atomic<bool> stopRequest{false};
    // 保存播放任务句柄，用于 stop() 超时后强制删除，避免双任务并发竞态
    TaskHandle_t playTaskHandle = nullptr;
    uint8_t volume = 80;
    PlayMode playMode = PLAY_ORDER;
    // playFile 模式：直接播放指定路径，绕过音乐索引
    String taskFilePath;        // 非空时 playbackTask 用此路径，否则用索引
    bool taskIsMp3 = false;     // playFile 模式下的格式标记

    bool rebuildIndex(const String& dir);  // 扫描目录，写入索引文件
    bool playWAV(File& file);
    bool playMP3(File& file);
    int getNextIndex();

    // 播放任务堆资源指针：playbackTask 分配，正常退出时置空，
    // stop() 强制 vTaskDelete 后兜底释放（vTaskDelete 不调用析构/不执行 free）
    void* taskMp3d = nullptr;
    void* taskReadBuf = nullptr;
    void* taskPcmBuf = nullptr;
    void* taskWavBuf = nullptr;
    File* taskFile = nullptr;  // playbackTask 中打开的文件，stop 兜底关闭
};

#endif // MUSIC_PLAYER_H
