#ifndef SD_FONT_H
#define SD_FONT_H

#include <Arduino.h>
#include <FS.h>
#include <SD_MMC.h>
#include <stdint.h>
#include <vector>
#include "lvgl.h"
#include "Reader.h"   // PSRAMAllocator

// ============================================================================
// SDFont —— SD 卡外挂字体的恒定内存加载器（借鉴 OnePage 索引常驻 + 位图流式）
// ----------------------------------------------------------------------------
// 字体不再编译进固件：/fonts/siyuan_hei_<size>.sfnt 由 tools/gen_sd_font.py 生成。
//   - 常驻内存：码点区间表 (8B/条) + 字形度量表 (10B/字形)，PSRAM 分配，单次仅一份
//   - 流式读取：1bpp 位图留在 SD 卡，渲染时按字形偏移读入固定 16 槽 × 128B 环形缓冲
//   - 内存上界与书籍大小、字号数量完全无关；切换字号先释放旧表再加载新表
//   - 直接实现 lv_font_t 回调，LVGL 真实测量 (lv_txt_get_width) 语义与原 C 字库一致
// ============================================================================

class SDFont {
public:
    static constexpr uint8_t  FORMAT_VERSION = 1;
    static constexpr uint8_t  SLOT_COUNT     = 16;
    static constexpr uint16_t SLOT_SIZE      = 128;   // 覆盖 32x32 1bpp 字形
    static constexpr uint8_t  MIN_SIZE       = 12;
    static constexpr uint8_t  MAX_SIZE       = 32;

    static SDFont& instance();

    // 加载 /fonts/siyuan_hei_<size>.sfnt；切换字号会释放旧字号资源
    bool load(uint8_t size);
    void unload();
    bool isLoaded() const { return loaded_; }
    uint8_t getSize() const { return size_; }

    const lv_font_t* getFont() const { return loaded_ ? &lvFont_ : nullptr; }

    // 扫描 /fonts 目录返回可用字号（升序，范围 MIN_SIZE..MAX_SIZE）
    static bool scanAvailableSizes(std::vector<uint8_t>& sizes);
    static String pathForSize(uint8_t size);

private:
    struct Header {
        char     magic[4];
        uint8_t  version;
        uint8_t  bpp;
        uint16_t lineHeight;
        uint16_t baseLine;
        int8_t   underlinePosition;
        uint8_t  underlineThickness;
        uint16_t rangeCount;
        uint16_t glyphCount;
        uint32_t rangeOffset;
        uint32_t glyphOffset;
        uint32_t bitmapOffset;
        uint32_t bitmapSize;
    };

    struct __attribute__((packed)) Range {
        uint32_t start;
        uint16_t count;
        uint16_t gidStart;
    };

    struct __attribute__((packed)) Glyph {
        uint32_t bmpOff;
        uint16_t advW;
        uint8_t  boxW;
        uint8_t  boxH;
        int8_t   ofsX;
        int8_t   ofsY;
    };
    static_assert(sizeof(Range) == 8, "SDFont Range must be 8 bytes");
    static_assert(sizeof(Glyph) == 10, "SDFont Glyph must be 10 bytes");

    struct Slot {
        uint8_t data[SLOT_SIZE];
    };

    SDFont() = default;
    SDFont(const SDFont&) = delete;
    SDFont& operator=(const SDFont&) = delete;

    uint16_t findGlyphId(uint32_t cp) const;
    const Glyph* getGlyph(uint32_t cp) const;

    static bool lvGetGlyphDsc(const lv_font_t* font, lv_font_glyph_dsc_t* out,
                              uint32_t letter, uint32_t letterNext);
    static const uint8_t* lvGetGlyphBitmap(const lv_font_t* font, uint32_t letter);

    bool                    loaded_ = false;
    uint8_t                 size_   = 0;
    uint32_t                bitmapOffset_ = 0;
    File                    file_;
    std::vector<Range, PSRAMAllocator<Range>>   ranges_;
    std::vector<Glyph, PSRAMAllocator<Glyph>>   glyphs_;
    Slot                    slots_[SLOT_COUNT];
    uint8_t                 slotCursor_ = 0;
    lv_font_t               lvFont_{};
};

// UI 统一字体入口：未加载时返回 LVGL 内置最小字体（不编译中文字库进固件）
const lv_font_t* appFont();

#endif
