#ifndef APPUI_H
#define APPUI_H

#include <Arduino.h>
#include <lvgl.h>
#include <vector>
#include <WiFi.h>
#include <WebServer.h>
#include "user_config.h"
#include "Reader.h"

enum AppState {
    STATE_MAIN,
    STATE_BOOKSHELF,
    STATE_READER,
    STATE_LOADING,
    STATE_MENU,
    STATE_ADJUST_PROGRESS,
    STATE_DELETE_SUCCESS,
    STATE_LOCKSCREEN,
    STATE_HELP,
    STATE_BOOKMARK,
    STATE_CACHING,
    STATE_LOADING_BOOK,
    STATE_CHAPTER_GROUP,
    STATE_CHAPTER_SELECT,
    STATE_SELECT,
    STATE_MUSIC_MAIN,
    STATE_MUSIC_LIST,
    STATE_MUSIC_PLAY,
    STATE_MUSIC_SETTINGS,
    STATE_PROVISIONING,     // AP 配网模式：手机连接热点 -> 输入 WiFi 信息
    STATE_FONT_SETUP,       // 首次字体引导：STA 传输模式，等待手机上传通用 TTF 字体
    STATE_TRANSFER,         // STA 传输模式：设备已连 WiFi，显示局域网 IP
    STATE_WIFI_CONNECTING,  // WiFi 连接中（过渡状态）
    STATE_SETTINGS,         // 系统设置页面（关机时间/锁屏时间/同步时间/配网）
    STATE_ALARM,            // 闹钟设置页面
    STATE_ALARM_FIRE        // 闹钟响起（全屏提示，按键关闭）
};

struct BookInfo {
    String name;
    String path;
};

extern AppState currentState;
extern lv_obj_t *mainPage;
extern lv_obj_t *mainTitleLabel;
extern lv_obj_t *mainInfoLabel;
extern lv_obj_t *batteryLabel;
extern lv_obj_t *timeLabel;    // 主页时间显示 (HH:MM:SS)
extern lv_obj_t *dateLabel;    // 主页日期显示 (YYYY年MM月DD日 周X)
extern lv_obj_t *hintLabel;    // 主页提示信息 (未配网提示 / 操作提示)
extern std::vector<BookInfo> bookList;
extern int selectedBookIndex;
extern lv_obj_t *shelfPage;
extern std::vector<lv_obj_t*> bookItemLabels;
extern lv_obj_t *prevSelectedBookLabel;
extern Reader reader;
extern lv_obj_t *readerPage;
extern std::vector<lv_obj_t*> lineLabels;     // 逐行 label（行数由真实字体行高与屏幕高度计算）
extern std::vector<lv_obj_t*> lineLabels2;    // 精确两端对齐的第二段 label（每行最多 2 段）
// APP_FONT 为运行时 SD 卡外挂字体（user_config.h 中通过 appFont() 获取）
extern bool sdMounted;
extern WebServer server;
extern bool wifiAPStarted;
extern String wifiAPIP;
extern File uploadFile;

// ========== WiFi 配网 / 传输 ==========
extern lv_obj_t *provisioningPage;
extern lv_obj_t *transferPage;
extern lv_obj_t *transferIPLabel;
// WiFi 配置（从 SD 卡加载）
extern String wifiConfigSSID;
extern String wifiConfigPassword;
extern int wifiFailCount;
extern bool wifiConfigLoaded;
#define WIFI_CONNECT_TIMEOUT_MS  15000
// 配网连接状态
enum WiFiConnState { WCONN_IDLE, WCONN_CONNECTING, WCONN_SUCCESS, WCONN_FAILED };
extern volatile WiFiConnState connState;
extern String connLanIP;
extern unsigned long apShutdownPendingTime;
extern int menuSelectedIndex;
extern lv_obj_t *menuPage;
extern lv_obj_t *menuOptionLabels[3];
extern const int MENU_OPTION_COUNT;
extern String currentBookName;
extern String currentBookPath;
// adjustPercent / adjustPage / adjustPercentLabel 已删除（百分比跳转功能移除）
extern lv_obj_t *deleteSuccessPage;
extern unsigned long deleteSuccessStartTime;
extern const unsigned long DELETE_SUCCESS_DISPLAY_MS;
// SCREEN_WIDTH, SCREEN_HEIGHT, margins, APP_FONT — defined in user_config.h


void createMainPage();
void updateMainPageTime();   // 更新主页时间/日期显示（每秒调用）
void createBookshelfPage();
void createReaderPage();
void displayReaderPage(const CachedPage& page);
void createMenuPage();
void createHelpPage();
void createSelectPage();
void updateSelectHighlight();

extern lv_obj_t *selectPage;
extern int selectIndex;
#define SELECT_ITEM_COUNT 3   // 0=阅读, 1=音乐, 2=设置

// ========== 系统设置页面 ==========
extern lv_obj_t *settingsPage;
extern int settingsSelectedIndex;
#define SETTINGS_ITEM_COUNT 8  // 0=关机,1=锁屏,2=字体,3=字号,4=排版优化,5=同步时间,6=WiFi传输,7=闹钟
// 选项数量（供选项弹窗使用）
#define SHUTDOWN_OPTION_COUNT 5
#define LOCK_OPTION_COUNT 5
// 设置项当前值（持久化到 /settings.json）
extern int settingsShutdownOptionIdx;       // 关机时间选项索引
extern int settingsLockOptionIdx;           // 锁屏时间选项索引
extern int settingsFontSize;                // 实时光栅化字号（7 档之一）
extern String settingsFontPath;             // 当前 SD 卡通用字体文件路径 (/fonts/*.ttf)
extern bool settingsLayoutOptimize;         // 排版优化开关（避头尾/两端对齐/缩进/段间空行）
extern unsigned long settingsAutoShutdownMs; // 派生：自动关机毫秒数 (0=永不)
extern unsigned long settingsAutoLockMs;     // 派生：自动锁屏毫秒数 (0=关闭)
extern std::vector<String> availableFonts;  // /fonts 扫描结果（通用 TTF 路径）
extern const uint8_t fontSizeLevels[FONT_SIZE_LEVEL_COUNT];
uint8_t normalizeFontSize(int size);        // 归一化到最接近的档位
int fontSizeLevelIndex(int size);           // 返回档位下标，不在档位中返回 -1
void createSettingsPage();
void updateSettingsHighlight();
void updateSettingsDisplay();
bool loadSettings();
void saveSettings();
bool applyFontFile(const String& path);     // 切换 SD 卡字体文件并重新排版当前书
bool applyFontSize(uint8_t size);           // 切换字号并重新排版当前书
void applyLayoutOptimize(bool on);          // 切换排版优化并重新排版当前页

// ========== 通用选项弹窗（所有开关/选项类统一交互） ==========
// 长按进入弹窗；弹窗内短按上下选择、长按 PWR 确定、长按 BOOT 取消
enum ModalAction {
    MODAL_NONE = 0,
    MODAL_SHUTDOWN,
    MODAL_LOCK,
    MODAL_FONT_FILE,
    MODAL_FONT_SIZE,
    MODAL_LAYOUT_OPT,
    MODAL_ALARM_ENABLE,
    MODAL_ALARM_HOUR,
    MODAL_ALARM_MINUTE,
    MODAL_MUSIC_MODE,
    MODAL_MUSIC_VOLUME
};

struct OptionModal {
    bool active = false;
    ModalAction action = MODAL_NONE;
    const char* title = "";
    std::vector<String> options;
    int selected = 0;
    int scrollOffset = 0;
    lv_obj_t* page = nullptr;
    std::vector<lv_obj_t*> labels;
};
extern OptionModal optionModal;
void openOptionModal(ModalAction action);
void closeOptionModal();
void moveOptionModal(int delta);
void confirmOptionModal();
void cancelOptionModal();

// ========== 闹钟功能 ==========
extern lv_obj_t *alarmPage;          // 闹钟设置页
extern lv_obj_t *alarmFirePage;      // 闹钟响起提示页
extern int alarmSelectedIndex;       // 闹钟页选中项 (0=开关, 1=时, 2=分)
extern bool alarmEnabled;            // 闹钟是否启用
extern int alarmHour;                // 闹钟小时 0-23
extern int alarmMinute;              // 闹钟分钟 0-59
extern time_t alarmLastFiredEpoch;   // 上次触发的时间戳（防重复触发）
#define ALARM_ITEM_COUNT 3
#define ALARM_SOUND_PATH "/alarm.mp3"  // 闹钟音频文件路径（独立于音乐）
#define ALARM_VOLUME 90                // 闹钟默认音量
void createAlarmPage();
void updateAlarmHighlight();
void updateAlarmDisplay();
void createAlarmFirePage();
bool loadAlarm();
void saveAlarm();
bool hasAlarmSound();                // 检查闹钟音频文件是否存在
void playAlarmSound();               // 播放闹钟音频（音量 ALARM_VOLUME，循环播放）
void stopAlarmSound();               // 停止闹钟音频

// ========== NTP 时间同步 ==========
// 同步模式：静默（失败不提示）/ 可见（失败显示 toast）
extern unsigned long lastNtpSyncTime;       // 上次成功 NTP 同步的时间戳（millis）
#define NTP_RESYNC_INTERVAL_MS 86400000UL   // 24 小时自动重新同步
// 主动同步时间（连接 WiFi → NTP 同步 → 断开 WiFi）
// showResult: true=显示同步结果 toast, false=静默
bool syncTimeFromNTP(bool showResult);


void loadScreenSaver();
extern lv_obj_t *lockScreenPage;
extern lv_obj_t *helpPage;
extern int helpCurrentPage;
extern int helpTotalPages;
extern bool hasScreenSaver;

void loadBookmarks(const String& bookPath);
void saveBookmark(const String& bookPath, uint32_t offset);
void deleteBookmark(const String& bookPath, int index);
void removeBookmarkFile(const String& bookPath);
void createBookmarkPage();
extern lv_obj_t *bookmarkPage;
extern std::vector<uint32_t> bookmarkList;
extern int selectedBookmarkIndex;
extern std::vector<lv_obj_t*> bookmarkItemLabels;
extern lv_obj_t *prevSelectedBookmarkLabel;

// WiFi 配网模式（AP 无密码，提供配网页面）
void startProvisioningMode();
// WiFi 传输模式（STA 连接路由器，提供文件传输页面）
void startTransferMode();
// 停止所有 WiFi 和 Web 服务
void stopWiFiMode();
// 加载/保存/清除 WiFi 配置
bool loadWiFiConfig();
void saveWiFiConfig(const String& ssid, const String& password, int fail);
void clearWiFiConfig();
// 尝试 STA 连接（阻塞式，带超时）
// 返回值：0=成功, 1=密码/认证错误, 2=超时/其他错误
int tryConnectSTA(const String& ssid, const String& password, int timeoutMs);
// 确保 Web 路由已注册（仅注册一次）
void ensureWebRoutes();
void createProvisioningPage();
void createFontSetupPage();
void createTransferPage();
void handleFileUpload();
void handleUploadReply();

void scanBookshelf();
unsigned long elapsed(unsigned long since);

// ========== 章节跳转相关 ==========
extern lv_obj_t *chapterGroupPage;
extern lv_obj_t *chapterSelectPage;
extern int chapterGroupIndex;        // 当前选中的组索引
extern int chapterGroupSelectedItem; // 当前组内选中的项索引
extern int chapterGroupStart;        // 当前组的起始章节索引
extern int chapterGroupCount;        // 当前组显示的章节数
extern uint32_t totalChapterCount;   // 总章节数
extern int chapterSelectSelected;    // 章节选择页选中的项
extern uint32_t chapterSelectStart;  // 章节选择页起始章节索引
extern uint32_t chapterSelectCount;  // 当前页显示的章节数
extern uint32_t chapterSelectTargetIndex; // 最终要跳转的章节索引

// 章节选择页 label 缓存（避免每次按键重建 UI）
// 数组大小为 LIST_LABEL_MAX，定义在 user_config.h
extern lv_obj_t* chapterSelectLabels[LIST_LABEL_MAX];
extern int chapterSelectLabelCount;  // 实际创建的 label 数量
extern int chapterSelectScrollOffset; // 当前滚动偏移

// 章节分组页滚动偏移（类似章节选择页的 chapterSelectScrollOffset）
extern int chapterGroupScrollOffset;

void createChapterGroupPage();
bool updateChapterGroupHighlight(); // 仅更新分组页高亮，返回false表示页面已重建
void createChapterSelectPage();
bool updateChapterSelectHighlight(); // 仅更新章节选择页高亮，返回false表示页面已重建

// ========== 音乐播放相关 ==========
#include "music_player.h"

extern MusicPlayer musicPlayer;
extern lv_obj_t *musicMainPage;
extern lv_obj_t *musicListPage;
extern lv_obj_t *musicPlayPage;
extern lv_obj_t *musicSettingsPage;

// 音乐主页选择: 0=正在播放, 1=全部音乐
extern int musicMainSelected;

// 全部音乐列表
extern int musicListSelected;
extern int musicListScrollOffset;

// 设置页
#define SETTINGS_COUNT 4
extern int musicSettingsFocus;  // 0=播放模式, 1=音量, 2=返回, 3=退出

// 缓存文件路径
#define MUSIC_CACHE_PATH "/music/.music_cache.dat"

// 缓存操作
void saveMusicCache();
void loadMusicCache();

// UI 创建和更新
void createMusicMainPage();
void updateMusicMainHighlight();
void createMusicListPage();
void updateMusicListHighlight();
void createMusicPlayPage();
void updateMusicPlayPage();
void createMusicSettingsPage();
void updateMusicSettingsHighlight();
void updateMusicSettingsText();

#endif