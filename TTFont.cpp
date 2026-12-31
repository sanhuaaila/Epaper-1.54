#include "TTFont.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#if LV_USE_USER_DATA != 1
#error "TTFont requires LV_USE_USER_DATA 1 in lv_conf.h"
#endif

namespace {

inline uint16_t be16(const uint8_t* p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}
inline int16_t be16s(const uint8_t* p) { return (int16_t)be16(p); }
inline uint32_t be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}
inline int32_t be32s(const uint8_t* p) { return (int32_t)be32(p); }

inline int32_t fixedRound(int32_t v, int32_t fp) {
    return (int32_t)(((int64_t)v * (int64_t)fp + 32768) / 65536);
}

inline uint32_t tagOf(const char* s) {
    return ((uint32_t)(uint8_t)s[0] << 24) | ((uint32_t)(uint8_t)s[1] << 16) |
           ((uint32_t)(uint8_t)s[2] << 8)  |  (uint32_t)(uint8_t)s[3];
}

constexpr uint32_t TAG_HEAD  = 0x68656164UL; // 'head'
constexpr uint32_t TAG_HHEA  = 0x68686561UL; // 'hhea'
constexpr uint32_t TAG_MAXP  = 0x6D617870UL; // 'maxp'
constexpr uint32_t TAG_HMTX  = 0x686D7478UL; // 'hmtx'
constexpr uint32_t TAG_LOCA  = 0x6C6F6361UL; // 'loca'
constexpr uint32_t TAG_GLYF  = 0x676C7966UL; // 'glyf'
constexpr uint32_t TAG_CMAP  = 0x636D6170UL; // 'cmap'
constexpr uint32_t TAG_TTCF  = 0x74746366UL; // 'ttcf'
constexpr uint32_t TAG_OTTO  = 0x4F54544FUL; // 'OTTO'
constexpr uint32_t TAG_TYP1  = 0x74797031UL; // 'typ1'
constexpr uint32_t TAG_TRUE  = 0x74727565UL; // 'true'
constexpr uint32_t VER_10    = 0x00010000UL;

constexpr uint16_t MAX_SEGMENTS = 4096;
constexpr uint16_t MAX_SEGMENTS_OUT = 4096;

// 度量缓存：与 advCache 等价但包含真实光栅 bbox，避免排版阶段重复读 glyf 头
struct MetricEntry {
    uint32_t gid;
    uint16_t advW;
    uint8_t  boxW;
    uint8_t  boxH;
    int8_t   ofsX;
    int8_t   ofsY;
};
constexpr uint16_t METRIC_CACHE_SIZE = 512;

} // namespace

TTFont::TTFont() {
    memset(advCache_, 0, sizeof(advCache_));
    memset(metricCache_, 0, sizeof(metricCache_));
}

TTFont& TTFont::instance() {
    static TTFont inst;
    return inst;
}

bool TTFont::readAt(uint32_t offset, void* dst, size_t len) const {
    if (!file_ || !dst || len == 0) return false;
    if ((uint64_t)offset + (uint64_t)len > (uint64_t)file_.size()) return false;
    if (!file_.seek(offset)) return false;
    return file_.read((uint8_t*)dst, len) == (int)len;
}

const TTFont::Table* TTFont::findTable(uint32_t tag) const {
    for (uint16_t i = 0; i < tableCount_; i++) {
        if (tables_[i].tag == tag) return &tables_[i];
    }
    return nullptr;
}

// 上传/扫描时的 O(1) 有界合法性校验：验证 sfnt 版本、表目录边界与必需表，
// 避免损坏字体写入 /fonts 后污染扫描列表或在渲染时触发越界读取。
bool TTFont::isValidFontFile(const char* path) {
    if (!path) return false;
    File f = SD_MMC.open(path, FILE_READ);
    if (!f) return false;
    uint32_t fsize = f.size();
    uint8_t head[12];
    bool ok = fsize >= 12 && f.read(head, 12) == 12;
    uint32_t ver = be32(head);
    uint16_t nt = be16(head + 4);
    uint32_t base = 0;
    if (ok && ver == TAG_TTCF) {
        if (nt == 0 || nt > 16) { f.close(); return false; }
        uint8_t offBuf[4];
        if (!f.seek(12) || f.read(offBuf, 4) != 4) { f.close(); return false; }
        base = be32(offBuf);
        ok = (uint64_t)base + 12 <= fsize && f.seek(base) && f.read(head, 12) == 12;
        ver = be32(head);
        nt = be16(head + 4);
    }
    if (!ok || nt == 0 || nt > MAX_TABLES || (ver != VER_10 && ver != TAG_TRUE)) {
        f.close();
        return false;
    }
    uint8_t dir[MAX_TABLES * 16];
    size_t dirLen = (size_t)nt * 16;
    if (!f.seek(base + 12) || f.read(dir, dirLen) != dirLen) { f.close(); return false; }
    static const uint32_t need[7] = {
        TAG_HEAD, TAG_HHEA, TAG_MAXP, TAG_HMTX, TAG_LOCA, TAG_GLYF, TAG_CMAP
    };
    bool has[7] = {false, false, false, false, false, false, false};
    for (uint16_t i = 0; i < nt; i++) {
        const uint8_t* p = dir + (size_t)i * 16;
        uint32_t tag = be32(p), off = be32(p + 8), len = be32(p + 12);
        if (off < base || (uint64_t)off + len > fsize) { f.close(); return false; }
        for (int k = 0; k < 7; k++) if (tag == need[k]) has[k] = true;
    }
    f.close();
    for (int k = 0; k < 7; k++) if (!has[k]) return false;
    return true;
}

bool TTFont::scanFonts(std::vector<String>& paths) {
    paths.clear();
    File root = SD_MMC.open(SD_DIR_FONTS);
    if (!root || !root.isDirectory()) {
        if (root) root.close();
        return false;
    }
    File entry = root.openNextFile();
    while (entry) {
        if (!entry.isDirectory()) {
            String name = entry.name();
            String lower = name;
            lower.toLowerCase();
            if (lower.endsWith(".ttf") || lower.endsWith(".otf") || lower.endsWith(".ttc")) {
                String full = String(SD_DIR_FONTS) + "/" + name;
                if (isValidFontFile(full.c_str())) paths.push_back(full);
            }
        }
        entry.close();
        entry = root.openNextFile();
    }
    root.close();
    std::sort(paths.begin(), paths.end());
    return !paths.empty();
}

String TTFont::defaultFontPath() {
    const char* preferred = SD_DEFAULT_FONT;
    if (isValidFontFile(preferred)) return String(preferred);
    std::vector<String> paths;
    if (scanFonts(paths)) return paths[0];
    return String();
}

void TTFont::unload() {
    if (file_) file_.close();
    cmapBuf_.clear();
    cmapBuf_.shrink_to_fit();
    memset(advCache_, 0, sizeof(advCache_));
    memset(metricCache_, 0, sizeof(metricCache_));
    memset(slots_, 0, sizeof(slots_));
    memset(&lastSlot_, 0, sizeof(lastSlot_));
    lastGid_ = 0xFFFFFFFF;
    pts_.clear();
    contourEnds_.clear();
    segs_.clear();
    memset(&lvFont_, 0, sizeof(lvFont_));
    tableCount_ = 0;
    fontBase_ = 0;
    loaded_ = false;
    size_ = 0;
    path_ = "";
}

bool TTFont::parseHeader() {
    uint8_t hdr[12];
    if (!readAt(0, hdr, 12)) return false;
    uint32_t ver = be32(hdr);
    uint16_t nt = be16(hdr + 4);

    if (ver == TAG_TTCF) {
        if (nt == 0 || nt > 16) return false;   // numFonts 上限
        uint8_t offBuf[4];
        if (!readAt(12, offBuf, 4)) return false;
        fontBase_ = be32(offBuf);
        if (!readAt(fontBase_, hdr, 12)) return false;
        ver = be32(hdr);
        nt = be16(hdr + 4);
    } else {
        fontBase_ = 0;
    }
    // 仅支持 TrueType 轮廓；CFF/OTTO 明确拒绝，不做静默降级
    if (ver != VER_10 && ver != TAG_TRUE) return false;
    if (nt == 0 || nt > MAX_TABLES) return false;

    uint8_t dir[MAX_TABLES * 16];
    if (!readAt(fontBase_ + 12, dir, (size_t)nt * 16)) return false;
    tableCount_ = nt;
    uint32_t fsize = file_.size();
    for (uint16_t i = 0; i < nt; i++) {
        const uint8_t* p = dir + i * 16;
        tables_[i].tag    = be32(p);
        tables_[i].offset = be32(p + 8);
        tables_[i].length = be32(p + 12);
        if (tables_[i].offset < fontBase_ ||
            (uint64_t)tables_[i].offset + tables_[i].length > fsize) return false;
    }

    const Table* head = findTable(TAG_HEAD);
    const Table* hhea = findTable(TAG_HHEA);
    const Table* maxp = findTable(TAG_MAXP);
    const Table* hmtx = findTable(TAG_HMTX);
    const Table* loca = findTable(TAG_LOCA);
    const Table* glyf = findTable(TAG_GLYF);
    const Table* cmap = findTable(TAG_CMAP);
    if (!head || !hhea || !maxp || !hmtx || !loca || !glyf || !cmap) return false;
    if (head->length < 54 || hhea->length < 36 || maxp->length < 32 || cmap->length < 4) return false;

    uint8_t b[54];
    if (!readAt(head->offset, b, 54)) return false;
    unitsPerEm_ = be16(b + 18);
    locaFormat_ = be16s(b + 50);
    if (unitsPerEm_ < 16 || unitsPerEm_ > 16384 || (locaFormat_ != 0 && locaFormat_ != 1)) return false;

    if (!readAt(hhea->offset, b, 36)) return false;
    ascender_    = be16s(b + 4);
    descender_   = be16s(b + 6);
    lineGap_     = be16s(b + 8);
    numHMetrics_ = be16(b + 34);

    if (!readAt(maxp->offset, b, 6)) return false;
    numGlyphs_ = be16(b + 4);
    if (numGlyphs_ == 0 || numHMetrics_ == 0 || numHMetrics_ > numGlyphs_) return false;

    // loca 表长度必须能容纳所有 glyph 的偏移
    uint32_t needLoca = (uint32_t)numGlyphs_ * (locaFormat_ == 0 ? 2u : 4u) + (locaFormat_ == 0 ? 2u : 4u);
    if (loca->length < needLoca) return false;
    return true;
}

bool TTFont::parseCmap() {
    cmapBuf_.clear();
    cmapFormat_ = 0;
    const Table* cmap = findTable(TAG_CMAP);
    if (!cmap || cmap->length < 4) return false;

    uint8_t hdr[4];
    if (!readAt(cmap->offset, hdr, 4)) return false;
    uint16_t numSub = be16(hdr + 2);
    if (numSub == 0 || numSub > 64) return false;

    uint8_t rec[64 * 8];
    if (!readAt(cmap->offset + 4, rec, (size_t)numSub * 8)) return false;

    // 优先级：Windows BMP(3,1) → Unicode BMP(0,3) → Windows UCS4(3,10) → Unicode UCS4(0,4)
    static const struct { uint16_t plat, enc; } prio[] = {
        {3, 1}, {0, 3}, {3, 10}, {0, 4}, {0, 0}, {0, 1}, {0, 2}, {0, 6}
    };
    for (uint8_t k = 0; k < sizeof(prio) / sizeof(prio[0]); k++) {
        for (uint16_t i = 0; i < numSub; i++) {
            const uint8_t* p = rec + i * 8;
            uint16_t plat = be16(p), enc = be16(p + 2);
            uint32_t subOff = be32(p + 4);
            if (plat != prio[k].plat || enc != prio[k].enc) continue;
            if ((uint64_t)subOff + 4 > cmap->length) continue;
            uint8_t sh[4];
            if (!readAt(cmap->offset + subOff, sh, 4)) continue;
            uint16_t fmt = be16(sh);
            uint16_t subLen = be16(sh + 2);
            if (fmt == 4 && subLen >= 16 && subLen <= MAX_CMAP4_BYTES) {
                cmapBuf_.resize(subLen);
                if (!readAt(cmap->offset + subOff, cmapBuf_.data(), subLen)) {
                    cmapBuf_.clear();
                    continue;
                }
                uint16_t segX2 = be16(cmapBuf_.data() + 6);
                segCount_ = segX2 >> 1;
                if (segCount_ == 0 || segCount_ > MAX_SEGMENTS) {
                    cmapBuf_.clear();
                    continue;
                }
                uint32_t pEnd = 14;
                uint32_t pStart = pEnd + (uint32_t)segCount_ * 2 + 2;
                uint32_t pDelta = pStart + (uint32_t)segCount_ * 2;
                uint32_t pRange = pDelta + (uint32_t)segCount_ * 2;
                if (pRange + (uint32_t)segCount_ * 2 > subLen) {
                    cmapBuf_.clear();
                    continue;
                }
                cmapFormat_ = 4;
                cmapOffset_ = cmap->offset + subOff;
                segEndOff_ = pEnd;
                segStartOff_ = pStart;
                segDeltaOff_ = pDelta;
                segRangeOff_ = pRange;
                return true;
            }
            if (fmt == 12 && subLen >= 16 && subLen <= MAX_CMAP12_BYTES) {
                cmapBuf_.resize(subLen);
                if (!readAt(cmap->offset + subOff, cmapBuf_.data(), subLen)) {
                    cmapBuf_.clear();
                    continue;
                }
                groupCount_ = be32(cmapBuf_.data() + 12);
                uint64_t need = 16 + (uint64_t)groupCount_ * 12;
                if (groupCount_ == 0 || need > subLen) {
                    cmapBuf_.clear();
                    continue;
                }
                cmapFormat_ = 12;
                cmapOffset_ = cmap->offset + subOff;
                return true;
            }
        }
    }
    return false;
}

uint16_t TTFont::cmapFormat4(uint32_t cp) const {
    if (cp > 0xFFFF || segCount_ == 0) return 0;
    int lo = 0, hi = (int)segCount_ - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        uint16_t end = be16(cmapBuf_.data() + segEndOff_ + mid * 2);
        if (cp > end) lo = mid + 1;
        else hi = mid - 1;
    }
    if (lo >= segCount_) return 0;
    uint16_t start = be16(cmapBuf_.data() + segStartOff_ + lo * 2);
    if (cp < start) return 0;
    int16_t delta = be16s(cmapBuf_.data() + segDeltaOff_ + lo * 2);
    uint16_t rangeOfs = be16(cmapBuf_.data() + segRangeOff_ + lo * 2);
    if (rangeOfs == 0) return (uint16_t)((cp + (uint32_t)delta) & 0xFFFF);
    uint32_t addr = segRangeOff_ + (uint32_t)lo * 2 + rangeOfs + (cp - start) * 2;
    if (addr + 2 > cmapBuf_.size()) return 0;
    uint16_t g = be16(cmapBuf_.data() + addr);
    if (g == 0) return 0;
    return (uint16_t)((g + (uint32_t)delta) & 0xFFFF);
}

uint16_t TTFont::cmapFormat12(uint32_t cp) const {
    uint32_t lo = 0, hi = groupCount_;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        const uint8_t* p = cmapBuf_.data() + 16 + mid * 12;
        uint32_t start = be32(p), end = be32(p + 4);
        if (cp < start) hi = mid;
        else if (cp > end) lo = mid + 1;
        else return (uint16_t)(be32(p + 8) + (cp - start));
    }
    return 0;
}

uint16_t TTFont::findGlyphId(uint32_t cp) const {
    if (cp == 0 || cmapFormat_ == 0 || cmapBuf_.empty()) return 0;
    uint16_t gid = (cmapFormat_ == 4) ? cmapFormat4(cp) : cmapFormat12(cp);
    return (gid < numGlyphs_) ? gid : 0;
}

uint16_t TTFont::advanceWidth(uint16_t gid) const {
    if (gid >= numGlyphs_) return 0;
    AdvEntry& e = advCache_[gid & (ADV_CACHE_SIZE - 1)];
    if (e.gid == (uint32_t)gid + 1) return e.adv;   // gid+1 避免 0 与未初始化冲突
    uint16_t idx = gid < numHMetrics_ ? gid : (uint16_t)(numHMetrics_ - 1);
    const Table* hmtx = findTable(TAG_HMTX);
    if (!hmtx) return 0;
    uint8_t b[2];
    if (!readAt(hmtx->offset + (uint32_t)idx * 4, b, 2)) return 0;
    e.gid = (uint32_t)gid + 1;
    e.adv = (uint16_t)fixedRound((int32_t)be16(b), fpScale_);
    return e.adv;
}

bool TTFont::readGlyphData(uint16_t gid, uint8_t* dst, uint16_t& len) const {
    len = 0;
    if (gid >= numGlyphs_ || !dst) return false;
    const Table* loca = findTable(TAG_LOCA);
    const Table* glyf = findTable(TAG_GLYF);
    if (!loca || !glyf) return false;

    uint32_t off[2];
    for (int i = 0; i < 2; i++) {
        uint32_t g = (uint32_t)gid + (uint32_t)i;
        if (g > numGlyphs_) return false;
        uint32_t pos = loca->offset + g * (locaFormat_ == 0 ? 2u : 4u);
        if (locaFormat_ == 0) {
            uint8_t b[2];
            if (!readAt(pos, b, 2)) return false;
            off[i] = (uint32_t)be16(b) * 2u;
        } else {
            uint8_t b[4];
            if (!readAt(pos, b, 4)) return false;
            off[i] = be32(b);
        }
    }
    if (off[1] < off[0] || off[1] > glyf->length) return false;
    uint32_t glen = off[1] - off[0];
    if (glen == 0) return true;   // 空字形
    if (glen > MAX_GLYPH_BYTES) return false;
    if (!readAt(glyf->offset + off[0], dst, glen)) return false;
    len = (uint16_t)glen;   // 必须回填实际字形字节数，否则 buildOutline 会把所有字形当成空字形
    return true;
}

bool TTFont::parseSimpleGlyph(const uint8_t* data, uint16_t len, int16_t contours) {
    if (contours <= 0 || contours > MAX_CONTOURS) return false;
    uint32_t p = 10;
    if (p + (uint32_t)contours * 2 + 2 > len) return false;
    for (int16_t i = 0; i < contours; i++) {
        endPtsBuf_[i] = be16(data + p);
        p += 2;
    }
    uint16_t instrLen = be16(data + p);
    p += 2 + instrLen;
    if (p > len) return false;

    uint16_t nPts = (uint16_t)(endPtsBuf_[contours - 1] + 1);
    if (nPts == 0 || nPts > MAX_POINTS) return false;

    uint16_t nFlags = 0;
    while (nFlags < nPts) {
        if (p >= len) return false;
        uint8_t fl = data[p++];
        flagsBuf_[nFlags++] = fl;
        if (fl & 0x08) {
            if (p >= len) return false;
            uint8_t rep = data[p++];
            if (nFlags + rep > nPts) return false;
            for (uint8_t r = 0; r < rep; r++) flagsBuf_[nFlags++] = fl;
        }
    }

    int32_t cur = 0;
    for (uint16_t i = 0; i < nPts; i++) {
        uint8_t fl = flagsBuf_[i];
        if (fl & 0x02) {
            if (p >= len) return false;
            uint16_t v = data[p++];
            cur += (fl & 0x10) ? (int32_t)v : -(int32_t)v;
        } else if (!(fl & 0x10)) {
            if (p + 2 > len) return false;
            cur += be16s(data + p);
            p += 2;
        }
        xsBuf_[i] = cur;
    }
    cur = 0;
    for (uint16_t i = 0; i < nPts; i++) {
        uint8_t fl = flagsBuf_[i];
        if (fl & 0x04) {
            if (p >= len) return false;
            uint16_t v = data[p++];
            cur += (fl & 0x20) ? (int32_t)v : -(int32_t)v;
        } else if (!(fl & 0x20)) {
            if (p + 2 > len) return false;
            cur += be16s(data + p);
            p += 2;
        }
        ysBuf_[i] = cur;
    }

    size_t base = pts_.size();
    if (base + nPts > MAX_POINTS) return false;
    for (uint16_t i = 0; i < nPts; i++) {
        Point pt = { xsBuf_[i], ysBuf_[i], (uint8_t)((flagsBuf_[i] & 0x01) ? 1 : 0) };
        pts_.push_back(pt);
    }
    for (int16_t c = 0; c < contours; c++) {
        contourEnds_.push_back((uint16_t)(endPtsBuf_[c] + 1 + base));
    }
    return true;
}

bool TTFont::parseCompositeGlyph(const uint8_t* data, uint16_t len, uint8_t depth,
                                 int32_t dx, int32_t dy, int32_t a, int32_t b,
                                 int32_t c, int32_t d) {
    if (depth > MAX_COMPONENT_DEPTH) return false;
    uint32_t p = 10;
    uint8_t count = 0;
    uint16_t flags = 0;
    do {
        if (p + 4 > len || ++count > MAX_COMPONENTS) return false;
        flags = be16(data + p);
        uint16_t gid = be16(data + p + 2);
        p += 4;

        int32_t tx = 0, ty = 0;
        int32_t sa = 65536, sb = 0, sc = 0, sd = 65536;
        if (flags & 0x0001) {   // ARG_1_AND_2_ARE_WORDS
            if (p + 4 > len) return false;
            if (flags & 0x0002) { tx = be16s(data + p); ty = be16s(data + p + 2); }
            else { tx = (int16_t)data[p]; ty = (int16_t)data[p + 1]; }
            p += 4;
        } else {
            if (p + 2 > len) return false;
            if (flags & 0x0002) { tx = (int8_t)data[p]; ty = (int8_t)data[p + 1]; }
            p += 2;
        }
        if (flags & 0x0008) {   // WE_HAVE_A_SCALE
            if (p + 2 > len) return false;
            sa = ((int32_t)be16s(data + p) * 65536) / 16384;
            sd = sa;
            p += 2;
        } else if (flags & 0x0040) { // WE_HAVE_AN_X_AND_Y_SCALE
            if (p + 4 > len) return false;
            sa = ((int32_t)be16s(data + p) * 65536) / 16384;
            sd = ((int32_t)be16s(data + p + 2) * 65536) / 16384;
            p += 4;
        } else if (flags & 0x0080) { // WE_HAVE_A_TWO_BY_TWO
            if (p + 8 > len) return false;
            sa = ((int32_t)be16s(data + p) * 65536) / 16384;
            sb = ((int32_t)be16s(data + p + 2) * 65536) / 16384;
            sc = ((int32_t)be16s(data + p + 4) * 65536) / 16384;
            sd = ((int32_t)be16s(data + p + 6) * 65536) / 16384;
            p += 8;
        }
        // 组合变换：外层 ∘ 内层
        int32_t na = (int32_t)(((int64_t)a * sa + (int64_t)b * sc) / 65536);
        int32_t nb = (int32_t)(((int64_t)a * sb + (int64_t)b * sd) / 65536);
        int32_t nc = (int32_t)(((int64_t)c * sa + (int64_t)d * sc) / 65536);
        int32_t nd = (int32_t)(((int64_t)c * sb + (int64_t)d * sd) / 65536);
        int32_t ndx = (int32_t)(((int64_t)a * tx + (int64_t)b * ty + (int64_t)dx * 65536) / 65536);
        int32_t ndy = (int32_t)(((int64_t)c * tx + (int64_t)d * ty + (int64_t)dy * 65536) / 65536);
        if (!buildOutline(gid, (uint8_t)(depth + 1), ndx, ndy, na, nb, nc, nd)) return false;
    } while (flags & 0x0020); // MORE_COMPONENTS
    return true;
}

bool TTFont::buildOutline(uint16_t gid, uint8_t depth,
                          int32_t dx, int32_t dy, int32_t a, int32_t b,
                          int32_t c, int32_t d) {
    if (gid >= numGlyphs_) return true;
    uint16_t len = 0;
    if (!readGlyphData(gid, glyphBuf_, len)) return false;
    if (len < 10) return true;
    int16_t contours = be16s(glyphBuf_);

    size_t start = pts_.size();
    bool ok = (contours >= 0)
        ? parseSimpleGlyph(glyphBuf_, len, contours)
        : parseCompositeGlyph(glyphBuf_, len, depth, dx, dy, a, b, c, d);
    if (!ok) return false;

    // 变换仅应用于简单字形：复合字形已在 parseCompositeGlyph 内把变换组合传递给子组件
    if (contours >= 0 && (dx != 0 || dy != 0 || a != 65536 || b != 0 || c != 0 || d != 65536)) {
        for (size_t i = start; i < pts_.size(); i++) {
            int32_t x = pts_[i].x, y = pts_[i].y;
            pts_[i].x = (int32_t)(((int64_t)a * x + (int64_t)b * y) / 65536) + dx;
            pts_[i].y = (int32_t)(((int64_t)c * x + (int64_t)d * y) / 65536) + dy;
        }
    }
    return true;
}

// 将一条 TrueType 二次贝塞尔轮廓转换为像素空间线段
void TTFont::contourToSegments(size_t start, size_t end) {
    if (end <= start || end - start > MAX_POINTS) return;
    const size_t n = end - start;
    const Point* p = pts_.data() + start;

    size_t first = 0;
    while (first < n && !p[first].onCurve) first++;
    if (first >= n) return;   // 全 off-curve 轮廓：跳过

    int32_t sx = fixedRound(p[first].x, fpScale_);
    int32_t sy = fixedRound(p[first].y, fpScale_);
    int32_t cx = sx, cy = sy;

    auto addLine = [&](int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
        if (segs_.size() >= MAX_SEGMENTS_OUT) return;
        if (x0 == x1 && y0 == y1) return;
        Seg s = { (int16_t)x0, (int16_t)y0, (int16_t)x1, (int16_t)y1 };
        segs_.push_back(s);
    };

    for (size_t k = 1; k <= n; k++) {
        size_t idx = (first + k) % n;
        int32_t px = fixedRound(p[idx].x, fpScale_);
        int32_t py = fixedRound(p[idx].y, fpScale_);
        if (p[idx].onCurve) {
            addLine(cx, cy, px, py);
            cx = px; cy = py;
        } else {
            size_t nxt = (first + k + 1) % n;
            int32_t qx = fixedRound(p[nxt].x, fpScale_);
            int32_t qy = fixedRound(p[nxt].y, fpScale_);
            if (p[nxt].onCurve) {
                // 终点为 on-curve
                int steps = 6;
                int32_t lx = cx, ly = cy;
                for (int s = 1; s <= steps; s++) {
                    int32_t t = (s * 65536) / steps;
                    int32_t u = 65536 - t;
                    int32_t nx = (int32_t)(((int64_t)u * u * cx + 2LL * u * t * px + (int64_t)t * t * qx) / 65536LL / 65536);
                    int32_t ny = (int32_t)(((int64_t)u * u * cy + 2LL * u * t * py + (int64_t)t * t * qy) / 65536LL / 65536);
                    addLine(lx, ly, nx, ny);
                    lx = nx; ly = ny;
                }
                cx = qx; cy = qy;
                k++;
            } else {
                // 两个 off-curve 控制点，中点为隐式 on-curve
                int32_t mx = (px + qx) / 2, my = (py + qy) / 2;
                int steps = 6;
                int32_t lx = cx, ly = cy;
                for (int s = 1; s <= steps; s++) {
                    int32_t t = (s * 65536) / steps;
                    int32_t u = 65536 - t;
                    int32_t nx = (int32_t)(((int64_t)u * u * cx + 2LL * u * t * px + (int64_t)t * t * mx) / 65536LL / 65536);
                    int32_t ny = (int32_t)(((int64_t)u * u * cy + 2LL * u * t * py + (int64_t)t * t * my) / 65536LL / 65536);
                    addLine(lx, ly, nx, ny);
                    lx = nx; ly = ny;
                }
                cx = mx; cy = my;
                k++;
            }
        }
    }
    addLine(cx, cy, sx, sy);
}

bool TTFont::rasterize(uint16_t gid, Slot& slot) {
    if (gid == lastGid_ && &slot != &lastSlot_) {
        slot = lastSlot_;
        return true;
    }
    slot.gid = gid;
    slot.advW = advanceWidth(gid);
    slot.boxW = slot.boxH = 0;
    slot.ofsX = slot.ofsY = 0;
    memset(slot.data, 0, sizeof(slot.data));
    if (gid == 0) { lastSlot_ = slot; lastGid_ = gid; return true; }

    pts_.clear();
    contourEnds_.clear();
    segs_.clear();
    if (!buildOutline(gid, 0, 0, 0, 65536, 0, 0, 65536)) {
        Serial.printf("[TTF] outline parse failed gid=%u path=%s\n", (unsigned)gid, path_.c_str());
        return false;
    }

    size_t cStart = 0;
    for (size_t ci = 0; ci < contourEnds_.size(); ci++) {
        contourToSegments(cStart, contourEnds_[ci]);
        cStart = contourEnds_[ci];
    }
    if (segs_.empty()) { lastSlot_ = slot; lastGid_ = gid; return true; }

    int32_t minX = 32767, maxX = -32768, minY = 32767, maxY = -32768;
    for (size_t i = 0; i < segs_.size(); i++) {
        const Seg& s = segs_[i];
        minX = std::min(minX, std::min((int32_t)s.x0, (int32_t)s.x1));
        maxX = std::max(maxX, std::max((int32_t)s.x0, (int32_t)s.x1));
        minY = std::min(minY, std::min((int32_t)s.y0, (int32_t)s.y1));
        maxY = std::max(maxY, std::max((int32_t)s.y0, (int32_t)s.y1));
    }
    if (maxX <= minX || maxY <= minY) { lastSlot_ = slot; lastGid_ = gid; return true; }

    int32_t boxW = maxX - minX + 1;
    int32_t boxH = maxY - minY + 1;
    int32_t maxPix = (int32_t)SLOT_SIZE * 8;
    if (boxW > maxPix) boxW = maxPix;
    if (boxH > 64) boxH = 64;
    if (boxW <= 0 || boxH <= 0) { lastSlot_ = slot; lastGid_ = gid; return true; }

    slot.boxW = (uint8_t)boxW;
    slot.boxH = (uint8_t)boxH;
    slot.ofsX = (int8_t)std::max((int32_t)-128, std::min((int32_t)127, minX));
    int32_t baseLine = fixedRound((int32_t)ascender_, fpScale_);
    int32_t lineHeight = fixedRound((int32_t)(ascender_ - descender_ + lineGap_), fpScale_);
    slot.ofsY = (int8_t)std::max((int32_t)-128, std::min((int32_t)127, lineHeight - 2 * baseLine - maxY));

    // 扫描线 non-zero winding：交点携带线段方向，按 x 升序累加 winding
    struct Cross { int32_t x; int8_t dir; };
    Cross crosses[64];
    for (int32_t row = 0; row < boxH; row++) {
        int32_t sy = minY + row;
        int32_t n = 0;
        for (size_t i = 0; i < segs_.size() && n < 64; i++) {
            const Seg& s = segs_[i];
            if (s.y0 <= sy && s.y1 > sy) {
                int32_t x = (int32_t)((int64_t)s.x0 + (int64_t)(sy - s.y0) * (s.x1 - s.x0) / (s.y1 - s.y0));
                crosses[n].x = x; crosses[n].dir = 1; n++;
            } else if (s.y1 <= sy && s.y0 > sy) {
                int32_t x = (int32_t)((int64_t)s.x0 + (int64_t)(sy - s.y0) * (s.x1 - s.x0) / (s.y1 - s.y0));
                crosses[n].x = x; crosses[n].dir = -1; n++;
            }
        }
        if (n < 2) continue;
        for (int32_t i = 1; i < n; i++) {
            Cross key = crosses[i];
            int32_t j = i - 1;
            while (j >= 0 && crosses[j].x > key.x) { crosses[j + 1] = crosses[j]; j--; }
            crosses[j + 1] = key;
        }
        int32_t winding = 0;
        for (int32_t i = 0; i + 1 < n; i++) {
            winding += crosses[i].dir;
            if (winding == 0) continue;
            int32_t c0 = std::max((int32_t)0, (int32_t)std::ceil(crosses[i].x - 0.5) - minX);
            int32_t c1 = std::min(boxW - 1, (int32_t)std::floor(crosses[i + 1].x - 0.5) - minX);
            for (int32_t col = c0; col <= c1; col++) {
                uint32_t bit = (uint32_t)row * (uint32_t)boxW + (uint32_t)col;
                if (bit < (uint32_t)SLOT_SIZE * 8) slot.data[bit >> 3] |= (uint8_t)(0x80 >> (bit & 7));
            }
        }
    }
    lastSlot_ = slot;
    lastGid_ = gid;
    return true;
}

bool TTFont::lvGetGlyphDsc(const lv_font_t* font, lv_font_glyph_dsc_t* out,
                           uint32_t letter, uint32_t letterNext) {
    (void)letterNext;
    TTFont* self = (TTFont*)font->user_data;
    if (!self || !self->loaded_ || letter == 0) return false;
    if (letter == '\t') letter = ' ';
    uint16_t gid = self->findGlyphId(letter);
    out->resolved_font = font;
    out->adv_w = 0;
    out->box_w = 0;
    out->box_h = 0;
    out->ofs_x = 0;
    out->ofs_y = 0;
    out->bpp = 1;
    out->is_placeholder = false;
    if (gid == 0) return true;

    MetricEntry& m = self->metricCache_[gid & (ADV_CACHE_SIZE - 1)];
    if (m.gid != (uint32_t)gid + 1) {
        Slot tmp;
        if (!self->rasterize(gid, tmp)) return false;
        m.gid  = (uint32_t)gid + 1;
        m.advW = tmp.advW;
        m.boxW = tmp.boxW;
        m.boxH = tmp.boxH;
        m.ofsX = tmp.ofsX;
        m.ofsY = tmp.ofsY;
    }
    out->adv_w = m.advW;
    out->box_w = m.boxW;
    out->box_h = m.boxH;
    out->ofs_x = m.ofsX;
    out->ofs_y = m.ofsY;
    return true;
}

const uint8_t* TTFont::lvGetGlyphBitmap(const lv_font_t* font, uint32_t letter) {
    TTFont* self = (TTFont*)font->user_data;
    if (!self || !self->loaded_ || letter == 0) return nullptr;
    if (letter == '\t') letter = ' ';
    uint16_t gid = self->findGlyphId(letter);
    if (gid == 0) return nullptr;

    for (uint8_t i = 0; i < SLOT_COUNT; i++) {
        if (self->slots_[i].gid == gid) return self->slots_[i].data;
    }
    Slot& slot = self->slots_[self->slotCursor_];
    self->slotCursor_ = (uint8_t)((self->slotCursor_ + 1) % SLOT_COUNT);
    if (!self->rasterize(gid, slot)) return nullptr;
    return slot.data;
}

bool TTFont::load(const char* path, uint8_t size) {
    if (!path || size < MIN_SIZE || size > MAX_SIZE) return false;
    unload();
    if (!SD_MMC.exists(path)) return false;
    file_ = SD_MMC.open(path, FILE_READ);
    if (!file_) return false;

    if (!parseHeader()) { Serial.printf("[TTF] parseHeader failed: %s\n", path); unload(); return false; }
    if (!parseCmap()) { Serial.printf("[TTF] parseCmap failed: %s\n", path); unload(); return false; }

    fpScale_ = (int32_t)(((int64_t)size << 16) / unitsPerEm_);
    int32_t lh = fixedRound((int32_t)(ascender_ - descender_ + lineGap_), fpScale_);
    int32_t bl = fixedRound((int32_t)ascender_, fpScale_);
    if (lh < (int32_t)size || lh > (int32_t)size * 4 || bl < 1 || bl > lh) {
        Serial.printf("[TTF] invalid metrics: %s lh=%d bl=%d\n", path, (int)lh, (int)bl);
        unload();
        return false;
    }
    size_ = size;
    path_ = path;

    lvFont_.get_glyph_dsc    = lvGetGlyphDsc;
    lvFont_.get_glyph_bitmap = lvGetGlyphBitmap;
    lvFont_.line_height      = (lv_coord_t)lh;
    lvFont_.base_line        = (lv_coord_t)bl;
    lvFont_.subpx            = LV_FONT_SUBPX_NONE;
    lvFont_.underline_position  = -1;
    lvFont_.underline_thickness = 1;
    lvFont_.dsc              = this;
    lvFont_.fallback         = nullptr;
    lvFont_.user_data        = this;
    loaded_ = true;
    return true;
}

bool TTFont::load(uint8_t size) {
    if (size < MIN_SIZE || size > MAX_SIZE) return false;
    String p = path_;
    if (p.isEmpty()) p = defaultFontPath();
    if (p.isEmpty()) return false;
    return load(p.c_str(), size);
}

const lv_font_t* appFont() {
    return TTFont::instance().getFont();
}
