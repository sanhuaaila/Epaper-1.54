#ifndef TT_FONT_H
#define TT_FONT_H

#include <Arduino.h>
#include <FS.h>
#include <SD_MMC.h>
#include <stdint.h>
#include <vector>
#include "lvgl.h"
#include "Reader.h"   // PSRAMAllocator

// ============================================================================
// TTFont —— SD 卡通用 TrueType 字体恒定内存流式加载器
// ----------------------------------------------------------------------------
// 直接读取标准 .ttf / .otf(TrueType outlines) / .ttc 文件，不依赖任何私有格式：
//   - 常驻内存：sfnt 表目录(<=768B) + cmap 子表(<=32KB) + hmtx 小缓存(2KB)
//              + 32 槽 x 384B 字形位图 LRU；与文件大小、字形数量无关
//   - 流式读取：head/hhea/maxp/cmap/loca/glyf/hmtx 均按偏移定点读取，
//              单字形轮廓临时缓冲硬上限 4096B，绝不整文件加载
//   - 真实光栅化：按当前字号即时扫描线填充 1bpp 位图，lv_txt_get_width()
//              使用真实 hmtx 步进，LVGL 测量与渲染完全一致
//   - 动态字号：12..32px 任意切换，无需为不同字号重复生成/上传字体文件
// ============================================================================

class TTFont {
public:
    static constexpr uint8_t  MIN_SIZE       = 12;
    static constexpr uint8_t  MAX_SIZE       = 32;
    static constexpr uint8_t  SLOT_COUNT     = 32;
    static constexpr uint16_t SLOT_SIZE      = 384;     // 覆盖 48x48 1bpp 字形
    static constexpr uint16_t MAX_GLYPH_BYTES = 4096;   // 单字形轮廓硬上限
    static constexpr uint16_t MAX_CMAP4_BYTES = 32768;  // cmap format4 缓存硬上限
    static constexpr uint32_t MAX_CMAP12_BYTES = 262144;// cmap format12 缓存硬上限

    static TTFont& instance();

    // 加载 SD 卡字体文件并设置字号；失败时不保留半成品状态
    bool load(const char* path, uint8_t size);
    bool load(uint8_t size);
    void unload();

    bool isLoaded() const { return loaded_; }
    uint8_t getSize() const { return size_; }
    const String& getPath() const { return path_; }
    const lv_font_t* getFont() const { return loaded_ ? &lvFont_ : nullptr; }

    // 扫描 /fonts 下可用的通用字体文件（.ttf/.otf/.ttc），按名称升序
    static bool scanFonts(std::vector<String>& paths);
    // 校验文件是否为可渲染的 TrueType 轮廓字体
    static bool isValidFontFile(const char* path);
    // 返回默认字体路径（优先 NotoSansSC-Regular.ttf，否则扫描首个）
    static String defaultFontPath();

private:
    struct Table {
        uint32_t tag;
        uint32_t offset;
        uint32_t length;
    };

    struct Point {
        int32_t x;
        int32_t y;
        uint8_t onCurve;
    };

    struct Seg {
        int16_t x0, y0, x1, y1;
    };

    struct Slot {
        uint32_t gid;
        uint16_t advW;
        uint8_t  boxW;
        uint8_t  boxH;
        int8_t   ofsX;
        int8_t   ofsY;
        uint8_t  data[SLOT_SIZE];
    };

    struct AdvEntry {
        uint32_t gid;
        uint16_t adv;
    };

    struct MetricEntry {
        uint32_t gid;
        uint16_t advW;
        uint8_t  boxW;
        uint8_t  boxH;
        int8_t   ofsX;
        int8_t   ofsY;
    };

    static constexpr uint8_t MAX_TABLES = 64;
    static constexpr uint16_t ADV_CACHE_SIZE = 512;
    static constexpr uint8_t  MAX_COMPONENT_DEPTH = 4;
    static constexpr uint8_t  MAX_COMPONENTS = 16;
    static constexpr uint16_t MAX_CONTOURS = 256;
    static constexpr uint16_t MAX_POINTS = 2048;

    TTFont();
    TTFont(const TTFont&) = delete;
    TTFont& operator=(const TTFont&) = delete;

    const Table* findTable(uint32_t tag) const;
    bool readAt(uint32_t offset, void* dst, size_t len) const;
    bool parseHeader();
    bool parseCmap();
    uint16_t cmapFormat4(uint32_t cp) const;
    uint16_t cmapFormat12(uint32_t cp) const;
    uint16_t findGlyphId(uint32_t cp) const;
    uint16_t advanceWidth(uint16_t gid) const;

    // 轮廓解析与光栅化
    bool readGlyphData(uint16_t gid, uint8_t* dst, uint16_t& len) const;
    bool parseSimpleGlyph(const uint8_t* data, uint16_t len, int16_t contours);
    bool parseCompositeGlyph(const uint8_t* data, uint16_t len, uint8_t depth,
                             int32_t dx, int32_t dy, int32_t a, int32_t b,
                             int32_t c, int32_t d);
    bool buildOutline(uint16_t gid, uint8_t depth,
                      int32_t dx, int32_t dy, int32_t a, int32_t b,
                      int32_t c, int32_t d);
    void contourToSegments(size_t start, size_t end);
    bool rasterize(uint16_t gid, Slot& slot);

    static bool lvGetGlyphDsc(const lv_font_t* font, lv_font_glyph_dsc_t* out,
                              uint32_t letter, uint32_t letterNext);
    static const uint8_t* lvGetGlyphBitmap(const lv_font_t* font, uint32_t letter);

    bool                    loaded_ = false;
    uint8_t                 size_   = 0;
    String                  path_;
    mutable File            file_;

    Table                   tables_[MAX_TABLES];
    uint16_t                tableCount_ = 0;
    uint32_t                fontBase_   = 0;   // TTC 中首个字体的起始偏移

    uint16_t                unitsPerEm_ = 1000;
    int16_t                 locaFormat_ = 0;
    uint16_t                numGlyphs_  = 0;
    uint16_t                numHMetrics_ = 0;
    int16_t                 ascender_   = 0;
    int16_t                 descender_  = 0;
    int16_t                 lineGap_    = 0;
    int32_t                 fpScale_    = 0;   // 16.16 定点缩放

    uint8_t                 cmapFormat_ = 0;   // 4 或 12
    uint32_t                cmapOffset_ = 0;   // 子表文件绝对偏移
    uint16_t                segCount_   = 0;
    uint32_t                segEndOff_  = 0;   // cmap 子表内绝对偏移
    uint32_t                segStartOff_= 0;
    uint32_t                segDeltaOff_= 0;
    uint32_t                segRangeOff_= 0;
    uint32_t                groupCount_ = 0;
    std::vector<uint8_t, PSRAMAllocator<uint8_t>> cmapBuf_;

    mutable AdvEntry        advCache_[ADV_CACHE_SIZE];
    MetricEntry             metricCache_[ADV_CACHE_SIZE];
    Slot                    slots_[SLOT_COUNT];
    Slot                    lastSlot_;
    uint32_t                lastGid_ = 0xFFFFFFFF;
    uint8_t                 slotCursor_ = 0;
    uint8_t                 glyphBuf_[MAX_GLYPH_BYTES];
    // 轮廓解析临时缓冲放成员而非栈：ESP32 主循环栈仅 8KB，避免栈溢出
    mutable uint16_t        endPtsBuf_[MAX_CONTOURS];
    mutable uint8_t         flagsBuf_[MAX_POINTS];
    mutable int32_t         xsBuf_[MAX_POINTS];
    mutable int32_t         ysBuf_[MAX_POINTS];
    std::vector<Point>      pts_;
    std::vector<uint16_t>   contourEnds_;
    std::vector<Seg>        segs_;
    lv_font_t               lvFont_{};
};

// UI 业务字体入口：仅返回真实已加载的 SD 卡 TTF；未加载时返回 nullptr（不静默替换为内置 ASCII 字体）
const lv_font_t* appFont();

#endif
