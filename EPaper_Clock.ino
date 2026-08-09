#pragma GCC optimize ("-Os")

#include <Arduino.h>
#include "FS.h"
#include "SD_MMC.h"
#include <atomic>
#include <vector>
#include "lvgl.h"
#include "lvgl_port.h"
#include "user_config.h"
#include "Reader.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "driver/rtc_io.h"
#include "board_power_bsp.h"
#include "epaper_driver_bsp.h"
#include "i2c_bsp.h"
#include <WiFi.h>
#include <WebServer.h>
#include <time.h>
#include "AppUI.h"

// ============================================================
// 按键处理器：只设置事件标志，不直接触发回调
// 调度器 processKeyEvents() 统一处理优先级
// ============================================================
class ButtonHandler {
public:
    // doubleClickMs: 释放后等待双击的窗口
    ButtonHandler(uint8_t pin, bool activeLow, uint16_t longPressMs = 400, uint16_t doubleClickMs = 100)
        : _pin(pin), _activeLow(activeLow), _longPressMs(longPressMs), _doubleClickMs(doubleClickMs),
          _state(IDLE), _counter(0),
          _pressTime(0), _firstPressTime(0), _longFired(false),
          _pendingClick(false) {}

    void init() {}

    // 事件标志（由定时器中断设置，调度器原子读清）
    std::atomic<bool> clickPending{false};
    std::atomic<bool> longPressPending{false};
    std::atomic<bool> doubleClickPending{false};

    // 每 2ms 调用一次
    void tick() {
        bool raw = digitalRead(_pin);
        bool pressed = _activeLow ? (raw == LOW) : (raw == HIGH);
        unsigned long now = millis();

        switch (_state) {
        case IDLE:
            if (pressed) {
                _counter = 1;
                _state = DEBOUNCE_PRESS;
            }
            // 双击窗口超时 → 确认单击
            if (_pendingClick && (now - _firstPressTime >= _doubleClickMs)) {
                _pendingClick = false;
                clickPending = true;
            }
            break;

        case DEBOUNCE_PRESS:
            if (pressed) { if (_counter < CONFIRM_COUNT) _counter++; }
            else         { if (_counter > 0) _counter--; }
            if (_counter >= CONFIRM_COUNT) {
                _pressTime = now;
                _longFired = false;
                // 窗口内再次按下 → 双击
                if (_pendingClick) {
                    _pendingClick = false;
                    doubleClickPending = true;
                    _state = WAIT_RELEASE;
                } else {
                    _state = PRESSED;
                }
            } else if (_counter == 0) {
                _state = IDLE;
            }
            break;

        case PRESSED:
            if (!pressed) {
                _counter = 1;
                _state = DEBOUNCE_RELEASE;
            } else {
                if (!_longFired && (now - _pressTime >= _longPressMs)) {
                    _longFired = true;
                    longPressPending = true;
                    _state = WAIT_RELEASE;
                }
            }
            break;

        case DEBOUNCE_RELEASE:
            if (!pressed) { if (_counter < CONFIRM_COUNT) _counter++; }
            else         { if (_counter > 0) _counter--; }
            if (_counter >= CONFIRM_COUNT) {
                // 释放确认 → 进入双击等待窗口
                _firstPressTime = now;
                _pendingClick = true;
                _state = IDLE;
            } else if (_counter == 0) {
                _state = PRESSED;
            }
            break;

        case WAIT_RELEASE:
            if (!pressed) {
                if (_counter < CONFIRM_COUNT) _counter++;
                if (_counter >= CONFIRM_COUNT) {
                    _firstPressTime = 0;
                    _state = IDLE;
                }
            } else {
                _counter = 0;
            }
            break;
        }
    }

private:
    static const uint8_t CONFIRM_COUNT = 3;
    enum State { IDLE, DEBOUNCE_PRESS, PRESSED, DEBOUNCE_RELEASE, WAIT_RELEASE };

    uint8_t _pin;
    bool _activeLow;
    uint16_t _longPressMs;
    uint16_t _doubleClickMs;
    State _state;
    uint8_t _counter;
    unsigned long _pressTime;
    unsigned long _firstPressTime;
    bool _longFired;
    bool _pendingClick;
};

AppState currentState = STATE_MAIN;

lv_obj_t *mainPage = NULL;
lv_obj_t *mainTitleLabel = NULL;
lv_obj_t *mainInfoLabel = NULL;
lv_obj_t *batteryLabel = NULL;
lv_obj_t *timeLabel = NULL;    // 主页时间显示 (HH:MM:SS)
lv_obj_t *dateLabel = NULL;    // 主页日期显示 (YYYY年MM月DD日 周X)
lv_obj_t *hintLabel = NULL;    // 主页提示信息 (未配网提示 / 操作提示)

ButtonHandler btnPwr(BUTTON_PWR, true, 400, 100);
ButtonHandler btnBoot(BUTTON_BOOT, true, 500, 100);

// 启动完成标志：setup() 跑完、主页加载好之后再置 true，
// 期间 processKeyEvents() 直接丢弃所有按键事件。
// 解决"电池供电开机时 PWR 按键抖动 → 误判成长按 → 立刻关机"
// （之前用 10 秒屏蔽 + checkLongPressBoot 实现，已应用户要求移除屏蔽，
//  改为在主界面未显示前静默丢弃事件，保留"开机即可长按"的语义）
bool g_bootComplete = false;

// 硬件定时器：每 2ms 采样按键，避免 EPD 阻塞导致按键丢失
static esp_timer_handle_t btnTimerHandle = NULL;
static void btnTimerCb(void*) {
    // 启动未完成时不采样按键：
    //   - tick() 内的状态机（_state/_counter/_pressTime 等）保持初始值
    //   - clickPending/longPressPending/doubleClickPending 不会被置位
    //   - setup() 期间即便用户按住 PWR 键或引脚抖动，loop() 第一次跑
    //     processKeyEvents() 时读到的也是干净的 false
    // 注意：g_bootComplete 默认为 false，setup() 末尾置 true 后才真正开始采样
    if (!g_bootComplete) return;
    btnPwr.tick();
    btnBoot.tick();
}

std::vector<BookInfo> bookList;
int selectedBookIndex = 0;
lv_obj_t *shelfPage = NULL;
std::vector<lv_obj_t*> bookItemLabels;
lv_obj_t *prevSelectedBookLabel = NULL;
std::vector<lv_obj_t*> bookmarkItemLabels;
lv_obj_t *prevSelectedBookmarkLabel = NULL;

Reader reader;
lv_obj_t *readerPage = NULL;
// contentLabel 已由 lineLabels[7] 替代（逐行标签支持两端对齐）

LV_FONT_DECLARE(siyuan_hei_17);

bool sdMounted = false;
unsigned long lastActivityTime = 0;

#define BATTERY_UPDATE_INTERVAL 30000
unsigned long lastBatteryUpdate = 0;

WebServer server(80);
bool wifiAPStarted = false;
String wifiAPIP = "";
// importPage / importIPLabel 已由 provisioningPage / transferPage 替代（声明在 AppUI.cpp）
File uploadFile;

// 构建锁：构建缓存时禁止一切按键
std::atomic<bool> g_busyBuilding{false};

// 导航锁：防止 lv_scr_load_anim 异步删除活动页面导致崩溃
std::atomic<bool> g_navLocked{false};

// 锁屏低功耗标志：进入锁屏时置 true，唤醒时置 false
bool lockScreenLowPower = false;
unsigned long lockScreenStartTime = 0;  // 锁屏开始时间（用于自动关机计时）

// 音频延迟初始化：首次进入音乐界面时才开启音频电源和初始化 Codec
bool audioInitialized = false;
static void ensureAudioInit() {
    if (audioInitialized) return;
    board_power_bsp_t *power = get_power_handle();
    if (power) power->POWER_Audio_ON();
    i2c_master_Init();
    musicPlayer.init();
    audioInitialized = true;
}

// 加载过渡覆盖层（跨 processKeyEvents → loop 传递，防止闪烁）
lv_obj_t *g_loadingTip = NULL;

// 非阻塞 toast 覆盖层（替代 vTaskDelay 阻塞方式）
lv_obj_t *g_toastOverlay = NULL;
unsigned long g_toastStartTime = 0;
#define TOAST_DISPLAY_MS 800

// 安全计算 millis 时间差，处理 50 天回绕
unsigned long elapsed(unsigned long since) {
    unsigned long now = millis();
    return (now >= since) ? (now - since) : (ULONG_MAX - since + now + 1);
}

// PSRAM 余量预检：低于 PSRAM_HEADROOM_BYTES 时拒绝分配，避免 OOM 导致 hard fault
static inline bool psramHasHeadroom() {
    size_t free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    return free > PSRAM_HEADROOM_BYTES;
}

// 安全创建顶层 overlay（PSRAM 不足时返回 NULL）
static lv_obj_t* safeOverlayCreate() {
    if (!psramHasHeadroom()) {
        Serial.println("[MEM] PSRAM low, skipping overlay");
        return NULL;
    }
    return lv_obj_create(lv_layer_top());
}

extern board_power_bsp_t* get_power_handle();
extern epaper_driver_display* get_driver_handle();

extern lv_obj_t *helpPage;
extern int helpCurrentPage;
extern int helpTotalPages;
extern bool hasScreenSaver;

extern lv_obj_t *bookmarkPage;
extern std::vector<uint32_t> bookmarkList;
extern int selectedBookmarkIndex;

// SCREEN_WIDTH, SCREEN_HEIGHT, margins, APP_FONT — defined in user_config.h

int menuSelectedIndex = 0;
lv_obj_t *menuPage = NULL;
lv_obj_t *menuOptionLabels[3] = {NULL, NULL, NULL};
const int MENU_OPTION_COUNT = 3;
String currentBookName;
String currentBookPath;

// adjustPercent / adjustPage 已删除（百分比跳转功能移除）

lv_obj_t *deleteSuccessPage = NULL;
unsigned long deleteSuccessStartTime = 0;
const unsigned long DELETE_SUCCESS_DISPLAY_MS = 1000;

bool mountSDCard();
void scanBookshelf();
void updateBookshelfSelection(int oldIndex, int newIndex);
void updateBookmarkSelection(int oldIndex, int newIndex);
void displayCurrentPage();
void safeCleanObj(lv_obj_t **obj);
void safeNavLoad(lv_obj_t *page, lv_scr_load_anim_t anim, uint32_t speed, uint32_t delay, bool autoDel);
void processKeyEvents();
void updateMenuSelection();
void updateBatteryDisplay();

// 功率管理
static void setPowerMode(bool highPerf) {
    if (highPerf) {
        setCpuFrequencyMhz(CPU_FREQ_HIGH_MHZ);
    } else {
        setCpuFrequencyMhz(CPU_FREQ_LOW_MHZ);
    }
}

// ========== NTP 时间同步 ==========
// 配置 NTP 服务器并等待时间同步（假定 WiFi 已连接）
// waitMs: 等待同步的最长时间（毫秒）
// 返回: true=同步成功, false=超时
static bool ntpSyncAndWait(unsigned long waitMs) {
    // CST-8 = 中国标准时间 (UTC+8)
    // NTP 服务器: 阿里云、腾讯云、pool.ntp.org
    configTzTime("CST-8", "ntp.aliyun.com", "ntp.tencent.com", "pool.ntp.org");

    struct tm timeinfo;
    unsigned long start = millis();
    while (elapsed(start) < waitMs) {
        if (getLocalTime(&timeinfo, 100)) {
            Serial.printf("[TIME] NTP sync success: %04d-%02d-%02d %02d:%02d:%02d\n",
                          timeinfo.tm_year + 1900, timeinfo.tm_mon + 1, timeinfo.tm_mday,
                          timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);
            lastNtpSyncTime = millis();
            return true;
        }
        lv_timer_handler();  // 保持 LVGL 响应
    }
    Serial.println("[TIME] NTP sync failed (timeout)");
    return false;
}

// 显示同步结果 toast
static void showSyncResultToast(bool success) {
    if (g_toastOverlay) { lv_obj_del(g_toastOverlay); g_toastOverlay = NULL; }
    g_toastOverlay = safeOverlayCreate();
    if (!g_toastOverlay) return;
    lv_obj_set_size(g_toastOverlay, 140, 40);
    lv_obj_set_style_bg_color(g_toastOverlay, lv_color_white(), 0);
    lv_obj_set_style_border_width(g_toastOverlay, 1, 0);
    lv_obj_set_style_border_color(g_toastOverlay, lv_color_black(), 0);
    lv_obj_set_style_radius(g_toastOverlay, 4, 0);
    lv_obj_center(g_toastOverlay);
    lv_obj_t *tip = lv_label_create(g_toastOverlay);
    if (tip) {
        lv_obj_set_style_text_font(tip, &APP_FONT, 0);
        lv_obj_set_style_text_color(tip, lv_color_black(), 0);
        lv_label_set_text(tip, success ? "同步成功" : "同步失败");
        lv_obj_center(tip);
    }
    g_toastStartTime = millis();
}

// 完整的 NTP 同步流程：连接 WiFi → 同步 NTP → 断开 WiFi
// showResult: true=显示同步结果 toast, false=静默
bool syncTimeFromNTP(bool showResult) {
    if (!wifiConfigLoaded) {
        if (showResult) showSyncResultToast(false);
        return false;
    }

    bool alreadyConnected = (WiFi.status() == WL_CONNECTED);
    if (alreadyConnected) {
        bool ok = ntpSyncAndWait(5000);
        if (showResult) showSyncResultToast(ok);
        return ok;
    }

    Serial.println("[TIME] Connecting WiFi for NTP sync...");
    setPowerMode(true);
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.begin(wifiConfigSSID.c_str(), wifiConfigPassword.c_str());

    unsigned long wifiStart = millis();
    while (WiFi.status() != WL_CONNECTED && elapsed(wifiStart) < 8000) {
        delay(100);
        lv_timer_handler();
    }

    bool synced = false;
    if (WiFi.status() == WL_CONNECTED) {
        Serial.println("[TIME] WiFi connected, starting NTP sync...");
        synced = ntpSyncAndWait(5000);
    } else {
        Serial.println("[TIME] WiFi connection failed, skipping NTP sync");
    }

    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    setPowerMode(false);

    if (showResult) showSyncResultToast(synced);
    return synced;
}

// 执行关机流程（自动关机 / 手动关机共用）
static void performShutdown() {
    board_power_bsp_t *power = get_power_handle();
    epaper_driver_display *driver = get_driver_handle();
    if (!power || !driver) return;
    lv_obj_t *shutdownPage = lv_obj_create(NULL);
    lv_obj_set_size(shutdownPage, SCREEN_WIDTH, SCREEN_HEIGHT);
    lv_obj_set_style_bg_color(shutdownPage, lv_color_white(), 0);
    lv_obj_t *label = lv_label_create(shutdownPage);
    lv_obj_set_style_text_font(label, &APP_FONT, 0);
    lv_label_set_text(label, "关机中...");
    lv_obj_center(label);
    lv_scr_load(shutdownPage);
    lv_refr_now(NULL);
    delay(800);
    // 必须先停止音乐播放任务：music task 在后台从 SD 卡读取数据，
    // 若先 SD_MMC.end() 会导致任务读取已卸载的 FATFS 触发崩溃
    if (musicPlayer.isPlaying()) musicPlayer.stop();
    if (reader.isOpen()) reader.close();
    if (sdMounted) { SD_MMC.end(); sdMounted = false; }
    delay(50);
    driver->EPD_Init();
    driver->EPD_Clear();
    driver->EPD_Display();
    delay(200);
    power->EnableDeepLowPowerMode();
}

// ========== 闹钟触发检测 ==========
// 检查当前时间是否匹配闹钟，匹配则触发闹钟
// 闹钟状态（alarmEnabled/alarmHour/alarmMinute）存储在 SD 卡，不受时间同步影响
// 防重复触发：记录上次触发的 epoch，同一分钟内不重复触发
static void checkAlarmFire() {
    if (!alarmEnabled) return;
    if (currentState == STATE_ALARM_FIRE) return;  // 已在响铃

    // 构建缓存 / 导航锁定期间禁止触发闹钟：
    //   - g_busyBuilding：reader.open() 正在扫描章节/排版，LVGL 页面处于过渡态
    //   - g_navLocked：safeNavLoad 正在执行 lv_scr_load_anim 异步动画
    // 此时若调用 createAlarmFirePage() + lv_scr_load() 会与正在进行的页面切换
    // 竞争活动屏幕，导致 LVGL 内部状态损坏（use-after-free / 双重删除）。
    // 闹钟时间匹配会持续 60 秒，等构建/导航完成后下一秒仍可触发。
    if (g_busyBuilding.load()) return;
    if (g_navLocked.load()) return;

    struct tm timeinfo;
    if (!getLocalTime(&timeinfo, 0)) return;  // 时间未同步，跳过

    // 时间合理性检查：年份 < 2024 说明时间未正确同步（epoch 0 = 1970 年），
    // 避免开机后时间从 1970 开始递增，误触发 00:00 等闹钟
    if (timeinfo.tm_year + 1900 < 2024) return;

    if (timeinfo.tm_hour != alarmHour || timeinfo.tm_min != alarmMinute) return;

    // 当前时间匹配闹钟，检查是否已触发过（同一分钟内不重复）
    time_t nowEpoch = mktime(&timeinfo);
    if (alarmLastFiredEpoch != 0 && (nowEpoch - alarmLastFiredEpoch) < 60) return;

    // 触发闹钟
    alarmLastFiredEpoch = nowEpoch;
    Serial.printf("[ALARM] Firing! %02d:%02d\n", alarmHour, alarmMinute);

    // 如果在锁屏状态，先唤醒（恢复电源、EPD、SD）
    if (currentState == STATE_LOCKSCREEN) {
        lockScreenLowPower = false;
        setPowerMode(false);
        board_power_bsp_t *p = get_power_handle();
        if (p) { p->POWER_EPD_ON(); p->POWER_Audio_ON(); p->VBAT_POWER_ON(); }
        epaper_driver_display *drv = get_driver_handle();
        if (drv) {
            drv->EPD_Init();
            drv->EPD_Clear();
            drv->EPD_DisplayPartBaseImage();
            drv->EPD_Init_Partial();
        }
        audioInitialized = false;
        if (!sdMounted) {
            sdMounted = mountSDCard();
            if (sdMounted) scanBookshelf();
        }
    }

    // 显示闹钟响起页面
    currentState = STATE_ALARM_FIRE;
    createAlarmFirePage();
    lv_scr_load(alarmFirePage);
    // 此时 alarmFirePage 已是活动屏幕，可安全删除锁屏页面
    // （之前在 lv_scr_load 之前删除会误删活动屏幕导致崩溃）
    if (lockScreenPage) {
        lv_obj_del(lockScreenPage); lockScreenPage = NULL;
    }
    lv_refr_now(NULL);
    lvgl_port_force_full_refresh();
    lastActivityTime = millis();  // 重置活动时间，避免触发自动锁屏/关机

    // 播放闹钟音频（音量 ALARM_VOLUME，循环播放直到按键关闭）
    playAlarmSound();
}

// ========== 闹钟音频播放 ==========
// 独立于音乐索引，直接播放 /alarm.mp3，循环播放
bool hasAlarmSound() {
    return sdMounted && SD_MMC.exists(ALARM_SOUND_PATH);
}

void playAlarmSound() {
    if (!hasAlarmSound()) {
        Serial.println("[ALARM] No alarm sound file, skipping playback");
        return;
    }
    // 确保音频硬件已初始化
    ensureAudioInit();
    // 设置闹钟音量
    musicPlayer.setVolume(ALARM_VOLUME);
    // 直接播放 alarm.mp3（mp3 格式），playbackTask 会循环播放
    musicPlayer.playFile(ALARM_SOUND_PATH, true);
    Serial.println("[ALARM] Sound playback started");
}

void stopAlarmSound() {
    if (musicPlayer.isPlaying()) {
        musicPlayer.stop();
        Serial.println("[ALARM] Sound playback stopped");
    }
}

void setup() {
    Serial.begin(115200);
    delay(100);
    delay(500);

    // 深度睡眠唤醒后，BUTTON_PWR 被设置为 RTC GPIO hold 状态（见 EnterDeepSleepKeepDisplay），
    // pinMode 不会自动释放 RTC hold，需要手动调用 rtc_gpio_hold_dis + rtc_gpio_deinit
    // 才能让 digitalRead 读到正确的电平。
    // 上电复位（非 Deep Sleep 唤醒）时 rtc_gpio_hold_dis 是 no-op，无副作用。
    // 注意：rtc_gpio_hold_is_valid_gpio 在 Arduino ESP32 core 中未暴露（仅 ESP-IDF 内部使用），
    // 但只要 rtc_gpio_is_valid_gpio 为 true，rtc_gpio_hold_dis / rtc_gpio_deinit
    // 在该引脚上调用都是安全的。
    #if defined(CONFIG_RTC_GPIO_SUPPORTED) || defined(ARDUINO_ARCH_ESP32)
    if (rtc_gpio_is_valid_gpio((gpio_num_t)BUTTON_PWR)) {
        rtc_gpio_hold_dis((gpio_num_t)BUTTON_PWR);
        rtc_gpio_deinit((gpio_num_t)BUTTON_PWR);
    }
    #endif

    pinMode(BUTTON_PWR, INPUT_PULLUP);
    pinMode(BUTTON_BOOT, INPUT_PULLUP);

    btnPwr.init();
    btnBoot.init();

    // 启动硬件定时器：每 2ms 采样按键（独立于主循环，不受 EPD 阻塞影响）
    {
        const esp_timer_create_args_t args = {
            .callback = &btnTimerCb,
            .name = "btn_tick"
        };
        esp_timer_create(&args, &btnTimerHandle);
        esp_timer_start_periodic(btnTimerHandle, 2000);  // 2ms = 2000us
    }

    lvgl_port_init();
    delay(500);

    lv_obj_t *scr = lv_scr_act();
    lv_obj_clean(scr);
    lv_obj_set_style_bg_color(scr, lv_color_white(), 0);
    lv_obj_t *label = lv_label_create(scr);
    lv_obj_set_style_text_font(label, &APP_FONT, 0);
    lv_label_set_text(label, "启动中...");
    lv_obj_center(label);
    lv_refr_now(NULL);
    lvgl_port_force_full_refresh();  // 启动时强制刷新

    sdMounted = mountSDCard();
    if (sdMounted) {
        scanBookshelf();
    }

    if (sdMounted) {
        // 创建缓存根目录（如果不存在）
        if (!SD_MMC.exists("/cache")) {
            SD_MMC.mkdir("/cache");
        }
        hasScreenSaver = SD_MMC.exists("/screensaver.raw");
        // 加载 WiFi 配置（不在此处连接，进入传输模式时再连接）
        loadWiFiConfig();
        // 加载系统设置（关机时间/锁屏时间）
        loadSettings();
        // 加载闹钟配置
        loadAlarm();
    } else {
        hasScreenSaver = false;
    }

    // 音频电源和 Codec 延迟到首次进入音乐界面时初始化（避免电池供电时电流冲击）
    if (sdMounted) {
        musicPlayer.scanFolder("/music");
        loadMusicCache();
    }

    // 始终先配置时区，恢复深度睡眠期间 RTC 保存的时间
    // （configTzTime 会设置时区并启动 SNTP，即使无网络 getLocalTime 也能返回 RTC 时间）
    configTzTime("CST-8", "ntp.aliyun.com", "ntp.tencent.com", "pool.ntp.org");

    // 已配网时静默连接 WiFi 同步 NTP 时间（失败不提示，RTC 时间仍可用）
    if (wifiConfigLoaded) {
        syncTimeFromNTP(false);
    }

    createMainPage();
    lv_scr_load_anim(mainPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);

    // 启动后降频至 80MHz 节能
    setPowerMode(false);
    lastActivityTime = millis();

    // btnTimerCb 在 g_bootComplete == true 之前根本不调用 tick()，
    // 所以此处清空事件标志只是双保险（防御性兜底，正常情况下标志本就是 false）。
    btnPwr.clickPending.exchange(false);
    btnPwr.longPressPending.exchange(false);
    btnPwr.doubleClickPending.exchange(false);
    btnBoot.clickPending.exchange(false);
    btnBoot.longPressPending.exchange(false);
    btnBoot.doubleClickPending.exchange(false);

    // 主页已显示 + 按键采样已开放
    g_bootComplete = true;
}

void loop() {
    processKeyEvents();

    // 闹钟触发检测（每秒检查一次，不受锁屏/时间同步影响）
    static unsigned long lastAlarmCheck = 0;
    if (elapsed(lastAlarmCheck) >= 1000) {
        checkAlarmFire();
        lastAlarmCheck = millis();
    }

    // 音乐播放完成处理（在播放器页面时自动下一曲）
    if (currentState == STATE_MUSIC_PLAY && musicPlayer.songFinished.exchange(false)) {
        Serial.println("[MUSIC] song finished, auto next");
        musicPlayer.next();
        setPowerMode(true);
        saveMusicCache();
        updateMusicPlayPage();
    }

    // 音乐进度条定时更新（仅在播放器页面，每 500ms）
    static unsigned long lastProgressUpdate = 0;
    if (currentState == STATE_MUSIC_PLAY && musicPlayer.isPlaying()) {
        if (millis() - lastProgressUpdate >= 500) {
            updateMusicPlayPage();
            lastProgressUpdate = millis();
        }
    }

    // 主页时间显示实时更新（每秒刷新一次）
    static unsigned long lastTimeUpdate = 0;
    if (currentState == STATE_MAIN && wifiConfigLoaded) {
        if (elapsed(lastTimeUpdate) >= 1000) {
            updateMainPageTime();
            lastTimeUpdate = millis();
        }
    }

    if (currentState == STATE_LOCKSCREEN) {
        // 锁屏低功耗：关 Audio + 降 CPU（不关 VBAT 和 EPD，避免 brownout 复位）
        if (!lockScreenLowPower) {
            board_power_bsp_t *power = get_power_handle();
            if (power) {
                power->POWER_EPD_OFF();
                power->POWER_Audio_OFF();
                power->EnterLowPowerMode();
            }
            lockScreenLowPower = true;
        }
        // 闹钟启用时需要 1 秒精度检测，用短 delay；
        // 闹钟禁用时用长 delay 减少 CPU 唤醒次数，按键响应仍可接受
        delay(alarmEnabled ? 10 : 100);
    } else {
        lv_timer_handler();
        delay(1);
    }
    
    // STATE_CHAPTER_CACHING 已移除 — chapters.idx 由 reader.open() 内部 buildCache 处理
    // 章节缓存在 reader.open() 内部构建，三章文本缓存在 open() 中初始化

    if (currentState == STATE_DELETE_SUCCESS) {
        // 首次进入时在顶层显示提示
        if (!deleteSuccessPage) {
            deleteSuccessPage = lv_obj_create(lv_layer_top());
            lv_obj_set_size(deleteSuccessPage, SCREEN_WIDTH, SCREEN_HEIGHT);
            lv_obj_set_style_bg_color(deleteSuccessPage, lv_color_white(), 0);
            lv_obj_t *label = lv_label_create(deleteSuccessPage);
            lv_obj_set_style_text_font(label, &APP_FONT, 0);
            lv_obj_set_style_text_color(label, lv_color_black(), 0);
            lv_label_set_text(label, "删除成功");
            lv_obj_center(label);
            deleteSuccessStartTime = millis();
        }
        if (elapsed(deleteSuccessStartTime) >= DELETE_SUCCESS_DISPLAY_MS) {
            lv_obj_del(deleteSuccessPage);
            deleteSuccessPage = NULL;
            currentState = STATE_BOOKSHELF;
            createBookshelfPage();
            safeNavLoad(shelfPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        }
    }

    // toast 超时（书签已添加等的非阻塞提示）
    if (g_toastOverlay != NULL) {
        if (elapsed(g_toastStartTime) >= TOAST_DISPLAY_MS) {
            lv_obj_del(g_toastOverlay);
            g_toastOverlay = NULL;
        }
    }

    if (wifiAPStarted) {
        server.handleClient();
    }

    // 配网成功检测：connState 被 /wifi-status handler 设为 WCONN_SUCCESS
    if (currentState == STATE_PROVISIONING && connState == WCONN_SUCCESS) {
        // 保存配置到 SD 卡（wifiConfigSSID/wifiConfigPassword 已在 /configure-wifi handler 中设置）
        saveWiFiConfig(wifiConfigSSID, wifiConfigPassword, 0);
        wifiConfigLoaded = true;
        wifiFailCount = 0;
        wifiAPIP = connLanIP;

        // 配网成功，WiFi 已连接，同步 NTP 时间（阻塞式，失败显示 toast）
        Serial.println("[TIME] Provisioning success, starting NTP sync...");
        ntpSyncAndWait(5000);  // WiFi 已连接，直接同步

        // 切换到传输模式（保持 AP+STA 5 秒让手机读到成功消息）
        currentState = STATE_TRANSFER;
        createTransferPage();
        lv_scr_load(transferPage);
        lv_refr_now(NULL);
        lvgl_port_force_full_refresh();

        // 延迟关闭 AP：记录时间，在下面的代码中处理
        apShutdownPendingTime = millis();
        connState = WCONN_IDLE;
    }

    // 配网成功后延迟 5 秒关闭 AP（让手机有时间读到成功响应）
    if (apShutdownPendingTime > 0 && elapsed(apShutdownPendingTime) > 5000) {
        if (currentState == STATE_TRANSFER) {
            // 切换到纯 STA 模式
            WiFi.softAPdisconnect(true);
            WiFi.mode(WIFI_STA);
            wifiAPIP = WiFi.localIP().toString();
            // 更新 IP 显示
            if (transferIPLabel && lv_obj_is_valid(transferIPLabel)) {
                String ipText = String("IP: ") + wifiAPIP;
                lv_label_set_text(transferIPLabel, ipText.c_str());
            }
            Serial.printf("[WIFI] AP stopped, STA IP: %s\n", wifiAPIP.c_str());
        }
        apShutdownPendingTime = 0;
    }

    // 锁屏状态下跳过电池检测以降低功耗
    if (batteryLabel != NULL && currentState != STATE_LOCKSCREEN) {
        if (elapsed(lastBatteryUpdate) > BATTERY_UPDATE_INTERVAL) {
            updateBatteryDisplay();
            lastBatteryUpdate = millis();
        }
    }

    // 自动锁屏：仅主界面 settingsAutoLockMs 无操作后触发
    if (currentState == STATE_MAIN && hasScreenSaver && settingsAutoLockMs > 0) {
        if (elapsed(lastActivityTime) > settingsAutoLockMs) {
            currentState = STATE_LOCKSCREEN;
            lockScreenStartTime = millis();  // 记录锁屏开始时间
            loadScreenSaver();
            // 先停音乐再卸载 SD：music task 后台读取 SD，若先 end 会触发 FATFS 崩溃
            if (musicPlayer.isPlaying()) musicPlayer.stop();
            if (sdMounted) {
                SD_MMC.end();
                sdMounted = false;
            }
        }
    }

    // 自动关机：仅锁屏界面，从锁屏开始计时
    // （退出锁屏后 currentState 不再是 LOCKSCREEN，计时自然重置）
    // 闹钟启用时不自动关机，确保闹钟能在锁屏期间触发唤醒
    if (settingsAutoShutdownMs > 0 && currentState == STATE_LOCKSCREEN && !alarmEnabled) {
        if (elapsed(lockScreenStartTime) > settingsAutoShutdownMs) {
            performShutdown();
        }
    }

    // 24 小时自动重新同步 NTP（静默，失败不提示）
    if (wifiConfigLoaded && lastNtpSyncTime > 0 &&
        elapsed(lastNtpSyncTime) >= NTP_RESYNC_INTERVAL_MS &&
        currentState == STATE_MAIN) {
        syncTimeFromNTP(false);
    }
}

// ============================================================
// 按键事件分派 handler（按事件类型 + 状态分派）
// ============================================================

static void handlePwrDoubleClick() {
    switch (currentState) {
    case STATE_READER:
        if (!reader.isOpen()) break;
        saveBookmark(currentBookPath, reader.getCurrentOffset());
        if (g_toastOverlay) { lv_obj_del(g_toastOverlay); g_toastOverlay = NULL; }
        g_toastOverlay = safeOverlayCreate();
        if (g_toastOverlay) {
            lv_obj_set_size(g_toastOverlay, 120, 28);
            lv_obj_set_style_bg_color(g_toastOverlay, lv_color_white(), 0);
            lv_obj_set_style_border_width(g_toastOverlay, 1, 0);
            lv_obj_set_style_border_color(g_toastOverlay, lv_color_black(), 0);
            lv_obj_set_style_radius(g_toastOverlay, 4, 0);
            lv_obj_center(g_toastOverlay);
            lv_obj_t *tip = lv_label_create(g_toastOverlay);
            if (tip) {
                lv_obj_set_style_text_font(tip, &APP_FONT, 0);
                lv_obj_set_style_text_color(tip, lv_color_black(), 0);
                lv_label_set_text(tip, "书签已添加");
                lv_obj_center(tip);
            }
            g_toastStartTime = millis();
        }
        break;
    case STATE_MAIN:
    case STATE_HELP:
        helpCurrentPage = 0;
        currentState = STATE_HELP;
        createHelpPage();
        safeNavLoad(helpPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        break;
    default: break;
    }
}

static void handlePwrShortPress() {
    Serial.printf("[BTN] PWR short, state=%d\n", currentState);
    switch (currentState) {
    case STATE_ALARM_FIRE:
        // 任意按键关闭闹钟，返回主页
        stopAlarmSound();
        currentState = STATE_MAIN;
        createMainPage();
        safeNavLoad(mainPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        lv_refr_now(NULL);
        lvgl_port_force_full_refresh();
        break;
    case STATE_HELP:
        if (helpTotalPages > 0 && helpCurrentPage < helpTotalPages - 1) {
            helpCurrentPage++;
            createHelpPage();
            lv_refr_now(NULL);
            lvgl_port_force_full_refresh();
            safeNavLoad(helpPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        } else {
            currentState = STATE_MAIN;
            createMainPage();
            lv_refr_now(NULL);
            lvgl_port_force_full_refresh();
            safeNavLoad(mainPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
            if (helpPage && lv_scr_act() != helpPage) { lv_obj_del(helpPage); helpPage = NULL; }
        }
        break;
    case STATE_LOCKSCREEN:
        currentState = STATE_MAIN;
        // 恢复供电和 CPU 频率
        lockScreenLowPower = false;
        setPowerMode(false);
        {
            board_power_bsp_t *p = get_power_handle();
            if (p) { p->POWER_EPD_ON(); p->POWER_Audio_ON(); p->VBAT_POWER_ON(); }
            // 锁屏期间 EPD 电源被切断（POWER_EPD_OFF），SSD1681 控制器内部状态
            // （LUT、RAM、配置寄存器）全部丢失。仅恢复供电不够，必须重新执行
            // EPD_Init() + EPD_Init_Partial() 恢复 LUT 和控制器配置，
            // 否则后续 EPD_DisplayPart() 刷新会白屏（数据写入未配置的控制器）
            epaper_driver_display *drv = get_driver_handle();
            if (drv) {
                // EPD 断电后 SSD1681 的 Base Image RAM（0x26）丢失，
                // 必须重新写入 Base Image，否则首次局部刷新会与屏保画面比较产生残影
                drv->EPD_Init();
                drv->EPD_Clear();
                drv->EPD_DisplayPartBaseImage();
                drv->EPD_Init_Partial();
            }
        audioInitialized = false;  // 音频电源刚恢复，需要重新初始化
        }
        if (!sdMounted) {
            sdMounted = mountSDCard();
            if (sdMounted) scanBookshelf();
        }
        createMainPage();
        safeNavLoad(mainPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        if (lockScreenPage && lv_scr_act() != lockScreenPage) {
            lv_obj_del(lockScreenPage); lockScreenPage = NULL;
        }
        lv_refr_now(NULL);
        lvgl_port_force_full_refresh();
        break;
    case STATE_MAIN:
        currentState = STATE_SELECT;
        selectIndex = 0;
        createSelectPage();
        safeNavLoad(selectPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        break;
    case STATE_SELECT:
        selectIndex = (selectIndex + 1) % SELECT_ITEM_COUNT;
        updateSelectHighlight();
        break;
    case STATE_SETTINGS:
        // PWR 短按：向下选择
        settingsSelectedIndex = (settingsSelectedIndex + 1) % SETTINGS_ITEM_COUNT;
        updateSettingsHighlight();
        break;
    case STATE_ALARM:
        // PWR 短按：向下选择
        alarmSelectedIndex = (alarmSelectedIndex + 1) % ALARM_ITEM_COUNT;
        updateAlarmHighlight();
        break;
    case STATE_MUSIC_MAIN:
        // PWR 短按：切换选择
        musicMainSelected = 1 - musicMainSelected;
        updateMusicMainHighlight();
        break;
    case STATE_MUSIC_LIST:
        // PWR 短按：切换选中
        if (musicPlayer.getCount() > 0) {
            musicListSelected = (musicListSelected + 1) % musicPlayer.getCount();
            updateMusicListHighlight();
        }
        break;
    case STATE_MUSIC_PLAY:
        // PWR 短按：暂停/继续/重新播放
        Serial.printf("[MUSIC] PWR short: playing=%d paused=%d idx=%d\n",
            musicPlayer.isPlaying(), musicPlayer.isPaused(), musicPlayer.getCurrentIndex());
        if (musicPlayer.isPlaying() && !musicPlayer.isPaused()) {
            Serial.println("[MUSIC] pausing");
            musicPlayer.pause();
            setPowerMode(false);
        } else {
            // 暂停状态或未播放，尝试恢复/开始播放
            int idx = musicPlayer.getCurrentIndex();
            if (idx < 0 && musicPlayer.getCount() > 0) idx = 0;
            if (idx >= 0) {
                if (musicPlayer.isPaused()) {
                    Serial.println("[MUSIC] resuming");
                    musicPlayer.resume();
                } else {
                    Serial.println("[MUSIC] starting play");
                    musicPlayer.play(idx);
                }
                setPowerMode(true);
            }
        }
        saveMusicCache();
        updateMusicPlayPage();
        break;
    case STATE_MUSIC_SETTINGS:
        // PWR 短按：向下切换焦点
        musicSettingsFocus = (musicSettingsFocus + 1) % SETTINGS_COUNT;
        updateMusicSettingsHighlight();
        break;
    case STATE_BOOKSHELF:
        if (!bookList.empty()) {
            int oldIndex = selectedBookIndex;
            selectedBookIndex = (selectedBookIndex + 1) % bookList.size();
            updateBookshelfSelection(oldIndex, selectedBookIndex);
            if (selectedBookIndex < (int)bookItemLabels.size())
                lv_obj_scroll_to_view(bookItemLabels[selectedBookIndex], LV_ANIM_OFF);
        }
        break;
    case STATE_READER:
        if (reader.nextPage()) {
            displayCurrentPage();
            lv_refr_now(NULL);
            lvgl_port_force_full_refresh();
        }
        break;
    case STATE_MENU:
        menuSelectedIndex = (menuSelectedIndex + 1) % MENU_OPTION_COUNT;
        updateMenuSelection();
        break;
    case STATE_BOOKMARK:
        if (!bookmarkList.empty()) {
            if (selectedBookmarkIndex < 0 || selectedBookmarkIndex >= (int)bookmarkList.size())
                selectedBookmarkIndex = 0;
            int oldIndex = selectedBookmarkIndex;
            selectedBookmarkIndex = (selectedBookmarkIndex + 1) % bookmarkList.size();
            updateBookmarkSelection(oldIndex, selectedBookmarkIndex);
            if (selectedBookmarkIndex < (int)bookmarkItemLabels.size())
                lv_obj_scroll_to_view(bookmarkItemLabels[selectedBookmarkIndex], LV_ANIM_OFF);
        }
        break;
    case STATE_CHAPTER_GROUP: {
        int groups = (totalChapterCount + CHAPTERS_PER_GROUP - 1) / CHAPTERS_PER_GROUP;
        if (groups < 1) groups = 1;
        chapterGroupSelectedItem = (chapterGroupSelectedItem + 1) % groups;
        chapterGroupIndex = chapterGroupSelectedItem;
        if (!updateChapterGroupHighlight()) lv_refr_now(NULL);
        break;
    }
    case STATE_CHAPTER_SELECT:
        if (chapterSelectCount > 0) {
            chapterSelectSelected = (chapterSelectSelected + 1) % (int)chapterSelectCount;
            if (!updateChapterSelectHighlight()) lv_refr_now(NULL);
        }
        break;
    default: break;
    }
}

static void handlePwrLongPress() {
    Serial.printf("[BTN] PWR long, state=%d\n", currentState);
    switch (currentState) {
    case STATE_ALARM_FIRE:
        // 任意按键关闭闹钟，返回主页
        stopAlarmSound();
        currentState = STATE_MAIN;
        createMainPage();
        safeNavLoad(mainPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        lv_refr_now(NULL);
        lvgl_port_force_full_refresh();
        break;
    case STATE_MAIN: {
        performShutdown();
        break;
    }
    case STATE_PROVISIONING:
    case STATE_TRANSFER: {
        // WiFi 页面长按 PWR 关机：先关 WiFi 再走统一关机流程
        stopWiFiMode();
        setPowerMode(false);
        performShutdown();
        break;
    }
    case STATE_SELECT:
        if (selectIndex == 0) {
            // 阅读 → 进入书架
            currentState = STATE_BOOKSHELF;
            selectedBookIndex = 0;
            createBookshelfPage();
            safeNavLoad(shelfPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        } else if (selectIndex == 1) {
            // 音乐 → 直接进入音乐列表
            ensureAudioInit();
            currentState = STATE_MUSIC_LIST;
            musicPlayer.scanFolder("/music");
            loadMusicCache();
            createMusicListPage();
            safeNavLoad(musicListPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        } else {
            // 设置 → 进入设置页面（关机/锁屏/同步时间/WiFi传输/闹钟）
            currentState = STATE_SETTINGS;
            settingsSelectedIndex = 0;
            createSettingsPage();
            safeNavLoad(settingsPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        }
        break;
    case STATE_SETTINGS:
        // PWR 长按：确认
        if (settingsSelectedIndex == 0) {
            // 关机时间：循环到下一个选项
            cycleShutdownOption();
            saveSettings();
            updateSettingsDisplay();
        } else if (settingsSelectedIndex == 1) {
            // 锁屏时间：循环到下一个选项
            cycleLockOption();
            saveSettings();
            updateSettingsDisplay();
        } else if (settingsSelectedIndex == 2) {
            // 同步时间：主动触发 NTP 同步（显示结果）
            syncTimeFromNTP(true);
        } else if (settingsSelectedIndex == 3) {
            // WiFi传输：已配网→连接WiFi进入传输页面，未配网→提示去配网
            if (wifiConfigLoaded) {
                setPowerMode(true);
                // 显示连接中页面
                lv_obj_t *connPage = lv_obj_create(NULL);
                lv_obj_set_size(connPage, SCREEN_WIDTH, SCREEN_HEIGHT);
                lv_obj_set_style_bg_color(connPage, lv_color_white(), 0);
                lv_obj_t *connTitle = lv_label_create(connPage);
                lv_obj_set_style_text_font(connTitle, &APP_FONT, 0);
                lv_obj_set_style_text_color(connTitle, lv_color_black(), 0);
                lv_label_set_text(connTitle, "WiFi \u8fde\u63a5\u4e2d");
                lv_obj_align(connTitle, LV_ALIGN_TOP_MID, 0, 5);
                lv_obj_t *connSep = lv_obj_create(connPage);
                lv_obj_set_size(connSep, SEPARATOR_W, SEPARATOR_H);
                lv_obj_set_style_bg_color(connSep, lv_color_black(), 0);
                lv_obj_set_style_border_width(connSep, 0, 0);
                lv_obj_align(connSep, LV_ALIGN_TOP_MID, 0, SEPARATOR_Y);
                lv_obj_t *connSSID = lv_label_create(connPage);
                lv_obj_set_style_text_font(connSSID, &APP_FONT, 0);
                lv_obj_set_style_text_color(connSSID, lv_color_black(), 0);
                lv_label_set_text(connSSID, wifiConfigSSID.c_str());
                lv_obj_align(connSSID, LV_ALIGN_CENTER, 0, -10);
                lv_obj_t *connWait = lv_label_create(connPage);
                lv_obj_set_style_text_font(connWait, &APP_FONT, 0);
                lv_obj_set_style_text_color(connWait, lv_color_black(), 0);
                lv_label_set_text(connWait, "\u8bf7\u7a0d\u5019...");
                lv_obj_align(connWait, LV_ALIGN_CENTER, 0, 15);
                lv_scr_load(connPage);
                lv_refr_now(NULL);
                lvgl_port_force_full_refresh();

                // 阻塞式连接（最长 15 秒）
                int connResult = tryConnectSTA(wifiConfigSSID, wifiConfigPassword, WIFI_CONNECT_TIMEOUT_MS);
                if (connResult == 0) {
                    // 连接成功：进入传输模式
                    wifiAPIP = WiFi.localIP().toString();
                    wifiFailCount = 0;
                    saveWiFiConfig(wifiConfigSSID, wifiConfigPassword, 0);

                    // WiFi 已连接，同步 NTP 时间（阻塞式）
                    Serial.println("[TIME] Transfer mode WiFi connected, starting NTP sync...");
                    ntpSyncAndWait(5000);

                    currentState = STATE_TRANSFER;
                    startTransferMode();
                    createTransferPage();
                    lv_scr_load(transferPage);
                    lv_refr_now(NULL);
                    lvgl_port_force_full_refresh();
                    lv_obj_del(connPage);
                } else {
                    // 连接失败
                    bool isPasswordError = (connResult == 1);
                    wifiFailCount++;
                    saveWiFiConfig(wifiConfigSSID, wifiConfigPassword, wifiFailCount);
                    WiFi.disconnect(true);

                    // 密码错误或连续失败 3 次：直接清空配置进入配网模式
                    if (isPasswordError || wifiFailCount >= 3) {
                        const char* reason = isPasswordError
                            ? "WiFi \u5bc6\u7801\u9519\u8bef\uff0c\u8bf7\u91cd\u65b0\u914d\u7f51"
                            : "WiFi \u8fde\u63a5\u5931\u8d25 3 \u6b21\uff0c\u8bf7\u91cd\u65b0\u914d\u7f51";
                        Serial.printf("[WIFI] Entering provisioning: %s\n", reason);
                        clearWiFiConfig();
                        currentState = STATE_PROVISIONING;
                        startProvisioningMode();
                        createProvisioningPage();
                        lv_scr_load(provisioningPage);
                        lv_obj_del(connPage);
                        lv_refr_now(NULL);
                        lvgl_port_force_full_refresh();
                        // toast 提示具体原因
                        if (g_toastOverlay) { lv_obj_del(g_toastOverlay); g_toastOverlay = NULL; }
                        g_toastOverlay = safeOverlayCreate();
                        if (g_toastOverlay) {
                            int boxW = isPasswordError ? 180 : 190;
                            lv_obj_set_size(g_toastOverlay, boxW, 40);
                            lv_obj_set_style_bg_color(g_toastOverlay, lv_color_white(), 0);
                            lv_obj_set_style_border_width(g_toastOverlay, 1, 0);
                            lv_obj_set_style_border_color(g_toastOverlay, lv_color_black(), 0);
                            lv_obj_set_style_radius(g_toastOverlay, 4, 0);
                            lv_obj_center(g_toastOverlay);
                            lv_obj_t *tip = lv_label_create(g_toastOverlay);
                            if (tip) {
                                lv_obj_set_style_text_font(tip, &APP_FONT, 0);
                                lv_obj_set_style_text_color(tip, lv_color_black(), 0);
                                lv_label_set_text(tip, reason);
                                lv_obj_center(tip);
                            }
                            g_toastStartTime = millis();
                        }
                    } else {
                        // 非密码错误且未达 3 次：返回设置页，显示失败计数
                        createSettingsPage();
                        lv_obj_del(connPage);
                        safeNavLoad(settingsPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
                        if (g_toastOverlay) { lv_obj_del(g_toastOverlay); g_toastOverlay = NULL; }
                        g_toastOverlay = safeOverlayCreate();
                        if (g_toastOverlay) {
                            lv_obj_set_size(g_toastOverlay, 160, 40);
                            lv_obj_set_style_bg_color(g_toastOverlay, lv_color_white(), 0);
                            lv_obj_set_style_border_width(g_toastOverlay, 1, 0);
                            lv_obj_set_style_border_color(g_toastOverlay, lv_color_black(), 0);
                            lv_obj_set_style_radius(g_toastOverlay, 4, 0);
                            lv_obj_center(g_toastOverlay);
                            lv_obj_t *tip = lv_label_create(g_toastOverlay);
                            if (tip) {
                                lv_obj_set_style_text_font(tip, &APP_FONT, 0);
                                lv_obj_set_style_text_color(tip, lv_color_black(), 0);
                                String failMsg = "WiFi \u8fde\u63a5\u5931\u8d25 (" + String(wifiFailCount) + "/3)";
                                lv_label_set_text(tip, failMsg.c_str());
                                lv_obj_center(tip);
                            }
                            g_toastStartTime = millis();
                        }
                    }
                }
            } else {
                // 未配网：直接进入配网模式（WiFi传输需要先配网）
                setPowerMode(true);
                currentState = STATE_PROVISIONING;
                startProvisioningMode();
                createProvisioningPage();
                lv_scr_load(provisioningPage);
                lv_refr_now(NULL);
                lvgl_port_force_full_refresh();
            }
        } else if (settingsSelectedIndex == 4) {
            // 闹钟 → 进入闹钟设置页面
            currentState = STATE_ALARM;
            alarmSelectedIndex = 0;
            createAlarmPage();
            safeNavLoad(alarmPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        }
        break;
    case STATE_ALARM:
        // PWR 长按：确认
        if (alarmSelectedIndex == 0) {
            // 开关：切换开/关
            alarmEnabled = !alarmEnabled;
        } else if (alarmSelectedIndex == 1) {
            // 时：循环 0-23
            alarmHour = (alarmHour + 1) % 24;
        } else if (alarmSelectedIndex == 2) {
            // 分：循环 0-59
            alarmMinute = (alarmMinute + 1) % 60;
        }
        saveAlarm();
        updateAlarmDisplay();
        break;
    case STATE_MUSIC_MAIN:
        // PWR 长按：进入选中的选项
        if (musicMainSelected == 0) {
            // 正在播放 → 进入播放器页面
            currentState = STATE_MUSIC_PLAY;
            createMusicPlayPage();
            safeNavLoad(musicPlayPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        } else {
            // 全部音乐 → 进入列表
            currentState = STATE_MUSIC_LIST;
            createMusicListPage();
            safeNavLoad(musicListPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        }
        break;
    case STATE_MUSIC_LIST:
        // PWR 长按：播放选中曲目，进入播放器页面
        if (musicPlayer.getCount() > 0 &&
            musicListSelected >= 0 && musicListSelected < musicPlayer.getCount()) {
            musicPlayer.play(musicListSelected);
            setPowerMode(true);
            saveMusicCache();
            currentState = STATE_MUSIC_PLAY;
            createMusicPlayPage();
            safeNavLoad(musicPlayPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        }
        break;
    case STATE_MUSIC_PLAY:
        // PWR 长按：进入设置
        currentState = STATE_MUSIC_SETTINGS;
        createMusicSettingsPage();
        safeNavLoad(musicSettingsPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        break;
    case STATE_MUSIC_SETTINGS:
        // PWR 长按：确认（音量特殊处理：不重建页面，只更新文字）
        if (musicSettingsFocus == 0) {
            // 切换播放模式
            PlayMode mode = musicPlayer.getPlayMode();
            mode = (PlayMode)((mode + 1) % 3);
            musicPlayer.setPlayMode(mode);
            saveMusicCache();
            updateMusicSettingsText();
        } else if (musicSettingsFocus == 1) {
            // 音量 +VOLUME_STEP（不重建页面，光标不跳走）
            uint8_t vol = musicPlayer.getVolume();
            if (vol <= VOLUME_MAX - VOLUME_STEP) vol += VOLUME_STEP; else vol = VOLUME_MAX;
            musicPlayer.setVolume(vol);
            saveMusicCache();
            updateMusicSettingsText();
        } else if (musicSettingsFocus == 2) {
            // 返回播放器
            currentState = STATE_MUSIC_PLAY;
            createMusicPlayPage();
            safeNavLoad(musicPlayPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        } else if (musicSettingsFocus == 3) {
            // 退出播放 → 返回音乐列表
            musicPlayer.stop();
            setPowerMode(false);
            saveMusicCache();
            currentState = STATE_MUSIC_LIST;
            createMusicListPage();
            safeNavLoad(musicListPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        }
        break;
    case STATE_BOOKSHELF:
        if (bookList.empty()) {
            currentState = STATE_MAIN;
            createMainPage();
            safeNavLoad(mainPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
            break;
        }
        if (selectedBookIndex >= (int)bookList.size()) selectedBookIndex = (int)bookList.size() - 1;
        if (selectedBookIndex < 0) selectedBookIndex = 0;
        {
            String bookPath = bookList[selectedBookIndex].path;
            String bookName = bookList[selectedBookIndex].name;
            Serial.printf("[BOOK] === open bookshelf entry ===\n");
            Serial.printf("[BOOK] idx=%d name='%s' len=%d\n", selectedBookIndex, bookName.c_str(), bookName.length());
            Serial.printf("[BOOK] path='%s' len=%d\n", bookPath.c_str(), bookPath.length());
            Serial.printf("[BOOK] SD.exists(path)=%d\n", SD_MMC.exists(bookPath));
            Serial.printf("[BOOK] freeHeap=%u freePsram=%u\n", ESP.getFreeHeap(), ESP.getFreePsram());
            if (g_loadingTip) { lv_obj_del(g_loadingTip); g_loadingTip = NULL; }
            bool needBuild = !SD_MMC.exists(ChapterManager::deriveCachePath(bookPath));
            Serial.printf("[BOOK] needBuild=%d\n", needBuild);
            bool opened;
            if (needBuild) {
                g_loadingTip = safeOverlayCreate();
                lv_obj_t *pctLabel = NULL;
                lv_obj_t *barLabel = NULL;
                if (g_loadingTip) {
                    lv_obj_set_size(g_loadingTip, SCREEN_WIDTH, SCREEN_HEIGHT);
                    lv_obj_set_style_bg_color(g_loadingTip, lv_color_white(), 0);
                    lv_obj_set_style_pad_all(g_loadingTip, 5, 0);
                    lv_obj_t *title = lv_label_create(g_loadingTip);
                    lv_obj_set_style_text_font(title, &APP_FONT, 0);
                    lv_obj_set_style_text_color(title, lv_color_black(), 0);
                    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
                    lv_label_set_text_fmt(title, "正在打开...\n%s", bookName.c_str());
                    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 15);
                    lv_obj_t *desc = lv_label_create(g_loadingTip);
                    lv_obj_set_style_text_font(desc, &APP_FONT, 0);
                    lv_obj_set_style_text_color(desc, lv_color_black(), 0);
                    lv_label_set_text(desc, "首次打开，正在扫描章节");
                    lv_obj_align(desc, LV_ALIGN_TOP_MID, 0, 70);
                    pctLabel = lv_label_create(g_loadingTip);
                    lv_obj_set_style_text_font(pctLabel, &APP_FONT, 0);
                    lv_obj_set_style_text_color(pctLabel, lv_color_black(), 0);
                    lv_label_set_text(pctLabel, "0%");
                    lv_obj_align(pctLabel, LV_ALIGN_TOP_MID, 0, 110);
                    barLabel = lv_label_create(g_loadingTip);
                    lv_obj_set_style_text_font(barLabel, &APP_FONT, 0);
                    lv_obj_set_style_text_color(barLabel, lv_color_black(), 0);
                    lv_label_set_text(barLabel, "[          ]");
                    lv_obj_align(barLabel, LV_ALIGN_TOP_MID, 0, 140);
                    lv_refr_now(NULL);
                    lvgl_port_force_full_refresh();
                }
                setPowerMode(true);
                g_busyBuilding = true;
                opened = reader.open(bookPath, &APP_FONT,
                                SCREEN_WIDTH, SCREEN_HEIGHT,
                                LEFT_MARGIN, RIGHT_MARGIN, TOP_MARGIN, BOTTOM_MARGIN,
                                [pctLabel, barLabel](int done, int total) {
                                    if (!pctLabel || !barLabel) return;
                                    if (!lv_obj_is_valid(pctLabel) || !lv_obj_is_valid(barLabel)) return;
                                    int percent = 0;
                                    if (total > 0) percent = (int)((int64_t)done * 100 / total);
                                    if (percent > 100) percent = 100;
                                    lv_label_set_text_fmt(pctLabel, "%d%%", percent);
                                    const int barLen = 10;
                                    int filled = (percent * barLen) / 100;
                                    String barStr = "[";
                                    for (int i = 0; i < barLen; i++) barStr += (i < filled) ? '#' : ' ';
                                    barStr += "]";
                                    lv_label_set_text(barLabel, barStr.c_str());
                                    lv_refr_now(NULL);
                                });
            } else {
                g_loadingTip = safeOverlayCreate();
                if (g_loadingTip) {
                    lv_obj_set_size(g_loadingTip, SCREEN_WIDTH, SCREEN_HEIGHT);
                    lv_obj_set_style_bg_color(g_loadingTip, lv_color_white(), 0);
                    lv_obj_t *lbl = lv_label_create(g_loadingTip);
                    lv_obj_set_style_text_font(lbl, &APP_FONT, 0);
                    lv_obj_set_style_text_color(lbl, lv_color_black(), 0);
                    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
                    lv_label_set_text_fmt(lbl, "正在打开...\n%s", bookName.c_str());
                    lv_obj_center(lbl);
                    lv_refr_now(NULL);
                }
                setPowerMode(true);
                g_busyBuilding = true;
                opened = reader.open(bookPath, &APP_FONT,
                                SCREEN_WIDTH, SCREEN_HEIGHT,
                                LEFT_MARGIN, RIGHT_MARGIN, TOP_MARGIN, BOTTOM_MARGIN);
            }
            g_busyBuilding = false;
            setPowerMode(false);
            Serial.printf("[BOOK] reader.open returned=%d\n", opened);
            Serial.printf("[BOOK] after open freeHeap=%u freePsram=%u\n", ESP.getFreeHeap(), ESP.getFreePsram());
            if (opened) {
                currentBookPath = bookPath;
                currentBookName = bookName;
                currentState = STATE_READER;
                Serial.printf("[BOOK] createReaderPage...\n");
                createReaderPage();
                Serial.printf("[BOOK] displayCurrentPage...\n");
                displayCurrentPage();
                Serial.printf("[BOOK] safeNavLoad...\n");
                safeNavLoad(readerPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
                Serial.printf("[BOOK] cleanup loadingTip...\n");
                if (g_loadingTip) { lv_obj_del(g_loadingTip); g_loadingTip = NULL; }
                lv_refr_now(NULL);
                lvgl_port_force_full_refresh();
                Serial.printf("[BOOK] open flow DONE\n");
            } else {
                Serial.printf("[BOOK] open FAILED -> back to shelf\n");
                if (g_loadingTip) { lv_obj_del(g_loadingTip); g_loadingTip = NULL; }
                currentState = STATE_BOOKSHELF;
                createBookshelfPage();
                safeNavLoad(shelfPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
            }
        }
        break;
    case STATE_READER:
        currentState = STATE_MENU;
        if (selectedBookIndex >= (int)bookList.size() || selectedBookIndex < 0) selectedBookIndex = 0;
        currentBookName = (selectedBookIndex < (int)bookList.size()) ? bookList[selectedBookIndex].name : "";
        currentBookPath = (selectedBookIndex < (int)bookList.size()) ? bookList[selectedBookIndex].path : "";
        createMenuPage();
        safeNavLoad(menuPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        break;
    case STATE_MENU:
        switch (menuSelectedIndex) {
        case 0:
            if (reader.isOpen()) {
                cleanupChapterGroupPage();
                cleanupChapterSelectPage();
                totalChapterCount = reader.chapterMgr.getCount();
                uint32_t curCh = reader.getCurrentChapterIndex();
                chapterGroupIndex = (int)(curCh / CHAPTERS_PER_GROUP);
                chapterGroupSelectedItem = chapterGroupIndex;
                int groups = (totalChapterCount + CHAPTERS_PER_GROUP - 1) / CHAPTERS_PER_GROUP;
                if (groups < 1) groups = 1;
                if (chapterGroupIndex >= groups) chapterGroupIndex = groups - 1;
                if (chapterGroupSelectedItem >= groups) chapterGroupSelectedItem = groups - 1;
                chapterSelectSelected = (int)(curCh % CHAPTERS_PER_GROUP);
                currentState = STATE_CHAPTER_GROUP;
                createChapterGroupPage();
                safeNavLoad(chapterGroupPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
            }
            break;
        case 1:
            loadBookmarks(currentBookPath);
            selectedBookmarkIndex = 0;
            currentState = STATE_BOOKMARK;
            createBookmarkPage();
            safeNavLoad(bookmarkPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
            break;
        case 2: {
            bool deleted = false;
            reader.close();
            if (SD_MMC.remove(currentBookPath)) {
                Reader::removeCacheByBookPath(currentBookPath);
                removeBookmarkFile(currentBookPath);
                scanBookshelf();
                deleted = true;
            }
            if (deleted) {
                currentState = STATE_DELETE_SUCCESS;
            } else {
                currentState = STATE_BOOKSHELF;
                createBookshelfPage();
                safeNavLoad(shelfPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
            }
            break;
        }
        default: break;
        }
        break;
    case STATE_BOOKMARK:
        if (!bookmarkList.empty() && selectedBookmarkIndex < (int)bookmarkList.size()) {
            uint32_t off = bookmarkList[selectedBookmarkIndex];
            if (reader.isOpen() && reader.jumpToOffset(off)) {
                currentState = STATE_READER;
                createReaderPage();
                displayCurrentPage();
                lv_refr_now(NULL);
                lvgl_port_force_full_refresh();
                safeNavLoad(readerPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
            }
        }
        break;
    case STATE_CHAPTER_GROUP:
        if (!reader.chapterMgr.isPSRAMLoaded()) reader.chapterMgr.loadToPSRAM();
        currentState = STATE_CHAPTER_SELECT;
        createChapterSelectPage();
        safeNavLoad(chapterSelectPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        break;
    case STATE_CHAPTER_SELECT:
        if (chapterSelectCount > 0 && chapterSelectSelected >= 0
            && (uint32_t)chapterSelectSelected < chapterSelectCount) {
            uint32_t targetIdx = chapterSelectStart + (uint32_t)chapterSelectSelected;
            lv_obj_t *jumpOverlay = lv_obj_create(lv_layer_top());
            lv_obj_set_size(jumpOverlay, SCREEN_WIDTH, SCREEN_HEIGHT);
            lv_obj_set_style_bg_color(jumpOverlay, lv_color_white(), 0);
            lv_obj_t *jumpLbl = lv_label_create(jumpOverlay);
            lv_obj_set_style_text_font(jumpLbl, &APP_FONT, 0);
            lv_obj_set_style_text_color(jumpLbl, lv_color_black(), 0);
            lv_label_set_text(jumpLbl, "正在跳转...");
            lv_obj_center(jumpLbl);
            lv_refr_now(NULL);
            lvgl_port_force_full_refresh();
            if (reader.jumpToChapter(targetIdx)) {
                currentState = STATE_READER;
                createReaderPage();
                displayCurrentPage();
                safeNavLoad(readerPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
                lv_obj_del(jumpOverlay);
                lv_refr_now(NULL);
                lvgl_port_force_full_refresh();
                cleanupChapterGroupPage();
                cleanupChapterSelectPage();
            } else {
                lv_obj_del(jumpOverlay);
            }
        }
        break;
    default: break;
    }
}

static void handleBootDoubleClick() {
    switch (currentState) {
    case STATE_BOOKMARK:
        if (!bookmarkList.empty() && selectedBookmarkIndex >= 0
            && selectedBookmarkIndex < (int)bookmarkList.size()) {
            deleteBookmark(currentBookPath, selectedBookmarkIndex);
            if (selectedBookmarkIndex >= (int)bookmarkList.size()) {
                if ((int)bookmarkList.size() > 0) selectedBookmarkIndex = (int)bookmarkList.size() - 1;
                else selectedBookmarkIndex = 0;
            }
            createBookmarkPage();
            safeNavLoad(bookmarkPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
            lv_refr_now(NULL);
        }
        break;
    default: break;
    }
}

static void handleBootShortPress() {
    Serial.printf("[BTN] BOOT short, state=%d\n", currentState);
    switch (currentState) {
    case STATE_ALARM_FIRE:
        // 任意按键关闭闹钟，返回主页
        stopAlarmSound();
        currentState = STATE_MAIN;
        createMainPage();
        safeNavLoad(mainPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        lv_refr_now(NULL);
        lvgl_port_force_full_refresh();
        break;
    case STATE_MAIN:
        if (hasScreenSaver) {
            currentState = STATE_LOCKSCREEN;
            loadScreenSaver();
            lv_refr_now(NULL);
            lvgl_port_force_full_refresh();
            // 先停音乐再卸载 SD：music task 后台读取 SD，若先 end 会触发 FATFS 崩溃
            if (musicPlayer.isPlaying()) musicPlayer.stop();
            if (sdMounted) { SD_MMC.end(); sdMounted = false; }
        }
        break;
    case STATE_SELECT:
        // BOOT 短按：向上选择
        selectIndex = (selectIndex + SELECT_ITEM_COUNT - 1) % SELECT_ITEM_COUNT;
        updateSelectHighlight();
        break;
    case STATE_SETTINGS:
        // BOOT 短按：向上选择
        settingsSelectedIndex = (settingsSelectedIndex + SETTINGS_ITEM_COUNT - 1) % SETTINGS_ITEM_COUNT;
        updateSettingsHighlight();
        break;
    case STATE_ALARM:
        // BOOT 短按：向上选择
        alarmSelectedIndex = (alarmSelectedIndex + ALARM_ITEM_COUNT - 1) % ALARM_ITEM_COUNT;
        updateAlarmHighlight();
        break;
    case STATE_MUSIC_MAIN:
        // BOOT 短按：返回选择页
        currentState = STATE_SELECT;
        createSelectPage();
        safeNavLoad(selectPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        break;
    case STATE_MUSIC_LIST:
        // BOOT 短按：切换选中（同 PWR 短按）
        if (musicPlayer.getCount() > 0) {
            musicListSelected = (musicListSelected + 1) % musicPlayer.getCount();
            updateMusicListHighlight();
        }
        break;
    case STATE_MUSIC_PLAY:
        // BOOT 短按：下一曲
        musicPlayer.next();
        setPowerMode(true);
        saveMusicCache();
        updateMusicPlayPage();
        break;
    case STATE_MUSIC_SETTINGS:
        // BOOT 短按：向上切换焦点
        musicSettingsFocus = (musicSettingsFocus + SETTINGS_COUNT - 1) % SETTINGS_COUNT;
        updateMusicSettingsHighlight();
        break;
    case STATE_BOOKSHELF:
        // BOOT 短按：向上选择（与 PWR 短按向下对应）
        if (!bookList.empty()) {
            int oldIndex = selectedBookIndex;
            selectedBookIndex = (selectedBookIndex == 0)
                ? ((int)bookList.size() - 1) : (selectedBookIndex - 1);
            updateBookshelfSelection(oldIndex, selectedBookIndex);
            if (selectedBookIndex < (int)bookItemLabels.size())
                lv_obj_scroll_to_view(bookItemLabels[selectedBookIndex], LV_ANIM_OFF);
        }
        break;
    case STATE_READER:
        if (reader.prevPage()) {
            displayCurrentPage();
            lv_refr_now(NULL);
            lvgl_port_force_full_refresh();
        }
        break;
    case STATE_MENU:
        menuSelectedIndex = (menuSelectedIndex == 0) ? (MENU_OPTION_COUNT - 1) : menuSelectedIndex - 1;
        updateMenuSelection();
        break;
    case STATE_BOOKMARK:
        if (!bookmarkList.empty()) {
            if (selectedBookmarkIndex < 0 || selectedBookmarkIndex >= (int)bookmarkList.size())
                selectedBookmarkIndex = 0;
            int oldIndex = selectedBookmarkIndex;
            selectedBookmarkIndex = (selectedBookmarkIndex == 0)
                ? ((int)bookmarkList.size() - 1) : (selectedBookmarkIndex - 1);
            updateBookmarkSelection(oldIndex, selectedBookmarkIndex);
            if (selectedBookmarkIndex < (int)bookmarkItemLabels.size())
                lv_obj_scroll_to_view(bookmarkItemLabels[selectedBookmarkIndex], LV_ANIM_OFF);
        }
        break;
    case STATE_CHAPTER_GROUP: {
        int groups = (totalChapterCount + CHAPTERS_PER_GROUP - 1) / CHAPTERS_PER_GROUP;
        if (groups < 1) groups = 1;
        chapterGroupSelectedItem = (chapterGroupSelectedItem == 0)
            ? (groups - 1) : (chapterGroupSelectedItem - 1);
        chapterGroupIndex = chapterGroupSelectedItem;
        if (!updateChapterGroupHighlight()) lv_refr_now(NULL);
        break;
    }
    case STATE_CHAPTER_SELECT:
        if (chapterSelectCount > 0) {
            chapterSelectSelected = (chapterSelectSelected == 0)
                ? ((int)chapterSelectCount - 1) : (chapterSelectSelected - 1);
            if (!updateChapterSelectHighlight()) lv_refr_now(NULL);
        }
        break;
    default: break;
    }
}

static void handleBootLongPress() {
    Serial.printf("[BTN] BOOT long, state=%d\n", currentState);
    switch (currentState) {
    case STATE_ALARM_FIRE:
        // 任意按键关闭闹钟，返回主页
        stopAlarmSound();
        currentState = STATE_MAIN;
        createMainPage();
        safeNavLoad(mainPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        lv_refr_now(NULL);
        lvgl_port_force_full_refresh();
        break;
    case STATE_READER:
        reader.close();
        currentState = STATE_BOOKSHELF;
        createBookshelfPage();
        safeNavLoad(shelfPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        break;
    case STATE_MENU:
        currentState = STATE_READER;
        safeNavLoad(readerPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        break;
    case STATE_BOOKSHELF:
        // 书架 BOOT 长按返回选择页
        currentState = STATE_SELECT;
        selectIndex = 0;
        createSelectPage();
        safeNavLoad(selectPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        break;
    case STATE_SELECT:
        // BOOT 长按：返回主页（WiFi传输已移至设置页面）
        currentState = STATE_MAIN;
        createMainPage();
        safeNavLoad(mainPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        break;
    case STATE_SETTINGS:
        // BOOT 长按：返回选择页
        currentState = STATE_SELECT;
        selectIndex = 0;
        createSelectPage();
        safeNavLoad(selectPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        break;
    case STATE_ALARM:
        // BOOT 长按：选中"时/分"时向上递减数字，选中"开关"时返回设置页
        if (alarmSelectedIndex == 0) {
            // 开关：返回设置页
            currentState = STATE_SETTINGS;
            settingsSelectedIndex = 0;
            createSettingsPage();
            safeNavLoad(settingsPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        } else if (alarmSelectedIndex == 1) {
            // 时：递减（循环 0-23）
            alarmHour = (alarmHour + 23) % 24;
            saveAlarm();
            updateAlarmDisplay();
        } else {
            // 分：递减（循环 0-59）
            alarmMinute = (alarmMinute + 59) % 60;
            saveAlarm();
            updateAlarmDisplay();
        }
        break;
    case STATE_PROVISIONING:
        // BOOT 长按：退出配网模式，返回设置页
        stopWiFiMode();
        setPowerMode(false);
        connState = WCONN_IDLE;
        currentState = STATE_SETTINGS;
        settingsSelectedIndex = 0;
        createSettingsPage();
        lv_refr_now(NULL);
        lvgl_port_force_full_refresh();
        safeNavLoad(settingsPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        break;
    case STATE_TRANSFER:
        // BOOT 长按：退出传输模式，断开 WiFi，返回设置页
        stopWiFiMode();
        setPowerMode(false);
        currentState = STATE_SETTINGS;
        settingsSelectedIndex = 0;
        createSettingsPage();
        lv_refr_now(NULL);
        lvgl_port_force_full_refresh();
        safeNavLoad(settingsPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        break;
    case STATE_MUSIC_MAIN:
        // BOOT 长按：返回选择页
        currentState = STATE_SELECT;
        createSelectPage();
        safeNavLoad(selectPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        break;
    case STATE_MUSIC_LIST:
        // BOOT 长按：返回选择页
        musicPlayer.stop();
        setPowerMode(false);
        currentState = STATE_SELECT;
        createSelectPage();
        safeNavLoad(selectPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        break;
    case STATE_MUSIC_PLAY:
        // BOOT 长按：上一曲
        musicPlayer.prev();
        setPowerMode(true);
        saveMusicCache();
        updateMusicPlayPage();
        break;
    case STATE_MUSIC_SETTINGS:
        if (musicSettingsFocus == 1) {
            // BOOT 长按：音量 -VOLUME_STEP（不重建页面）
            uint8_t vol = musicPlayer.getVolume();
            if (vol >= VOLUME_MIN + VOLUME_STEP) vol -= VOLUME_STEP; else vol = VOLUME_MIN;
            musicPlayer.setVolume(vol);
            saveMusicCache();
            updateMusicSettingsText();
        } else {
            // BOOT 长按：返回音乐列表
            musicPlayer.stop();
            setPowerMode(false);
            saveMusicCache();
            currentState = STATE_MUSIC_LIST;
            createMusicListPage();
            safeNavLoad(musicListPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        }
        break;
    case STATE_HELP:
        currentState = STATE_MAIN;
        createMainPage();
        lv_refr_now(NULL);
        lvgl_port_force_full_refresh();
        safeNavLoad(mainPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        if (helpPage && lv_scr_act() != helpPage) { lv_obj_del(helpPage); helpPage = NULL; }
        break;
    case STATE_BOOKMARK:
        currentState = STATE_MENU;
        createMenuPage();
        safeNavLoad(menuPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        break;
    case STATE_CHAPTER_GROUP:
        currentState = STATE_MENU;
        createMenuPage();
        safeNavLoad(menuPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        cleanupChapterGroupPage();
        break;
    case STATE_CHAPTER_SELECT:
        currentState = STATE_CHAPTER_GROUP;
        createChapterGroupPage();
        safeNavLoad(chapterGroupPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        cleanupChapterSelectPage();
        break;
    default: break;
    }
}

// ============================================================
// 调度器（对外唯一入口）
// ============================================================

void processKeyEvents() {
    if (currentState == STATE_LOADING) return;
    if (g_busyBuilding) return;
    if (g_navLocked) return;

    // 启动未完成时（主界面尚未显示）：丢弃所有按键事件。
    // 注意：必须先把事件标志 exchange 清空再 return，否则标志会一直置位，
    // 等到启动完成后第一帧 loop() 会把抖动事件当成真实按键触发。
    if (!g_bootComplete) {
        btnPwr.clickPending.exchange(false);
        btnPwr.longPressPending.exchange(false);
        btnPwr.doubleClickPending.exchange(false);
        btnBoot.clickPending.exchange(false);
        btnBoot.longPressPending.exchange(false);
        btnBoot.doubleClickPending.exchange(false);
        return;
    }

    // 原子读取并清除事件标志（exchange 保证不丢中断设置的标志）
    bool pwrClick  = btnPwr.clickPending.exchange(false);
    bool pwrLong   = btnPwr.longPressPending.exchange(false);
    bool pwrDbl    = btnPwr.doubleClickPending.exchange(false);
    bool bootClick = btnBoot.clickPending.exchange(false);
    bool bootLong  = btnBoot.longPressPending.exchange(false);
    bool bootDbl   = btnBoot.doubleClickPending.exchange(false);

    if (!pwrClick && !pwrLong && !pwrDbl && !bootClick && !bootLong && !bootDbl) return;

    lastActivityTime = millis();

    // 优先级：双击 > 长按 > 单击（双击会抑制同键的长按和单击）
    if (pwrDbl)    handlePwrDoubleClick();
    if (bootDbl)   handleBootDoubleClick();
    if (pwrLong && !pwrDbl)   handlePwrLongPress();
    if (bootLong && !bootDbl) handleBootLongPress();
    if (pwrClick && !pwrLong && !pwrDbl)  handlePwrShortPress();
    if (bootClick && !bootLong && !bootDbl) handleBootShortPress();
}

bool mountSDCard() {
    if (!SD_MMC.setPins(SDMMC_CLK, SDMMC_CMD, SDMMC_D0)) {
        return false;
    }
    // 1-bit 模式（该硬件只接 D0/CLK/CMD 三线），从高速到低速降频重试
    int freqs[] = {40000, 20000, 10000, 5000};
    for (int freq : freqs) {
        if (SD_MMC.begin("/sdcard", true, false, freq)) {
            return true;
        }
        delay(200);
    }
    return false;
}

void scanBookshelf() {
    bookList.clear();
    if (!sdMounted) return;

    File root = SD_MMC.open("/book");
    if (!root || !root.isDirectory()) {
        if (root) root.close();
        if (!SD_MMC.mkdir("/book")) return;
        root = SD_MMC.open("/book");
        if (!root) return;
    }

    File entry = root.openNextFile();
    while (entry) {
        if (!entry.isDirectory()) {
            String name = entry.name();
            String lower = name;
            lower.toLowerCase();
            if (lower.endsWith(".txt")) {
                BookInfo book;
                book.name = name;
                book.path = String("/book/") + name;
                bookList.push_back(book);
                if ((int)bookList.size() >= MAX_BOOKSHELF) {
                    entry.close();
                    break;
                }
            }
        }
        entry.close();
        entry = root.openNextFile();
    }
    root.close();
}

void safeCleanObj(lv_obj_t **obj) {
    if (*obj != NULL) {
        // 安全检查：如果该对象是当前活动屏幕，先导航到临时页再删除
        if (lv_scr_act() == *obj) {
            lv_obj_t *tmp = lv_obj_create(NULL);
            lv_scr_load(tmp);
            lv_obj_del(*obj);
            lv_obj_del(tmp);
        } else {
            lv_obj_del(*obj);
        }
        *obj = NULL;
    }
}

// 安全导航加载：加锁防止 lv_scr_load_anim 异步时序导致活动页面被意外删除
void safeNavLoad(lv_obj_t *page, lv_scr_load_anim_t anim, uint32_t speed, uint32_t delayMs, bool autoDel) {
    g_navLocked = true;
    lv_scr_load_anim(page, anim, speed, delayMs, autoDel);
    // 等待动画完成后再释放锁，防止异步时序问题
    // 最大等待 500ms 防止长时间阻塞 loop() 中的电池更新/WiFi 处理/自动锁屏
    uint32_t waitMs = (speed + delayMs) + 10;  // 加 10ms 余量
    if (waitMs > 500) waitMs = 500;            // 安全上限
    uint32_t start = millis();
    while (elapsed(start) < waitMs) {
        lv_timer_handler();
        delay(1);
    }
    g_navLocked = false;
}

void updateBookshelfSelection(int oldIndex, int newIndex) {
    if (oldIndex >= 0 && oldIndex < (int)bookItemLabels.size()) {
        lv_obj_t *oldLabel = bookItemLabels[oldIndex];
        if (oldLabel && lv_obj_is_valid(oldLabel)) {
            lv_obj_set_style_bg_opa(oldLabel, LV_OPA_TRANSP, 0);
            lv_obj_set_style_text_color(oldLabel, lv_color_black(), 0);
        }
    }
    if (newIndex >= 0 && newIndex < (int)bookItemLabels.size()) {
        lv_obj_t *newLabel = bookItemLabels[newIndex];
        if (newLabel && lv_obj_is_valid(newLabel)) {
            lv_obj_set_style_bg_color(newLabel, lv_color_black(), 0);
            lv_obj_set_style_bg_opa(newLabel, LV_OPA_COVER, 0);
            lv_obj_set_style_text_color(newLabel, lv_color_white(), 0);
            prevSelectedBookLabel = newLabel;
        }
    }
    if (shelfPage && lv_obj_is_valid(shelfPage)) {
        lv_obj_invalidate(shelfPage);
    }
}

void updateBookmarkSelection(int oldIndex, int newIndex) {
    if (bookmarkItemLabels.empty()) return;
    if (oldIndex >= 0 && oldIndex < (int)bookmarkItemLabels.size()) {
        lv_obj_t *oldLabel = bookmarkItemLabels[oldIndex];
        if (oldLabel && lv_obj_is_valid(oldLabel)) {
            lv_obj_set_style_bg_opa(oldLabel, LV_OPA_TRANSP, 0);
            lv_obj_set_style_text_color(oldLabel, lv_color_black(), 0);
        }
    }
    if (newIndex >= 0 && newIndex < (int)bookmarkItemLabels.size()) {
        lv_obj_t *newLabel = bookmarkItemLabels[newIndex];
        if (newLabel && lv_obj_is_valid(newLabel)) {
            lv_obj_set_style_bg_color(newLabel, lv_color_black(), 0);
            lv_obj_set_style_bg_opa(newLabel, LV_OPA_COVER, 0);
            lv_obj_set_style_text_color(newLabel, lv_color_white(), 0);
            prevSelectedBookmarkLabel = newLabel;
        }
    }
    if (bookmarkPage && lv_obj_is_valid(bookmarkPage)) {
        lv_obj_invalidate(bookmarkPage);
    }
}

void displayCurrentPage() {
    Serial.printf("[BOOK] displayCurrentPage: enter\n");
    const CachedPage* page = reader.getCurrentCachedPage();
    Serial.printf("[BOOK] displayCurrentPage: page=%p\n", page);
    if (!page) {
        Serial.printf("[BOOK] displayCurrentPage: page NULL -> return\n");
        return;
    }
    Serial.printf("[BOOK] displayCurrentPage: page text len=%u lineCount=%u\n",
                  page->text.length(), page->lineCount);
    displayReaderPage(*page);
    Serial.printf("[BOOK] displayCurrentPage: done\n");
}

void updateMenuSelection() {
    for (int i = 0; i < MENU_OPTION_COUNT; i++) {
        if (menuOptionLabels[i] == NULL || !lv_obj_is_valid(menuOptionLabels[i])) {
            menuOptionLabels[i] = NULL;
            continue;
        }
        if (i == menuSelectedIndex) {
            lv_obj_set_style_bg_color(menuOptionLabels[i], lv_color_black(), 0);
            lv_obj_set_style_bg_opa(menuOptionLabels[i], LV_OPA_COVER, 0);
            lv_obj_set_style_text_color(menuOptionLabels[i], lv_color_white(), 0);
        } else {
            lv_obj_set_style_bg_opa(menuOptionLabels[i], LV_OPA_TRANSP, 0);
            lv_obj_set_style_text_color(menuOptionLabels[i], lv_color_black(), 0);
        }
    }
    if (menuPage && lv_obj_is_valid(menuPage)) {
        lv_obj_invalidate(menuPage);
    }
}

void updateBatteryDisplay() {
    if (batteryLabel == NULL) return;
    if (!lv_obj_is_valid(batteryLabel)) {
        batteryLabel = NULL;
        return;
    }
    board_power_bsp_t *power = get_power_handle();
    if (power == NULL) return;
    float voltage = power->getBatteryVoltage();
    uint8_t percent = power->getBatteryPercent();

    // 校验硬件返回值边界：ADC 采样全部失败时 voltage 返回 0.0（lastDisplayVoltage 初值），
    // 此时显示 "0% / 0.00V" 会误导用户以为电池耗尽。
    // 锂电池合理电压范围：BAT_VOLTAGE_MIN（保护板截止）~ BAT_VOLTAGE_MAX（充电中上限），
    // 超出此范围说明硬件读取异常，跳过本次更新保持上次有效显示。
    if (voltage < BAT_VOLTAGE_MIN || voltage > BAT_VOLTAGE_MAX) {
        Serial.printf("[BAT] skip update: voltage=%.2fV out of range\n", voltage);
        return;
    }
    // percent 理论上已被 voltageToPercent 钳位到 [0,100]，此处二次保护
    if (percent > 100) percent = 100;

    String text = "电量: ";
    text += String(percent) + "%";
    lv_label_set_text(batteryLabel, text.c_str());
}