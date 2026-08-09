#ifndef USER_CONFIG_H
#define USER_CONFIG_H

#include "pins_config.h"
#include "lvgl.h"

// 屏幕尺寸（UI 层统一使用这两个宏，适配不同尺寸屏幕只需改 pins_config.h 中的 EPD_WIDTH/HEIGHT）
#define SCREEN_WIDTH   EPD_WIDTH
#define SCREEN_HEIGHT  EPD_HEIGHT

// 布局边距
#define LEFT_MARGIN    5
#define RIGHT_MARGIN   5
#define TOP_MARGIN     5
#define BOTTOM_MARGIN  5
// 字体行高自动从 APP_FONT.line_height 读取，无需手动配置
// 字体无效时回退到 FONT_FALLBACK_LINE_HEIGHT（基于屏幕高度自动计算，见下文）

#define EXAMPLE_LVGL_TICK_PERIOD_MS    5

// UI 字体：所有 UI 代码统一通过 APP_FONT 引用字体，更换字体只需修改此处
// 当前: 思源黑体 17px / bpp1（由 SiYuanHeiTi OTF 经 lv_font_conv 生成）
// line_height=31, base_line=9, bpp=1
// 生成命令见 tools/gen_font.py
extern const lv_font_t siyuan_hei_17;
#define APP_FONT  siyuan_hei_17

// ========== 列表 / 分页布局参数 ==========
// 列表行高：从字体 line_height 派生，换字体自动适配
#define LIST_LINE_H        (APP_FONT.line_height)
// 列表起始 Y 坐标（标题 + 分割线之下）
#define LIST_TOP_Y         35
// 列表可见项数：基于屏幕高度、列表起始 Y、行高自动计算
#define LIST_VISIBLE_ITEMS ((SCREEN_HEIGHT - LIST_TOP_Y - BOTTOM_MARGIN) / LIST_LINE_H)
// 列表 label 数组上限（静态数组大小，需覆盖最大可能屏幕的可见项数）
// 200px 屏幕: (200-35-5)/31=5, 400px 屏幕: (400-35-5)/31=11
#define LIST_LABEL_MAX     16

// ========== 通用页面布局 ==========
// 页面通用 padding
#define PAGE_PAD           5
// 标题 Y 坐标
#define TITLE_Y            5
// 分割线
#define SEPARATOR_W        (SCREEN_WIDTH - 20)
#define SEPARATOR_H        2
#define SEPARATOR_Y        28

// ========== 章节分组 ==========
// 每组章节数（章节分组页和章节选择页共用）
#define CHAPTERS_PER_GROUP 30

// ========== 阅读器参数 ==========
// 字体未加载/无效时的回退行高：基于屏幕高度自动估算（约屏幕高度的 1/10）
// 200px 屏幕 → 20px，400px 屏幕 → 40px，保证任何屏幕尺寸下 UI 可用
#define FONT_FALLBACK_LINE_HEIGHT  (SCREEN_HEIGHT / 10)
// 字符宽度回退值：CJK 约为行高一半
#define FONT_FALLBACK_CHAR_WIDTH   (FONT_FALLBACK_LINE_HEIGHT / 2)
// 自动保存间隔（毫秒）
#define AUTOSAVE_INTERVAL_MS  60000
// 预渲染触发阈值（距章首/章尾剩余页数）
#define PRERENDER_THRESHOLD   2
// PSRAM 余量阈值（字节），低于此值拒绝分配新缓存
#define PSRAM_HEADROOM_BYTES  (16 * 1024)

// ========== 音乐播放器 ==========
// 音量步进与上下限
#define VOLUME_STEP        10
#define VOLUME_MAX         100
#define VOLUME_MIN         0
// 进度条布局
#define MUSIC_BAR_Y        125
#define MUSIC_BAR_H        6
// 曲名 label 高度（3 行）
#define MUSIC_NAME_LINES   3

// ========== 系统参数 ==========
// 自动锁屏超时（毫秒）
#define AUTO_LOCK_MS       600000
// CPU 频率（MHz）
#define CPU_FREQ_HIGH_MHZ  240
#define CPU_FREQ_LOW_MHZ   80
// 电池电压合理范围（V）
#define BAT_VOLTAGE_MIN    2.5f
#define BAT_VOLTAGE_MAX    5.0f
// 默认音量（缓存读取失败时）
#define DEFAULT_VOLUME     80

// ========== 业务限制 ==========
// 书签最大数量
#define MAX_BOOKMARKS      50
// 书架最大书籍数（防止海量文件耗尽堆内存）
#define MAX_BOOKSHELF      200

#endif
