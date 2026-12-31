#ifndef USER_CONFIG_H
#define USER_CONFIG_H

#include "pins_config.h"
#include "lvgl.h"

// 固件版本（与 GitHub Release 标签 v1.0.1 一致，启动串口实测打印）
#define APP_VERSION    "1.0.1"

// 屏幕尺寸（UI 层统一使用这两个宏，适配不同尺寸屏幕只需改 pins_config.h 中的 EPD_WIDTH/HEIGHT）
#define SCREEN_WIDTH   EPD_WIDTH
#define SCREEN_HEIGHT  EPD_HEIGHT

// 布局边距（阅读器与 UI 共用）
#define LEFT_MARGIN    5
#define RIGHT_MARGIN   5
#define TOP_MARGIN     5
#define BOTTOM_MARGIN  5
// 字体行高自动从 APP_FONT.line_height 读取，无需手动配置

// ============================================================
// 布局基准：全部由屏幕尺寸与运行时字体真实行高派生，不写死像素坐标
// ============================================================
#define PAGE_PAD            LEFT_MARGIN
#define TITLE_Y             PAGE_PAD
#define TITLE_H             (APP_FONT.line_height)
#define SEPARATOR_W         (SCREEN_WIDTH - 2 * PAGE_PAD)
#define SEPARATOR_H         2
#define SEPARATOR_Y         (TITLE_Y + TITLE_H)
#define LIST_TOP_Y          (SEPARATOR_Y + SEPARATOR_H + PAGE_PAD)
#define LIST_LINE_H         (APP_FONT.line_height)
#define LIST_X              (2 * PAGE_PAD)
#define LIST_W              (SCREEN_WIDTH - 2 * PAGE_PAD)
#define LIST_VISIBLE_ITEMS  ((SCREEN_HEIGHT - LIST_TOP_Y - BOTTOM_MARGIN) / LIST_LINE_H)
#define LIST_LABEL_MAX      16   // 静态数组编译期上限（必要：C++ 数组大小须为常量）
#define FOOTER_MARGIN       BOTTOM_MARGIN
#define FOOTER_Y            (SCREEN_HEIGHT - BOTTOM_MARGIN - LIST_LINE_H)

#define EXAMPLE_LVGL_TICK_PERIOD_MS    5

// UI 字体：运行时从 SD 卡 /fonts/*.ttf 流式加载（不编译进固件）
// 所有业务页面统一通过 APP_FONT 引用；切换字号/字体只需 TTFont::instance().load(path, size)
const lv_font_t* appFont();
#define APP_FONT  (*appFont())
// 仅用于未加载 TTF 时的英文引导/硬件故障提示页；绝不参与业务页面渲染
#define BOOT_GUIDE_FONT  (&lv_font_montserrat_12)

// 字号 7 档（设置页上下可调节，单 TTF 文件实时光栅化）
#define FONT_SIZE_LEVEL_COUNT 7
#define FONT_SIZE_LEVELS      { 14, 17, 20, 23, 26, 29, 32 }
#define DEFAULT_FONT_SIZE     17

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
// 进度条布局：由屏幕高度与字体行高派生，避免大字号重叠
#define MUSIC_BAR_H        6
#define MUSIC_BAR_Y        (SCREEN_HEIGHT - BOTTOM_MARGIN - MUSIC_BAR_H - LIST_LINE_H - PAGE_PAD)
#define MUSIC_TIME_Y       (MUSIC_BAR_Y + MUSIC_BAR_H + PAGE_PAD)
// 曲名 label 行数（基于字体行高自动计算）
#define MUSIC_NAME_LINES   3

// ========== 系统参数（CPU 频率、串口等硬件参数在 pins_config.h） ==========
#define AUTO_LOCK_MS       600000
#define DEFAULT_VOLUME     80
#define NTP_TIMEZONE       "CST-8"
#define NTP_SERVERS        "ntp.aliyun.com", "ntp.tencent.com", "pool.ntp.org"
#define WIFI_CONNECT_TIMEOUT_MS  15000
#define NTP_RESYNC_INTERVAL_MS   86400000UL

// ========== 业务限制 ==========
// 书签最大数量
#define MAX_BOOKMARKS      50
// 书架最大书籍数（防止海量文件耗尽堆内存）
#define MAX_BOOKSHELF      200

#endif
