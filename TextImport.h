#ifndef TEXT_IMPORT_H
#define TEXT_IMPORT_H

#include <Arduino.h>
#include <FS.h>
#include <cstddef>
#include <cstdint>

// ============================================================================
// TextImport —— ESP32-S3 侧原文件导入（手机端零预处理）
// ----------------------------------------------------------------------------
// 1. 上传阶段：手机直接发送原始文件字节，ESP32 原样落盘，O(1) 每分片。
// 2. 导入阶段：后台单任务流式检测编码并按需转 UTF-8（原子替换 + 失败回滚）。
//    主链路（打开/翻页/跳章）仍严格 O(1)，与文件大小无关。
// 3. UTF-8 原文件不做任何改写；段首缩进与段间空行由 Reader 排版层实时实现。
// ============================================================================

class TextImport {
public:
    enum class Encoding : uint8_t {
        UTF8 = 0,
        UTF8_BOM,
        UTF16LE,
        UTF16BE,
        GBK,        // GBK / GB18030（含四字节线性映射）
        BIG5,
        UNKNOWN
    };

    struct Status {
        bool     running   = false;
        bool     done      = false;
        bool     converted = false;
        bool     failed    = false;   // 内存/IO/编码检测失败，未改写原文件
        Encoding encoding  = Encoding::UTF8;
        uint32_t processed = 0;
    };

    // O(1) 编码检测：仅采样前 ≤64KB，纯规则判定，不估算内容
    static Encoding detect(const String& path);

    // 启动后台流式导入（单任务所有权，重复调用会取消前一次任务）
    static void startImport(const String& path);

    // 取消后台导入并等待任务退出（SD 卡卸载/关机/锁屏前调用）
    static void cancelImport();
    static bool isRunning();
    // 正在转换的文件路径（未运行时返回空串），用于打开书籍前避免并发读写同一文件
    static String currentPath();

    static Status getStatus();

    // 纯函数：按编码从字节流解码一个 Unicode 码点，used 为消费字节数（≥1）
    static uint32_t decodeCodepoint(const uint8_t* p, size_t avail, size_t& used, Encoding enc);
    // 纯函数：Unicode 码点 → UTF-8 字节，返回字节数
    static size_t encodeUtf8(uint32_t cp, uint8_t* out);
    static const char* encodingName(Encoding enc);
};

#endif
