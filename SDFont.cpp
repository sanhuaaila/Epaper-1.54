#include "SDFont.h"

#include <algorithm>
#include <cstring>

#if LV_USE_USER_DATA != 1
#error "SDFont requires LV_USE_USER_DATA 1 in lv_conf.h"
#endif

namespace {
constexpr uint32_t HEADER_SIZE = 32;
constexpr char     MAGIC[4]    = {'S', 'F', 'N', 'T'};
constexpr uint8_t  BPP_1       = 1;
} // namespace

SDFont& SDFont::instance() {
    static SDFont inst;
    return inst;
}

String SDFont::pathForSize(uint8_t size) {
    return String("/fonts/siyuan_hei_") + String(size) + ".sfnt";
}

bool SDFont::scanAvailableSizes(std::vector<uint8_t>& sizes) {
    sizes.clear();
    File root = SD_MMC.open("/fonts");
    if (!root || !root.isDirectory()) {
        if (root) root.close();
        return false;
    }
    File entry = root.openNextFile();
    while (entry) {
        if (!entry.isDirectory()) {
            String name = entry.name();
            if (name.startsWith("siyuan_hei_") && name.endsWith(".sfnt")) {
                String num = name.substring(11, name.length() - 5);
                int v = num.toInt();
                if (v >= MIN_SIZE && v <= MAX_SIZE && num == String(v)) {
                    sizes.push_back((uint8_t)v);
                }
            }
        }
        entry.close();
        entry = root.openNextFile();
    }
    root.close();
    std::sort(sizes.begin(), sizes.end());
    sizes.erase(std::unique(sizes.begin(), sizes.end()), sizes.end());
    return !sizes.empty();
}

void SDFont::unload() {
    if (file_) file_.close();
    ranges_.clear();
    glyphs_.clear();
    memset(&lvFont_, 0, sizeof(lvFont_));
    loaded_ = false;
    size_   = 0;
}

bool SDFont::load(uint8_t size) {
    unload();
    String path = pathForSize(size);
    file_ = SD_MMC.open(path.c_str(), FILE_READ);
    if (!file_) return false;
    if (file_.size() < HEADER_SIZE) { unload(); return false; }

    Header hdr;
    if (file_.read((uint8_t*)&hdr, HEADER_SIZE) != HEADER_SIZE ||
        memcmp(hdr.magic, MAGIC, 4) != 0 ||
        hdr.version != FORMAT_VERSION || hdr.bpp != BPP_1 ||
        hdr.rangeOffset < HEADER_SIZE || hdr.glyphOffset < hdr.rangeOffset ||
        hdr.bitmapOffset < hdr.glyphOffset ||
        hdr.rangeCount == 0 || hdr.glyphCount == 0) {
        unload();
        return false;
    }

    uint32_t rangeBytes = (uint32_t)hdr.rangeCount * sizeof(Range);
    uint32_t glyphBytes = (uint32_t)hdr.glyphCount * sizeof(Glyph);
    if (hdr.glyphOffset < hdr.rangeOffset + rangeBytes ||
        hdr.bitmapOffset < hdr.glyphOffset + glyphBytes ||
        hdr.bitmapOffset + hdr.bitmapSize > file_.size()) {
        unload();
        return false;
    }

    ranges_.resize(hdr.rangeCount);
    glyphs_.resize(hdr.glyphCount);
    if (!file_.seek(hdr.rangeOffset) ||
        file_.read((uint8_t*)ranges_.data(), rangeBytes) != rangeBytes ||
        !file_.seek(hdr.glyphOffset) ||
        file_.read((uint8_t*)glyphs_.data(), glyphBytes) != glyphBytes) {
        unload();
        return false;
    }

    bitmapOffset_ = hdr.bitmapOffset;
    size_ = size;

    lvFont_.get_glyph_dsc    = lvGetGlyphDsc;
    lvFont_.get_glyph_bitmap = lvGetGlyphBitmap;
    lvFont_.line_height      = hdr.lineHeight;
    lvFont_.base_line        = hdr.baseLine;
    lvFont_.subpx            = LV_FONT_SUBPX_NONE;
    lvFont_.underline_position  = hdr.underlinePosition;
    lvFont_.underline_thickness = hdr.underlineThickness;
    lvFont_.dsc              = this;
    lvFont_.fallback         = nullptr;
    lvFont_.user_data        = this;
    loaded_ = true;
    return true;
}

uint16_t SDFont::findGlyphId(uint32_t cp) const {
    if (cp == 0 || ranges_.empty()) return 0;
    int lo = 0, hi = (int)ranges_.size() - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        const Range& r = ranges_[mid];
        if (cp < r.start) hi = mid - 1;
        else if (cp >= (uint64_t)r.start + r.count) lo = mid + 1;
        else return (uint16_t)(r.gidStart + (cp - r.start));
    }
    return 0;
}

const SDFont::Glyph* SDFont::getGlyph(uint32_t cp) const {
    uint16_t gid = findGlyphId(cp);
    if (gid == 0 || gid >= glyphs_.size()) return nullptr;
    return &glyphs_[gid];
}

bool SDFont::lvGetGlyphDsc(const lv_font_t* font, lv_font_glyph_dsc_t* out,
                           uint32_t letter, uint32_t letterNext) {
    (void)letterNext;
    SDFont* self = (SDFont*)font->user_data;
    if (!self || !self->loaded_ || letter == 0) return false;
    if (letter == '\t') letter = ' ';
    const Glyph* g = self->getGlyph(letter);
    if (!g) return false;
    out->resolved_font   = font;
    out->adv_w           = g->advW;
    out->box_w           = g->boxW;
    out->box_h           = g->boxH;
    out->ofs_x           = g->ofsX;
    out->ofs_y           = g->ofsY;
    out->bpp             = BPP_1;
    out->is_placeholder  = false;
    return true;
}

const uint8_t* SDFont::lvGetGlyphBitmap(const lv_font_t* font, uint32_t letter) {
    SDFont* self = (SDFont*)font->user_data;
    if (!self || !self->loaded_ || letter == 0) return nullptr;
    if (letter == '\t') letter = ' ';
    const Glyph* g = self->getGlyph(letter);
    if (!g) return nullptr;

    Slot& slot = self->slots_[self->slotCursor_];
    self->slotCursor_ = (uint8_t)((self->slotCursor_ + 1) % SLOT_COUNT);
    memset(slot.data, 0, sizeof(slot.data));

    uint32_t need = ((uint32_t)g->boxW * g->boxH + 7u) >> 3;
    if (need == 0) return slot.data;
    if (need > sizeof(slot.data)) need = sizeof(slot.data);
    if (self->file_.seek(self->bitmapOffset_ + g->bmpOff)) {
        self->file_.read(slot.data, need);
    }
    return slot.data;
}

const lv_font_t* appFont() {
    const lv_font_t* f = SDFont::instance().getFont();
    return f ? f : &lv_font_montserrat_12;
}
