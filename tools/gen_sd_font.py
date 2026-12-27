#!/usr/bin/env python3
"""生成 ESP32-S3 阅读器 SD 卡外挂字体 (.sfnt v1)。

把原本编译进固件的 9MB LVGL C 字库转为 SD 卡二进制文件：
  - 码点区间表 (8B/条) + 字形度量表 (10B/字形) 常驻 PSRAM， O(log R) 查询
  - 1bpp 位图块留在 SD 卡，渲染时按字形偏移流式读取到固定槽位
  - 与 LVGL 8.4 真实测量接口 (lv_font_t) 直接对接，保持实测分页能力

用法：
  # 从现有 LVGL C 字库精确转换（17px，与固件字库逐字形一致）
  python3 tools/gen_sd_font.py --from-c siyuan_hei_17.c --out sd_fonts/siyuan_hei_17.sfnt

  # 从 TTF/OTF/TTC 生成任意字号（--index 指定 TTC 字面，例如 NotoSansCJK SC 为 2）
  python3 tools/gen_sd_font.py --ttf /usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc \\
      --index 2 --size 20 --line-height 36 --base-line 11 --out sd_fonts/siyuan_hei_20.sfnt
"""

import argparse
import math
import re
import struct
from pathlib import Path

MAGIC = b"SFNT"
VERSION = 1
HEADER_SIZE = 32
RANGE_SIZE = 8
GLYPH_SIZE = 10

# 与 siyuan_hei_17.c 相同的字符集覆盖（CJK 常用 + ASCII + 标点 + 假名等）
DEFAULT_RANGES = [
    (0x0020, 0x007E),
    (0x00A0, 0x0103),
    (0x2000, 0x206F),
    (0x3000, 0x303F),
    (0x3041, 0x30FF),
    (0x3400, 0x4DB5),
    (0x4E00, 0x9FD0),
    (0xFF01, 0xFFEE),
]


def parse_lvgl_c(path: Path):
    """解析 lv_font_conv 生成的 C 字库，抽取 bitmap / glyph_dsc / cmaps。"""
    text = path.read_text(encoding="utf-8", errors="replace")

    m = re.search(r"static LV_ATTRIBUTE_LARGE_CONST const uint8_t glyph_bitmap\[\] = \{(.*?)\n\};", text, re.S)
    assert m, "glyph_bitmap not found"
    bitmap = bytes(int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]{1,2})", m.group(1)))

    m = re.search(r"static const lv_font_fmt_txt_glyph_dsc_t glyph_dsc\[\] = \{(.*?)\n\};", text, re.S)
    assert m, "glyph_dsc not found"
    glyphs = []
    pat = re.compile(
        r"\{\.bitmap_index\s*=\s*(\d+),\s*\.adv_w\s*=\s*(-?\d+),\s*\.box_w\s*=\s*(\d+),"
        r"\s*\.box_h\s*=\s*(\d+),\s*\.ofs_x\s*=\s*(-?\d+),\s*\.ofs_y\s*=\s*(-?\d+)\}"
    )
    for bi, adv, bw, bh, ox, oy in pat.findall(m.group(1)):
        glyphs.append({
            "bmp_off": int(bi),
            "adv_w": (int(adv) + 8) >> 4,  # LVGL fmt_txt 为 1/16px 定点
            "box_w": int(bw),
            "box_h": int(bh),
            "ofs_x": int(ox),
            "ofs_y": int(oy),
        })
    assert len(glyphs) > 1000, "too few glyph descriptors"

    # 解析 unicode_list_* 数组
    lists = {}
    for typ, name, body in re.findall(
            r"static const (uint16_t|uint8_t) ((?:unicode_list|glyph_id_ofs_list)_\d+)\[\] = \{(.*?)\};", text, re.S):
        lists[name] = [int(x, 16) if x.startswith("0x") else int(x)
                       for x in re.findall(r"(0x[0-9a-fA-F]+|\d+)", body)]

    # 解析 cmaps
    m = re.search(r"static const lv_font_fmt_txt_cmap_t cmaps\[\] =(.*?)\n\};", text, re.S)
    assert m, "cmaps not found"
    cmap = {}
    for block in re.findall(r"\{(.*?)\}", m.group(1), re.S):
        rs = re.search(r"\.range_start\s*=\s*(\d+)", block)
        rl = re.search(r"\.range_length\s*=\s*(\d+)", block)
        gs = re.search(r"\.glyph_id_start\s*=\s*(\d+)", block)
        ul = re.search(r"\.unicode_list\s*=\s*(unicode_list_\d+|NULL)", block)
        tp = re.search(r"\.type\s*=\s*(LV_FONT_FMT_TXT_CMAP_\w+)", block)
        if not (rs and rl and gs and ul and tp):
            continue
        start, length, gid_start = int(rs.group(1)), int(rl.group(1)), int(gs.group(1))
        kind = tp.group(1)
        if kind == "LV_FONT_FMT_TXT_CMAP_FORMAT0_TINY":
            for i in range(length + 1):
                cmap[start + i] = gid_start + i
        elif kind == "LV_FONT_FMT_TXT_CMAP_FORMAT0_FULL":
            ofs_name = re.search(r"\.glyph_id_ofs_list\s*=\s*(\w+)", block).group(1)
            assert ofs_name in lists, "missing " + ofs_name
            for i, gofs in enumerate(lists[ofs_name]):
                cmap[start + i] = gid_start + gofs
        elif kind == "LV_FONT_FMT_TXT_CMAP_SPARSE_TINY":
            assert ul.group(1) in lists, "missing " + ul.group(1)
            for i, delta in enumerate(lists[ul.group(1)]):
                cmap[start + delta] = gid_start + i
        else:
            raise ValueError("unsupported cmap type " + kind)

    m_lh = re.search(r"\.line_height\s*=\s*(\d+)", text)
    m_bl = re.search(r"\.base_line\s*=\s*(-?\d+)", text)
    line_height = int(m_lh.group(1)) if m_lh else 31
    base_line = int(m_bl.group(1)) if m_bl else 9
    return bitmap, glyphs, cmap, line_height, base_line


def parse_coverage(font):
    """从 fontTools TTFont 提取 (codepoint -> glyphName) 覆盖表。"""
    best = font.getBestCmap() or {}
    return {cp: name for cp, name in best.items() if cp < 0x10000}


def render_from_fonttools(ttf_path: Path, face_index: int, size: int, coverage_ranges, font_number: int = 0):
    """用 fontTools + Pillow FreeType 渲染 1bpp 字形并按 LVGL plain 格式连续打包。"""
    from PIL import Image, ImageDraw, ImageFont
    from fontTools.ttLib import TTCollection, TTFont

    if ttf_path.suffix.lower() in (".ttc", ".otc"):
        collection = TTCollection(str(ttf_path))
        tt = collection.fonts[face_index]
    else:
        tt = TTFont(str(ttf_path))
    cmap_tt = parse_coverage(tt)
    units_per_em = tt["head"].unitsPerEm
    ascent = tt["hhea"].ascent

    pil_font = ImageFont.truetype(str(ttf_path), size=size, index=face_index)
    ascent_px, _ = pil_font.getmetrics()

    # 收集覆盖范围内的码点
    codepoints = []
    for lo, hi in coverage_ranges:
        for cp in range(lo, hi + 1):
            if cp in cmap_tt:
                codepoints.append(cp)

    glyphs = [{"bmp_off": 0, "adv_w": 0, "box_w": 0, "box_h": 0, "ofs_x": 0, "ofs_y": 0}]
    cmap = {}
    bitstream = bytearray()
    acc = 0
    acc_bits = 0

    def push_bits(bits: int, count: int):
        nonlocal acc, acc_bits
        for k in range(count - 1, -1, -1):
            acc = (acc << 1) | ((bits >> k) & 1)
            acc_bits += 1
            if acc_bits == 8:
                bitstream.append(acc)
                acc = 0
                acc_bits = 0

    for cp in codepoints:
        ch = chr(cp)
        adv_px = int(round(pil_font.getlength(ch)))
        if adv_px <= 0:
            adv_px = size
        # 渲染单字形（'1' 模式），把 Pillow 锚点偏移换算成 LVGL 的 ofs_x/ofs_y
        # LVGL: glyph_top = baseline - box_h - ofs_y  =>  ofs_y = glyph_bottom - baseline
        box = pil_font.getbbox(ch)
        w, h = box[2] - box[0], box[3] - box[1]
        ofs_x = box[0]
        ofs_y = box[3] - ascent_px
        bpp_pixels = w * h
        if bpp_pixels == 0:
            bmp_off = len(bitstream)
        else:
            canvas = Image.new("L", (w, h), 0)
            ImageDraw.Draw(canvas).text((-box[0], -box[1]), ch, font=pil_font, fill=255)
            raw = canvas.convert("1").tobytes()
            bmp_off = len(bitstream) + (1 if acc_bits else 0)
            stride = (w + 7) // 8
            for y in range(h):
                row = raw[y * stride:(y + 1) * stride]
                for x in range(w):
                    bit = (row[x >> 3] >> (7 - (x & 7))) & 1
                    push_bits(bit, 1)
        if acc_bits:
            bitstream.append(acc << (8 - acc_bits))
            acc = 0
            acc_bits = 0
        gid = len(glyphs)
        cmap[cp] = gid
        glyphs.append({
            "bmp_off": bmp_off,
            "adv_w": min(adv_px, 255),
            "box_w": min(w, 255),
            "box_h": min(h, 255),
            "ofs_x": max(-128, min(127, ofs_x)),
            "ofs_y": max(-128, min(127, ofs_y)),
        })

    # line_height / base_line：与 17px 基线字库保持同一比例 (31/17, 9/31)
    ascent, _descent = pil_font.getmetrics()
    line_height = int(round(size * 31 / 17))
    base_line = max(1, min(line_height - 1, line_height - ascent))
    return bytes(bitstream), glyphs, cmap, line_height, base_line


def pack_ranges(cmap: dict):
    """把 codepoint->gid 映射压缩成连续区间表 (8B/条)。"""
    items = sorted(cmap.items())
    ranges = []
    for cp, gid in items:
        if ranges and cp == ranges[-1][0] + ranges[-1][1] and gid == ranges[-1][2] + ranges[-1][1]:
            r = ranges[-1]
            ranges[-1] = (r[0], r[1] + 1, r[2])
        else:
            ranges.append((cp, 1, gid))
    assert len(ranges) <= 65535, "too many ranges"
    return ranges


def write_sfnt(out_path: Path, bitmap, glyphs, cmap, line_height, base_line,
               underline_position=-2, underline_thickness=1):
    ranges = pack_ranges(cmap)
    assert len(glyphs) <= 65535, "too many glyphs"
    range_off = HEADER_SIZE
    glyph_off = range_off + len(ranges) * RANGE_SIZE
    bitmap_off = glyph_off + len(glyphs) * GLYPH_SIZE

    out_path.parent.mkdir(parents=True, exist_ok=True)
    with out_path.open("wb") as f:
        f.write(struct.pack(
            "<4sBBHHbbHHIIII",
            MAGIC, VERSION, 1, line_height, base_line,
            underline_position, underline_thickness,
            len(ranges), len(glyphs),
            range_off, glyph_off, bitmap_off, len(bitmap)
        ))
        assert f.tell() == HEADER_SIZE
        for start, count, gid_start in ranges:
            f.write(struct.pack("<IHH", start, count, gid_start))
        for g in glyphs:
            f.write(struct.pack("<IHBBbb",
                                g["bmp_off"], g["adv_w"], g["box_w"], g["box_h"],
                                g["ofs_x"], g["ofs_y"]))
        f.write(bitmap)
    print(f"WROTE {out_path}: {out_path.stat().st_size} B, "
          f"ranges={len(ranges)}, glyphs={len(glyphs)}, bitmap={len(bitmap)} B, "
          f"line_height={line_height}, base_line={base_line}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--from-c", type=Path, help="从 lv_font_conv 生成的 C 字库精确转换")
    ap.add_argument("--ttf", type=Path, help="从 TTF/OTF/TTC 生成")
    ap.add_argument("--index", type=int, default=0, help="TTC 字面索引")
    ap.add_argument("--size", type=int, default=17, help="字号(px)")
    ap.add_argument("--line-height", type=int, default=0, help="覆盖行高")
    ap.add_argument("--base-line", type=int, default=0, help="覆盖基线")
    ap.add_argument("--out", type=Path, required=True)
    args = ap.parse_args()

    if args.from_c:
        bitmap, glyphs, cmap, lh, bl = parse_lvgl_c(args.from_c)
    elif args.ttf:
        ranges = DEFAULT_RANGES
        bitmap, glyphs, cmap, lh, bl = render_from_fonttools(args.ttf, args.index, args.size, ranges)
    else:
        raise SystemExit("需要 --from-c 或 --ttf")

    if args.line_height:
        lh = args.line_height
    if args.base_line:
        bl = args.base_line
    write_sfnt(args.out, bitmap, glyphs, cmap, lh, bl)


if __name__ == "__main__":
    main()
