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

#define EXAMPLE_LVGL_TICK_PERIOD_MS    5

// UI 字体：运行时从 SD 卡 /fonts/*.ttf 流式加载（不编译进固件）
// 所有 UI 代码统一通过 APP_FONT 引用；切换字号/字体只需 TTFont::instance().load(path, size)
// LVGL 仅保留最小 ASCII 默认字体用于启动前英文提示
const lv_font_t* appFont();
#define APP_FONT  (*appFont())

// 字号 7 档（设置页上下可调节，单 TTF 文件实时光栅化）
#define FONT_SIZE_LEVEL_COUNT 7
#define FONT_SIZE_LEVELS      { 14, 17, 20, 23, 26, 29, 32 }
#define DEFAULT_FONT_SIZE     17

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
// 阅读进度自动保存间隔（毫秒）：每次翻页/跳章即原子落盘，间隔仅用于抑制重复同偏移写入
#define AUTOSAVE_INTERVAL_MS  0
// 预渲染触发阈值（距章首/章尾剩余页数）
#define PRERENDER_THRESHOLD   2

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
// 默认音量
#define DEFAULT_VOLUME     80

// ========== 业务限制 ==========
// 书签最大数量
#define MAX_BOOKMARKS      50
// 书架最大书籍数（防止海量文件耗尽堆内存）
#define MAX_BOOKSHELF      200

#endif
