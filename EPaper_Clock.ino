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
#include "TextImport.h"

// 主循环任务栈：Reader 实测排版使用约 2KB 行缓冲，叠加 LVGL/字体回调/UI 构建需要余量
SET_LOOP_TASK_STACK_SIZE(16 * 1024);

// ============================================================
// 硬件配置静态校验：所有实际使用的 GPIO 必须在 0..48 且互不冲突
// ============================================================
namespace hwcfg {
constexpr int kMaxGpio = 48;
constexpr int kUsedPins[] = {
    EPD_SCK_PIN, EPD_MOSI_PIN, EPD_CS_PIN, EPD_DC_PIN, EPD_RST_PIN, EPD_BUSY_PIN,
    EPD_PWR_PIN, AUDIO_PWR_PIN, VBAT_PWR_PIN,
    BUTTON_PWR, BUTTON_BOOT,
    SDMMC_CLK, SDMMC_CMD, SDMMC_D0,
    BAT_ADC_PIN,
    I2C_SDA_PIN, I2C_SCL_PIN,
    AUDIO_PA_PIN, AUDIO_I2S_BCLK_PIN, AUDIO_I2S_WS_PIN, AUDIO_I2S_DOUT_PIN,
    AUDIO_I2S_DIN_PIN, AUDIO_I2S_MCLK_PIN,
};
constexpr int kUsedPinCount = (int)(sizeof(kUsedPins) / sizeof(kUsedPins[0]));
constexpr bool pinsValid() {
    for (int i = 0; i < kUsedPinCount; i++) {
        if (kUsedPins[i] < 0 || kUsedPins[i] > kMaxGpio) return false;
        for (int j = i + 1; j < kUsedPinCount; j++) {
            if (kUsedPins[i] == kUsedPins[j]) return false;
        }
    }
    return true;
}
static_assert(pinsValid(), "pins_config.h: GPIO 越界或引脚冲突");
static_assert(EPD_WIDTH > 0 && EPD_HEIGHT > 0 && EPD_BPP == 1, "pins_config.h: 屏幕参数非法");
static_assert(EPD_BUSY_ACTIVE_LEVEL == 0 || EPD_BUSY_ACTIVE_LEVEL == 1, "pins_config.h: BUSY 有效电平非法");
}

// ============================================================
// 按键处理器：只设置事件标志，不直接触发回调
// 调度器 processKeyEvents() 统一处理优先级
// ============================================================
class ButtonHandler {
public:
    // doubleClickMs: 释放后等待双击的窗口
    ButtonHandler(uint8_t pin, bool activeLow,
                  uint16_t longPressMs = BUTTON_LONG_PRESS_MS,
                  uint16_t doubleClickMs = BUTTON_DOUBLE_CLICK_MS)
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
    static const uint8_t CONFIRM_COUNT = BUTTON_DEBOUNCE_COUNT;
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

ButtonHandler btnPwr(BUTTON_PWR, (BUTTON_ACTIVE_LEVEL == 0),
                     BUTTON_LONG_PRESS_MS, BUTTON_DOUBLE_CLICK_MS);
ButtonHandler btnBoot(BUTTON_BOOT, (BUTTON_ACTIVE_LEVEL == 0),
                      BUTTON_BOOT_LONG_PRESS_MS, BUTTON_DOUBLE_CLICK_MS);

// 启动完成标志：setup() 跑完、主页加载好之后再置 true，此前定时器不采样按键
bool g_bootComplete = false;
// 致命硬件故障（如 SD 挂载失败）：停在英文错误页，禁止业务状态机继续运行
bool g_hardwareHalted = false;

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

#include "TTFont.h"

bool sdMounted = false;
unsigned long lastActivityTime = 0;

#define BATTERY_UPDATE_INTERVAL 30000
unsigned long lastBatteryUpdate = 0;

WebServer server(80);
bool wifiAPStarted = false;
String wifiAPIP = "";
// importPage / importIPLabel 已由 provisioningPage / transferPage 替代（声明在 AppUI.cpp）
File uploadFile;

// 锁屏低功耗标志：进入锁屏时置 true，唤醒时置 false
bool lockScreenLowPower = false;
unsigned long lockScreenStartTime = 0;  // 锁屏开始时间（用于自动关机计时）

// 音频延迟初始化：首次进入音乐界面时才开启音频电源和初始化 Codec
// 返回 true=硬件就绪, false=明确失败（调用方必须提示用户，不得静音降级）
bool audioInitialized = false;
static bool ensureAudioInit() {
    if (audioInitialized) return true;
    if (!get_power_handle()) {
        Serial.println("[AUDIO] FATAL: power handle unavailable");
        return false;
    }
    get_power_handle()->POWER_Audio_ON();
    audioInitialized = musicPlayer.init();
    if (!audioInitialized) {
        get_power_handle()->POWER_Audio_OFF();
        Serial.println("[AUDIO] FATAL: codec/I2S init failed");
        return false;
    }
    return true;
}

// 非阻塞 toast 覆盖层（替代 vTaskDelay 阻塞方式）
lv_obj_t *g_toastOverlay = NULL;
unsigned long g_toastStartTime = 0;
#define TOAST_DISPLAY_MS 800

// 安全计算 millis 时间差，处理 50 天回绕
unsigned long elapsed(unsigned long since) {
    unsigned long now = millis();
    return (now >= since) ? (now - since) : (ULONG_MAX - since + now + 1);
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
void processKeyEvents();
void updateMenuSelection();
void updateBatteryDisplay();

static void showBootErrorPage(const char *line1, const char *line2 = NULL);

// ========== 锁屏进出（统一 SD/字体/后台任务生命周期） ==========
// 进入锁屏：必须先渲染屏保（依赖 SD 与字体），再释放全部持有 SD 句柄的任务/对象并卸载 FATFS
static void enterLockScreen() {
    currentState = STATE_LOCKSCREEN;
    lockScreenStartTime = millis();
    lockScreenLowPower = false;
    loadScreenSaver();
    // 以下顺序固定：先停后台任务并关闭所有文件句柄，最后才能 SD_MMC.end()
    if (musicPlayer.isPlaying()) musicPlayer.stop();
    TextImport::cancelImport();
    reader.close();                       // 关闭书籍/页索引/章节索引并取消后台索引任务
    TTFont::instance().unload();          // 关闭字体文件句柄
    if (sdMounted) {
        SD_MMC.end();
        sdMounted = false;
    }
}

// 退出锁屏：恢复供电、重新初始化掉电丢失配置的 EPD、重挂 SD 并重载字体
// 返回 false=SD 挂载或字体加载失败，调用方不得继续进入中文业务界面
static bool resumeFromLockScreen() {
    lockScreenLowPower = false;
    setPowerMode(false);
    board_power_bsp_t *p = get_power_handle();
    p->POWER_EPD_ON();
    p->POWER_Audio_ON();
    p->VBAT_POWER_ON();
    epaper_driver_display *drv = get_driver_handle();
    drv->EPD_Init();
    drv->EPD_Clear();
    drv->EPD_DisplayPartBaseImage();
    drv->EPD_Init_Partial();
    audioInitialized = false;
    if (!sdMounted) {
        sdMounted = mountSDCard();
        if (!sdMounted) {
            Serial.println("[SD] FATAL: remount failed on lock screen resume");
            g_hardwareHalted = true;
            showBootErrorPage("SD mount failed", "Hold BOOT to reboot");
            return false;
        }
        TTFont::scanFonts(availableFonts);
        if (settingsFontPath.isEmpty() || !SD_MMC.exists(settingsFontPath)) {
            settingsFontPath = TTFont::defaultFontPath();
        }
        if (settingsFontPath.isEmpty() ||
            !TTFont::instance().load(settingsFontPath.c_str(), settingsFontSize)) {
            Serial.printf("[FONT] FATAL: reload failed: %s\n", settingsFontPath.c_str());
            g_hardwareHalted = true;
            showBootErrorPage("Font load failed", "Hold BOOT to reboot");
            return false;
        }
        scanBookshelf();
    }
    return true;
}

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
    configTzTime(NTP_TIMEZONE, NTP_SERVERS);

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

static void showToast(const char *text, int w, int h) {
    if (g_toastOverlay) { lv_obj_del(g_toastOverlay); g_toastOverlay = NULL; }
    g_toastOverlay = lv_obj_create(lv_layer_top());
    lv_obj_set_size(g_toastOverlay, w, h);
    lv_obj_set_style_bg_color(g_toastOverlay, lv_color_white(), 0);
    lv_obj_set_style_border_width(g_toastOverlay, 1, 0);
    lv_obj_set_style_border_color(g_toastOverlay, lv_color_black(), 0);
    lv_obj_set_style_radius(g_toastOverlay, 4, 0);
    lv_obj_center(g_toastOverlay);
    lv_obj_t *tip = lv_label_create(g_toastOverlay);
    lv_obj_set_style_text_font(tip, &APP_FONT, 0);
    lv_obj_set_style_text_color(tip, lv_color_black(), 0);
    lv_label_set_text(tip, text);
    lv_obj_center(tip);
    g_toastStartTime = millis();
}

// 硬件故障英文错误页：仅使用 BOOT_GUIDE_FONT 与引导字体行高，绝不依赖未加载的 APP_FONT
static lv_obj_t *bootErrorPage = NULL;
static void showBootErrorPage(const char *line1, const char *line2) {
    if (bootErrorPage) lv_obj_del(bootErrorPage);
    bootErrorPage = lv_obj_create(NULL);
    lv_obj_set_size(bootErrorPage, SCREEN_WIDTH, SCREEN_HEIGHT);
    lv_obj_set_style_bg_color(bootErrorPage, lv_color_white(), 0);
    const int lh = BOOT_GUIDE_FONT->line_height;
    lv_obj_t *l1 = lv_label_create(bootErrorPage);
    lv_obj_set_style_text_font(l1, BOOT_GUIDE_FONT, 0);
    lv_obj_set_style_text_color(l1, lv_color_black(), 0);
    lv_label_set_text(l1, line1);
    lv_obj_align(l1, LV_ALIGN_CENTER, 0, line2 ? -lh / 2 : 0);
    if (line2) {
        lv_obj_t *l2 = lv_label_create(bootErrorPage);
        lv_obj_set_style_text_font(l2, BOOT_GUIDE_FONT, 0);
        lv_obj_set_style_text_color(l2, lv_color_black(), 0);
        lv_label_set_text(l2, line2);
        lv_obj_align(l2, LV_ALIGN_CENTER, 0, lh / 2);
    }
    lv_scr_load(bootErrorPage);
    lv_refr_now(NULL);
    lvgl_port_force_full_refresh();
}

// 完整的 NTP 同步流程：连接 WiFi → 同步 NTP → 断开 WiFi
// showResult: true=显示同步结果 toast, false=静默
bool syncTimeFromNTP(bool showResult) {
    if (!wifiConfigLoaded) {
        if (showResult) showToast("同步失败", 140, 40);
        return false;
    }

    bool alreadyConnected = (WiFi.status() == WL_CONNECTED);
    if (alreadyConnected) {
        bool ok = ntpSyncAndWait(5000);
        if (showResult) showToast(ok ? "同步成功" : "同步失败", 140, 40);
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

    if (showResult) showToast(synced ? "同步成功" : "同步失败", 140, 40);
    return synced;
}

// 执行关机流程（自动关机 / 手动关机共用）
static void performShutdown() {
    board_power_bsp_t *power = get_power_handle();
    epaper_driver_display *driver = get_driver_handle();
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
    // 停止所有后台任务并关闭持有 SD 句柄的对象，最后才能卸载 FATFS
    if (wifiAPStarted) stopWiFiMode();
    if (musicPlayer.isPlaying()) musicPlayer.stop();
    TextImport::cancelImport();
    reader.close();
    TTFont::instance().unload();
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

    // 如果在锁屏状态，先唤醒（恢复电源、EPD、SD）；唤醒失败不得继续渲染中文闹钟页
    if (currentState == STATE_LOCKSCREEN) {
        if (!resumeFromLockScreen()) return;
    }

    // 显示闹钟响起页面
    currentState = STATE_ALARM_FIRE;
    createAlarmFirePage();
    lv_scr_load(alarmFirePage);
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
    // 确保音频硬件已初始化；失败直接暴露，不静音假装响铃
    if (!ensureAudioInit()) {
        Serial.println("[ALARM] FATAL: audio hardware unavailable, alarm silent");
        return;
    }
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
    Serial.begin(SERIAL_BAUD_RATE);
    delay(100);
    delay(500);

    // 启动时实测并打印固件版本与板载 Flash / PSRAM 容量，便于核对 Arduino 开发板选项
    Serial.printf("[FW] EPaper Clock v%s\n", APP_VERSION);
    Serial.printf("[HW] Flash=%uMB @ %uMHz, PSRAM=%uMB\n",
                  (unsigned)(ESP.getFlashChipSize() / (1024 * 1024)),
                  (unsigned)(ESP.getFlashChipSpeed() / 1000000),
                  (unsigned)(ESP.getPsramSize() / (1024 * 1024)));

    if (!i2c_master_Init()) {
        Serial.println("[I2C] FATAL: I2C bus unavailable, audio features will report failure");
    }

    // 深度睡眠唤醒后 BUTTON_PWR 处于 RTC GPIO hold 状态（见 EnableDeepLowPowerMode），
    // 需释放 hold 才能让按键恢复正常工作。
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

    // 启动硬件定时器：按配置周期采样按键（独立于主循环，不受 EPD 阻塞影响）
    {
        const esp_timer_create_args_t args = {
            .callback = &btnTimerCb,
            .name = "btn_tick"
        };
        esp_timer_create(&args, &btnTimerHandle);
        esp_timer_start_periodic(btnTimerHandle, BUTTON_TICK_PERIOD_US);
    }

    lvgl_port_init();
    delay(500);

    // 先挂载 SD 并加载外挂字体，之后所有业务 UI 均使用 &APP_FONT
    sdMounted = mountSDCard();
    if (!sdMounted) {
        Serial.println("[SD] FATAL: mount failed, halting in error page (check card / wiring)");
        g_hardwareHalted = true;
        hasScreenSaver = false;
        showBootErrorPage("SD mount failed", "Hold BOOT to reboot");
        g_bootComplete = true;
        return;
    }
    if (!SD_MMC.exists(SD_DIR_CACHE)) SD_MMC.mkdir(SD_DIR_CACHE);
    loadWiFiConfig();
    if (!loadSettings()) {
        Serial.println("[SETTINGS] FATAL: settings/font load failed");
    }
    if (!loadAlarm()) {
        Serial.println("[ALARM] FATAL: alarm config load failed");
    }
    scanBookshelf();
    hasScreenSaver = SD_MMC.exists(SD_FILE_SCREENSAVER);

    lv_obj_t *scr = lv_scr_act();
    lv_obj_clean(scr);
    lv_obj_set_style_bg_color(scr, lv_color_white(), 0);
    lv_obj_t *label = lv_label_create(scr);
    const bool fontReady = TTFont::instance().isLoaded();
    lv_obj_set_style_text_font(label, fontReady ? &APP_FONT : BOOT_GUIDE_FONT, 0);
    lv_label_set_text(label, fontReady ? "启动中..." : "Booting: install a TTF font");
    lv_obj_center(label);
    lv_refr_now(NULL);
    lvgl_port_force_full_refresh();

    // 音频电源和 Codec 延迟到首次进入音乐界面时初始化（避免电池供电时电流冲击）
    if (sdMounted) {
        musicPlayer.scanFolder(SD_DIR_MUSIC);
        loadMusicCache();
    }

    // 始终先配置时区，恢复深度睡眠期间 RTC 保存的时间
    // （configTzTime 会设置时区并启动 SNTP，即使无网络 getLocalTime 也能返回 RTC 时间）
    configTzTime(NTP_TIMEZONE, NTP_SERVERS);

    // 已配网时静默连接 WiFi 同步 NTP 时间（失败不提示，RTC 时间仍可用）
    if (wifiConfigLoaded) {
        syncTimeFromNTP(false);
    }

    // 启动引导：先配网 → 再强制上传字体 → 最后进入主界面
    if (!wifiConfigLoaded) {
        setPowerMode(true);
        currentState = STATE_PROVISIONING;
        startProvisioningMode();
        createProvisioningPage();
        lv_scr_load(provisioningPage);
        lv_refr_now(NULL);
        lvgl_port_force_full_refresh();
    } else if (!TTFont::instance().isLoaded()) {
        setPowerMode(true);
        int res = tryConnectSTA(wifiConfigSSID, wifiConfigPassword, WIFI_CONNECT_TIMEOUT_MS);
        if (res == 0) {
            startTransferMode();
            currentState = STATE_FONT_SETUP;
            createFontSetupPage();
            lv_scr_load(transferPage);
            lv_refr_now(NULL);
            lvgl_port_force_full_refresh();
        } else {
            currentState = STATE_PROVISIONING;
            startProvisioningMode();
            createProvisioningPage();
            lv_scr_load(provisioningPage);
            lv_refr_now(NULL);
            lvgl_port_force_full_refresh();
        }
    } else {
        createMainPage();
        lv_scr_load(mainPage);
        setPowerMode(false);
    }
    lastActivityTime = millis();

    // 主页/引导页已显示 + 按键采样已开放
    g_bootComplete = true;
}

void loop() {
    // 致命硬件故障后不再进入任何业务状态机；仅保留 BOOT 长按显式重启脱困
    if (g_hardwareHalted) {
        if (btnBoot.longPressPending.exchange(false)) {
            Serial.println("[HALT] BOOT long press, restarting");
            esp_restart();
        }
        delay(100);
        return;
    }
    processKeyEvents();

    // 后台章节索引完成 → 自动刷新目录页（后台任务零 LVGL 调用，仅主循环低频轮询）
    static unsigned long lastIdxPoll = 0;
    static bool idxWasReady = false;
    if (elapsed(lastIdxPoll) >= 300) {
        lastIdxPoll = millis();
        bool ready = reader.isOpen() && reader.chapterMgr.getIndexStatus().ready;
        if (ready && !idxWasReady) {
            totalChapterCount = reader.chapterMgr.getCount();
            if (currentState == STATE_CHAPTER_GROUP) {
                createChapterGroupPage();
                lv_refr_now(NULL);
            } else if (currentState == STATE_CHAPTER_SELECT) {
                createChapterSelectPage();
                lv_refr_now(NULL);
            }
            Serial.printf("[CHIDX] index ready, chapters=%lu\n", totalChapterCount);
        }
        idxWasReady = ready;
    }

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
            power->POWER_EPD_OFF();
            power->POWER_Audio_OFF();
            power->EnterLowPowerMode();
            lockScreenLowPower = true;
        }
        // 闹钟启用时需要 1 秒精度检测，用短 delay；
        // 闹钟禁用时用长 delay 减少 CPU 唤醒次数，按键响应仍可接受
        delay(alarmEnabled ? 10 : 100);
    } else {
        lv_timer_handler();
        delay(1);
    }
    
    // 章节索引由 ChapterManager 后台任务增量构建（独立 File 句柄、原子提交）
    // reader.open() 仅做 O(1) 指纹校验 + 单页排版，索引未就绪时使用虚拟 32KB 分段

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
            lv_scr_load(shelfPage);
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

        // 保持 AP+STA 5 秒让手机读到成功消息；未安装字体则先进入字体引导
        if (!TTFont::instance().isLoaded()) {
            currentState = STATE_FONT_SETUP;
            createFontSetupPage();
        } else {
            currentState = STATE_TRANSFER;
            createTransferPage();
        }
        lv_scr_load(transferPage);
        lv_refr_now(NULL);
        lvgl_port_force_full_refresh();

        // 延迟关闭 AP：记录时间，在下面的代码中处理
        apShutdownPendingTime = millis();
        connState = WCONN_IDLE;
    }

    // 配网成功后延迟 5 秒关闭 AP（让手机有时间读到成功响应）
    if (apShutdownPendingTime > 0 && elapsed(apShutdownPendingTime) > 5000) {
        if (currentState == STATE_TRANSFER || currentState == STATE_FONT_SETUP) {
            WiFi.softAPdisconnect(true);
            WiFi.mode(WIFI_STA);
            wifiAPIP = WiFi.localIP().toString();
            if (transferIPLabel) {
                String ipText = (currentState == STATE_FONT_SETUP)
                    ? (String("http://") + wifiAPIP)
                    : (String("IP: ") + wifiAPIP);
                lv_label_set_text(transferIPLabel, ipText.c_str());
            }
            Serial.printf("[WIFI] AP stopped, STA IP: %s\n", wifiAPIP.c_str());
        }
        apShutdownPendingTime = 0;
    }

    // 锁屏状态下跳过电池检测以降低功耗
    if (currentState != STATE_LOCKSCREEN) {
        if (elapsed(lastBatteryUpdate) > BATTERY_UPDATE_INTERVAL) {
            updateBatteryDisplay();
            lastBatteryUpdate = millis();
        }
    }

    // 自动锁屏：仅主界面 settingsAutoLockMs 无操作后触发
    if (currentState == STATE_MAIN && hasScreenSaver && settingsAutoLockMs > 0) {
        if (elapsed(lastActivityTime) > settingsAutoLockMs) {
            enterLockScreen();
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
        showToast("书签已添加", 120, 28);
        break;
    case STATE_MAIN:
    case STATE_HELP:
        helpCurrentPage = 0;
        currentState = STATE_HELP;
        createHelpPage();
        lv_scr_load(helpPage);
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
        lv_scr_load(mainPage);
        lv_refr_now(NULL);
        lvgl_port_force_full_refresh();
        break;
    case STATE_HELP:
        if (helpTotalPages > 0 && helpCurrentPage < helpTotalPages - 1) {
            helpCurrentPage++;
            createHelpPage();
            lv_scr_load(helpPage);
            lv_refr_now(NULL);
            lvgl_port_force_full_refresh();
        } else {
            currentState = STATE_MAIN;
            createMainPage();
            lv_scr_load(mainPage);
            lv_refr_now(NULL);
            lvgl_port_force_full_refresh();
        }
        break;
    case STATE_LOCKSCREEN:
        // 恢复供电/CPU、重新初始化 EPD、重挂 SD 并重载字体
        if (!resumeFromLockScreen()) break;
        currentState = STATE_MAIN;
        createMainPage();
        lv_scr_load(mainPage);
        lv_refr_now(NULL);
        lvgl_port_force_full_refresh();
        break;
    case STATE_MAIN:
        currentState = STATE_SELECT;
        selectIndex = 0;
        createSelectPage();
        lv_scr_load(selectPage);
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
        lv_scr_load(mainPage);
        lv_refr_now(NULL);
        lvgl_port_force_full_refresh();
        break;
    case STATE_MAIN: {
        performShutdown();
        break;
    }
    case STATE_PROVISIONING:
    case STATE_FONT_SETUP:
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
            lv_scr_load(shelfPage);
        } else if (selectIndex == 1) {
            // 音乐 → 音频硬件失败时明确提示，不进入静音界面
            if (!ensureAudioInit()) {
                showToast("音频初始化失败", 160, 40);
                break;
            }
            currentState = STATE_MUSIC_LIST;
            musicPlayer.scanFolder(SD_DIR_MUSIC);
            loadMusicCache();
            createMusicListPage();
            lv_scr_load(musicListPage);
        } else {
            // 设置 → 进入设置页面（关机/锁屏/同步时间/WiFi传输/闹钟）
            currentState = STATE_SETTINGS;
            settingsSelectedIndex = 0;
            createSettingsPage();
            lv_scr_load(settingsPage);
        }
        break;
    case STATE_SETTINGS:
        // PWR 长按：开关/选项类打开弹窗，动作类直接执行
        if (settingsSelectedIndex == 0) {
            openOptionModal(MODAL_SHUTDOWN);
        } else if (settingsSelectedIndex == 1) {
            openOptionModal(MODAL_LOCK);
        } else if (settingsSelectedIndex == 2) {
            openOptionModal(MODAL_FONT_FILE);
        } else if (settingsSelectedIndex == 3) {
            openOptionModal(MODAL_FONT_SIZE);
        } else if (settingsSelectedIndex == 4) {
            openOptionModal(MODAL_LAYOUT_OPT);
        } else if (settingsSelectedIndex == 5) {
            // 同步时间：主动触发 NTP 同步（显示结果）
            syncTimeFromNTP(true);
        } else if (settingsSelectedIndex == 6) {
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
                lv_obj_align(connTitle, LV_ALIGN_TOP_MID, 0, TITLE_Y);
                lv_obj_t *connSep = lv_obj_create(connPage);
                lv_obj_set_size(connSep, SEPARATOR_W, SEPARATOR_H);
                lv_obj_set_style_bg_color(connSep, lv_color_black(), 0);
                lv_obj_set_style_border_width(connSep, 0, 0);
                lv_obj_align(connSep, LV_ALIGN_TOP_MID, 0, SEPARATOR_Y);
                lv_obj_t *connSSID = lv_label_create(connPage);
                lv_obj_set_style_text_font(connSSID, &APP_FONT, 0);
                lv_obj_set_style_text_color(connSSID, lv_color_black(), 0);
                lv_label_set_text(connSSID, wifiConfigSSID.c_str());
                lv_obj_align(connSSID, LV_ALIGN_CENTER, 0, -LIST_LINE_H / 2);
                lv_obj_t *connWait = lv_label_create(connPage);
                lv_obj_set_style_text_font(connWait, &APP_FONT, 0);
                lv_obj_set_style_text_color(connWait, lv_color_black(), 0);
                lv_label_set_text(connWait, "\u8bf7\u7a0d\u5019...");
                lv_obj_align(connWait, LV_ALIGN_CENTER, 0, LIST_LINE_H / 2);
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
                        showToast(reason, isPasswordError ? 180 : 190, 40);
                    } else {
                        // 非密码错误且未达 3 次：返回设置页，显示失败计数
                        createSettingsPage();
                        lv_obj_del(connPage);
                        lv_scr_load(settingsPage);
                        String failMsg = "WiFi \u8fde\u63a5\u5931\u8d25 (" + String(wifiFailCount) + "/3)";
                        showToast(failMsg.c_str(), 160, 40);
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
        } else if (settingsSelectedIndex == 7) {
            // 闹钟 → 进入闹钟设置页面
            currentState = STATE_ALARM;
            alarmSelectedIndex = 0;
            createAlarmPage();
            lv_scr_load(alarmPage);
        }
        break;
    case STATE_ALARM:
        // PWR 长按：开关/数值类打开弹窗
        if (alarmSelectedIndex == 0) openOptionModal(MODAL_ALARM_ENABLE);
        else if (alarmSelectedIndex == 1) openOptionModal(MODAL_ALARM_HOUR);
        else if (alarmSelectedIndex == 2) openOptionModal(MODAL_ALARM_MINUTE);
        break;
    case STATE_MUSIC_MAIN:
        // PWR 长按：进入选中的选项
        if (musicMainSelected == 0) {
            // 正在播放 → 进入播放器页面
            currentState = STATE_MUSIC_PLAY;
            createMusicPlayPage();
            lv_scr_load(musicPlayPage);
        } else {
            // 全部音乐 → 进入列表
            currentState = STATE_MUSIC_LIST;
            createMusicListPage();
            lv_scr_load(musicListPage);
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
            lv_scr_load(musicPlayPage);
        }
        break;
    case STATE_MUSIC_PLAY:
        // PWR 长按：进入设置
        currentState = STATE_MUSIC_SETTINGS;
        createMusicSettingsPage();
        lv_scr_load(musicSettingsPage);
        break;
    case STATE_MUSIC_SETTINGS:
        // PWR 长按：模式/音量打开弹窗，导航项直接执行
        if (musicSettingsFocus == 0) {
            openOptionModal(MODAL_MUSIC_MODE);
        } else if (musicSettingsFocus == 1) {
            openOptionModal(MODAL_MUSIC_VOLUME);
        } else if (musicSettingsFocus == 2) {
            // 返回播放器
            currentState = STATE_MUSIC_PLAY;
            createMusicPlayPage();
            lv_scr_load(musicPlayPage);
        } else if (musicSettingsFocus == 3) {
            // 退出播放 → 返回音乐列表
            musicPlayer.stop();
            setPowerMode(false);
            saveMusicCache();
            currentState = STATE_MUSIC_LIST;
            createMusicListPage();
            lv_scr_load(musicListPage);
        }
        break;
    case STATE_BOOKSHELF:
        if (bookList.empty()) {
            currentState = STATE_MAIN;
            createMainPage();
            lv_scr_load(mainPage);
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
            // 若该书的后台编码转换尚未完成，先等待其原子替换结束，避免读写同一文件
            if (TextImport::isRunning() && TextImport::currentPath() == bookPath) {
                lv_obj_t *convPage = lv_obj_create(NULL);
                lv_obj_set_size(convPage, SCREEN_WIDTH, SCREEN_HEIGHT);
                lv_obj_set_style_bg_color(convPage, lv_color_white(), 0);
                lv_obj_t *convLbl = lv_label_create(convPage);
                lv_obj_set_style_text_font(convLbl, &APP_FONT, 0);
                lv_obj_set_style_text_color(convLbl, lv_color_black(), 0);
                lv_label_set_text(convLbl, "正在转换文本...");
                lv_obj_center(convLbl);
                lv_scr_load(convPage);
                lv_refr_now(NULL);
                while (TextImport::isRunning()) {
                    lv_timer_handler();
                    delay(20);
                }
                lv_obj_del(convPage);
                scanBookshelf();
            }
            // O(1) 打开：指纹校验 + 单页排版；章节索引由后台任务增量构建，不阻塞主链路
            setPowerMode(true);
            bool opened = reader.open(bookPath, &APP_FONT,
                            SCREEN_WIDTH, SCREEN_HEIGHT,
                            LEFT_MARGIN, RIGHT_MARGIN, TOP_MARGIN, BOTTOM_MARGIN);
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
                Serial.printf("[BOOK] switch to reader page...\n");
                lv_scr_load(readerPage);
                lv_refr_now(NULL);
                lvgl_port_force_full_refresh();
                Serial.printf("[BOOK] open flow DONE\n");
            } else {
                Serial.printf("[BOOK] FATAL: open FAILED -> back to shelf\n");
                currentState = STATE_BOOKSHELF;
                createBookshelfPage();
                lv_scr_load(shelfPage);
                showToast("打开失败", 110, 32);
            }
        }
        break;
    case STATE_READER:
        currentState = STATE_MENU;
        if (selectedBookIndex >= (int)bookList.size() || selectedBookIndex < 0) selectedBookIndex = 0;
        currentBookName = bookList[selectedBookIndex].name;
        currentBookPath = bookList[selectedBookIndex].path;
        createMenuPage();
        lv_scr_load(menuPage);
        break;
    case STATE_MENU:
        switch (menuSelectedIndex) {
        case 0:
            if (reader.isOpen()) {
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
                lv_scr_load(chapterGroupPage);
            }
            break;
        case 1:
            loadBookmarks(currentBookPath);
            selectedBookmarkIndex = 0;
            currentState = STATE_BOOKMARK;
            createBookmarkPage();
            lv_scr_load(bookmarkPage);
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
                lv_scr_load(shelfPage);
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
                lv_scr_load(readerPage);
                lv_refr_now(NULL);
                lvgl_port_force_full_refresh();
            }
        }
        break;
    case STATE_CHAPTER_GROUP:
        currentState = STATE_CHAPTER_SELECT;
        createChapterSelectPage();
        lv_scr_load(chapterSelectPage);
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
                lv_scr_load(readerPage);
                lv_obj_del(jumpOverlay);
                lv_refr_now(NULL);
                lvgl_port_force_full_refresh();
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
            lv_scr_load(bookmarkPage);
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
        lv_scr_load(mainPage);
        lv_refr_now(NULL);
        lvgl_port_force_full_refresh();
        break;
    case STATE_MAIN:
        if (hasScreenSaver) {
            enterLockScreen();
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
        lv_scr_load(selectPage);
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
        lv_scr_load(mainPage);
        lv_refr_now(NULL);
        lvgl_port_force_full_refresh();
        break;
    case STATE_READER:
        reader.close();
        currentState = STATE_BOOKSHELF;
        createBookshelfPage();
        lv_scr_load(shelfPage);
        break;
    case STATE_MENU:
        currentState = STATE_READER;
        lv_scr_load(readerPage);
        break;
    case STATE_BOOKSHELF:
        // 书架 BOOT 长按返回选择页
        currentState = STATE_SELECT;
        selectIndex = 0;
        createSelectPage();
        lv_scr_load(selectPage);
        break;
    case STATE_SELECT:
        // BOOT 长按：返回主页（WiFi传输已移至设置页面）
        currentState = STATE_MAIN;
        createMainPage();
        lv_scr_load(mainPage);
        break;
    case STATE_SETTINGS:
        // BOOT 长按：返回选择页
        currentState = STATE_SELECT;
        selectIndex = 0;
        createSelectPage();
        lv_scr_load(selectPage);
        break;
    case STATE_ALARM:
        // BOOT 长按：返回设置页
        currentState = STATE_SETTINGS;
        settingsSelectedIndex = 7;
        createSettingsPage();
        lv_scr_load(settingsPage);
        break;
    case STATE_PROVISIONING:
        // BOOT 长按：退出配网模式，返回设置页
        stopWiFiMode();
        setPowerMode(false);
        connState = WCONN_IDLE;
        currentState = STATE_SETTINGS;
        settingsSelectedIndex = 0;
        createSettingsPage();
        lv_scr_load(settingsPage);
        lv_refr_now(NULL);
        lvgl_port_force_full_refresh();
        break;
    case STATE_FONT_SETUP:
    case STATE_TRANSFER:
        // BOOT 长按：退出传输模式，断开 WiFi，返回设置页
        stopWiFiMode();
        setPowerMode(false);
        currentState = STATE_SETTINGS;
        settingsSelectedIndex = 0;
        createSettingsPage();
        lv_scr_load(settingsPage);
        lv_refr_now(NULL);
        lvgl_port_force_full_refresh();
        break;
    case STATE_MUSIC_MAIN:
        // BOOT 长按：返回选择页
        currentState = STATE_SELECT;
        createSelectPage();
        lv_scr_load(selectPage);
        break;
    case STATE_MUSIC_LIST:
        // BOOT 长按：返回选择页
        musicPlayer.stop();
        setPowerMode(false);
        currentState = STATE_SELECT;
        createSelectPage();
        lv_scr_load(selectPage);
        break;
    case STATE_MUSIC_PLAY:
        // BOOT 长按：上一曲
        musicPlayer.prev();
        setPowerMode(true);
        saveMusicCache();
        updateMusicPlayPage();
        break;
    case STATE_MUSIC_SETTINGS:
        // BOOT 长按：返回音乐列表（选项调整统一在弹窗内完成）
        musicPlayer.stop();
        setPowerMode(false);
        saveMusicCache();
        currentState = STATE_MUSIC_LIST;
        createMusicListPage();
        lv_scr_load(musicListPage);
        break;
    case STATE_HELP:
        currentState = STATE_MAIN;
        createMainPage();
        lv_scr_load(mainPage);
        lv_refr_now(NULL);
        lvgl_port_force_full_refresh();
        if (helpPage && lv_scr_act() != helpPage) { lv_obj_del(helpPage); helpPage = NULL; }
        break;
    case STATE_BOOKMARK:
        currentState = STATE_MENU;
        createMenuPage();
        lv_scr_load(menuPage);
        break;
    case STATE_CHAPTER_GROUP:
        currentState = STATE_MENU;
        createMenuPage();
        lv_scr_load(menuPage);
        break;
    case STATE_CHAPTER_SELECT:
        currentState = STATE_CHAPTER_GROUP;
        createChapterGroupPage();
        lv_scr_load(chapterGroupPage);
        break;
    default: break;
    }
}

// ============================================================
// 调度器（对外唯一入口）
// ============================================================

void processKeyEvents() {
    if (g_hardwareHalted || currentState == STATE_LOADING) return;

    // 原子读取并清除事件标志（exchange 保证不丢中断设置的标志）
    bool pwrClick  = btnPwr.clickPending.exchange(false);
    bool pwrLong   = btnPwr.longPressPending.exchange(false);
    bool pwrDbl    = btnPwr.doubleClickPending.exchange(false);
    bool bootClick = btnBoot.clickPending.exchange(false);
    bool bootLong  = btnBoot.longPressPending.exchange(false);
    bool bootDbl   = btnBoot.doubleClickPending.exchange(false);

    if (!pwrClick && !pwrLong && !pwrDbl && !bootClick && !bootLong && !bootDbl) return;

    lastActivityTime = millis();

    // 选项弹窗优先接管：短按上下选择，长按 PWR 确定，长按 BOOT 取消
    if (optionModal.active) {
        if (pwrLong) confirmOptionModal();
        else if (bootLong) cancelOptionModal();
        else if (pwrClick && !pwrDbl) moveOptionModal(+1);
        else if (bootClick && !bootDbl) moveOptionModal(-1);
        return;
    }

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
    // 引脚、1-bit 模式、挂载点、40MHz High Speed 与最大打开文件数全部来自 pins_config.h，
    // 与微雪官方 sdcard_bsp.cpp 一致；不格式化、不做降频兜底
    return SD_MMC.begin(SD_MOUNT_POINT, SD_MODE_1BIT, false,
                        SD_FREQ_MHZ * 1000, SD_MAX_OPEN_FILES);
}

void scanBookshelf() {
    bookList.clear();
    if (!sdMounted) return;

    File root = SD_MMC.open(SD_DIR_BOOK);
    if (!root || !root.isDirectory()) {
        if (root) root.close();
        if (!SD_MMC.mkdir(SD_DIR_BOOK)) return;
        root = SD_MMC.open(SD_DIR_BOOK);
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
                book.path = String(SD_DIR_BOOK) + "/" + name;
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

void updateBookshelfSelection(int oldIndex, int newIndex) {
    if (oldIndex >= 0 && oldIndex < (int)bookItemLabels.size()) {
        lv_obj_t *oldLabel = bookItemLabels[oldIndex];
        if (oldLabel) {
            lv_obj_set_style_bg_opa(oldLabel, LV_OPA_TRANSP, 0);
            lv_obj_set_style_text_color(oldLabel, lv_color_black(), 0);
        }
    }
    if (newIndex >= 0 && newIndex < (int)bookItemLabels.size()) {
        lv_obj_t *newLabel = bookItemLabels[newIndex];
        if (newLabel) {
            lv_obj_set_style_bg_color(newLabel, lv_color_black(), 0);
            lv_obj_set_style_bg_opa(newLabel, LV_OPA_COVER, 0);
            lv_obj_set_style_text_color(newLabel, lv_color_white(), 0);
            prevSelectedBookLabel = newLabel;
        }
    }
    lv_obj_invalidate(shelfPage);
}

void updateBookmarkSelection(int oldIndex, int newIndex) {
    if (bookmarkItemLabels.empty()) return;
    if (oldIndex >= 0 && oldIndex < (int)bookmarkItemLabels.size()) {
        lv_obj_t *oldLabel = bookmarkItemLabels[oldIndex];
        if (oldLabel) {
            lv_obj_set_style_bg_opa(oldLabel, LV_OPA_TRANSP, 0);
            lv_obj_set_style_text_color(oldLabel, lv_color_black(), 0);
        }
    }
    if (newIndex >= 0 && newIndex < (int)bookmarkItemLabels.size()) {
        lv_obj_t *newLabel = bookmarkItemLabels[newIndex];
        if (newLabel) {
            lv_obj_set_style_bg_color(newLabel, lv_color_black(), 0);
            lv_obj_set_style_bg_opa(newLabel, LV_OPA_COVER, 0);
            lv_obj_set_style_text_color(newLabel, lv_color_white(), 0);
            prevSelectedBookmarkLabel = newLabel;
        }
    }
    lv_obj_invalidate(bookmarkPage);
}

void displayCurrentPage() {
    displayReaderPage(*reader.getCurrentCachedPage());
}

void updateMenuSelection() {
    for (int i = 0; i < MENU_OPTION_COUNT; i++) {
        if (!menuOptionLabels[i]) continue;
        if (i == menuSelectedIndex) {
            lv_obj_set_style_bg_color(menuOptionLabels[i], lv_color_black(), 0);
            lv_obj_set_style_bg_opa(menuOptionLabels[i], LV_OPA_COVER, 0);
            lv_obj_set_style_text_color(menuOptionLabels[i], lv_color_white(), 0);
        } else {
            lv_obj_set_style_bg_opa(menuOptionLabels[i], LV_OPA_TRANSP, 0);
            lv_obj_set_style_text_color(menuOptionLabels[i], lv_color_black(), 0);
        }
    }
    lv_obj_invalidate(menuPage);
}

void updateBatteryDisplay() {
    uint8_t percent;
    if (!get_power_handle()->getBatteryPercent(percent)) {
        Serial.println("[PWR] FATAL: battery ADC unavailable");
        if (batteryLabel) lv_label_set_text(batteryLabel, "\u7535\u91cf: --");
        return;
    }
    String text = "电量: ";
    text += String(percent) + "%";
    if (batteryLabel) lv_label_set_text(batteryLabel, text.c_str());
}