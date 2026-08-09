#include "AppUI.h"
#include "user_config.h"
#include "board_power_bsp.h"
#include "epaper_driver_bsp.h"
#include "lvgl_port.h"
#include <SD_MMC.h>
#include <ArduinoJson.h>
#include <time.h>
#include "upload_html.h"
#include "provisioning_html.h"

extern void updateBatteryDisplay();
extern void scanBookshelf();
extern volatile bool g_busyBuilding;

#define UPLOAD_BUF_SIZE 32768
static uint8_t* uploadBuf = nullptr;
static size_t uploadBufPos = 0;
static bool uploadWriteFailed = false;  // 跟踪 SD 写入是否失败

lv_obj_t *bookmarkPage = NULL;
std::vector<uint32_t> bookmarkList;
int selectedBookmarkIndex = 0;

lv_obj_t *lockScreenPage = NULL;
lv_obj_t *helpPage = NULL;
int helpCurrentPage = 0;
bool hasScreenSaver = false;

// ========== WiFi 配网 / 传输 ==========
lv_obj_t *provisioningPage = NULL;
lv_obj_t *transferPage = NULL;
lv_obj_t *transferIPLabel = NULL;
String wifiConfigSSID = "";
String wifiConfigPassword = "";
int wifiFailCount = 0;
bool wifiConfigLoaded = false;
volatile WiFiConnState connState = WCONN_IDLE;
String connLanIP = "";
static unsigned long connStartTime = 0;
#define WIFI_CONFIG_PATH "/wifi_config.json"
static bool webRoutesRegistered = false;
// 配网成功后延迟关闭 AP（让手机有时间读到成功消息）
unsigned long apShutdownPendingTime = 0;

// WiFi 断开事件回调：捕获断开原因码，判断是否为密码错误
// ESP32 reason code 参考：https://github.com/espressif/esp-idf/components/esp_wifi/include/esp_wifi_types.h
//   15 = WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT  (密码错误，4次握手超时)
//    2 = WIFI_REASON_AUTH_EXPIRE             (密码错误，认证过期)
//    3 = WIFI_REASON_AUTH_LEAVE              (认证离开/deauth)
//   202 = WIFI_REASON_AUTH_FAIL              (认证失败)
static volatile int wifiDisconnectReason = 0;  // 0=无断开事件
static volatile bool wifiAuthFailed = false;   // 是否为认证失败（密码错误）
// 存储失败原因（供 WCONN_FAILED 状态下后续轮询使用）
static String wifiFailReason = "timeout";
// WiFi 事件回调句柄（用于防止重复注册）
static wifi_event_id_t wifiEventHandle = 0;

// ESP32 Arduino Core 3.x: WiFiEventFuncCb 签名 = void(arduino_event_id_t, arduino_event_info_t)
// 注意 info 是值传递，不是指针
static void onWiFiEvent(arduino_event_id_t event, arduino_event_info_t info) {
    if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
        int reason = info.wifi_sta_disconnected.reason;
        Serial.printf("[WIFI] Disconnect event: reason=%d (connState=%d)\n", reason, (int)connState);
        // 【关键】仅在主动连接期间记录认证失败
        // WiFi.disconnect(true) / WiFi.mode() 切换时也会触发 STA_DISCONNECTED 事件，
        // 但这些是清理操作，不是真正的认证失败，必须忽略
        if (connState == WCONN_CONNECTING) {
            wifiDisconnectReason = reason;
            if (reason == 2 || reason == 3 || reason == 15 || reason == 202) {
                wifiAuthFailed = true;
            }
        }
    }
}

// 注册 WiFi 事件回调（自动移除旧注册，防止重复回调）
static void registerWiFiEvent() {
    if (wifiEventHandle != 0) {
        WiFi.removeEvent(wifiEventHandle);
        wifiEventHandle = 0;
    }
    wifiAuthFailed = false;
    wifiDisconnectReason = 0;
    wifiEventHandle = WiFi.onEvent(onWiFiEvent);
}

lv_obj_t *selectPage = NULL;
int selectIndex = 0;  // 0=阅读, 1=音乐, 2=设置, 3=闹钟

// ========== 系统设置页面 ==========
lv_obj_t *settingsPage = NULL;
int settingsSelectedIndex = 0;
int settingsShutdownOptionIdx = 4;  // 默认永不
int settingsLockOptionIdx = 2;      // 默认10分钟
unsigned long settingsAutoShutdownMs = 0;          // 默认永不
unsigned long settingsAutoLockMs = 600000UL;       // 默认10分钟
static lv_obj_t *settingsItemLabels[SETTINGS_ITEM_COUNT] = {NULL, NULL, NULL, NULL, NULL};

// 关机时间预设：0=15分钟, 1=30分钟, 2=45分钟, 3=60分钟, 4=永不
static const unsigned long SHUTDOWN_OPTIONS[SHUTDOWN_OPTION_COUNT] = {900000UL, 1800000UL, 2700000UL, 3600000UL, 0};
static const char* const SHUTDOWN_OPTION_NAMES[SHUTDOWN_OPTION_COUNT] = {"15分钟", "30分钟", "45分钟", "60分钟", "永不"};
// 锁屏时间预设：0=1分钟, 1=5分钟, 2=10分钟, 3=30分钟, 4=关闭
static const unsigned long LOCK_OPTIONS[LOCK_OPTION_COUNT] = {60000UL, 300000UL, 600000UL, 1800000UL, 0};
static const char* const LOCK_OPTION_NAMES[LOCK_OPTION_COUNT] = {"1分钟", "5分钟", "10分钟", "30分钟", "关闭"};

// NTP 同步跟踪
unsigned long lastNtpSyncTime = 0;

// ========== 闹钟功能 ==========
lv_obj_t *alarmPage = NULL;
lv_obj_t *alarmFirePage = NULL;
int alarmSelectedIndex = 0;
bool alarmEnabled = false;
int alarmHour = 7;
int alarmMinute = 0;
time_t alarmLastFiredEpoch = 0;
static lv_obj_t *alarmItemLabels[ALARM_ITEM_COUNT] = {NULL, NULL, NULL};
#define ALARM_PATH "/alarm.json"

#define SETTINGS_PATH "/settings.json"

// 记录加载书签时对应的书籍路径，用于书签页预览，避免 currentBookPath 中途被覆盖导致预览错书
static String bookmarkBookPath = "";

void loadScreenSaver() {
    auto *drv = get_driver_handle();
    if (!drv) return;

    // 重置标志：文件损坏或大小不匹配时不应保持旧的 hasScreenSaver=true，
    // 否则自动锁屏继续触发但 EPD_DisplayPart 未调用，屏幕卡在当前画面
    hasScreenSaver = false;

    if (!SD_MMC.exists("/screensaver.raw")) {
        if (lockScreenPage) {
            lv_obj_clean(lockScreenPage);
        } else {
            lockScreenPage = lv_obj_create(NULL);
        }
        lv_obj_set_size(lockScreenPage, SCREEN_WIDTH, SCREEN_HEIGHT);
        lv_obj_set_style_bg_color(lockScreenPage, lv_color_white(), 0);
        lv_obj_t *l = lv_label_create(lockScreenPage);
        lv_obj_set_style_text_font(l, &APP_FONT, 0);
        lv_obj_set_style_text_color(l, lv_color_black(), 0);
        lv_label_set_text(l, "屏保");
        lv_obj_center(l);
        lv_scr_load_anim(lockScreenPage, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        lv_refr_now(NULL);
        return;
    }
    
    File f = SD_MMC.open("/screensaver.raw", FILE_READ);
    if (!f) { hasScreenSaver = false; return; }
    uint8_t *buf = drv->getBuffer();
    int len = drv->getBufferLen();
    if (!buf) { f.close(); return; }
    
    uint8_t tmp[512];
    int total = 0;
    while (total < len) {
        int toRead = (len - total) > 512 ? 512 : (len - total);
        int n = f.read(tmp, toRead);
        if (n <= 0) break;
        memcpy(buf + total, tmp, n);
        total += n;
    }
    f.close();
    
    if (total == len) {
        for (int i = 0; i < len; i++) buf[i] = ~buf[i];
        drv->EPD_DisplayPart();
        hasScreenSaver = true;
    }
}

static String bookmarkPath(const String& bookPath) {
    String p = bookPath;
    int dot = p.lastIndexOf('.');
    if (dot > 0) p = p.substring(0, dot);
    // 安全替换：如果路径不以 /book/ 开头，强制使用 /bookmark/ 前缀
    if (p.startsWith("/book/")) {
        p = "/bookmark/" + p.substring(6);  // 精确前缀替换，避免 replace 误伤书名
    } else {
        if (p.startsWith("/")) p = p.substring(1);
        p = "/bookmark/" + p;
    }
    return p + "_bmk.dat";
}

void removeBookmarkFile(const String& bookPath) {
    String path = bookmarkPath(bookPath);
    if (SD_MMC.exists(path)) SD_MMC.remove(path);
}

void loadBookmarks(const String& bookPath) {
    bookmarkBookPath = bookPath;
    bookmarkList.clear();
    String path = bookmarkPath(bookPath);
    if (!SD_MMC.exists(path)) return;
    File f = SD_MMC.open(path, FILE_READ);
    if (!f) return;
    uint32_t off;
    while (f.read((uint8_t*)&off, 4) == 4) {
        bookmarkList.push_back(off);
    }
    f.close();
}

void saveBookmark(const String& bookPath, uint32_t offset) {
    if (!SD_MMC.exists("/bookmark")) SD_MMC.mkdir("/bookmark");
    loadBookmarks(bookPath);
    for (auto o : bookmarkList) if (o == offset) return;
    // FIFO 淘汰：最多保留 MAX_BOOKMARKS 条书签，超限时删除最旧的
    while (bookmarkList.size() >= MAX_BOOKMARKS) {
        bookmarkList.erase(bookmarkList.begin());
    }
    bookmarkList.push_back(offset);
    String path = bookmarkPath(bookPath);
    // ESP32 Arduino core 2.x 的 FILE_WRITE = O_APPEND，文件已存在时会追加而非覆盖，
    // 导致书签重复写入、文件膨胀。必须先 remove 再 open。
    SD_MMC.remove(path);
    File f = SD_MMC.open(path, FILE_WRITE);
    if (!f) return;
    for (auto o : bookmarkList) f.write((uint8_t*)&o, 4);
    f.close();
}

void deleteBookmark(const String& bookPath, int index) {
    if (index < 0 || index >= (int)bookmarkList.size()) return;
    bookmarkList.erase(bookmarkList.begin() + index);
    String path = bookmarkPath(bookPath);
    // 无论 remove 是否成功，open(FILE_WRITE) 在 O_APPEND 模式下都可能追加；
    // 先 remove，open 时若文件不存在则新建，避免追加到旧数据
    SD_MMC.remove(path);
    if (bookmarkList.empty()) return;
    File f = SD_MMC.open(path, FILE_WRITE);
    if (!f) return;
    for (auto off : bookmarkList) f.write((uint8_t*)&off, 4);
    f.close();
}

void createBookmarkPage() {
    // 边界保护：确保 selectedBookmarkIndex 不越界
    if (selectedBookmarkIndex < 0) selectedBookmarkIndex = 0;
    if (!bookmarkList.empty() && selectedBookmarkIndex >= (int)bookmarkList.size())
        selectedBookmarkIndex = (int)bookmarkList.size() - 1;

    // 不删除旧 bookmarkPage，避免意外删除活动屏幕
    bookmarkItemLabels.clear();
    prevSelectedBookmarkLabel = NULL;

    if (bookmarkPage) {
        lv_obj_clean(bookmarkPage);
    } else {
        bookmarkPage = lv_obj_create(NULL);
        lv_obj_set_size(bookmarkPage, SCREEN_WIDTH, SCREEN_HEIGHT);
        lv_obj_set_style_bg_color(bookmarkPage, lv_color_white(), 0);
    }
    lv_obj_set_style_pad_all(bookmarkPage, 5, 0);
    lv_obj_set_scroll_dir(bookmarkPage, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(bookmarkPage, LV_SCROLLBAR_MODE_ON);

    lv_obj_t *title = lv_label_create(bookmarkPage);
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_label_set_text(title, "书签");
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 5);

    lv_obj_t *line = lv_obj_create(bookmarkPage);
    lv_obj_set_size(line, SEPARATOR_W, SEPARATOR_H);
    lv_obj_set_style_bg_color(line, lv_color_black(), 0);
    lv_obj_set_style_border_width(line, 0, 0);
    lv_obj_align(line, LV_ALIGN_TOP_MID, 0, SEPARATOR_Y);

    if (bookmarkList.empty()) {
        lv_obj_t *empty = lv_label_create(bookmarkPage);
        lv_obj_set_style_text_font(empty, &APP_FONT, 0);
        lv_label_set_text(empty, "暂无书签\n\n阅读时双击 PWR 添加");
        lv_obj_align(empty, LV_ALIGN_CENTER, 0, 0);
        return;
    }

    const int LINE_H = LIST_LINE_H;
    const int startY = LIST_TOP_Y;
    // 在循环外统一打开文件，避免每次迭代都进行 SD 卡操作
    File bf;
    if (bookmarkBookPath.length() > 0) {
        bf = SD_MMC.open(bookmarkBookPath, FILE_READ);
    }
    for (size_t i = 0; i < bookmarkList.size(); i++) {
        String preview;
        if (bf) {
            // seek 失败时不能 continue 跳过 push_back，否则 bookmarkItemLabels
            // 比 bookmarkList 短，后续 selectedBookmarkIndex 索引会越界崩溃
            if (bf.seek(bookmarkList[i])) {
                char buf[257];
                int n = bf.read((uint8_t*)buf, 256);
                if (n > 0) {
                    buf[n] = 0;
                    preview = String(buf);
                    // 替换换行符为空格，确保多行内容拼接
                    preview.replace('\n', ' ');
                    preview.replace('\r', ' ');
                    // 合并连续空格
                    while (preview.indexOf("  ") >= 0) preview.replace("  ", " ");
                    preview.trim();
                    // UTF-8 安全截取前 8 个汉字
                    // Arduino String::substring 按字节索引操作，不能直接用于 UTF-8
                    // 改为手动遍历 UTF-8 序列，确保不截断多字节字符
                    {
                        int charCount = 0, bytePos = 0;
                        int len = preview.length();
                        while (bytePos < len && charCount < 8) {
                            uint8_t c = (uint8_t)preview[bytePos];
                            int seqLen;
                            if ((c & 0x80) == 0) seqLen = 1;
                            else if ((c & 0xE0) == 0xC0) seqLen = 2;
                            else if ((c & 0xF0) == 0xE0) seqLen = 3;
                            else if ((c & 0xF8) == 0xF0) seqLen = 4;
                            else seqLen = 1;
                            if (bytePos + seqLen > len) break;
                            bytePos += seqLen;
                            charCount++;
                        }
                        if (bytePos < len) preview = preview.substring(0, bytePos);
                    }
                }
            }
            // seek 失败或 read 失败时 preview 为空，但仍创建 label 保持索引一致
        }

        lv_obj_t *item = lv_label_create(bookmarkPage);
        lv_obj_set_style_text_font(item, &APP_FONT, 0);
        lv_obj_set_style_text_color(item, lv_color_black(), 0);
        if (preview.length() > 0) {
            lv_label_set_text_fmt(item, "%d %s", i + 1, preview.c_str());
        } else {
            lv_label_set_text_fmt(item, "%d", i + 1);
        }
        lv_label_set_long_mode(item, LV_LABEL_LONG_DOT);

        if ((int)i == selectedBookmarkIndex) {
            lv_obj_set_style_bg_color(item, lv_color_black(), 0);
            lv_obj_set_style_bg_opa(item, LV_OPA_COVER, 0);
            lv_obj_set_style_text_color(item, lv_color_white(), 0);
            prevSelectedBookmarkLabel = item;
        }
        lv_obj_set_pos(item, 5, startY + i * LINE_H);
        lv_obj_set_size(item, SCREEN_WIDTH - 10, LINE_H);
        bookmarkItemLabels.push_back(item);
    }
    if (bf) bf.close();

    lv_obj_set_content_height(bookmarkPage, startY + bookmarkList.size() * LINE_H + 10);

    // selectedBookmarkIndex 已在函数开头按 bookmarkList.size() 限制，
    // 但 seek 失败时 bookmarkItemLabels 可能更短，这里二次保护避免越界
    if (!bookmarkItemLabels.empty()) {
        int idx = selectedBookmarkIndex;
        if (idx < 0) idx = 0;
        if (idx >= (int)bookmarkItemLabels.size()) idx = (int)bookmarkItemLabels.size() - 1;
        lv_obj_scroll_to_view(bookmarkItemLabels[idx], LV_ANIM_OFF);
    }
}



static const char* helpPages[][14] = {
    {
        "[ 页面 1/5 ]",
        "[主页]",
        "PWR短按 -> 功能选择",
        "PWR长按 -> 关机",
        "PWR双击 -> 帮助",
        "BOOT短按 -> 锁屏",
        "自动锁屏->设置可调",
        "[功能选择]",
        "PWR短按切换 长按确认",
        "阅读/音乐/设置",
        "BOOT短按返回主页",
        "BOOT长按->传输/提示"
    },
    {
        "[ 页面 2/5 ]",
        "[阅读器]",
        "PWR短按 -> 下一页",
        "BOOT短按 -> 上一页",
        "PWR双击 -> 添加书签",
        "PWR长按 -> 菜单",
        "BOOT长按 -> 关闭回书架",
        "[菜单]",
        "PWR短按 -> 下一选项",
        "BOOT短按 -> 上一选项",
        "PWR长按 -> 确认",
        "BOOT长按 -> 返回阅读器"
    },
    {
        "[ 页面 3/5 ]",
        "[书架]",
        "PWR短按 -> 切换选中",
        "PWR长按 -> 打开书籍",
        "BOOT短按 -> 返回主页",
        "BOOT长按 -> 返回主页",
        "[WiFi \u4f20\u8f93]",
        "\u9996\u6b21: \u914d\u7f51\u8fde\u63a5WiFi",
        "\u4e4b\u540e: \u81ea\u52a8\u8fde\u63a5",
        "\u624b\u673a\u8bbf\u95eeIP\u4e0a\u4f20",
        "BOOT\u957f\u6309\u9000\u51fa",
        ""
    },
    {
        "[ 页面 4/5 ]",
        "[音乐列表]",
        "PWR/BOOT短按切换",
        "PWR长按播放",
        "BOOT长按返回选择页",
        "[播放器]",
        "PWR短按暂停/播放",
        "PWR长按进入设置",
        "BOOT短按下一曲",
        "BOOT长按上一曲",
        "[音乐设置]",
        "PWR短按向下切换",
        "BOOT短按向上切换",
        "PWR长按确认"
    },
    {
        "[ 页面 5/5 ]",
        "[音乐设置]",
        "音量:PWR+10/BOOT-10",
        "退出播放->返回列表",
        "BOOT长按返回列表",
        "[书签]",
        "PWR/BOOT短按切换",
        "PWR长按跳转"
    }
};
// 帮助页总数：从 helpPages 数组大小自动计算，避免与数组实际长度不同步
int helpTotalPages = sizeof(helpPages) / sizeof(helpPages[0]);

void createHelpPage() {
    if (helpPage) {
        lv_obj_clean(helpPage);
    } else {
        helpPage = lv_obj_create(NULL);
        lv_obj_set_size(helpPage, SCREEN_WIDTH, SCREEN_HEIGHT);
        lv_obj_set_style_bg_color(helpPage, lv_color_white(), 0);
    }
    
    // 帮助页行高：略小于字体行高以容纳更多条目（密集信息页）
    // 16 是经验值，在 200px 屏幕可显示 12 行（留出顶部标题空间）
    const int LINE_H = 16;
    // 越界保护：确保 helpCurrentPage 在有效范围 [0, 4]
    if (helpCurrentPage < 0 || helpCurrentPage >= helpTotalPages) helpCurrentPage = 0;
    for (int i = 0; i < (int)(sizeof(helpPages[0])/sizeof(helpPages[0][0])) && helpPages[helpCurrentPage][i] != NULL; i++) {
        const char *text = helpPages[helpCurrentPage][i];
        if (strlen(text) == 0) continue;
        lv_obj_t *label = lv_label_create(helpPage);
        lv_obj_set_style_text_font(label, &APP_FONT, 0);
        lv_obj_set_style_text_color(label, lv_color_black(), 0);
        lv_label_set_text(label, text);
        lv_obj_set_pos(label, 3, 2 + i * LINE_H);
    }
}

// ========== 功能选择页 ==========
static lv_obj_t *selectItemLabels[SELECT_ITEM_COUNT] = {NULL, NULL, NULL};
static const char* const SELECT_ITEM_NAMES[SELECT_ITEM_COUNT] = {"阅读", "音乐", "设置"};

void updateSelectHighlight() {
    for (int i = 0; i < SELECT_ITEM_COUNT; i++) {
        if (!selectItemLabels[i] || !lv_obj_is_valid(selectItemLabels[i])) continue;
        bool sel = (i == selectIndex);
        if (sel) {
            lv_obj_set_style_bg_color(selectItemLabels[i], lv_color_black(), 0);
            lv_obj_set_style_bg_opa(selectItemLabels[i], LV_OPA_COVER, 0);
            lv_obj_set_style_text_color(selectItemLabels[i], lv_color_white(), 0);
        } else {
            lv_obj_set_style_bg_opa(selectItemLabels[i], LV_OPA_TRANSP, 0);
            lv_obj_set_style_text_color(selectItemLabels[i], lv_color_black(), 0);
        }
    }
    if (selectPage) lv_obj_invalidate(selectPage);
}

void createSelectPage() {
    for (int i = 0; i < SELECT_ITEM_COUNT; i++) selectItemLabels[i] = NULL;

    if (selectPage) {
        lv_obj_clean(selectPage);
    } else {
        selectPage = lv_obj_create(NULL);
        lv_obj_set_size(selectPage, SCREEN_WIDTH, SCREEN_HEIGHT);
        lv_obj_set_style_bg_color(selectPage, lv_color_white(), 0);
    }
    lv_obj_set_style_pad_all(selectPage, 5, 0);

    // 标题
    lv_obj_t *title = lv_label_create(selectPage);
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_obj_set_style_text_color(title, lv_color_black(), 0);
    lv_label_set_text(title, "功能选择");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 6);

    // 分割线
    lv_obj_t *sep = lv_obj_create(selectPage);
    lv_obj_set_size(sep, SEPARATOR_W, SEPARATOR_H);
    lv_obj_set_style_bg_color(sep, lv_color_black(), 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_align(sep, LV_ALIGN_TOP_MID, 0, SEPARATOR_Y);

    // 3 个选项（垂直列表）
    const int ITEM_START_Y = 40;
    for (int i = 0; i < SELECT_ITEM_COUNT; i++) {
        selectItemLabels[i] = lv_label_create(selectPage);
        lv_obj_set_style_text_font(selectItemLabels[i], &APP_FONT, 0);
        lv_obj_set_style_text_color(selectItemLabels[i], lv_color_black(), 0);
        lv_label_set_text(selectItemLabels[i], SELECT_ITEM_NAMES[i]);
        lv_obj_set_pos(selectItemLabels[i], 10, ITEM_START_Y + i * LIST_LINE_H);
        lv_obj_set_size(selectItemLabels[i], SEPARATOR_W, LIST_LINE_H);
    }

    updateSelectHighlight();
}

// ========== 系统设置页面 ==========

void updateSettingsDisplay() {
    // 刷新关机/锁屏选项文字（切换选项后调用）
    if (settingsItemLabels[0]) {
        String s = "关机: ";
        s += SHUTDOWN_OPTION_NAMES[settingsShutdownOptionIdx];
        lv_label_set_text(settingsItemLabels[0], s.c_str());
    }
    if (settingsItemLabels[1]) {
        String s = "锁屏: ";
        s += LOCK_OPTION_NAMES[settingsLockOptionIdx];
        lv_label_set_text(settingsItemLabels[1], s.c_str());
    }
}

void updateSettingsHighlight() {
    for (int i = 0; i < SETTINGS_ITEM_COUNT; i++) {
        if (!settingsItemLabels[i] || !lv_obj_is_valid(settingsItemLabels[i])) continue;
        bool sel = (i == settingsSelectedIndex);
        if (sel) {
            lv_obj_set_style_bg_color(settingsItemLabels[i], lv_color_black(), 0);
            lv_obj_set_style_bg_opa(settingsItemLabels[i], LV_OPA_COVER, 0);
            lv_obj_set_style_text_color(settingsItemLabels[i], lv_color_white(), 0);
        } else {
            lv_obj_set_style_bg_opa(settingsItemLabels[i], LV_OPA_TRANSP, 0);
            lv_obj_set_style_text_color(settingsItemLabels[i], lv_color_black(), 0);
        }
    }
    if (settingsPage) lv_obj_invalidate(settingsPage);
}

void createSettingsPage() {
    for (int i = 0; i < SETTINGS_ITEM_COUNT; i++) settingsItemLabels[i] = NULL;

    if (settingsPage) {
        lv_obj_clean(settingsPage);
    } else {
        settingsPage = lv_obj_create(NULL);
        lv_obj_set_size(settingsPage, SCREEN_WIDTH, SCREEN_HEIGHT);
        lv_obj_set_style_bg_color(settingsPage, lv_color_white(), 0);
    }
    lv_obj_set_style_pad_all(settingsPage, 5, 0);

    // 标题
    lv_obj_t *title = lv_label_create(settingsPage);
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_obj_set_style_text_color(title, lv_color_black(), 0);
    lv_label_set_text(title, "设置");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 6);

    // 分割线
    lv_obj_t *sep = lv_obj_create(settingsPage);
    lv_obj_set_size(sep, SEPARATOR_W, SEPARATOR_H);
    lv_obj_set_style_bg_color(sep, lv_color_black(), 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_align(sep, LV_ALIGN_TOP_MID, 0, SEPARATOR_Y);

    // 5 个设置项（垂直列表）：关机/锁屏/同步时间/WiFi传输/闹钟
    const int ITEM_START_Y = 40;
    for (int i = 0; i < SETTINGS_ITEM_COUNT; i++) {
        settingsItemLabels[i] = lv_label_create(settingsPage);
        lv_obj_set_style_text_font(settingsItemLabels[i], &APP_FONT, 0);
        lv_obj_set_style_text_color(settingsItemLabels[i], lv_color_black(), 0);
        lv_obj_set_pos(settingsItemLabels[i], 10, ITEM_START_Y + i * LIST_LINE_H);
        lv_obj_set_size(settingsItemLabels[i], SEPARATOR_W, LIST_LINE_H);
    }

    // 设置各项文字
    updateSettingsDisplay();
    lv_label_set_text(settingsItemLabels[2], "同步时间");
    lv_label_set_text(settingsItemLabels[3], "WiFi传输");
    lv_label_set_text(settingsItemLabels[4], "闹钟");

    updateSettingsHighlight();
}

// ========== 闹钟设置页面 ==========

void updateAlarmDisplay() {
    if (alarmItemLabels[0]) {
        String s = "闹钟: ";
        s += alarmEnabled ? "开" : "关";
        lv_label_set_text(alarmItemLabels[0], s.c_str());
    }
    if (alarmItemLabels[1]) {
        char buf[16];
        snprintf(buf, sizeof(buf), "时: %02d", alarmHour);
        lv_label_set_text(alarmItemLabels[1], buf);
    }
    if (alarmItemLabels[2]) {
        char buf[16];
        snprintf(buf, sizeof(buf), "分: %02d", alarmMinute);
        lv_label_set_text(alarmItemLabels[2], buf);
    }
}

void updateAlarmHighlight() {
    for (int i = 0; i < ALARM_ITEM_COUNT; i++) {
        if (!alarmItemLabels[i] || !lv_obj_is_valid(alarmItemLabels[i])) continue;
        bool sel = (i == alarmSelectedIndex);
        if (sel) {
            lv_obj_set_style_bg_color(alarmItemLabels[i], lv_color_black(), 0);
            lv_obj_set_style_bg_opa(alarmItemLabels[i], LV_OPA_COVER, 0);
            lv_obj_set_style_text_color(alarmItemLabels[i], lv_color_white(), 0);
        } else {
            lv_obj_set_style_bg_opa(alarmItemLabels[i], LV_OPA_TRANSP, 0);
            lv_obj_set_style_text_color(alarmItemLabels[i], lv_color_black(), 0);
        }
    }
    if (alarmPage) lv_obj_invalidate(alarmPage);
}

void createAlarmPage() {
    for (int i = 0; i < ALARM_ITEM_COUNT; i++) alarmItemLabels[i] = NULL;

    if (alarmPage) {
        lv_obj_clean(alarmPage);
    } else {
        alarmPage = lv_obj_create(NULL);
        lv_obj_set_size(alarmPage, SCREEN_WIDTH, SCREEN_HEIGHT);
        lv_obj_set_style_bg_color(alarmPage, lv_color_white(), 0);
    }
    lv_obj_set_style_pad_all(alarmPage, 5, 0);

    // 标题
    lv_obj_t *title = lv_label_create(alarmPage);
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_obj_set_style_text_color(title, lv_color_black(), 0);
    lv_label_set_text(title, "闹钟");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 6);

    // 分割线
    lv_obj_t *sep = lv_obj_create(alarmPage);
    lv_obj_set_size(sep, SEPARATOR_W, SEPARATOR_H);
    lv_obj_set_style_bg_color(sep, lv_color_black(), 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_align(sep, LV_ALIGN_TOP_MID, 0, SEPARATOR_Y);

    // 3 个闹钟项（垂直列表）：开关/时/分
    const int ITEM_START_Y = 45;
    for (int i = 0; i < ALARM_ITEM_COUNT; i++) {
        alarmItemLabels[i] = lv_label_create(alarmPage);
        lv_obj_set_style_text_font(alarmItemLabels[i], &APP_FONT, 0);
        lv_obj_set_style_text_color(alarmItemLabels[i], lv_color_black(), 0);
        lv_obj_set_pos(alarmItemLabels[i], 10, ITEM_START_Y + i * LIST_LINE_H);
        lv_obj_set_size(alarmItemLabels[i], SEPARATOR_W, LIST_LINE_H);
    }

    // 闹钟音频缺失提示：未上传 alarm.mp3 时提示用户去 WiFi传输 上传
    if (!hasAlarmSound()) {
        lv_obj_t *audioHint = lv_label_create(alarmPage);
        lv_obj_set_style_text_font(audioHint, &APP_FONT, 0);
        lv_obj_set_style_text_color(audioHint, lv_color_black(), 0);
        lv_obj_set_width(audioHint, SCREEN_WIDTH - 10);
        lv_label_set_long_mode(audioHint, LV_LABEL_LONG_WRAP);
        lv_label_set_text(audioHint, "请上传闹钟音频\n设置→WiFi传输→闹钟音频");
        lv_obj_set_style_text_align(audioHint, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(audioHint, LV_ALIGN_BOTTOM_MID, 0, -10);
    }

    updateAlarmDisplay();
    updateAlarmHighlight();
}

void createAlarmFirePage() {
    if (alarmFirePage) {
        lv_obj_clean(alarmFirePage);
    } else {
        alarmFirePage = lv_obj_create(NULL);
        lv_obj_set_size(alarmFirePage, SCREEN_WIDTH, SCREEN_HEIGHT);
        lv_obj_set_style_bg_color(alarmFirePage, lv_color_white(), 0);
    }

    lv_obj_t *title = lv_label_create(alarmFirePage);
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_obj_set_style_text_color(title, lv_color_black(), 0);
    lv_label_set_text(title, "闹钟");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 30);

    char buf[16];
    snprintf(buf, sizeof(buf), "%02d:%02d", alarmHour, alarmMinute);
    lv_obj_t *timeLbl = lv_label_create(alarmFirePage);
    lv_obj_set_style_text_font(timeLbl, &APP_FONT, 0);
    lv_obj_set_style_text_color(timeLbl, lv_color_black(), 0);
    lv_label_set_text(timeLbl, buf);
    lv_obj_align(timeLbl, LV_ALIGN_TOP_MID, 0, 80);

    lv_obj_t *hint = lv_label_create(alarmFirePage);
    lv_obj_set_style_text_font(hint, &APP_FONT, 0);
    lv_obj_set_style_text_color(hint, lv_color_black(), 0);
    lv_label_set_text(hint, "按键关闭");
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 140);
}

bool loadAlarm() {
    alarmEnabled = false;
    alarmHour = 7;
    alarmMinute = 0;

    if (sdMounted && SD_MMC.exists(ALARM_PATH)) {
        File f = SD_MMC.open(ALARM_PATH, FILE_READ);
        if (f) {
            JsonDocument doc;
            DeserializationError err = deserializeJson(doc, f);
            f.close();
            if (!err) {
                alarmEnabled = doc["enabled"] | false;
                alarmHour = doc["hour"] | 7;
                alarmMinute = doc["minute"] | 0;
                if (alarmHour < 0 || alarmHour > 23) alarmHour = 7;
                if (alarmMinute < 0 || alarmMinute > 59) alarmMinute = 0;
            }
        }
    }
    Serial.printf("[ALARM] Loaded: enabled=%d, %02d:%02d\n", alarmEnabled, alarmHour, alarmMinute);
    return true;
}

void saveAlarm() {
    if (!sdMounted) return;
    if (SD_MMC.exists(ALARM_PATH)) SD_MMC.remove(ALARM_PATH);
    File f = SD_MMC.open(ALARM_PATH, FILE_WRITE);
    if (!f) return;
    JsonDocument doc;
    doc["enabled"] = alarmEnabled;
    doc["hour"] = alarmHour;
    doc["minute"] = alarmMinute;
    serializeJson(doc, f);
    f.close();
    Serial.printf("[ALARM] Saved: enabled=%d, %02d:%02d\n", alarmEnabled, alarmHour, alarmMinute);
}

void cycleShutdownOption() {
    settingsShutdownOptionIdx = (settingsShutdownOptionIdx + 1) % SHUTDOWN_OPTION_COUNT;
    settingsAutoShutdownMs = SHUTDOWN_OPTIONS[settingsShutdownOptionIdx];
}

void cycleLockOption() {
    settingsLockOptionIdx = (settingsLockOptionIdx + 1) % LOCK_OPTION_COUNT;
    settingsAutoLockMs = LOCK_OPTIONS[settingsLockOptionIdx];
}

bool loadSettings() {
    // 默认值
    settingsShutdownOptionIdx = 4;  // 永不
    settingsLockOptionIdx = 2;      // 10分钟

    if (sdMounted && SD_MMC.exists(SETTINGS_PATH)) {
        File f = SD_MMC.open(SETTINGS_PATH, FILE_READ);
        if (f) {
            JsonDocument doc;
            DeserializationError err = deserializeJson(doc, f);
            f.close();
            if (!err) {
                int sIdx = doc["shutdown_idx"] | 0;
                int lIdx = doc["lock_idx"] | 2;
                if (sIdx >= 0 && sIdx < SHUTDOWN_OPTION_COUNT) settingsShutdownOptionIdx = sIdx;
                if (lIdx >= 0 && lIdx < LOCK_OPTION_COUNT) settingsLockOptionIdx = lIdx;
            }
        }
    }

    settingsAutoShutdownMs = SHUTDOWN_OPTIONS[settingsShutdownOptionIdx];
    settingsAutoLockMs = LOCK_OPTIONS[settingsLockOptionIdx];
    Serial.printf("[SETTINGS] Loaded: shutdown=%lu ms, lock=%lu ms\n",
                  settingsAutoShutdownMs, settingsAutoLockMs);
    return true;
}

void saveSettings() {
    if (!sdMounted) return;
    if (SD_MMC.exists(SETTINGS_PATH)) SD_MMC.remove(SETTINGS_PATH);
    File f = SD_MMC.open(SETTINGS_PATH, FILE_WRITE);
    if (!f) return;
    JsonDocument doc;
    doc["shutdown_idx"] = settingsShutdownOptionIdx;
    doc["lock_idx"] = settingsLockOptionIdx;
    serializeJson(doc, f);
    f.close();
    Serial.printf("[SETTINGS] Saved: shutdown_idx=%d, lock_idx=%d\n",
                  settingsShutdownOptionIdx, settingsLockOptionIdx);
}

void createMainPage() {
    batteryLabel = NULL;  // 即将重建，先置空防止悬空指针
    timeLabel = NULL;
    dateLabel = NULL;
    hintLabel = NULL;
    mainInfoLabel = NULL;
    // 检查 mainPage 是否仍有效（非 NULL 且未被 LVGL 删除）
    if (!mainPage || !lv_obj_is_valid(mainPage)) {
        // 旧 mainPage 已失效 — 创建全新屏幕对象，不依赖 lv_scr_act()
        // lv_scr_act() 可能返回 readerPage/shelfPage 等任意页面，清理会误伤
        mainPage = lv_obj_create(NULL);
        lv_obj_set_size(mainPage, SCREEN_WIDTH, SCREEN_HEIGHT);
    }
    lv_obj_t *scr = mainPage;
    lv_obj_clean(scr);
    lv_obj_set_style_bg_color(scr, lv_color_white(), 0);

    // 已删除标题和分割线，时间居中显示

    if (wifiConfigLoaded) {
        // 已配网：显示时间和日期（时间放大，仅 HH:MM）
        timeLabel = lv_label_create(scr);
        // 使用 montserrat 32 大号数字字体显示时间（lv_conf.h 已启用）
        lv_obj_set_style_text_font(timeLabel, &lv_font_montserrat_32, 0);
        lv_obj_set_style_text_color(timeLabel, lv_color_black(), 0);
        lv_label_set_text(timeLabel, "--:--");
        lv_obj_align(timeLabel, LV_ALIGN_TOP_MID, 0, 35);

        dateLabel = lv_label_create(scr);
        lv_obj_set_style_text_font(dateLabel, &APP_FONT, 0);
        lv_obj_set_style_text_color(dateLabel, lv_color_black(), 0);
        lv_label_set_text(dateLabel, "----\u5e74--\u6708--\u65e5");
        lv_obj_align(dateLabel, LV_ALIGN_TOP_MID, 0, 95);

        // 闹钟提示（启用时显示）
        if (alarmEnabled) {
            lv_obj_t *alarmHint = lv_label_create(scr);
            lv_obj_set_style_text_font(alarmHint, &APP_FONT, 0);
            lv_obj_set_style_text_color(alarmHint, lv_color_black(), 0);
            char buf[24];
            snprintf(buf, sizeof(buf), "闹钟 %02d:%02d", alarmHour, alarmMinute);
            lv_label_set_text(alarmHint, buf);
            lv_obj_align(alarmHint, LV_ALIGN_TOP_MID, 0, 135);
        }

        // 立即更新一次时间显示
        updateMainPageTime();
    } else {
        // 未配网：提示去设置页面进行 WiFi传输
        hintLabel = lv_label_create(scr);
        lv_obj_set_style_text_font(hintLabel, &APP_FONT, 0);
        lv_obj_set_style_text_color(hintLabel, lv_color_black(), 0);
        lv_obj_set_width(hintLabel, SCREEN_WIDTH - 10);
        lv_label_set_long_mode(hintLabel, LV_LABEL_LONG_WRAP);
        lv_label_set_text(hintLabel,
            "未配网\n"
            "PWR短按 → 选择页\n"
            "选择 设置 → WiFi传输");
        lv_obj_set_style_text_align(hintLabel, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(hintLabel, LV_ALIGN_TOP_MID, 0, 50);
    }

    // 电量
    batteryLabel = lv_label_create(scr);
    lv_obj_set_style_text_font(batteryLabel, &APP_FONT, 0);
    lv_label_set_text(batteryLabel, "\u7535\u91cf: --");
    lv_obj_align(batteryLabel, LV_ALIGN_BOTTOM_MID, 0, -10);

    updateBatteryDisplay();
}

// ========== 主页时间更新 ==========

void updateMainPageTime() {
    if (!timeLabel || !lv_obj_is_valid(timeLabel)) return;
    if (!dateLabel || !lv_obj_is_valid(dateLabel)) return;

    struct tm timeinfo;
    if (!getLocalTime(&timeinfo, 100)) {
        // 时间未同步
        lv_label_set_text(timeLabel, "--:--");
        lv_label_set_text(dateLabel, "\u65f6\u95f4\u540c\u6b65\u4e2d...");
        return;
    }

    // 仅显示 HH:MM（已删除秒数，配合大号字体）
    char timeStr[8];
    snprintf(timeStr, sizeof(timeStr), "%02d:%02d",
             timeinfo.tm_hour, timeinfo.tm_min);
    lv_label_set_text(timeLabel, timeStr);

    // 星期：tm_wday: 0=周日, 1=周一, ..., 6=周六
    const char* weekdays[] = {"\u65e5", "\u4e00", "\u4e8c", "\u4e09", "\u56db", "\u4e94", "\u516d"};
    char dateStr[32];
    snprintf(dateStr, sizeof(dateStr), "%04d\u5e74%02d\u6708%02d\u65e5 \u5468%s",
             timeinfo.tm_year + 1900, timeinfo.tm_mon + 1, timeinfo.tm_mday,
             weekdays[timeinfo.tm_wday]);
    lv_label_set_text(dateLabel, dateStr);
}

bool isTimeSynced() {
    struct tm timeinfo;
    return getLocalTime(&timeinfo, 0);
}

void createBookshelfPage() {
    if (selectedBookIndex >= (int)bookList.size() && bookList.size() > 0) {
        selectedBookIndex = bookList.size() - 1;
    }
    if (selectedBookIndex < 0) selectedBookIndex = 0;

    // 不删除旧 shelfPage，避免意外删除活动屏幕
    bookItemLabels.clear();
    prevSelectedBookLabel = NULL;

    if (shelfPage) {
        lv_obj_clean(shelfPage);
    } else {
        shelfPage = lv_obj_create(NULL);
    }
    lv_obj_set_size(shelfPage, SCREEN_WIDTH, SCREEN_HEIGHT);
    lv_obj_set_style_bg_color(shelfPage, lv_color_white(), 0);
    lv_obj_set_style_pad_all(shelfPage, 5, 0);
    lv_obj_set_scroll_dir(shelfPage, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(shelfPage, LV_SCROLLBAR_MODE_ON);

    lv_obj_t *title = lv_label_create(shelfPage);
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_label_set_text(title, "我的书架");
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 5);

    lv_obj_t *line = lv_obj_create(shelfPage);
    lv_obj_set_size(line, SEPARATOR_W, SEPARATOR_H);
    lv_obj_set_style_bg_color(line, lv_color_black(), 0);
    lv_obj_set_style_border_width(line, 0, 0);
    lv_obj_align(line, LV_ALIGN_TOP_MID, 0, SEPARATOR_Y);

    if (bookList.empty()) {
        lv_obj_t *empty = lv_label_create(shelfPage);
        lv_obj_set_style_text_font(empty, &APP_FONT, 0);
        lv_label_set_text(empty, "(书架上还没有书)");
        lv_obj_center(empty);
        return;
    }

    const int lineHeight = LIST_LINE_H;
    const int startY = 40;
    for (size_t i = 0; i < bookList.size(); i++) {
        lv_obj_t *label = lv_label_create(shelfPage);
        lv_obj_set_style_text_font(label, &APP_FONT, 0);
        lv_obj_set_style_text_color(label, lv_color_black(), 0);
        lv_label_set_text(label, bookList[i].name.c_str());
        lv_obj_set_pos(label, 5, startY + i * lineHeight);
        lv_obj_set_size(label, SCREEN_WIDTH - 10, lineHeight);
        lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
        bookItemLabels.push_back(label);
    }

    lv_obj_set_content_height(shelfPage, startY + bookList.size() * lineHeight + 10);

    if (!bookItemLabels.empty()) {
        lv_obj_t *first = bookItemLabels[selectedBookIndex];
        lv_obj_set_style_bg_color(first, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(first, LV_OPA_COVER, 0);
        lv_obj_set_style_text_color(first, lv_color_white(), 0);
        prevSelectedBookLabel = first;
        lv_obj_scroll_to_view(first, LV_ANIM_OFF);
    }
}

lv_obj_t *lineLabels[MAX_PAGE_LINES] = {NULL};

void createReaderPage() {
    Serial.printf("[BOOK] createReaderPage: enter\n");
    // 先重置所有 label 指针，防止 displayReaderPage 读到悬空指针
    for (int i = 0; i < MAX_PAGE_LINES; i++) lineLabels[i] = NULL;

    // 如果 readerPage 已被 LVGL 删除（对象无效），重新创建
    if (readerPage && !lv_obj_is_valid(readerPage)) readerPage = NULL;

    if (readerPage) {
        lv_obj_clean(readerPage);
    } else {
        readerPage = lv_obj_create(NULL);
    }
    lv_obj_set_size(readerPage, SCREEN_WIDTH, SCREEN_HEIGHT);
    lv_obj_set_style_bg_color(readerPage, lv_color_white(), 0);
    lv_obj_set_style_pad_all(readerPage, 0, 0);

    int nLines = reader.getPageLines();
    int fontLH = reader.getFontLineHeight();
    int labelW = SCREEN_WIDTH - LEFT_MARGIN - RIGHT_MARGIN;
    // labelW 下限保护：极端小屏幕（SCREEN_WIDTH < LEFT_MARGIN + RIGHT_MARGIN）时为负数，
    // 传入 lv_obj_set_size 负值时 LVGL 行为未定义。与 maxAvailH 的处理保持对称
    if (labelW < 1) labelW = 1;
    Serial.printf("[BOOK] createReaderPage: nLines=%d fontLH=%d labelW=%d\n",
                  nLines, fontLH, labelW);

    // 先清空旧指针
    for (int i = 0; i < MAX_PAGE_LINES; i++) lineLabels[i] = NULL;

    // 创建 pageLines 个行 label（运行时测量值，不再硬编码）
    // label 高度上限：不超过可用高度（SCREEN_HEIGHT - TOP_MARGIN - BOTTOM_MARGIN），
    // 防止超大字体下 label 底部越出屏幕
    int maxAvailH = SCREEN_HEIGHT - TOP_MARGIN - BOTTOM_MARGIN;
    if (maxAvailH < 1) maxAvailH = 1;
    for (int i = 0; i < nLines && i < MAX_PAGE_LINES; i++) {
        lineLabels[i] = lv_label_create(readerPage);
        lv_obj_set_style_text_font(lineLabels[i], &APP_FONT, 0);
        lv_obj_set_style_text_color(lineLabels[i], lv_color_black(), 0);
        int labelH = fontLH;
        if (labelH > maxAvailH) labelH = maxAvailH;  // 防止越出屏幕
        lv_obj_set_size(lineLabels[i], labelW, labelH);
        // 用 LV_LABEL_LONG_CLIP 而非 LV_LABEL_LONG_DOT：
        // DOT 模式超宽时把字符替换为 "..."（内容丢失）；
        // CLIP 模式只裁剪像素，字符在内存中完整保留，左半部分仍可见。
        // layoutPage 已按 safeMaxWidth 排版，正常情况不会溢出；
        // 极端情况（单字符宽于 label）下 CLIP 保证内容不丢失。
        lv_label_set_long_mode(lineLabels[i], LV_LABEL_LONG_CLIP);
        // label 溢出方向：仅水平裁剪，垂直方向完整显示（行高已适配）
        lv_obj_set_style_clip_corner(lineLabels[i], false, 0);
        lv_obj_set_pos(lineLabels[i], LEFT_MARGIN, TOP_MARGIN + i * fontLH);
    }
    Serial.printf("[BOOK] createReaderPage: done\n");
}

// 使用 CachedPage 数据显示阅读页（含逐行两端对齐）
void displayReaderPage(const CachedPage& page) {
    Serial.printf("[BOOK] displayReaderPage: enter readerPage=%p valid=%d\n",
                  readerPage, readerPage ? lv_obj_is_valid(readerPage) : 0);
    if (!readerPage || !lv_obj_is_valid(readerPage)) {
        Serial.printf("[BOOK] displayReaderPage: readerPage invalid -> return\n");
        return;
    }
    int nLines = reader.getPageLines();
    int lineStart = 0;
    int totalLen = page.text.length();
    int labelW = SCREEN_WIDTH - LEFT_MARGIN - RIGHT_MARGIN;
    if (labelW < 1) labelW = 1;
    Serial.printf("[BOOK] displayReaderPage: nLines=%d totalLen=%d lineCount=%u\n",
                  nLines, totalLen, page.lineCount);

    for (int i = 0; i < nLines && i < MAX_PAGE_LINES; i++) {
        if (!lineLabels[i] || !lv_obj_is_valid(lineLabels[i])) continue;

        if (i >= page.lineCount) {
            lv_obj_add_flag(lineLabels[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }

        lv_obj_clear_flag(lineLabels[i], LV_OBJ_FLAG_HIDDEN);

        // 提取第 i 行文本
        int nl = page.text.indexOf('\n', lineStart);
        String lineText;
        if (nl >= 0 && nl < totalLen) {
            lineText = page.text.substring(lineStart, nl);
            lineStart = nl + 1;
        } else if (lineStart < totalLen) {
            lineText = page.text.substring(lineStart);
            lineStart = totalLen;
        } else {
            lineText = "";
        }

        lv_label_set_text(lineLabels[i], lineText.c_str());

        // ---- 渲染后实测行宽 + 自动降低 letter_space 重试 ----
        // layoutPage 用 getCharWidth 逐字累加估算行宽，但 LVGL 实际渲染时可能因
        // kerning / ligature / 字体缺失字形 fallback 等原因产生偏差。
        // 极端场景下实际行宽 > labelW，末字像素会被 CLIP 裁剪（字符本身不丢，仅裁剪像素）。
        // 此处用 lv_txt_get_size 实测渲染行宽，超宽时降低 letter_space 重试。
        // 使用二分法查找最大的不超宽 letter_space，最多 log2(256) = 8 次测量，
        // 比逐像素下降（最坏 255 次）快 30 倍，对翻页性能几乎无影响。
        int16_t ls = page.lineLetterSpace[i];
        if (ls > 0 && !lineText.isEmpty()) {
            const lv_font_t* font = lv_obj_get_style_text_font(lineLabels[i], 0);
            lv_point_t actualSize;
            lv_txt_get_size(&actualSize, lineText.c_str(), font, ls, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
            if (actualSize.x > labelW) {
                // 二分查找：在 [-2, ls] 范围内找最大的不超宽 letter_space
                // 允许微负值压缩字符间距，避免 best=0 仍超宽时末字被 CLIP 不可见
                const int MIN_LS = -2;
                int lo = MIN_LS, hi = ls, best = MIN_LS;
                while (lo <= hi) {
                    int mid = (lo + hi) / 2;
                    lv_txt_get_size(&actualSize, lineText.c_str(), font, mid, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
                    if (actualSize.x <= labelW) {
                        best = mid;
                        lo = mid + 1;
                    } else {
                        hi = mid - 1;
                    }
                }
                ls = (int16_t)best;
            }
        }
        lv_obj_set_style_text_letter_space(lineLabels[i], ls, 0);
    }
    // 超出 pageLines 的旧 label（如果存在）隐藏
    for (int i = nLines; i < MAX_PAGE_LINES; i++) {
        if (lineLabels[i]) lv_obj_add_flag(lineLabels[i], LV_OBJ_FLAG_HIDDEN);
    }
    Serial.printf("[BOOK] displayReaderPage: done\n");
}

void createMenuPage() {
    if (menuPage) {
        lv_obj_clean(menuPage);
    } else {
        menuPage = lv_obj_create(NULL);
    }
    lv_obj_set_size(menuPage, SCREEN_WIDTH, SCREEN_HEIGHT);
    lv_obj_set_style_bg_color(menuPage, lv_color_white(), 0);
    lv_obj_set_style_pad_all(menuPage, PAGE_PAD, 0);

    lv_obj_t *title = lv_label_create(menuPage);
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    String shortName = currentBookName;
    if (shortName.length() > 20) shortName = Reader::utf8SafeSubstring(shortName, 18) + "...";
    lv_label_set_text_fmt(title, "菜单: %s", shortName.c_str());
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, PAGE_PAD, TITLE_Y);

    const char *options[] = {" 章节跳转", " 书签管理", " 删除本书"};
    for (int i = 0; i < 3; i++) {
        lv_obj_t *opt = lv_label_create(menuPage);
        lv_obj_set_style_text_font(opt, &APP_FONT, 0);
        lv_label_set_text(opt, options[i]);
        lv_obj_set_pos(opt, 10, LIST_TOP_Y + i * LIST_LINE_H);
        lv_obj_set_size(opt, SEPARATOR_W, LIST_LINE_H);
        menuOptionLabels[i] = opt;
    }

    lv_obj_t *info = lv_label_create(menuPage);
    lv_obj_set_style_text_font(info, &APP_FONT, 0);
    if (reader.isOpen()) {
        uint32_t chIdx = reader.getCurrentChapterIndex();
        int32_t pageInCh = reader.getCurrentPageInChapter();
        uint32_t totalCh = reader.chapterMgr.getCount();
        lv_label_set_text_fmt(info, "第%lu章 第%d页  共%lu章",
                              chIdx + 1, (int)(pageInCh + 1), totalCh);
    } else {
        lv_label_set_text(info, "进度: --");
    }
    lv_obj_align(info, LV_ALIGN_BOTTOM_LEFT, 10, -10);

    menuSelectedIndex = 0;
    if (menuOptionLabels[0] != NULL) {
        lv_obj_set_style_bg_color(menuOptionLabels[0], lv_color_black(), 0);
        lv_obj_set_style_bg_opa(menuOptionLabels[0], LV_OPA_COVER, 0);
        lv_obj_set_style_text_color(menuOptionLabels[0], lv_color_white(), 0);
    }
    for (int i = 1; i < 3; i++) {
        if (menuOptionLabels[i] != NULL) {
            lv_obj_set_style_bg_opa(menuOptionLabels[i], LV_OPA_TRANSP, 0);
            lv_obj_set_style_text_color(menuOptionLabels[i], lv_color_black(), 0);
        }
    }
}

// createAdjustProgressPage 已删除（百分比跳转功能移除）
// 删除成功提示使用 loop() 中 lv_layer_top() 覆盖层

// ========== WiFi 配置管理 ==========

bool loadWiFiConfig() {
    if (!sdMounted) return false;
    if (!SD_MMC.exists(WIFI_CONFIG_PATH)) return false;
    File f = SD_MMC.open(WIFI_CONFIG_PATH, FILE_READ);
    if (!f) return false;

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, f);
    f.close();
    if (err) return false;

    String ssid = doc["ssid"].as<String>();
    String password = doc["password"].as<String>();
    int fail = doc["fail"] | 0;

    // 边界校验：SSID 不能为空，长度不超过 32（IEEE 802.11 标准）
    if (ssid.length() == 0 || ssid.length() > 32) return false;

    wifiConfigSSID = ssid;
    wifiConfigPassword = password;
    wifiFailCount = fail;
    wifiConfigLoaded = true;
    Serial.printf("[WIFI] Config loaded: ssid='%s' fail=%d\n", ssid.c_str(), fail);
    return true;
}

void saveWiFiConfig(const String& ssid, const String& password, int fail) {
    if (!sdMounted) {
        Serial.println("[WIFI] saveWiFiConfig: SD not mounted, skipped");
        return;
    }
    // 先删除旧文件，避免 ESP32 Arduino core 2.x 的 O_APPEND 追加问题
    if (SD_MMC.exists(WIFI_CONFIG_PATH)) SD_MMC.remove(WIFI_CONFIG_PATH);
    File f = SD_MMC.open(WIFI_CONFIG_PATH, FILE_WRITE);
    if (!f) {
        Serial.println("[WIFI] saveWiFiConfig: open file failed");
        return;
    }
    JsonDocument doc;
    doc["ssid"] = ssid;
    doc["password"] = password;
    doc["fail"] = fail;
    serializeJson(doc, f);
    f.close();
    Serial.printf("[WIFI] Config saved: ssid='%s' fail=%d\n", ssid.c_str(), fail);
}

void clearWiFiConfig() {
    if (sdMounted && SD_MMC.exists(WIFI_CONFIG_PATH)) {
        SD_MMC.remove(WIFI_CONFIG_PATH);
        Serial.println("[WIFI] Config cleared");
    }
    wifiConfigSSID = "";
    wifiConfigPassword = "";
    wifiFailCount = 0;
    wifiConfigLoaded = false;
}

int tryConnectSTA(const String& ssid, const String& password, int timeoutMs) {
    // 注册事件回调（自动移除旧注册，重置标志）
    registerWiFiEvent();
    connState = WCONN_CONNECTING;  // 使 onWiFiEvent 能记录认证失败

    WiFi.mode(WIFI_STA);
    WiFi.begin(ssid.c_str(), password.c_str());
    Serial.printf("[WIFI] Connecting to '%s'...\n", ssid.c_str());

    unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED && elapsed(start) < (unsigned long)timeoutMs) {
        // 通过事件回调检测认证失败：authFailed 标志在断开回调中被设置，
        // 无论状态机当前处于什么瞬态都能可靠捕获
        if (wifiAuthFailed) {
            Serial.printf("[WIFI] Auth failed (reason=%d), likely wrong password\n", wifiDisconnectReason);
            connState = WCONN_IDLE;  // 先置状态，防止 disconnect 事件被误记录
            WiFi.disconnect(true);
            return 1;  // 密码/认证错误
        }
        delay(100);
        // 保持 LVGL 响应（显示"连接中"动画）
        lv_timer_handler();
    }

    if (WiFi.status() == WL_CONNECTED) {
        Serial.printf("[WIFI] Connected! IP: %s\n", WiFi.localIP().toString().c_str());
        connState = WCONN_IDLE;
        return 0;  // 成功
    }
    // 超时后检查事件回调：可能在超时前就已检测到认证失败
    Serial.printf("[WIFI] Connection failed (reason=%d)\n", wifiDisconnectReason);
    connState = WCONN_IDLE;  // 先置状态，防止 disconnect 事件被误记录
    WiFi.disconnect(true);
    if (wifiAuthFailed) {
        return 1;  // 密码/认证错误
    }
    return 2;  // 超时/其他错误
}

// ========== 配网页面（EPaper UI） ==========

void createProvisioningPage() {
    if (provisioningPage) {
        lv_obj_clean(provisioningPage);
    } else {
        provisioningPage = lv_obj_create(NULL);
    }
    lv_obj_set_size(provisioningPage, SCREEN_WIDTH, SCREEN_HEIGHT);
    lv_obj_set_style_bg_color(provisioningPage, lv_color_white(), 0);
    lv_obj_set_style_pad_all(provisioningPage, 5, 0);

    lv_obj_t *title = lv_label_create(provisioningPage);
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_obj_set_style_text_color(title, lv_color_black(), 0);
    lv_label_set_text(title, "WiFi \u914d\u7f51");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 5);

    lv_obj_t *sep = lv_obj_create(provisioningPage);
    lv_obj_set_size(sep, SEPARATOR_W, SEPARATOR_H);
    lv_obj_set_style_bg_color(sep, lv_color_black(), 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_align(sep, LV_ALIGN_TOP_MID, 0, SEPARATOR_Y);

    lv_obj_t *line1 = lv_label_create(provisioningPage);
    lv_obj_set_style_text_font(line1, &APP_FONT, 0);
    lv_obj_set_style_text_color(line1, lv_color_black(), 0);
    lv_label_set_text(line1, "\u70ed\u70b9: ePaper-Config");
    lv_obj_align(line1, LV_ALIGN_TOP_MID, 0, 38);

    lv_obj_t *line2 = lv_label_create(provisioningPage);
    lv_obj_set_style_text_font(line2, &APP_FONT, 0);
    lv_obj_set_style_text_color(line2, lv_color_black(), 0);
    lv_label_set_text(line2, "\u65e0\u9700\u5bc6\u7801");
    lv_obj_align(line2, LV_ALIGN_TOP_MID, 0, 60);

    lv_obj_t *line3 = lv_label_create(provisioningPage);
    lv_obj_set_style_text_font(line3, &APP_FONT, 0);
    lv_obj_set_style_text_color(line3, lv_color_black(), 0);
    lv_label_set_text(line3, "\u8bf7\u8fde\u63a5\u70ed\u70b9\u540e");
    lv_obj_align(line3, LV_ALIGN_TOP_MID, 0, 85);

    lv_obj_t *line4 = lv_label_create(provisioningPage);
    lv_obj_set_style_text_font(line4, &APP_FONT, 0);
    lv_obj_set_style_text_color(line4, lv_color_black(), 0);
    lv_label_set_text(line4, "\u6d4f\u89c8\u5668\u8bbf\u95ee:");
    lv_obj_align(line4, LV_ALIGN_TOP_MID, 0, 107);

    lv_obj_t *ipLine = lv_label_create(provisioningPage);
    lv_obj_set_style_text_font(ipLine, &APP_FONT, 0);
    lv_obj_set_style_text_color(ipLine, lv_color_black(), 0);
    lv_label_set_text(ipLine, "192.168.4.1");
    lv_obj_align(ipLine, LV_ALIGN_TOP_MID, 0, 129);

    lv_obj_t *hint = lv_label_create(provisioningPage);
    lv_obj_set_style_text_font(hint, &APP_FONT, 0);
    lv_obj_set_style_text_color(hint, lv_color_black(), 0);
    lv_label_set_text(hint, "BOOT\u957f\u6309\u9000\u51fa");
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -10);
}

// ========== 传输页面（EPaper UI） ==========

void createTransferPage() {
    if (transferPage) {
        lv_obj_clean(transferPage);
    } else {
        transferPage = lv_obj_create(NULL);
    }
    lv_obj_set_size(transferPage, SCREEN_WIDTH, SCREEN_HEIGHT);
    lv_obj_set_style_bg_color(transferPage, lv_color_white(), 0);
    lv_obj_set_style_pad_all(transferPage, 5, 0);

    lv_obj_t *title = lv_label_create(transferPage);
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_obj_set_style_text_color(title, lv_color_black(), 0);
    lv_label_set_text(title, "WiFi \u4f20\u8f93");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 5);

    lv_obj_t *sep = lv_obj_create(transferPage);
    lv_obj_set_size(sep, SEPARATOR_W, SEPARATOR_H);
    lv_obj_set_style_bg_color(sep, lv_color_black(), 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_align(sep, LV_ALIGN_TOP_MID, 0, SEPARATOR_Y);

    // WiFi 名称（UTF-8 安全截断：最多 12 个字符避免超宽）
    String displaySSID = wifiConfigSSID;
    {
        int charCount = 0, bytePos = 0;
        int len = displaySSID.length();
        while (bytePos < len && charCount < 12) {
            uint8_t c = (uint8_t)displaySSID[bytePos];
            int seqLen;
            if ((c & 0x80) == 0) seqLen = 1;
            else if ((c & 0xE0) == 0xC0) seqLen = 2;
            else if ((c & 0xF0) == 0xE0) seqLen = 3;
            else if ((c & 0xF8) == 0xF0) seqLen = 4;
            else seqLen = 1;
            if (bytePos + seqLen > len) break;
            bytePos += seqLen;
            charCount++;
        }
        if (bytePos < len) displaySSID = displaySSID.substring(0, bytePos) + "...";
    }

    lv_obj_t *wifiLine = lv_label_create(transferPage);
    lv_obj_set_style_text_font(wifiLine, &APP_FONT, 0);
    lv_obj_set_style_text_color(wifiLine, lv_color_black(), 0);
    String wifiText = String("WiFi: ") + displaySSID;
    lv_label_set_text(wifiLine, wifiText.c_str());
    lv_obj_align(wifiLine, LV_ALIGN_TOP_MID, 0, 38);

    transferIPLabel = lv_label_create(transferPage);
    lv_obj_set_style_text_font(transferIPLabel, &APP_FONT, 0);
    lv_obj_set_style_text_color(transferIPLabel, lv_color_black(), 0);
    String ipText = (wifiAPIP.length() > 0) ? String("IP: ") + wifiAPIP : "IP: \u83b7\u53d6\u4e2d...";
    lv_label_set_text(transferIPLabel, ipText.c_str());
    lv_obj_align(transferIPLabel, LV_ALIGN_TOP_MID, 0, 63);

    lv_obj_t *hint1 = lv_label_create(transferPage);
    lv_obj_set_style_text_font(hint1, &APP_FONT, 0);
    lv_obj_set_style_text_color(hint1, lv_color_black(), 0);
    lv_label_set_text(hint1, "\u6d4f\u89c8\u5668\u8bbf\u95ee\u4e0a\u8ff0IP");
    lv_obj_align(hint1, LV_ALIGN_TOP_MID, 0, 95);

    lv_obj_t *hint2 = lv_label_create(transferPage);
    lv_obj_set_style_text_font(hint2, &APP_FONT, 0);
    lv_obj_set_style_text_color(hint2, lv_color_black(), 0);
    lv_label_set_text(hint2, "\u4e0a\u4f20\u4e66\u7c4d/\u97f3\u4e50/\u56fe\u7247");
    lv_obj_align(hint2, LV_ALIGN_TOP_MID, 0, 117);

    lv_obj_t *exitHint = lv_label_create(transferPage);
    lv_obj_set_style_text_font(exitHint, &APP_FONT, 0);
    lv_obj_set_style_text_color(exitHint, lv_color_black(), 0);
    lv_label_set_text(exitHint, "BOOT\u957f\u6309\u9000\u51fa");
    lv_obj_align(exitHint, LV_ALIGN_BOTTOM_MID, 0, -10);
}

// ========== Web 路由注册（仅注册一次） ==========

void ensureWebRoutes() {
    if (webRoutesRegistered) return;
    webRoutesRegistered = true;

    // 根路由：根据状态返回不同页面
    server.on("/", HTTP_GET, []() {
        if (currentState == STATE_PROVISIONING) {
            server.send(200, "text/html", PROVISIONING_HTML);
        } else {
            server.send(200, "text/html", UPLOAD_HTML);
        }
    });

    // WiFi 扫描（配网模式专用）
    server.on("/scan-wifi", HTTP_GET, []() {
        if (currentState != STATE_PROVISIONING) {
            server.send(403, "application/json", "{\"error\":\"Not available\"}");
            return;
        }
        Serial.println("[WIFI] Scanning networks...");
        int n = WiFi.scanNetworks();
        Serial.printf("[WIFI] Found %d networks\n", n);

        JsonDocument doc;
        JsonArray networks = doc.to<JsonArray>();
        for (int i = 0; i < n; i++) {
            // 跳过隐藏网络（空 SSID）和自身热点
            String ssid = WiFi.SSID(i);
            if (ssid.length() == 0) continue;
            if (ssid == "ePaper-Config") continue;
            JsonObject net = networks.add<JsonObject>();
            net["ssid"] = ssid;
            net["rssi"] = WiFi.RSSI(i);
            net["enc"] = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN);
        }
        String json;
        serializeJson(doc, json);
        server.send(200, "application/json", json);
        WiFi.scanDelete();
    });

    // WiFi 配置（配网模式专用：发起连接）
    server.on("/configure-wifi", HTTP_POST, []() {
        if (currentState != STATE_PROVISIONING) {
            server.send(403, "application/json", "{\"ok\":false,\"error\":\"Not in provisioning mode\"}");
            return;
        }
        String ssid = server.arg("ssid");
        String password = server.arg("password");

        // 输入校验
        if (ssid.length() == 0) {
            server.send(400, "application/json", "{\"ok\":false,\"error\":\"SSID cannot be empty\"}");
            return;
        }
        if (ssid.length() > 32) {
            server.send(400, "application/json", "{\"ok\":false,\"error\":\"SSID too long\"}");
            return;
        }
        if (password.length() > 64) {
            server.send(400, "application/json", "{\"ok\":false,\"error\":\"Password too long\"}");
            return;
        }

        // 注册事件回调（自动移除旧注册，重置标志，防止上次失败残留）
        // 必须在 WiFi.begin() 之前设置 connState，否则 onWiFiEvent 忽略事件
        wifiConfigSSID = ssid;
        wifiConfigPassword = password;
        connState = WCONN_CONNECTING;
        connStartTime = millis();
        registerWiFiEvent();

        // 切换到 AP+STA 模式，开始连接
        WiFi.mode(WIFI_AP_STA);
        WiFi.begin(ssid.c_str(), password.c_str());
        Serial.printf("[WIFI] Provisioning: connecting to '%s'...\n", ssid.c_str());

        server.send(200, "application/json", "{\"ok\":true}");
    });

    // WiFi 连接状态轮询（配网模式专用）
    server.on("/wifi-status", HTTP_GET, []() {
        JsonDocument doc;

        switch (connState) {
        case WCONN_IDLE:
            doc["status"] = "idle";
            break;
        case WCONN_CONNECTING: {
            wl_status_t wst = WiFi.status();
            if (wst == WL_CONNECTED) {
                connState = WCONN_SUCCESS;
                connLanIP = WiFi.localIP().toString();
                doc["status"] = "connected";
                doc["ip"] = connLanIP;
                Serial.printf("[WIFI] Provisioning success! LAN IP: %s\n", connLanIP.c_str());
            } else if (wifiAuthFailed) {
                Serial.printf("[WIFI] Provisioning: auth failed (reason=%d), likely wrong password\n",
                              wifiDisconnectReason);
                connState = WCONN_FAILED;
                wifiFailReason = "password";
                WiFi.disconnect(true);
                WiFi.mode(WIFI_AP);
                doc["status"] = "failed";
                doc["reason"] = "password";
                doc["error"] = "Wrong password";
            } else if (elapsed(connStartTime) > WIFI_CONNECT_TIMEOUT_MS) {
                connState = WCONN_FAILED;
                wifiFailReason = "timeout";
                WiFi.disconnect(true);
                WiFi.mode(WIFI_AP);
                doc["status"] = "failed";
                doc["reason"] = "timeout";
                doc["error"] = "Connection timeout";
                Serial.println("[WIFI] Provisioning timeout");
            } else {
                doc["status"] = "connecting";
            }
        }
            break;
        case WCONN_SUCCESS:
            doc["status"] = "connected";
            doc["ip"] = connLanIP;
            break;
        case WCONN_FAILED:
            doc["status"] = "failed";
            doc["reason"] = wifiFailReason;
            doc["error"] = (wifiFailReason == "password") ? "Wrong password" : "Connection failed";
            break;
        }

        String json;
        serializeJson(doc, json);
        server.send(200, "application/json", json);
    });

    // 文件上传（传输模式专用）
    server.on("/upload", HTTP_POST, handleUploadReply, handleFileUpload);

    // 闹钟音频上传（传输模式专用，独立于音乐，固定保存为 /alarm.mp3）
    server.on("/upload-alarm", HTTP_POST, []() {
        server.send(200, "text/plain", uploadWriteFailed ? "SD write failed" : "OK");
    }, []() {
        HTTPUpload& upload = server.upload();
        if (upload.status == UPLOAD_FILE_START) {
            if (currentState != STATE_TRANSFER) {
                uploadWriteFailed = true;
                return;
            }
            uploadWriteFailed = false;
            if (uploadFile) { uploadFile.close(); uploadFile = File(); }
            if (uploadBuf) { free(uploadBuf); uploadBuf = nullptr; }
            uploadBufPos = 0;
            uploadBuf = (uint8_t*)malloc(UPLOAD_BUF_SIZE);
            if (!uploadBuf) return;
            // 固定路径覆盖写入
            if (SD_MMC.exists(ALARM_SOUND_PATH)) SD_MMC.remove(ALARM_SOUND_PATH);
            uploadFile = SD_MMC.open(ALARM_SOUND_PATH, FILE_WRITE);
            if (!uploadFile) {
                free(uploadBuf);
                uploadBuf = nullptr;
                return;
            }
            uploadBufPos = 0;
            Serial.println("[ALARM] Uploading alarm.mp3...");
        } else if (upload.status == UPLOAD_FILE_WRITE) {
            if (uploadFile && uploadBuf && !uploadWriteFailed) {
                const uint8_t* src = upload.buf;
                size_t remaining = upload.currentSize;
                while (remaining > 0) {
                    size_t space = UPLOAD_BUF_SIZE - uploadBufPos;
                    if (space == 0) {
                        if (uploadFile.write(uploadBuf, uploadBufPos) != uploadBufPos) {
                            uploadWriteFailed = true;
                            break;
                        }
                        uploadBufPos = 0;
                        space = UPLOAD_BUF_SIZE;
                    }
                    size_t copy = (remaining < space) ? remaining : space;
                    memcpy(uploadBuf + uploadBufPos, src, copy);
                    uploadBufPos += copy;
                    src += copy;
                    remaining -= copy;
                }
            }
        } else if (upload.status == UPLOAD_FILE_END) {
            if (uploadFile && uploadBuf && !uploadWriteFailed) {
                if (uploadBufPos > 0) {
                    if (uploadFile.write(uploadBuf, uploadBufPos) != uploadBufPos) {
                        uploadWriteFailed = true;
                    }
                    uploadBufPos = 0;
                }
                uploadFile.close();
                Serial.println("[ALARM] alarm.mp3 uploaded");
            }
            if (uploadBuf) { free(uploadBuf); }
            uploadBuf = nullptr;
            uploadBufPos = 0;
        }
    });

    // 文件列表（传输模式专用）
    server.on("/list-files", HTTP_GET, []() {
        if (currentState != STATE_TRANSFER) {
            server.send(403, "application/json", "{\"error\":\"Not available\"}");
            return;
        }
        JsonDocument doc;
        doc["sdMounted"] = sdMounted;
        JsonArray files = doc["files"].to<JsonArray>();

        if (SD_MMC.exists("/book")) {
            File root = SD_MMC.open("/book");
            if (root && root.isDirectory()) {
                File entry = root.openNextFile();
                while (entry) {
                    if (!entry.isDirectory()) {
                        JsonObject f = files.add<JsonObject>();
                        f["name"] = String("/book/") + String(entry.name());
                        f["size"] = entry.size();
                    }
                    entry.close();
                    entry = root.openNextFile();
                }
                root.close();
            }
        }

        if (SD_MMC.exists("/music")) {
            File root = SD_MMC.open("/music");
            if (root && root.isDirectory()) {
                File entry = root.openNextFile();
                while (entry) {
                    if (!entry.isDirectory()) {
                        JsonObject f = files.add<JsonObject>();
                        f["name"] = String("/music/") + String(entry.name());
                        f["size"] = entry.size();
                    }
                    entry.close();
                    entry = root.openNextFile();
                }
                root.close();
            }
        }

        // 闹钟音频文件（独立于音乐，根目录下）
        if (SD_MMC.exists(ALARM_SOUND_PATH)) {
            File af = SD_MMC.open(ALARM_SOUND_PATH, FILE_READ);
            if (af) {
                JsonObject f = files.add<JsonObject>();
                f["name"] = ALARM_SOUND_PATH;
                f["size"] = af.size();
                af.close();
            }
        }

        String json;
        serializeJson(doc, json);
        server.send(200, "application/json", json);
    });

    // 文件删除（传输模式专用）
    server.on("/delete-file", HTTP_GET, []() {
        JsonDocument doc;
        auto sendJson = [&](int code) {
            String json;
            serializeJson(doc, json);
            server.send(code, "application/json", json);
        };

        if (currentState != STATE_TRANSFER) { doc["ok"] = false; sendJson(403); return; }
        if (!server.hasArg("path")) { doc["ok"] = false; sendJson(400); return; }
        String path = server.arg("path");
        // 允许删除书籍、音乐、闹钟音频
        if (!path.startsWith("/book/") && !path.startsWith("/music/") && path != ALARM_SOUND_PATH) {
            doc["ok"] = false; sendJson(400); return;
        }
        if (path.indexOf("/../") >= 0) { doc["ok"] = false; sendJson(400); return; }
        if (reader.isOpen() && path.equalsIgnoreCase(reader.getCurrentPath())) {
            doc["ok"] = false;
            doc["error"] = "Cannot delete currently reading file";
            sendJson(409);
            return;
        }
        bool ok = SD_MMC.exists(path) && SD_MMC.remove(path);
        if (ok && path.startsWith("/book/")) {
            Reader::removeCacheByBookPath(path);
            removeBookmarkFile(path);
        }
        doc["ok"] = ok;
        sendJson(200);
    });

    // 重置配网信息（传输模式专用：清除 WiFi 配置，设备重启后进入配网模式）
    server.on("/reset-wifi", HTTP_POST, []() {
        JsonDocument doc;
        if (currentState != STATE_TRANSFER) {
            doc["ok"] = false;
            doc["error"] = "Not in transfer mode";
            String json;
            serializeJson(doc, json);
            server.send(403, "application/json", json);
            return;
        }
        // 清除 SD 卡上的配置文件
        clearWiFiConfig();
        Serial.println("[WIFI] Config reset via web UI");
        doc["ok"] = true;
        String json;
        serializeJson(doc, json);
        server.send(200, "application/json", json);
        // 延迟 2 秒后停止 WiFi（给前端时间读到成功响应）
        delay(2000);
        // 停止所有 WiFi 服务，返回配网模式
        stopWiFiMode();
        currentState = STATE_PROVISIONING;
        startProvisioningMode();
        createProvisioningPage();
        lv_scr_load(provisioningPage);
        lv_refr_now(NULL);
        lvgl_port_force_full_refresh();
    });

    Serial.println("[WIFI] Web routes registered");
}

// ========== 启动配网模式（AP 无密码） ==========

void startProvisioningMode() {
    if (wifiAPStarted) return;

    // 注册 WiFi 事件回调（自动移除旧注册，重置标志）
    registerWiFiEvent();

    WiFi.mode(WIFI_AP);
    // 无密码热点
    if (!WiFi.softAP("ePaper-Config")) {
        Serial.println("[WIFI] softAP failed");
        return;
    }
    WiFi.setSleep(false);

    wifiAPIP = WiFi.softAPIP().toString();
    wifiAPStarted = true;
    connState = WCONN_IDLE;

    ensureWebRoutes();
    server.begin();
    Serial.printf("[WIFI] Provisioning AP started, IP: %s\n", wifiAPIP.c_str());
}

// ========== 启动传输模式（STA 连接路由器） ==========

void startTransferMode() {
    if (wifiAPStarted) return;

    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);

    wifiAPIP = WiFi.localIP().toString();
    wifiAPStarted = true;

    ensureWebRoutes();
    server.begin();
    Serial.printf("[WIFI] Transfer server started, IP: %s\n", wifiAPIP.c_str());
}

// ========== 停止所有 WiFi 和 Web 服务 ==========

void stopWiFiMode() {
    if (!wifiAPStarted) return;
    server.stop();
    server.close();
    // 先置状态再断开，防止 WiFi.disconnect 触发 onWiFiEvent 误记录认证失败
    connState = WCONN_IDLE;
    // 移除事件回调，防止断开过程中触发残留回调
    if (wifiEventHandle != 0) {
        WiFi.removeEvent(wifiEventHandle);
        wifiEventHandle = 0;
    }
    wifiAuthFailed = false;
    wifiDisconnectReason = 0;
    // 安全断开：先 STA 再 AP，避免 AP+STA 残留
    WiFi.disconnect(true);
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_OFF);
    wifiAPStarted = false;
    apShutdownPendingTime = 0;
    // 清理上传缓冲
    if (uploadBuf) { free(uploadBuf); uploadBuf = nullptr; uploadBufPos = 0; }
    if (uploadFile) { uploadFile.close(); uploadFile = File(); }
    uploadWriteFailed = false;
    Serial.println("[WIFI] WiFi mode stopped");
}

// startWiFiAPAndWebServer / stopWiFiAPAndWebServer 已由
// startProvisioningMode / startTransferMode / stopWiFiMode 替代

void handleUploadReply() {
    // 上传完成后，库会自动调用此函数发送最终响应
    // 通过 server.upload() 可以获取上传的最终状态
    HTTPUpload& upload = server.upload();
    if (upload.status == UPLOAD_FILE_ABORTED) {
        server.send(500, "text/plain", "Upload Aborted");
    } else if (uploadWriteFailed) {
        server.send(500, "text/plain", "SD write failed");
    } else if (upload.totalSize > 0) {
        server.send(200, "text/plain", "OK");
    } else {
        server.send(500, "text/plain", "Upload Failed");
    }
}

void handleFileUpload() {
    HTTPUpload& upload = server.upload();

    if (upload.status == UPLOAD_FILE_START) {
        // 仅传输模式允许上传（配网模式 AP 为开放热点，防止未授权上传）
        if (currentState != STATE_TRANSFER) {
            uploadWriteFailed = true;
            return;
        }
        uploadWriteFailed = false;
        // 安全防护：关闭并重置上一次可能残留的 uploadFile
        if (uploadFile) { uploadFile.close(); uploadFile = File(); }
        // 动态分配上传缓冲区，用完即释放
        // 先释放上一次可能残留的缓冲（连接意外断开时 UPLOAD_FILE_END/ABORTED 可能未触发）
        if (uploadBuf) { free(uploadBuf); uploadBuf = nullptr; }
        uploadBufPos = 0;
        uploadBuf = (uint8_t*)malloc(UPLOAD_BUF_SIZE);
        if (!uploadBuf) {
            // malloc 失败：uploadFile 已在上方关闭重置，直接跳过本次上传
            return;
        }

        String filename = upload.filename;

        // 路径穿越防护：只取文件名（去掉任何目录前缀）
        {
            int lastSlash = filename.lastIndexOf('/');
            int lastBackslash = filename.lastIndexOf('\\');
            int splitAt = (lastSlash > lastBackslash) ? lastSlash : lastBackslash;
            if (splitAt >= 0) filename = filename.substring(splitAt + 1);
        }

        String lowerName = filename;
        lowerName.toLowerCase();

        if (lowerName.endsWith(".txt")) {
            if (!SD_MMC.exists("/book")) SD_MMC.mkdir("/book");

            String safeName = filename;
            safeName.replace(":", "_");
            safeName.replace("/", "_");
            safeName.replace("\\", "_");
            safeName.replace("..", "__");
            String fullPath = "/book/" + safeName;
            
            if (SD_MMC.exists(fullPath)) {
                int cnt = 1;
                String base = safeName.substring(0, safeName.lastIndexOf('.'));
                String ext = ".txt";
                while (SD_MMC.exists("/book/" + base + "_" + String(cnt) + ext)) cnt++;
                fullPath = "/book/" + base + "_" + String(cnt) + ext;
            }

            uploadFile = SD_MMC.open(fullPath, FILE_WRITE);
            if (!uploadFile) {
                free(uploadBuf);
                uploadBuf = nullptr;
                return;
            }
            uploadBufPos = 0;
        }
        else if (lowerName.endsWith(".raw")) {
            // 删除旧的屏保文件，直接覆盖写入新的
            if (SD_MMC.exists("/screensaver.raw")) {
                SD_MMC.remove("/screensaver.raw");
            }
            uploadFile = SD_MMC.open("/screensaver.raw", FILE_WRITE);
            if (!uploadFile) {
                free(uploadBuf);
                uploadBuf = nullptr;
                return;
            }
            uploadBufPos = 0;
        }
        else if (lowerName.endsWith(".wav") || lowerName.endsWith(".mp3")) {
            if (!SD_MMC.exists("/music")) SD_MMC.mkdir("/music");

            String safeName = filename;
            safeName.replace(":", "_");
            safeName.replace("/", "_");
            safeName.replace("\\", "_");
            safeName.replace("..", "__");
            String fullPath = "/music/" + safeName;

            if (SD_MMC.exists(fullPath)) {
                int dotIdx = safeName.lastIndexOf('.');
                String base = safeName.substring(0, dotIdx);
                String ext = safeName.substring(dotIdx);
                int cnt = 1;
                while (SD_MMC.exists("/music/" + base + "_" + String(cnt) + ext)) cnt++;
                fullPath = "/music/" + base + "_" + String(cnt) + ext;
            }

            uploadFile = SD_MMC.open(fullPath, FILE_WRITE);
            if (!uploadFile) {
                free(uploadBuf);
                uploadBuf = nullptr;
                return;
            }
            uploadBufPos = 0;
        }
        else {
            // 非预期类型：释放已分配的缓冲区后返回
            free(uploadBuf);
            uploadBuf = nullptr;
            return;
        }
    } else if (upload.status == UPLOAD_FILE_WRITE) {
        if (uploadFile && uploadBuf && !uploadWriteFailed) {
            const uint8_t* src = upload.buf;
            size_t remaining = upload.currentSize;
            while (remaining > 0) {
                size_t space = UPLOAD_BUF_SIZE - uploadBufPos;
                if (space == 0) {
                    if (uploadFile.write(uploadBuf, uploadBufPos) != uploadBufPos) {
                        uploadWriteFailed = true;
                        break;
                    }
                    uploadBufPos = 0;
                    space = UPLOAD_BUF_SIZE;
                }
                size_t copy = (remaining < space) ? remaining : space;
                memcpy(uploadBuf + uploadBufPos, src, copy);
                uploadBufPos += copy;
                src += copy;
                remaining -= copy;
            }
        }
    } else if (upload.status == UPLOAD_FILE_END) {
        if (uploadFile && uploadBuf && !uploadWriteFailed) {
            if (uploadBufPos > 0) {
                if (uploadFile.write(uploadBuf, uploadBufPos) != uploadBufPos) {
                    uploadWriteFailed = true;
                }
                uploadBufPos = 0;
            }
            uploadFile.close();
            String endLower = String(upload.filename);
            endLower.toLowerCase();
            if (endLower.endsWith(".txt")) {
                scanBookshelf();
            } else if (endLower.endsWith(".raw")) {
                hasScreenSaver = true;
            } else if (endLower.endsWith(".wav") || endLower.endsWith(".mp3")) {
                // 音乐文件上传后重新扫描
                musicPlayer.scanFolder("/music");
            }
        }
        if (uploadBuf) { free(uploadBuf); }
        uploadBuf = nullptr;
        // ★ 注意：不要在 upload handler 中调用 server.send()！
        //   WebServer 库会在 UPLOAD_FILE_END 之后自动调用 handleUploadReply (replyFn) 来发送响应
    } else if (upload.status == UPLOAD_FILE_ABORTED) {
        if (uploadFile) uploadFile.close();
        free(uploadBuf);
        uploadBuf = nullptr;
    }
}

// ========== 章节跳转相关 ==========
lv_obj_t *chapterGroupPage = NULL;
lv_obj_t *chapterSelectPage = NULL;
int chapterGroupIndex = 0;
int chapterGroupSelectedItem = 0;
int chapterGroupStart = 0;
int chapterGroupCount = 0;
uint32_t totalChapterCount = 0;
int chapterSelectSelected = 0;
uint32_t chapterSelectStart = 0;
uint32_t chapterSelectCount = 0;
uint32_t chapterSelectTargetIndex = 0;

// 章节分组页 label 缓存（避免每次按键重建 UI）
// 数组大小基于 LIST_LABEL_MAX，覆盖任何合理屏幕的可见项数
#define MAX_GROUP_LABELS LIST_LABEL_MAX
static lv_obj_t* chapterGroupLabels[MAX_GROUP_LABELS] = {NULL};
static int chapterGroupLabelCount = 0;
int chapterGroupScrollOffset = 0; // 分组页滚动偏移

// 章节选择页 label 缓存（避免每次按键重建 UI）
lv_obj_t* chapterSelectLabels[LIST_LABEL_MAX] = {NULL};
int chapterSelectLabelCount = 0;
int chapterSelectScrollOffset = 0;

// 安全清理章节页面对象（同时清空 label 缓存，防止悬空指针）
// 注意：不要删除当前活动屏幕，否则 LVGL 会崩溃
// 额外检查 g_navLocked：如果在导航动画执行期间，延迟清理
bool cleanupChapterGroupPage() {
    if (!chapterGroupPage) return true;
    if (lv_scr_act() == chapterGroupPage) {
        // 当前是活动页面，不能删除 — 调用方应确保先导航到其他页面
        return false;
    }
    lv_obj_del(chapterGroupPage);
    chapterGroupPage = NULL;
    for (int i = 0; i < MAX_GROUP_LABELS; i++) {
        chapterGroupLabels[i] = NULL;
    }
    chapterGroupLabelCount = 0;
    chapterGroupScrollOffset = 0;
    return true;
}

bool cleanupChapterSelectPage() {
    if (!chapterSelectPage) return true;
    if (lv_scr_act() == chapterSelectPage) {
        return false;
    }
    lv_obj_del(chapterSelectPage);
    chapterSelectPage = NULL;
    for (int i = 0; i < LIST_LABEL_MAX; i++) {
        chapterSelectLabels[i] = NULL;
    }
    chapterSelectLabelCount = 0;
    chapterSelectScrollOffset = 0;
    return true;
}

void createChapterGroupPage() {
    // 清除所有 label 缓存
    for (int i = 0; i < MAX_GROUP_LABELS; i++) chapterGroupLabels[i] = NULL;
    chapterGroupLabelCount = 0;

    if (chapterGroupPage) {
        // 直接清理内容重建，不切换活动屏幕
        // 注意：lv_obj_clean() 仅删除子对象，页面本身保留
        lv_obj_clean(chapterGroupPage);
    } else {
        chapterGroupPage = lv_obj_create(NULL);
    }
    lv_obj_set_size(chapterGroupPage, SCREEN_WIDTH, SCREEN_HEIGHT);
    lv_obj_set_style_bg_color(chapterGroupPage, lv_color_white(), 0);
    lv_obj_set_style_pad_all(chapterGroupPage, 5, 0);

    lv_obj_t *title = lv_label_create(chapterGroupPage);
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_obj_set_style_text_color(title, lv_color_black(), 0);
    lv_label_set_text(title, "章节跳转 - 选择分组");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 5);

    lv_obj_t *line = lv_obj_create(chapterGroupPage);
    lv_obj_set_size(line, SEPARATOR_W, SEPARATOR_H);
    lv_obj_set_style_bg_color(line, lv_color_black(), 0);
    lv_obj_set_style_border_width(line, 0, 0);
    lv_obj_align(line, LV_ALIGN_TOP_MID, 0, SEPARATOR_Y);

    uint32_t total = totalChapterCount;
    int groups = (total + CHAPTERS_PER_GROUP - 1) / CHAPTERS_PER_GROUP;
    if (groups < 1 || total == 0) groups = 1;      // 至少显示1组

    const int LINE_H = LIST_LINE_H;
    const int LIST_TOP = LIST_TOP_Y;
    const int VISIBLE_ITEMS = LIST_VISIBLE_ITEMS;

    // 计算滚动偏移：确保 chapterGroupSelectedItem 在可视区域内
    chapterGroupScrollOffset = 0;
    if (chapterGroupSelectedItem >= VISIBLE_ITEMS) {
        chapterGroupScrollOffset = chapterGroupSelectedItem - VISIBLE_ITEMS + 1;
    }
    if (chapterGroupScrollOffset + VISIBLE_ITEMS > groups) {
        chapterGroupScrollOffset = max(0, groups - VISIBLE_ITEMS);
    }

    // 显示组列表（每行一个组），从 scrollOffset 开始
    int y = LIST_TOP;
    int endIdx = min(chapterGroupScrollOffset + VISIBLE_ITEMS, groups);

    for (int i = chapterGroupScrollOffset; i < endIdx; i++) {
        uint32_t startCh = (uint32_t)i * CHAPTERS_PER_GROUP + 1;
        uint32_t endCh = ((uint32_t)(i + 1) * CHAPTERS_PER_GROUP < total) ? (uint32_t)(i + 1) * CHAPTERS_PER_GROUP : total;

        lv_obj_t *item = lv_label_create(chapterGroupPage);
        lv_obj_set_style_text_font(item, &APP_FONT, 0);
        lv_obj_set_style_text_color(item, lv_color_black(), 0);

        if (total == 0) {
            lv_label_set_text(item, "(无章节)");
        } else {
            lv_label_set_text_fmt(item, "第%lu-%lu章", startCh, endCh);
        }

        if (i == chapterGroupSelectedItem) {
            lv_obj_set_style_bg_color(item, lv_color_black(), 0);
            lv_obj_set_style_bg_opa(item, LV_OPA_COVER, 0);
            lv_obj_set_style_text_color(item, lv_color_white(), 0);
        }

        lv_obj_set_pos(item, 5, y);
        lv_obj_set_size(item, SCREEN_WIDTH - 10, LINE_H);
        y += LINE_H;

        // 缓存 label 指针（使用相对于 scrollOffset 的索引）
        int cacheIdx = i - chapterGroupScrollOffset;
        if (cacheIdx >= 0 && cacheIdx < MAX_GROUP_LABELS) {
            chapterGroupLabels[cacheIdx] = item;
            chapterGroupLabelCount = cacheIdx + 1;
        }
    }
}

// 仅更新分组页高亮，不重建
// 返回值：true=仅更新高亮，false=页面已重建（调用方需 lv_scr_load_anim）
bool updateChapterGroupHighlight() {
    if (!chapterGroupPage) return true;

    const int VISIBLE_ITEMS = LIST_VISIBLE_ITEMS;
    int groups = (totalChapterCount + CHAPTERS_PER_GROUP - 1) / CHAPTERS_PER_GROUP;
    if (groups < 1) groups = 1;

    // 计算新的滚动偏移
    int newScrollOffset = 0;
    if (chapterGroupSelectedItem >= VISIBLE_ITEMS) {
        newScrollOffset = chapterGroupSelectedItem - VISIBLE_ITEMS + 1;
    }
    if (newScrollOffset + VISIBLE_ITEMS > groups) {
        newScrollOffset = max(0, groups - VISIBLE_ITEMS);
    }

    // 如果滚动偏移变化，需要重建页面（内容变了）
    if (newScrollOffset != chapterGroupScrollOffset) {
        createChapterGroupPage();
        return false;
    }

    // 仅更新高亮：遍历所有 label
    for (int i = 0; i < chapterGroupLabelCount; i++) {
        if (!chapterGroupLabels[i] || !lv_obj_is_valid(chapterGroupLabels[i])) {
            chapterGroupLabels[i] = NULL;
            continue;
        }

        int itemIndex = chapterGroupScrollOffset + i;

        if (itemIndex == chapterGroupSelectedItem) {
            lv_obj_set_style_bg_color(chapterGroupLabels[i], lv_color_black(), 0);
            lv_obj_set_style_bg_opa(chapterGroupLabels[i], LV_OPA_COVER, 0);
            lv_obj_set_style_text_color(chapterGroupLabels[i], lv_color_white(), 0);
        } else {
            lv_obj_set_style_bg_opa(chapterGroupLabels[i], LV_OPA_TRANSP, 0);
            lv_obj_set_style_text_color(chapterGroupLabels[i], lv_color_black(), 0);
        }
    }
    if (chapterGroupLabelCount == 0) {
        createChapterGroupPage();
        return false;
    }
    lv_obj_invalidate(chapterGroupPage);
    return true;
}

void createChapterSelectPage() {
    const int LINE_H = LIST_LINE_H;
    const int VISIBLE_ITEMS = LIST_VISIBLE_ITEMS;
    const int LIST_TOP = LIST_TOP_Y;

    // 计算当前组范围
    chapterSelectStart = chapterGroupIndex * CHAPTERS_PER_GROUP;
    chapterSelectCount = CHAPTERS_PER_GROUP;
    if (chapterSelectStart + chapterSelectCount > totalChapterCount) {
        chapterSelectCount = totalChapterCount - chapterSelectStart;
    }
    // 边界防护：确保 chapterSelectCount 不溢出
    if (chapterSelectCount > totalChapterCount) {
        chapterSelectCount = totalChapterCount;
    }

    // 确保 chapterSelectSelected 在有效范围内
    if (chapterSelectCount == 0) {
        chapterSelectSelected = 0;
    } else {
        if (chapterSelectSelected < 0) chapterSelectSelected = 0;
        if (chapterSelectSelected >= (int)chapterSelectCount)
            chapterSelectSelected = (int)chapterSelectCount - 1;
    }

    // 计算滚动偏移
    chapterSelectScrollOffset = 0;
    if (chapterSelectCount > 0) {
        if (chapterSelectSelected >= VISIBLE_ITEMS) {
            chapterSelectScrollOffset = chapterSelectSelected - VISIBLE_ITEMS + 1;
        }
        if (chapterSelectScrollOffset + VISIBLE_ITEMS > (int)chapterSelectCount) {
            chapterSelectScrollOffset = max(0, (int)chapterSelectCount - VISIBLE_ITEMS);
        }
    }

    // 首次创建页面（或组变化时需要重建）
    if (chapterSelectPage) {
        // 直接清理内容，不切换活动屏幕。lv_obj_clean() 仅删除子对象，页面本身保留
        lv_obj_clean(chapterSelectPage);
    } else {
        chapterSelectPage = lv_obj_create(NULL);
    }
    lv_obj_set_size(chapterSelectPage, SCREEN_WIDTH, SCREEN_HEIGHT);
    lv_obj_set_style_bg_color(chapterSelectPage, lv_color_white(), 0);
    lv_obj_set_style_pad_all(chapterSelectPage, 5, 0);

    lv_obj_t *title = lv_label_create(chapterSelectPage);
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_obj_set_style_text_color(title, lv_color_black(), 0);
    lv_label_set_text_fmt(title, "章节选择 (组%d)", chapterGroupIndex + 1);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 5);

    lv_obj_t *line = lv_obj_create(chapterSelectPage);
    lv_obj_set_size(line, SEPARATOR_W, SEPARATOR_H);
    lv_obj_set_style_bg_color(line, lv_color_black(), 0);
    lv_obj_set_style_border_width(line, 0, 0);
    lv_obj_align(line, LV_ALIGN_TOP_MID, 0, SEPARATOR_Y);

    // 清除旧的 label 缓存
    for (int i = 0; i < LIST_LABEL_MAX; i++) chapterSelectLabels[i] = NULL;
    chapterSelectLabelCount = 0;

    // 如果组内没有章节，显示空提示
    if (chapterSelectCount == 0) {
        lv_obj_t *empty = lv_label_create(chapterSelectPage);
        lv_obj_set_style_text_font(empty, &APP_FONT, 0);
        lv_obj_set_style_text_color(empty, lv_color_black(), 0);
        lv_label_set_text(empty, "(无章节)");
        lv_obj_align(empty, LV_ALIGN_CENTER, 0, 0);
        return;
    }

    int y = LIST_TOP;
    uint32_t endIdx = min((uint32_t)(chapterSelectScrollOffset + VISIBLE_ITEMS), chapterSelectCount);
    uint32_t batchCount = endIdx - chapterSelectScrollOffset;

    // 批量获取章节信息（一次文件 I/O 替代多次，大幅减少 SD 卡操作）
    // 数组大小基于 LIST_LABEL_MAX，与可见项数联动
    ChapterManager::ChapterInfo batchInfos[LIST_LABEL_MAX];
    uint32_t got = reader.chapterMgr.getInfoBatch(chapterSelectStart + chapterSelectScrollOffset, batchInfos, batchCount);
    if (got < batchCount) batchCount = got;

    for (uint32_t i = 0; i < batchCount; i++) {
        uint32_t chIdx = chapterSelectStart + chapterSelectScrollOffset + i;
        ChapterManager::ChapterInfo& info = batchInfos[i];

        lv_obj_t *item = lv_label_create(chapterSelectPage);
        lv_obj_set_style_text_font(item, &APP_FONT, 0);
        lv_obj_set_style_text_color(item, lv_color_black(), 0);

        // 保留完整标题，让 LV_LABEL_LONG_DOT 根据 label 宽度自动截断并追加 "..."
        // APP_FONT 每个汉字宽度运行时从字体测量，可显示汉字数取决于屏幕宽度和字体行高
        // 为防止极端长标题撑爆格式化缓冲区，限制最大 60 字节（约 20 汉字）
        String display = info.title;
        if (display.length() > 60) display = Reader::utf8SafeSubstring(display, 60);
        lv_label_set_text(item, display.c_str());
        lv_label_set_long_mode(item, LV_LABEL_LONG_DOT);

        if ((int)(chapterSelectScrollOffset + i) == chapterSelectSelected) {
            lv_obj_set_style_bg_color(item, lv_color_black(), 0);
            lv_obj_set_style_bg_opa(item, LV_OPA_COVER, 0);
            lv_obj_set_style_text_color(item, lv_color_white(), 0);
        }

        lv_obj_set_pos(item, 5, y);
        lv_obj_set_size(item, SCREEN_WIDTH - 10, LINE_H);
        y += LINE_H;

        // 缓存 label 指针
        if ((int)i < LIST_LABEL_MAX) {
            chapterSelectLabels[i] = item;
            chapterSelectLabelCount = (int)i + 1;
        }
    }
}

// 仅更新高亮状态，不重建页面
// 返回值：true=仅更新高亮，false=页面已重建（调用方需 lv_scr_load_anim）
bool updateChapterSelectHighlight() {
    if (!chapterSelectPage) return true;

    const int VISIBLE_ITEMS = LIST_VISIBLE_ITEMS;

    // 边界防护：如果 chapterSelectCount 为 0，重建页面
    if (chapterSelectCount == 0) {
        createChapterSelectPage();
        return false;
    }

    // 二次确保 chapterSelectSelected 在有效范围内
    if (chapterSelectCount == 0) {
        chapterSelectSelected = 0;
        createChapterSelectPage();
        return false;
    }
    if (chapterSelectSelected < 0) chapterSelectSelected = 0;
    if (chapterSelectSelected >= (int)chapterSelectCount)
        chapterSelectSelected = (int)chapterSelectCount - 1;

    // 检查是否需要重新滚动（选中项移出可视区域）
    int newScrollOffset = 0;
    if (chapterSelectSelected >= VISIBLE_ITEMS) {
        newScrollOffset = chapterSelectSelected - VISIBLE_ITEMS + 1;
    }
    if (newScrollOffset + VISIBLE_ITEMS > (int)chapterSelectCount) {
        newScrollOffset = max(0, (int)chapterSelectCount - VISIBLE_ITEMS);
    }

    // 如果滚动偏移变化，需要重建页面（内容变了）
    if (newScrollOffset != chapterSelectScrollOffset) {
        createChapterSelectPage();
        return false;
    }

    // 仅更新高亮：遍历所有 label
    for (int i = 0; i < chapterSelectLabelCount; i++) {
        if (!chapterSelectLabels[i] || !lv_obj_is_valid(chapterSelectLabels[i])) {
            chapterSelectLabels[i] = NULL;
            continue;
        }

        int itemIndex = chapterSelectScrollOffset + i;

        if (itemIndex == chapterSelectSelected) {
            lv_obj_set_style_bg_color(chapterSelectLabels[i], lv_color_black(), 0);
            lv_obj_set_style_bg_opa(chapterSelectLabels[i], LV_OPA_COVER, 0);
            lv_obj_set_style_text_color(chapterSelectLabels[i], lv_color_white(), 0);
        } else {
            lv_obj_set_style_bg_opa(chapterSelectLabels[i], LV_OPA_TRANSP, 0);
            lv_obj_set_style_text_color(chapterSelectLabels[i], lv_color_black(), 0);
        }
    }
    // 若所有 label 失效（labelCount==0），重建页面
    if (chapterSelectLabelCount == 0) {
        createChapterSelectPage();
        return false;
    }
    // 标记页面需要重绘
    lv_obj_invalidate(chapterSelectPage);
    return true;
}

// ========== 音乐播放 UI ==========

MusicPlayer musicPlayer;
lv_obj_t *musicMainPage = NULL;
lv_obj_t *musicListPage = NULL;
lv_obj_t *musicPlayPage = NULL;
lv_obj_t *musicSettingsPage = NULL;
int musicMainSelected = 0;      // 0=正在播放, 1=全部音乐
int musicListSelected = 0;
int musicListScrollOffset = 0;
int musicSettingsFocus = 0;

// 格式化时间（秒）
static String formatTime(uint32_t seconds) {
    char buf[16];
    snprintf(buf, sizeof(buf), "%02lu:%02lu", seconds / 60, seconds % 60);
    return String(buf);
}

// ========== 缓存文件读写 ==========
// 缓存结构: [4字节currentIndex][1字节volume][1字节playMode][4字节保留]
void saveMusicCache() {
    if (!sdMounted) return;
    if (!SD_MMC.exists("/music")) SD_MMC.mkdir("/music");
    File f = SD_MMC.open(MUSIC_CACHE_PATH, FILE_WRITE);
    if (!f) return;
    int32_t idx = musicPlayer.getCurrentIndex();
    uint8_t vol = musicPlayer.getVolume();
    uint8_t mode = (uint8_t)musicPlayer.getPlayMode();
    f.write((uint8_t*)&idx, 4);
    f.write(&vol, 1);
    f.write(&mode, 1);
    uint8_t reserved[4] = {0};
    f.write(reserved, 4);
    f.close();
}

void loadMusicCache() {
    if (!sdMounted) return;
    if (!SD_MMC.exists(MUSIC_CACHE_PATH)) return;
    File f = SD_MMC.open(MUSIC_CACHE_PATH, FILE_READ);
    if (!f || f.size() < 10) { if (f) f.close(); return; }
    int32_t idx = -1;
    uint8_t vol = DEFAULT_VOLUME, mode = 0;
    f.read((uint8_t*)&idx, 4);
    f.read(&vol, 1);
    f.read(&mode, 1);
    f.close();
    musicPlayer.setVolume(vol);
    if (mode <= PLAY_SHUFFLE) musicPlayer.setPlayMode((PlayMode)mode);
    // 恢复 currentIndex（不自动播放）
    if (idx >= 0 && idx < musicPlayer.getCount()) {
        musicPlayer.setCurrentIndex(idx);
    }
}

// ========== 音乐主页 ==========
static lv_obj_t *mainOptionLabels[2] = {NULL};

void updateMusicMainHighlight() {
    for (int i = 0; i < 2; i++) {
        if (!mainOptionLabels[i]) continue;
        if (i == musicMainSelected) {
            lv_obj_set_style_bg_color(mainOptionLabels[i], lv_color_black(), 0);
            lv_obj_set_style_bg_opa(mainOptionLabels[i], LV_OPA_COVER, 0);
            lv_obj_set_style_text_color(mainOptionLabels[i], lv_color_white(), 0);
        } else {
            lv_obj_set_style_bg_opa(mainOptionLabels[i], LV_OPA_TRANSP, 0);
            lv_obj_set_style_text_color(mainOptionLabels[i], lv_color_black(), 0);
        }
    }
    lv_obj_invalidate(musicMainPage);
}

void createMusicMainPage() {
    mainOptionLabels[0] = mainOptionLabels[1] = NULL;

    if (musicMainPage) {
        lv_obj_clean(musicMainPage);
    } else {
        musicMainPage = lv_obj_create(NULL);
        lv_obj_set_size(musicMainPage, SCREEN_WIDTH, SCREEN_HEIGHT);
        lv_obj_set_style_bg_color(musicMainPage, lv_color_white(), 0);
    }
    lv_obj_set_style_pad_all(musicMainPage, 0, 0);

    // 标题
    lv_obj_t *title = lv_label_create(musicMainPage);
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_obj_set_style_text_color(title, lv_color_black(), 0);
    lv_label_set_text(title, "音乐");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 6);

    // 分割线
    lv_obj_t *sep = lv_obj_create(musicMainPage);
    lv_obj_set_size(sep, SEPARATOR_W, SEPARATOR_H);
    lv_obj_set_style_bg_color(sep, lv_color_black(), 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_align(sep, LV_ALIGN_TOP_MID, 0, SEPARATOR_Y);

    // 选项：正在播放
    mainOptionLabels[0] = lv_label_create(musicMainPage);
    lv_obj_set_style_text_font(mainOptionLabels[0], &APP_FONT, 0);
    lv_obj_set_style_text_color(mainOptionLabels[0], lv_color_black(), 0);
    lv_label_set_text(mainOptionLabels[0], "  正在播放  ");
    lv_obj_set_pos(mainOptionLabels[0], 30, 60);
    lv_obj_set_size(mainOptionLabels[0], SCREEN_WIDTH - 60, 30);

    // 选项：全部音乐
    mainOptionLabels[1] = lv_label_create(musicMainPage);
    lv_obj_set_style_text_font(mainOptionLabels[1], &APP_FONT, 0);
    lv_obj_set_style_text_color(mainOptionLabels[1], lv_color_black(), 0);
    lv_label_set_text(mainOptionLabels[1], "  全部音乐  ");
    lv_obj_set_pos(mainOptionLabels[1], 30, 100);
    lv_obj_set_size(mainOptionLabels[1], SCREEN_WIDTH - 60, 30);

    updateMusicMainHighlight();
}

// ========== 全部音乐列表（虚拟滚动） ==========
// 可见项数与列表 label 数组都基于 LIST_VISIBLE_ITEMS / LIST_LABEL_MAX 自动计算
#define MUSIC_LIST_VISIBLE  LIST_VISIBLE_ITEMS
static lv_obj_t *musicListLabels[LIST_LABEL_MAX] = {NULL};

void updateMusicListHighlight() {
    int count = musicPlayer.getCount();

    if (musicListLabels[MUSIC_LIST_VISIBLE]) {
        lv_label_set_text_fmt(musicListLabels[MUSIC_LIST_VISIBLE], "全部音乐 (%d)", count);
    }

    if (count == 0) {
        for (int i = 0; i < MUSIC_LIST_VISIBLE; i++) {
            if (musicListLabels[i] && lv_obj_is_valid(musicListLabels[i])) {
                if (i == 0) {
                    lv_obj_clear_flag(musicListLabels[i], LV_OBJ_FLAG_HIDDEN);
                    lv_label_set_text(musicListLabels[i], "(暂无音乐文件)");
                    lv_obj_set_style_bg_opa(musicListLabels[i], LV_OPA_TRANSP, 0);
                    lv_obj_set_style_text_color(musicListLabels[i], lv_color_black(), 0);
                } else {
                    lv_obj_add_flag(musicListLabels[i], LV_OBJ_FLAG_HIDDEN);
                }
            }
        }
        return;
    }

    if (musicListSelected < musicListScrollOffset) {
        musicListScrollOffset = musicListSelected;
    }
    if (musicListSelected >= musicListScrollOffset + MUSIC_LIST_VISIBLE) {
        musicListScrollOffset = musicListSelected - MUSIC_LIST_VISIBLE + 1;
    }
    if (musicListScrollOffset < 0) musicListScrollOffset = 0;

    for (int i = 0; i < MUSIC_LIST_VISIBLE; i++) {
        int idx = musicListScrollOffset + i;
        if (!musicListLabels[i] || !lv_obj_is_valid(musicListLabels[i])) continue;

        if (idx < count) {
            lv_obj_clear_flag(musicListLabels[i], LV_OBJ_FLAG_HIDDEN);
            // 去除扩展名显示
            String name = musicPlayer.getName(idx);
            int dot = name.lastIndexOf('.');
            if (dot > 0) name = name.substring(0, dot);
            lv_label_set_text(musicListLabels[i], name.c_str());

            if (idx == musicListSelected) {
                lv_obj_set_style_bg_color(musicListLabels[i], lv_color_black(), 0);
                lv_obj_set_style_bg_opa(musicListLabels[i], LV_OPA_COVER, 0);
                lv_obj_set_style_text_color(musicListLabels[i], lv_color_white(), 0);
            } else {
                lv_obj_set_style_bg_opa(musicListLabels[i], LV_OPA_TRANSP, 0);
                lv_obj_set_style_text_color(musicListLabels[i], lv_color_black(), 0);
            }
        } else {
            lv_obj_add_flag(musicListLabels[i], LV_OBJ_FLAG_HIDDEN);
        }
    }

    lv_obj_invalidate(musicListPage);
}

void createMusicListPage() {
    musicListSelected = 0;
    musicListScrollOffset = 0;

    for (int i = 0; i <= MUSIC_LIST_VISIBLE; i++) {
        musicListLabels[i] = NULL;
    }

    if (musicListPage) {
        lv_obj_clean(musicListPage);
    } else {
        musicListPage = lv_obj_create(NULL);
        lv_obj_set_size(musicListPage, SCREEN_WIDTH, SCREEN_HEIGHT);
        lv_obj_set_style_bg_color(musicListPage, lv_color_white(), 0);
    }
    lv_obj_set_style_pad_all(musicListPage, 5, 0);

    // 标题（占一个 label 槽位）
    musicListLabels[MUSIC_LIST_VISIBLE] = lv_label_create(musicListPage);
    lv_obj_set_style_text_font(musicListLabels[MUSIC_LIST_VISIBLE], &APP_FONT, 0);
    lv_obj_set_style_text_color(musicListLabels[MUSIC_LIST_VISIBLE], lv_color_black(), 0);
    lv_label_set_text_fmt(musicListLabels[MUSIC_LIST_VISIBLE], "全部音乐 (%d)", musicPlayer.getCount());
    lv_obj_align(musicListLabels[MUSIC_LIST_VISIBLE], LV_ALIGN_TOP_LEFT, 0, 5);

    // 分割线
    lv_obj_t *sep = lv_obj_create(musicListPage);
    lv_obj_set_size(sep, SEPARATOR_W, SEPARATOR_H);
    lv_obj_set_style_bg_color(sep, lv_color_black(), 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_align(sep, LV_ALIGN_TOP_MID, 0, SEPARATOR_Y);

    // 列表项（虚拟滚动，只创建 LIST_VISIBLE_ITEMS 个 label）
    const int LINE_H = LIST_LINE_H;
    const int LIST_TOP = LIST_TOP_Y;

    for (int i = 0; i < MUSIC_LIST_VISIBLE; i++) {
        musicListLabels[i] = lv_label_create(musicListPage);
        lv_obj_set_style_text_font(musicListLabels[i], &APP_FONT, 0);
        lv_obj_set_style_text_color(musicListLabels[i], lv_color_black(), 0);
        lv_label_set_long_mode(musicListLabels[i], LV_LABEL_LONG_DOT);
        lv_obj_set_pos(musicListLabels[i], 5, LIST_TOP + i * LINE_H);
        lv_obj_set_size(musicListLabels[i], SCREEN_WIDTH - 10, LINE_H);
    }

    // 填充内容
    updateMusicListHighlight();
}

// ========== 正在播放页 ==========
static lv_obj_t *playNameLabel = NULL;
static lv_obj_t *playProgressBar = NULL;
static lv_obj_t *playProgressFill = NULL;
static lv_obj_t *playCurTimeLabel = NULL;   // 左：已播放时间
static lv_obj_t *playSymbolLabel = NULL;    // 中：播放/暂停符号
static lv_obj_t *playTotalTimeLabel = NULL; // 右：总时长

void createMusicPlayPage() {
    if (musicPlayPage) {
        lv_obj_clean(musicPlayPage);
    } else {
        musicPlayPage = lv_obj_create(NULL);
        lv_obj_set_size(musicPlayPage, SCREEN_WIDTH, SCREEN_HEIGHT);
        lv_obj_set_style_bg_color(musicPlayPage, lv_color_white(), 0);
    }
    lv_obj_set_style_pad_all(musicPlayPage, 5, 0);

    // 标题
    lv_obj_t *title = lv_label_create(musicPlayPage);
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_obj_set_style_text_color(title, lv_color_black(), 0);
    lv_label_set_text(title, "正在播放");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 6);

    // 分割线
    lv_obj_t *sep = lv_obj_create(musicPlayPage);
    lv_obj_set_size(sep, SEPARATOR_W, SEPARATOR_H);
    lv_obj_set_style_bg_color(sep, lv_color_black(), 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_align(sep, LV_ALIGN_TOP_MID, 0, SEPARATOR_Y);

    // 曲名（最多 3 行自动换行）
    playNameLabel = lv_label_create(musicPlayPage);
    lv_obj_set_style_text_font(playNameLabel, &APP_FONT, 0);
    lv_obj_set_style_text_color(playNameLabel, lv_color_black(), 0);
    lv_label_set_long_mode(playNameLabel, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(playNameLabel, SCREEN_WIDTH - 20);
    lv_obj_set_pos(playNameLabel, 10, 35);
    // 限制高度为 MUSIC_NAME_LINES 行（基于字体行高自动计算）
    lv_obj_set_height(playNameLabel, LIST_LINE_H * MUSIC_NAME_LINES);

    // 进度条
    const int BAR_Y = MUSIC_BAR_Y;
    const int BAR_W = SCREEN_WIDTH - 30;
    const int BAR_H = MUSIC_BAR_H;

    playProgressBar = lv_obj_create(musicPlayPage);
    lv_obj_set_size(playProgressBar, BAR_W, BAR_H);
    lv_obj_set_pos(playProgressBar, 15, BAR_Y);
    lv_obj_set_style_bg_color(playProgressBar, lv_color_make(0xE0, 0xE0, 0xE0), 0);
    lv_obj_set_style_border_width(playProgressBar, 0, 0);
    lv_obj_set_style_radius(playProgressBar, 3, 0);
    lv_obj_set_style_pad_all(playProgressBar, 0, 0);

    playProgressFill = lv_obj_create(playProgressBar);
    lv_obj_set_size(playProgressFill, 0, BAR_H);
    lv_obj_set_pos(playProgressFill, 0, 0);
    lv_obj_set_style_bg_color(playProgressFill, lv_color_black(), 0);
    lv_obj_set_style_border_width(playProgressFill, 0, 0);
    lv_obj_set_style_radius(playProgressFill, 3, 0);

    // 进度条下方：左时间 | 中符号 | 右时长
    const int TIME_Y = 140;

    playCurTimeLabel = lv_label_create(musicPlayPage);
    lv_obj_set_style_text_font(playCurTimeLabel, &APP_FONT, 0);
    lv_obj_set_style_text_color(playCurTimeLabel, lv_color_black(), 0);
    lv_label_set_text(playCurTimeLabel, "00:00");
    lv_obj_set_pos(playCurTimeLabel, 15, TIME_Y);

    playSymbolLabel = lv_label_create(musicPlayPage);
    lv_obj_set_style_text_font(playSymbolLabel, &APP_FONT, 0);
    lv_obj_set_style_text_color(playSymbolLabel, lv_color_black(), 0);
    lv_label_set_text(playSymbolLabel, ">");
    lv_obj_set_pos(playSymbolLabel, SCREEN_WIDTH / 2 - 5, TIME_Y);

    playTotalTimeLabel = lv_label_create(musicPlayPage);
    lv_obj_set_style_text_font(playTotalTimeLabel, &APP_FONT, 0);
    lv_obj_set_style_text_color(playTotalTimeLabel, lv_color_black(), 0);
    lv_label_set_text(playTotalTimeLabel, "00:00");
    lv_obj_set_pos(playTotalTimeLabel, SCREEN_WIDTH - 55, TIME_Y);

    updateMusicPlayPage();
}

void updateMusicPlayPage() {
    if (!playNameLabel || !playSymbolLabel) return;

    int idx = musicPlayer.getCurrentIndex();

    // 曲名
    if (musicPlayer.isPlaying() || musicPlayer.isPaused()) {
        if (idx >= 0 && idx < musicPlayer.getCount()) {
            String name = musicPlayer.getName(idx);
            int dot = name.lastIndexOf('.');
            if (dot > 0) name = name.substring(0, dot);
            lv_label_set_text(playNameLabel, name.c_str());
        }
    } else {
        lv_label_set_text(playNameLabel, "暂无播放");
    }

    // 中间符号：播放中 ||  暂停/停止 >
    if (musicPlayer.isPlaying() && !musicPlayer.isPaused()) {
        lv_label_set_text(playSymbolLabel, "||");
    } else {
        lv_label_set_text(playSymbolLabel, ">");
    }

    // 进度条 + 时间
    if (playProgressFill && playCurTimeLabel && playTotalTimeLabel) {
        uint32_t cur = musicPlayer.currentBytes.load();
        uint32_t total = musicPlayer.totalBytes.load();

        if (total > 0) {
            const int BAR_W = SCREEN_WIDTH - 30;
            int fillW = (int)((uint64_t)cur * BAR_W / total);
            if (fillW > BAR_W) fillW = BAR_W;
            lv_obj_set_width(playProgressFill, fillW);

            uint32_t bps = musicPlayer.bytesPerSec.load();
            if (bps == 0) {
                // 新曲目尚未解析出码率（MP3 第一帧未解码完）：
                // 不显示时间，等 bytesPerSec 被播放任务设置后再显示，
                // 避免用残留/默认值算出错误总时长导致跳动
                lv_label_set_text(playCurTimeLabel, "00:00");
                lv_label_set_text(playTotalTimeLabel, "00:00");
            } else {
                uint32_t totalSec = total / bps;
                uint32_t curSec = cur / bps;
                if (curSec > totalSec) curSec = totalSec;

                lv_label_set_text(playCurTimeLabel, formatTime(curSec).c_str());
                lv_label_set_text(playTotalTimeLabel, formatTime(totalSec).c_str());
            }
        } else {
            lv_obj_set_width(playProgressFill, 0);
            lv_label_set_text(playCurTimeLabel, "00:00");
            lv_label_set_text(playTotalTimeLabel, "00:00");
        }
    }
}

// ========== 设置页 ==========
static lv_obj_t *settingsLabels[SETTINGS_COUNT] = {NULL};

static const char* getPlayModeStr(PlayMode mode) {
    switch (mode) {
    case PLAY_ORDER:      return "顺序播放";
    case PLAY_REPEAT_ONE: return "单曲循环";
    case PLAY_SHUFFLE:    return "随机播放";
    default:              return "顺序播放";
    }
}

void updateMusicSettingsHighlight() {
    for (int i = 0; i < SETTINGS_COUNT; i++) {
        if (!settingsLabels[i] || !lv_obj_is_valid(settingsLabels[i])) continue;

        if (i == musicSettingsFocus) {
            lv_obj_set_style_bg_color(settingsLabels[i], lv_color_black(), 0);
            lv_obj_set_style_bg_opa(settingsLabels[i], LV_OPA_COVER, 0);
            lv_obj_set_style_text_color(settingsLabels[i], lv_color_white(), 0);
        } else {
            lv_obj_set_style_bg_opa(settingsLabels[i], LV_OPA_TRANSP, 0);
            lv_obj_set_style_text_color(settingsLabels[i], lv_color_black(), 0);
        }
    }
    lv_obj_invalidate(musicSettingsPage);
}

// 只更新设置项文字，不重建页面（避免光标跳走）
void updateMusicSettingsText() {
    if (settingsLabels[0]) {
        lv_label_set_text_fmt(settingsLabels[0], "模式: %s", getPlayModeStr(musicPlayer.getPlayMode()));
    }
    if (settingsLabels[1]) {
        lv_label_set_text_fmt(settingsLabels[1], "音量: %d", musicPlayer.getVolume());
    }
    updateMusicSettingsHighlight();
}

void createMusicSettingsPage() {
    for (int i = 0; i < SETTINGS_COUNT; i++) settingsLabels[i] = NULL;

    if (musicSettingsPage) {
        lv_obj_clean(musicSettingsPage);
    } else {
        musicSettingsPage = lv_obj_create(NULL);
        lv_obj_set_size(musicSettingsPage, SCREEN_WIDTH, SCREEN_HEIGHT);
        lv_obj_set_style_bg_color(musicSettingsPage, lv_color_white(), 0);
    }
    lv_obj_set_style_pad_all(musicSettingsPage, 5, 0);

    // 标题
    lv_obj_t *title = lv_label_create(musicSettingsPage);
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_obj_set_style_text_color(title, lv_color_black(), 0);
    lv_label_set_text(title, "播放设置");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 6);

    // 分割线
    lv_obj_t *sep = lv_obj_create(musicSettingsPage);
    lv_obj_set_size(sep, SEPARATOR_W, SEPARATOR_H);
    lv_obj_set_style_bg_color(sep, lv_color_black(), 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_align(sep, LV_ALIGN_TOP_MID, 0, SEPARATOR_Y);

    // 播放模式 / 音量 / 返回 / 退出播放：Y 坐标基于 LIST_LINE_H 步进
    const int SETTINGS_START_Y = 40;
    settingsLabels[0] = lv_label_create(musicSettingsPage);
    lv_obj_set_style_text_font(settingsLabels[0], &APP_FONT, 0);
    lv_obj_set_style_text_color(settingsLabels[0], lv_color_black(), 0);
    lv_label_set_text_fmt(settingsLabels[0], "模式: %s", getPlayModeStr(musicPlayer.getPlayMode()));
    lv_obj_set_pos(settingsLabels[0], 10, SETTINGS_START_Y);
    lv_obj_set_size(settingsLabels[0], SEPARATOR_W, LIST_LINE_H);

    // 音量
    settingsLabels[1] = lv_label_create(musicSettingsPage);
    lv_obj_set_style_text_font(settingsLabels[1], &APP_FONT, 0);
    lv_obj_set_style_text_color(settingsLabels[1], lv_color_black(), 0);
    lv_label_set_text_fmt(settingsLabels[1], "音量: %d", musicPlayer.getVolume());
    lv_obj_set_pos(settingsLabels[1], 10, SETTINGS_START_Y + LIST_LINE_H);
    lv_obj_set_size(settingsLabels[1], SEPARATOR_W, LIST_LINE_H);

    // 返回
    settingsLabels[2] = lv_label_create(musicSettingsPage);
    lv_obj_set_style_text_font(settingsLabels[2], &APP_FONT, 0);
    lv_obj_set_style_text_color(settingsLabels[2], lv_color_black(), 0);
    lv_label_set_text(settingsLabels[2], "返回");
    lv_obj_set_pos(settingsLabels[2], 10, SETTINGS_START_Y + 2 * LIST_LINE_H);
    lv_obj_set_size(settingsLabels[2], SEPARATOR_W, LIST_LINE_H);

    // 退出播放
    settingsLabels[3] = lv_label_create(musicSettingsPage);
    lv_obj_set_style_text_font(settingsLabels[3], &APP_FONT, 0);
    lv_obj_set_style_text_color(settingsLabels[3], lv_color_black(), 0);
    lv_label_set_text(settingsLabels[3], "退出播放");
    lv_obj_set_pos(settingsLabels[3], 10, SETTINGS_START_Y + 3 * LIST_LINE_H);
    lv_obj_set_size(settingsLabels[3], SEPARATOR_W, LIST_LINE_H);

    updateMusicSettingsHighlight();
}