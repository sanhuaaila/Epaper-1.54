#include "AppUI.h"
#include "user_config.h"
#include "board_power_bsp.h"
#include "epaper_driver_bsp.h"
#include "lvgl_port.h"
#include <SD_MMC.h>
#include <ArduinoJson.h>
#include <time.h>
#include "upload_html.h"
#include "TextImport.h"
#include "TTFont.h"
#include "provisioning_html.h"

extern void updateBatteryDisplay();
extern void scanBookshelf();
extern void displayCurrentPage();
static void handleAlarmUpload();

#define UPLOAD_BUF_SIZE (32 * 1024)
static uint8_t* uploadBuf = nullptr;
static size_t uploadBufPos = 0;
static bool uploadWriteFailed = false;  // 跟踪 SD 写入是否失败
static String lastUploadBookPath;       // 本次上传的书籍原文件路径（供后台导入处理）
static String lastUploadPath;           // 本次上传实际写入的 SD 路径（失败/中断时清理半成品）

static void uploadResetBuf() {
    if (uploadBuf) heap_caps_free(uploadBuf);
    uploadBuf = nullptr;
    uploadBufPos = 0;
}

static bool uploadBeginBuf() {
    uploadResetBuf();
    // 32KB 缓冲固定分配在 PSRAM，与官方 OPI PSRAM 配置一致
    uploadBuf = (uint8_t*)heap_caps_malloc(UPLOAD_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return uploadBuf != nullptr;
}

// 分块缓冲写入 SD，满 32KB 时刷盘；multipart 与 RAW 上传共用
static void uploadWriteChunk(const uint8_t* src, size_t remaining) {
    if (!uploadFile || !uploadBuf || uploadWriteFailed || !src) return;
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

// 刷入剩余缓冲并关闭文件；返回本次上传是否成功完成
static bool uploadFinish() {
    bool ok = false;
    if (uploadFile && uploadBuf && !uploadWriteFailed) {
        if (uploadBufPos > 0) {
            if (uploadFile.write(uploadBuf, uploadBufPos) != uploadBufPos) {
                uploadWriteFailed = true;
            }
            uploadBufPos = 0;
        }
        uploadFile.close();
        ok = !uploadWriteFailed;
    }
    if (uploadFile) uploadFile.close();
    uploadResetBuf();
    return ok;
}

// 原子写小配置文件：先写 .tmp 并刷盘，再替换目标；避免断电写一半造成配置损坏
static bool atomicWriteText(const char* path, const String& content) {
    String tmp = String(path) + ".tmp";
    File f = SD_MMC.open(tmp.c_str(), FILE_WRITE);
    if (!f) return false;
    bool ok = f.write((const uint8_t*)content.c_str(), content.length()) == content.length();
    f.flush();
    f.close();
    if (!ok) { SD_MMC.remove(tmp.c_str()); return false; }
    SD_MMC.remove(path);
    if (!SD_MMC.rename(tmp.c_str(), path)) {
        SD_MMC.remove(tmp.c_str());
        return false;
    }
    return true;
}

static void uploadAbort() {
    if (uploadFile) { uploadFile.close(); uploadFile = File(); }
    uploadResetBuf();
}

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
#define WIFI_CONFIG_PATH SD_FILE_WIFI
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
static lv_obj_t *settingsItemLabels[SETTINGS_ITEM_COUNT] = {NULL};
const uint8_t fontSizeLevels[FONT_SIZE_LEVEL_COUNT] = FONT_SIZE_LEVELS;
int settingsFontSize = DEFAULT_FONT_SIZE;

int fontSizeLevelIndex(int size) {
    for (int i = 0; i < FONT_SIZE_LEVEL_COUNT; i++) {
        if (fontSizeLevels[i] == size) return i;
    }
    return -1;
}

uint8_t normalizeFontSize(int size) {
    int best = 0;
    int bestDist = 1000000;
    for (int i = 0; i < FONT_SIZE_LEVEL_COUNT; i++) {
        int d = size >= fontSizeLevels[i] ? size - fontSizeLevels[i]
                                          : fontSizeLevels[i] - size;
        if (d < bestDist) { bestDist = d; best = i; }
    }
    return fontSizeLevels[best];
}
String settingsFontPath;
bool settingsLayoutOptimize = true;
std::vector<String> availableFonts;
static int settingsScrollOffset = 0;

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
#define ALARM_PATH    SD_FILE_ALARM
#define SETTINGS_PATH SD_FILE_SETTINGS

// 记录加载书签时对应的书籍路径，用于书签页预览，避免 currentBookPath 中途被覆盖导致预览错书
static String bookmarkBookPath = "";

void loadScreenSaver() {
    auto *drv = get_driver_handle();

    // 重置标志：文件损坏或大小不匹配时不应保持旧的 hasScreenSaver=true，
    // 否则自动锁屏继续触发但 EPD_DisplayPart 未调用，屏幕卡在当前画面
    hasScreenSaver = false;

    if (!SD_MMC.exists(SD_FILE_SCREENSAVER)) {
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
        lv_scr_load(lockScreenPage);
        lv_refr_now(NULL);
        return;
    }

    File f = SD_MMC.open(SD_FILE_SCREENSAVER, FILE_READ);
    if (!f) { hasScreenSaver = false; return; }
    uint8_t *buf = drv->getBuffer();
    int len = drv->getBufferLen();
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

// 按 UTF-8 字符数安全截断；超长时按 addEllipsis 追加 "..."
static String utf8TruncateByChars(const String& src, int maxChars, bool addEllipsis) {
    int bytePos = 0;
    int charCount = 0;
    int len = src.length();
    while (bytePos < len && charCount < maxChars) {
        uint8_t c = (uint8_t)src[bytePos];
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
    if (bytePos >= len) return src;
    return src.substring(0, bytePos) + (addEllipsis ? "..." : "");
}

// 路径穿越防护：只保留最后一级文件名，并替换非法字符
static String sanitizeFilename(const String& filename) {
    int lastSlash = filename.lastIndexOf('/');
    int lastBackslash = filename.lastIndexOf('\\');
    int splitAt = (lastSlash > lastBackslash) ? lastSlash : lastBackslash;
    String safeName = (splitAt >= 0) ? filename.substring(splitAt + 1) : filename;
    safeName.replace(":", "_");
    safeName.replace("/", "_");
    safeName.replace("\\", "_");
    safeName.replace("..", "__");
    return safeName;
}

// 目标文件已存在时追加 _1 / _2 ... 避免覆盖
static String uniqueFilePath(const String& dir, const String& safeName, const String& fixedExt) {
    String fullPath = dir + "/" + safeName;
    if (!SD_MMC.exists(fullPath)) return fullPath;
    int dotIdx = safeName.lastIndexOf('.');
    String base = (dotIdx >= 0) ? safeName.substring(0, dotIdx) : safeName;
    String ext = fixedExt.length() > 0 ? fixedExt
                                       : ((dotIdx >= 0) ? safeName.substring(dotIdx) : "");
    int cnt = 1;
    while (SD_MMC.exists(dir + "/" + base + "_" + String(cnt) + ext)) cnt++;
    return dir + "/" + base + "_" + String(cnt) + ext;
}

static String bookmarkPath(const String& bookPath) {
    String p = bookPath;
    int dot = p.lastIndexOf('.');
    if (dot > 0) p = p.substring(0, dot);
    // 书籍路径统一为 /book/...，映射到 /bookmark/...
    const String bookPrefix = String(SD_DIR_BOOK) + "/";
    p = String(SD_DIR_BOOKMARK) + "/" + p.substring(bookPrefix.length());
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
    if (!SD_MMC.exists(SD_DIR_BOOKMARK)) SD_MMC.mkdir(SD_DIR_BOOKMARK);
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
    lv_obj_set_style_pad_all(bookmarkPage, PAGE_PAD, 0);
    lv_obj_set_scroll_dir(bookmarkPage, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(bookmarkPage, LV_SCROLLBAR_MODE_ON);

    lv_obj_t *title = lv_label_create(bookmarkPage);
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_label_set_text(title, "书签");
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, TITLE_Y);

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
        bool previewFailed = false;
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
                    preview = utf8TruncateByChars(preview, 8, false);
                } else {
                    previewFailed = true;
                }
            } else {
                previewFailed = true;
            }
        }
        if (previewFailed) {
            Serial.printf("[BOOKMARK] FATAL: preview read failed at offset %lu\n",
                          (unsigned long)bookmarkList[i]);
        }

        lv_obj_t *item = lv_label_create(bookmarkPage);
        lv_obj_set_style_text_font(item, &APP_FONT, 0);
        lv_obj_set_style_text_color(item, lv_color_black(), 0);
        if (previewFailed) {
            lv_label_set_text_fmt(item, "%d (预览读取失败)", i + 1);
        } else if (preview.length() > 0) {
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
        lv_obj_set_pos(item, PAGE_PAD, startY + i * LINE_H);
        lv_obj_set_size(item, LIST_W, LINE_H);
        bookmarkItemLabels.push_back(item);
    }
    if (bf) bf.close();

    lv_obj_set_content_height(bookmarkPage, startY + bookmarkList.size() * LINE_H + FOOTER_MARGIN);

    // 每个书签恒对应一个 label，selectedBookmarkIndex 已在函数开头钳位
    lv_obj_scroll_to_view(bookmarkItemLabels[selectedBookmarkIndex], LV_ANIM_OFF);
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
    
    lv_obj_set_scroll_dir(helpPage, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(helpPage, LV_SCROLLBAR_MODE_ON);

    // 帮助页行高取字体实测行高，任意字号下均不重叠，超出屏幕时垂直滚动
    const int LINE_H = LIST_LINE_H;
    // 越界保护：确保 helpCurrentPage 在有效范围 [0, helpTotalPages-1]
    if (helpCurrentPage < 0 || helpCurrentPage >= helpTotalPages) helpCurrentPage = 0;
    int row = 0;
    for (int i = 0; i < (int)(sizeof(helpPages[0])/sizeof(helpPages[0][0])) && helpPages[helpCurrentPage][i] != NULL; i++) {
        const char *text = helpPages[helpCurrentPage][i];
        if (strlen(text) == 0) continue;
        lv_obj_t *label = lv_label_create(helpPage);
        lv_obj_set_style_text_font(label, &APP_FONT, 0);
        lv_obj_set_style_text_color(label, lv_color_black(), 0);
        lv_label_set_text(label, text);
        lv_obj_set_pos(label, PAGE_PAD, PAGE_PAD + row * LINE_H);
        row++;
    }
    lv_obj_set_content_height(helpPage, PAGE_PAD + row * LINE_H + FOOTER_MARGIN);
}

// ========== 功能选择页 ==========
static lv_obj_t *selectItemLabels[SELECT_ITEM_COUNT] = {NULL, NULL, NULL};
static const char* const SELECT_ITEM_NAMES[SELECT_ITEM_COUNT] = {"阅读", "音乐", "设置"};

void updateSelectHighlight() {
    for (int i = 0; i < SELECT_ITEM_COUNT; i++) {
        if (!selectItemLabels[i]) continue;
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
    lv_obj_set_style_pad_all(selectPage, PAGE_PAD, 0);

    // 标题
    lv_obj_t *title = lv_label_create(selectPage);
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_obj_set_style_text_color(title, lv_color_black(), 0);
    lv_label_set_text(title, "功能选择");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, TITLE_Y);

    // 分割线
    lv_obj_t *sep = lv_obj_create(selectPage);
    lv_obj_set_size(sep, SEPARATOR_W, SEPARATOR_H);
    lv_obj_set_style_bg_color(sep, lv_color_black(), 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_align(sep, LV_ALIGN_TOP_MID, 0, SEPARATOR_Y);

    // 3 个选项（垂直列表）
    const int ITEM_START_Y = LIST_TOP_Y;
    for (int i = 0; i < SELECT_ITEM_COUNT; i++) {
        selectItemLabels[i] = lv_label_create(selectPage);
        lv_obj_set_style_text_font(selectItemLabels[i], &APP_FONT, 0);
        lv_obj_set_style_text_color(selectItemLabels[i], lv_color_black(), 0);
        lv_label_set_text(selectItemLabels[i], SELECT_ITEM_NAMES[i]);
        lv_obj_set_pos(selectItemLabels[i], LIST_X, ITEM_START_Y + i * LIST_LINE_H);
        lv_obj_set_size(selectItemLabels[i], LIST_W, LIST_LINE_H);
    }

    updateSelectHighlight();
}

// ========== 系统设置页面 ==========

void updateSettingsDisplay() {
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
    if (settingsItemLabels[2]) {
        String fn = settingsFontPath;
        int slash = fn.lastIndexOf('/');
        if (slash >= 0) fn = fn.substring(slash + 1);
        int dot = fn.lastIndexOf('.');
        if (dot > 0) fn = fn.substring(0, dot);
        if (fn.length() > 14) fn = fn.substring(0, 14);
        String s = "字体: ";
        s += fn.isEmpty() ? "未加载" : fn;
        lv_label_set_text(settingsItemLabels[2], s.c_str());
    }
    if (settingsItemLabels[3]) {
        lv_label_set_text_fmt(settingsItemLabels[3], "字号: %dpx", settingsFontSize);
    }
    if (settingsItemLabels[4]) {
        String s = "排版优化: ";
        s += settingsLayoutOptimize ? "开" : "关";
        lv_label_set_text(settingsItemLabels[4], s.c_str());
    }
}

void updateSettingsHighlight() {
    // 可见行数随字号变化，滚动保证选中项始终在可视区内
    int visible = LIST_VISIBLE_ITEMS;
    if (visible < 1) visible = 1;
    if (settingsSelectedIndex < settingsScrollOffset) settingsScrollOffset = settingsSelectedIndex;
    if (settingsSelectedIndex >= settingsScrollOffset + visible) {
        settingsScrollOffset = settingsSelectedIndex - visible + 1;
    }
    for (int i = 0; i < SETTINGS_ITEM_COUNT; i++) {
        lv_obj_t* lbl = settingsItemLabels[i];
        if (!lbl) continue;
        int row = i - settingsScrollOffset;
        if (row < 0 || row >= visible) {
            lv_obj_add_flag(lbl, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_clear_flag(lbl, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(lbl, LIST_X, LIST_TOP_Y + row * LIST_LINE_H);
        bool sel = (i == settingsSelectedIndex);
        if (sel) {
            lv_obj_set_style_bg_color(lbl, lv_color_black(), 0);
            lv_obj_set_style_bg_opa(lbl, LV_OPA_COVER, 0);
            lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
        } else {
            lv_obj_set_style_bg_opa(lbl, LV_OPA_TRANSP, 0);
            lv_obj_set_style_text_color(lbl, lv_color_black(), 0);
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
    lv_obj_set_style_pad_all(settingsPage, PAGE_PAD, 0);

    lv_obj_t *title = lv_label_create(settingsPage);
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_obj_set_style_text_color(title, lv_color_black(), 0);
    lv_label_set_text(title, "设置");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, TITLE_Y);

    lv_obj_t *sep = lv_obj_create(settingsPage);
    lv_obj_set_size(sep, SEPARATOR_W, SEPARATOR_H);
    lv_obj_set_style_bg_color(sep, lv_color_black(), 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_align(sep, LV_ALIGN_TOP_MID, 0, SEPARATOR_Y);

    const int ITEM_START_Y = LIST_TOP_Y;
    for (int i = 0; i < SETTINGS_ITEM_COUNT; i++) {
        settingsItemLabels[i] = lv_label_create(settingsPage);
        lv_obj_set_style_text_font(settingsItemLabels[i], &APP_FONT, 0);
        lv_obj_set_style_text_color(settingsItemLabels[i], lv_color_black(), 0);
        lv_obj_set_pos(settingsItemLabels[i], LIST_X, ITEM_START_Y + i * LIST_LINE_H);
        lv_obj_set_size(settingsItemLabels[i], LIST_W, LIST_LINE_H);
    }

    updateSettingsDisplay();
    lv_label_set_text(settingsItemLabels[5], "同步时间");
    lv_label_set_text(settingsItemLabels[6], "WiFi传输");
    lv_label_set_text(settingsItemLabels[7], "闹钟");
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
        if (!alarmItemLabels[i]) continue;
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
    lv_obj_set_style_pad_all(alarmPage, PAGE_PAD, 0);

    // 标题
    lv_obj_t *title = lv_label_create(alarmPage);
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_obj_set_style_text_color(title, lv_color_black(), 0);
    lv_label_set_text(title, "闹钟");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, TITLE_Y);

    // 分割线
    lv_obj_t *sep = lv_obj_create(alarmPage);
    lv_obj_set_size(sep, SEPARATOR_W, SEPARATOR_H);
    lv_obj_set_style_bg_color(sep, lv_color_black(), 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_align(sep, LV_ALIGN_TOP_MID, 0, SEPARATOR_Y);

    // 3 个闹钟项（垂直列表）：开关/时/分
    const int ITEM_START_Y = LIST_TOP_Y;
    for (int i = 0; i < ALARM_ITEM_COUNT; i++) {
        alarmItemLabels[i] = lv_label_create(alarmPage);
        lv_obj_set_style_text_font(alarmItemLabels[i], &APP_FONT, 0);
        lv_obj_set_style_text_color(alarmItemLabels[i], lv_color_black(), 0);
        lv_obj_set_pos(alarmItemLabels[i], LIST_X, ITEM_START_Y + i * LIST_LINE_H);
        lv_obj_set_size(alarmItemLabels[i], LIST_W, LIST_LINE_H);
    }

    // 闹钟音频缺失提示：未上传 alarm.mp3 时提示用户去 WiFi传输 上传
    if (!hasAlarmSound()) {
        lv_obj_t *audioHint = lv_label_create(alarmPage);
        lv_obj_set_style_text_font(audioHint, &APP_FONT, 0);
        lv_obj_set_style_text_color(audioHint, lv_color_black(), 0);
        lv_obj_set_width(audioHint, LIST_W);
        lv_label_set_long_mode(audioHint, LV_LABEL_LONG_WRAP);
        lv_label_set_text(audioHint, "请上传闹钟音频\n设置→WiFi传输→闹钟音频");
        lv_obj_set_style_text_align(audioHint, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(audioHint, LV_ALIGN_BOTTOM_MID, 0, -FOOTER_MARGIN);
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
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, TITLE_Y);

    char buf[16];
    snprintf(buf, sizeof(buf), "%02d:%02d", alarmHour, alarmMinute);
    lv_obj_t *timeLbl = lv_label_create(alarmFirePage);
    lv_obj_set_style_text_font(timeLbl, &APP_FONT, 0);
    lv_obj_set_style_text_color(timeLbl, lv_color_black(), 0);
    lv_label_set_text(timeLbl, buf);
    lv_obj_align(timeLbl, LV_ALIGN_CENTER, 0, -LIST_LINE_H / 2);

    lv_obj_t *hint = lv_label_create(alarmFirePage);
    lv_obj_set_style_text_font(hint, &APP_FONT, 0);
    lv_obj_set_style_text_color(hint, lv_color_black(), 0);
    lv_label_set_text(hint, "按键关闭");
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -FOOTER_MARGIN);
}

bool loadAlarm() {
    alarmEnabled = false;
    alarmHour = 7;
    alarmMinute = 0;

    if (!sdMounted || !SD_MMC.exists(ALARM_PATH)) {
        Serial.println("[ALARM] No config file, using defaults");
        return true;
    }
    File f = SD_MMC.open(ALARM_PATH, FILE_READ);
    if (!f) {
        Serial.println("[ALARM] FATAL: cannot open alarm config");
        return false;
    }
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, f);
    f.close();
    if (err) {
        Serial.printf("[ALARM] FATAL: config parse failed (%s)\n", err.c_str());
        return false;
    }
    alarmEnabled = doc["enabled"] | false;
    alarmHour = doc["hour"] | 7;
    alarmMinute = doc["minute"] | 0;
    if (alarmHour < 0 || alarmHour > 23 || alarmMinute < 0 || alarmMinute > 59) {
        Serial.printf("[ALARM] FATAL: invalid time %02d:%02d\n", alarmHour, alarmMinute);
        alarmHour = 7;
        alarmMinute = 0;
        return false;
    }
    Serial.printf("[ALARM] Loaded: enabled=%d, %02d:%02d\n", alarmEnabled, alarmHour, alarmMinute);
    return true;
}

bool saveAlarm() {
    if (!sdMounted) { Serial.println("[ALARM] FATAL: SD not mounted"); return false; }
    JsonDocument doc;
    doc["enabled"] = alarmEnabled;
    doc["hour"] = alarmHour;
    doc["minute"] = alarmMinute;
    String json;
    serializeJson(doc, json);
    if (!atomicWriteText(ALARM_PATH, json)) {
        Serial.printf("[ALARM] FATAL: write failed %s\n", ALARM_PATH);
        return false;
    }
    Serial.printf("[ALARM] Saved: enabled=%d, %02d:%02d\n", alarmEnabled, alarmHour, alarmMinute);
    return true;
}

bool loadSettings() {
    settingsShutdownOptionIdx = 4;          // 永不
    settingsLockOptionIdx = 2;              // 10分钟
    settingsFontSize = DEFAULT_FONT_SIZE;
    settingsLayoutOptimize = true;
    settingsFontPath = "";

    bool ok = true;
    if (sdMounted) {
        TTFont::scanFonts(availableFonts);
        if (SD_MMC.exists(SETTINGS_PATH)) {
            File f = SD_MMC.open(SETTINGS_PATH, FILE_READ);
            if (!f) {
                Serial.println("[SETTINGS] FATAL: cannot open settings");
                ok = false;
            } else {
                JsonDocument doc;
                DeserializationError err = deserializeJson(doc, f);
                f.close();
                if (err) {
                    Serial.printf("[SETTINGS] FATAL: parse failed (%s)\n", err.c_str());
                    ok = false;
                } else {
                    int sIdx = doc["shutdown_idx"] | 4;
                    int lIdx = doc["lock_idx"] | 2;
                    if (sIdx >= 0 && sIdx < SHUTDOWN_OPTION_COUNT) settingsShutdownOptionIdx = sIdx;
                    if (lIdx >= 0 && lIdx < LOCK_OPTION_COUNT) settingsLockOptionIdx = lIdx;
                    int fs = doc["font_size"] | DEFAULT_FONT_SIZE;
                    settingsFontSize = normalizeFontSize(fs);
                    settingsLayoutOptimize = doc["layout_opt"] | true;
                    const char* fp = doc["font_path"] | "";
                    if (fp[0] && TTFont::isValidFontFile(fp)) settingsFontPath = fp;
                    else if (fp[0]) {
                        Serial.printf("[SETTINGS] FATAL: configured font invalid: %s\n", fp);
                        ok = false;
                    }
                }
            }
        }
        // 无配置字体路径时选择 SD 卡上的默认字体；配置路径加载失败不回退，直接暴露故障
        if (settingsFontPath.isEmpty()) settingsFontPath = TTFont::defaultFontPath();
        if (!settingsFontPath.isEmpty()) {
            if (!TTFont::instance().load(settingsFontPath.c_str(), settingsFontSize)) {
                Serial.printf("[SETTINGS] FATAL: font load failed: %s\n", settingsFontPath.c_str());
                ok = false;
            }
        } else {
            Serial.println("[SETTINGS] FATAL: no valid TTF font on SD card");
            ok = false;
        }
    } else {
        ok = false;
    }

    settingsAutoShutdownMs = SHUTDOWN_OPTIONS[settingsShutdownOptionIdx];
    settingsAutoLockMs = LOCK_OPTIONS[settingsLockOptionIdx];
    Serial.printf("[SETTINGS] Loaded: shutdown=%lu ms, lock=%lu ms, font=%s %dpx, layout=%d ok=%d\n",
                  settingsAutoShutdownMs, settingsAutoLockMs,
                  settingsFontPath.c_str(), settingsFontSize, (int)settingsLayoutOptimize, (int)ok);
    return ok;
}

bool saveSettings() {
    if (!sdMounted) { Serial.println("[SETTINGS] FATAL: SD not mounted"); return false; }
    JsonDocument doc;
    doc["shutdown_idx"] = settingsShutdownOptionIdx;
    doc["lock_idx"] = settingsLockOptionIdx;
    doc["font_size"] = settingsFontSize;
    doc["font_path"] = settingsFontPath;
    doc["layout_opt"] = settingsLayoutOptimize;
    String json;
    serializeJson(doc, json);
    if (!atomicWriteText(SETTINGS_PATH, json)) {
        Serial.printf("[SETTINGS] FATAL: write failed %s\n", SETTINGS_PATH);
        return false;
    }
    Serial.printf("[SETTINGS] Saved: shutdown=%d, lock=%d, font=%s %d, layout=%d\n",
                  settingsShutdownOptionIdx, settingsLockOptionIdx, settingsFontPath.c_str(),
                  settingsFontSize, (int)settingsLayoutOptimize);
    return true;
}

// 递归刷新页面上所有对象的字体指针（字体/字号切换后旧 lv_font_t 已释放）
static void refreshFontRecursive(lv_obj_t* obj) {
    if (!obj) return;
    lv_obj_set_style_text_font(obj, &APP_FONT, 0);
    for (uint32_t i = 0; i < lv_obj_get_child_cnt(obj); i++) {
        refreshFontRecursive(lv_obj_get_child(obj, i));
    }
}

static void refreshAllFontsAndRelayout() {
    lv_obj_t* roots[] = {
        mainPage, shelfPage, readerPage, menuPage, settingsPage, alarmPage,
        helpPage, bookmarkPage, chapterGroupPage, chapterSelectPage, selectPage,
        musicMainPage, musicListPage, musicPlayPage, musicSettingsPage,
        provisioningPage, transferPage, lockScreenPage, deleteSuccessPage
    };
    for (lv_obj_t* r : roots) refreshFontRecursive(r);

    if (reader.isOpen()) {
        uint32_t off = reader.getCurrentOffset();
        bool reopened = reader.open(currentBookPath, &APP_FONT,
                    SCREEN_WIDTH, SCREEN_HEIGHT, LEFT_MARGIN, RIGHT_MARGIN, TOP_MARGIN, BOTTOM_MARGIN);
        if (!reopened || !reader.jumpToOffset(off)) {
            Serial.printf("[FONT] FATAL: reader relayout failed path=%s offset=%lu\n",
                          currentBookPath.c_str(), (unsigned long)off);
        } else {
            createReaderPage();
            displayCurrentPage();
        }
    }
    createSettingsPage();
    updateSettingsHighlight();
    if (currentState == STATE_SETTINGS) lv_scr_load(settingsPage);
    lv_refr_now(NULL);
    lvgl_port_force_full_refresh();
}

bool applyFontFile(const String& path) {
    if (path.isEmpty() || !TTFont::isValidFontFile(path.c_str())) return false;
    const String oldPath = settingsFontPath;
    if (!TTFont::instance().load(path.c_str(), settingsFontSize)) {
        if (!oldPath.isEmpty()) TTFont::instance().load(oldPath.c_str(), settingsFontSize);
        return false;
    }
    settingsFontPath = path;
    saveSettings();
    refreshAllFontsAndRelayout();
    Serial.printf("[FONT] Loaded %s at %dpx\n", path.c_str(), settingsFontSize);
    return true;
}

bool applyFontSize(uint8_t size) {
    if (fontSizeLevelIndex(size) < 0) return false;
    if (size == settingsFontSize && TTFont::instance().isLoaded()) return true;
    String path = settingsFontPath.isEmpty() ? TTFont::defaultFontPath() : settingsFontPath;
    if (path.isEmpty()) return false;
    if (!TTFont::instance().load(path.c_str(), size)) {
        if (!settingsFontPath.isEmpty()) TTFont::instance().load(settingsFontPath.c_str(), settingsFontSize);
        return false;
    }
    settingsFontPath = path;
    settingsFontSize = size;
    saveSettings();
    refreshAllFontsAndRelayout();
    return true;
}

void applyLayoutOptimize(bool on) {
    settingsLayoutOptimize = on;
    reader.setLayoutOptimize(on);
    saveSettings();
    if (reader.isOpen()) {
        uint32_t off = reader.getCurrentOffset();
        reader.jumpToOffset(off);
        displayCurrentPage();
        lv_refr_now(NULL);
        lvgl_port_force_full_refresh();
    }
}

// ========== 通用选项弹窗 ==========
// 所有开关/选项类设置：长按打开弹窗 → 弹窗内短按上下选择 → 长按 PWR 确定 / 长按 BOOT 取消
OptionModal optionModal;

static int modalVisibleRows() {
    // 底部提示占一行，由屏幕尺寸与字体实测行高派生
    int rows = LIST_VISIBLE_ITEMS - 1;
    return rows < 1 ? 1 : rows;
}

void closeOptionModal() {
    if (optionModal.page) {
        lv_obj_del(optionModal.page);
        optionModal.page = nullptr;
    }
    optionModal.labels.clear();
    optionModal.options.clear();
    optionModal.active = false;
    optionModal.action = MODAL_NONE;
    optionModal.selected = 0;
    optionModal.scrollOffset = 0;
}

void updateOptionModal() {
    if (!optionModal.active) return;
    int visible = modalVisibleRows();
    int n = (int)optionModal.options.size();
    if (optionModal.selected < optionModal.scrollOffset) optionModal.scrollOffset = optionModal.selected;
    if (optionModal.selected >= optionModal.scrollOffset + visible) {
        optionModal.scrollOffset = optionModal.selected - visible + 1;
    }
    for (int i = 0; i < (int)optionModal.labels.size(); i++) {
        lv_obj_t* lbl = optionModal.labels[i];
        int row = i - optionModal.scrollOffset;
        if (row < 0 || row >= visible || i >= n) {
            lv_obj_add_flag(lbl, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_clear_flag(lbl, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(lbl, LIST_X, LIST_TOP_Y + row * LIST_LINE_H);
        lv_label_set_text(lbl, optionModal.options[i].c_str());
        if (i == optionModal.selected) {
            lv_obj_set_style_bg_color(lbl, lv_color_black(), 0);
            lv_obj_set_style_bg_opa(lbl, LV_OPA_COVER, 0);
            lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
        } else {
            lv_obj_set_style_bg_opa(lbl, LV_OPA_TRANSP, 0);
            lv_obj_set_style_text_color(lbl, lv_color_black(), 0);
        }
    }
    if (optionModal.page) lv_obj_invalidate(optionModal.page);
}

void openOptionModal(ModalAction action) {
    closeOptionModal();
    optionModal.action = action;
    switch (action) {
    case MODAL_SHUTDOWN:
        optionModal.title = "关机时间";
        for (int i = 0; i < SHUTDOWN_OPTION_COUNT; i++) optionModal.options.push_back(SHUTDOWN_OPTION_NAMES[i]);
        optionModal.selected = settingsShutdownOptionIdx;
        break;
    case MODAL_LOCK:
        optionModal.title = "锁屏时间";
        for (int i = 0; i < LOCK_OPTION_COUNT; i++) optionModal.options.push_back(LOCK_OPTION_NAMES[i]);
        optionModal.selected = settingsLockOptionIdx;
        break;
    case MODAL_FONT_FILE:
        optionModal.title = "字体文件";
        for (const String& p : availableFonts) {
            String fn = p;
            int slash = fn.lastIndexOf('/');
            if (slash >= 0) fn = fn.substring(slash + 1);
            if (fn.length() > 20) fn = fn.substring(0, 20);
            optionModal.options.push_back(fn);
        }
        if (optionModal.options.empty()) optionModal.options.push_back("无字体文件");
        for (int i = 0; i < (int)availableFonts.size(); i++) {
            if (availableFonts[i] == settingsFontPath) { optionModal.selected = i; break; }
        }
        break;
    case MODAL_FONT_SIZE:
        optionModal.title = "字号选择";
        for (int i = 0; i < FONT_SIZE_LEVEL_COUNT; i++) {
            optionModal.options.push_back(String(fontSizeLevels[i]) + "px");
        }
        {
            int idx = fontSizeLevelIndex(settingsFontSize);
            optionModal.selected = idx >= 0 ? idx : 0;
        }
        break;
    case MODAL_LAYOUT_OPT:
        optionModal.title = "排版优化";
        optionModal.options.push_back("开");
        optionModal.options.push_back("关");
        optionModal.selected = settingsLayoutOptimize ? 0 : 1;
        break;
    case MODAL_ALARM_ENABLE:
        optionModal.title = "闹钟开关";
        optionModal.options.push_back("开");
        optionModal.options.push_back("关");
        optionModal.selected = alarmEnabled ? 0 : 1;
        break;
    case MODAL_ALARM_HOUR:
        optionModal.title = "闹钟小时";
        for (int h = 0; h < 24; h++) {
            char b[8]; snprintf(b, sizeof(b), "%02d", h);
            optionModal.options.push_back(b);
        }
        optionModal.selected = alarmHour;
        break;
    case MODAL_ALARM_MINUTE:
        optionModal.title = "闹钟分钟";
        for (int m = 0; m < 60; m++) {
            char b[8]; snprintf(b, sizeof(b), "%02d", m);
            optionModal.options.push_back(b);
        }
        optionModal.selected = alarmMinute;
        break;
    case MODAL_MUSIC_MODE:
        optionModal.title = "播放模式";
        optionModal.options.push_back("顺序播放");
        optionModal.options.push_back("单曲循环");
        optionModal.options.push_back("随机播放");
        optionModal.selected = (int)musicPlayer.getPlayMode();
        break;
    case MODAL_MUSIC_VOLUME:
        optionModal.title = "音量";
        for (int v = VOLUME_MIN; v <= VOLUME_MAX; v += VOLUME_STEP) {
            optionModal.options.push_back(String(v));
        }
        optionModal.selected = musicPlayer.getVolume() / VOLUME_STEP;
        break;
    default:
        return;
    }
    if (optionModal.options.empty()) return;
    if (optionModal.selected < 0 || optionModal.selected >= (int)optionModal.options.size()) {
        optionModal.selected = 0;
    }

    optionModal.active = true;
    optionModal.page = lv_obj_create(lv_layer_top());
    lv_obj_set_size(optionModal.page, SCREEN_WIDTH, SCREEN_HEIGHT);
    lv_obj_set_style_bg_color(optionModal.page, lv_color_white(), 0);
    lv_obj_set_style_border_width(optionModal.page, 0, 0);
    lv_obj_set_style_radius(optionModal.page, 0, 0);
    lv_obj_set_style_pad_all(optionModal.page, 0, 0);

    lv_obj_t* title = lv_label_create(optionModal.page);
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_obj_set_style_text_color(title, lv_color_black(), 0);
    lv_label_set_text(title, optionModal.title);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, TITLE_Y);

    lv_obj_t* sep = lv_obj_create(optionModal.page);
    lv_obj_set_size(sep, SEPARATOR_W, SEPARATOR_H);
    lv_obj_set_style_bg_color(sep, lv_color_black(), 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_align(sep, LV_ALIGN_TOP_MID, 0, SEPARATOR_Y);

    int visible = modalVisibleRows();
    optionModal.labels.resize(optionModal.options.size(), nullptr);
    for (int i = 0; i < (int)optionModal.options.size(); i++) {
        lv_obj_t* lbl = lv_label_create(optionModal.page);
        lv_obj_set_style_text_font(lbl, &APP_FONT, 0);
        lv_obj_set_style_text_color(lbl, lv_color_black(), 0);
        lv_obj_set_size(lbl, LIST_W, LIST_LINE_H);
        optionModal.labels[i] = lbl;
    }
    lv_obj_t* hint = lv_label_create(optionModal.page);
    lv_obj_set_style_text_font(hint, &APP_FONT, 0);
    lv_obj_set_style_text_color(hint, lv_color_black(), 0);
    lv_label_set_text(hint, "短按选 长按定");
    lv_obj_set_pos(hint, LIST_X, LIST_TOP_Y + visible * LIST_LINE_H);
    lv_obj_set_size(hint, LIST_W, LIST_LINE_H);

    updateOptionModal();
    lv_refr_now(NULL);
    lvgl_port_force_full_refresh();
}

void moveOptionModal(int delta) {
    if (!optionModal.active) return;
    int n = (int)optionModal.options.size();
    if (n <= 1) return;
    optionModal.selected = (optionModal.selected + delta + n) % n;
    updateOptionModal();
    lv_refr_now(NULL);
    lvgl_port_force_full_refresh();
}

void confirmOptionModal() {
    if (!optionModal.active) return;
    ModalAction action = optionModal.action;
    int sel = optionModal.selected;
    closeOptionModal();

    switch (action) {
    case MODAL_SHUTDOWN:
        settingsShutdownOptionIdx = sel;
        settingsAutoShutdownMs = SHUTDOWN_OPTIONS[sel];
        saveSettings();
        updateSettingsDisplay();
        break;
    case MODAL_LOCK:
        settingsLockOptionIdx = sel;
        settingsAutoLockMs = LOCK_OPTIONS[sel];
        saveSettings();
        updateSettingsDisplay();
        break;
    case MODAL_FONT_FILE:
        if (sel >= 0 && sel < (int)availableFonts.size()) {
            applyFontFile(availableFonts[sel]);
            updateSettingsDisplay();
        }
        break;
    case MODAL_FONT_SIZE:
        if (sel >= 0 && sel < FONT_SIZE_LEVEL_COUNT) {
            applyFontSize(fontSizeLevels[sel]);
        }
        updateSettingsDisplay();
        break;
    case MODAL_LAYOUT_OPT:
        applyLayoutOptimize(sel == 0);
        updateSettingsDisplay();
        break;
    case MODAL_ALARM_ENABLE:
        alarmEnabled = (sel == 0);
        saveAlarm();
        updateAlarmDisplay();
        break;
    case MODAL_ALARM_HOUR:
        alarmHour = sel;
        saveAlarm();
        updateAlarmDisplay();
        break;
    case MODAL_ALARM_MINUTE:
        alarmMinute = sel;
        saveAlarm();
        updateAlarmDisplay();
        break;
    case MODAL_MUSIC_MODE:
        musicPlayer.setPlayMode((PlayMode)sel);
        saveMusicCache();
        updateMusicSettingsText();
        break;
    case MODAL_MUSIC_VOLUME:
        musicPlayer.setVolume((uint8_t)(sel * VOLUME_STEP));
        saveMusicCache();
        updateMusicSettingsText();
        break;
    default:
        break;
    }
    lv_refr_now(NULL);
    lvgl_port_force_full_refresh();
}

void cancelOptionModal() {
    if (!optionModal.active) return;
    closeOptionModal();
    lv_refr_now(NULL);
    lvgl_port_force_full_refresh();
}

void createMainPage() {
    batteryLabel = NULL;  // 即将重建，先置空防止悬空指针
    timeLabel = NULL;
    dateLabel = NULL;
    hintLabel = NULL;
    mainInfoLabel = NULL;
    if (!mainPage) {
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
        const int timeY = TITLE_Y + LIST_LINE_H;
        lv_obj_align(timeLabel, LV_ALIGN_TOP_MID, 0, timeY);

        dateLabel = lv_label_create(scr);
        lv_obj_set_style_text_font(dateLabel, &APP_FONT, 0);
        lv_obj_set_style_text_color(dateLabel, lv_color_black(), 0);
        lv_label_set_text(dateLabel, "----\u5e74--\u6708--\u65e5");
        const int dateY = timeY + lv_font_montserrat_32.line_height + PAGE_PAD;
        lv_obj_align(dateLabel, LV_ALIGN_TOP_MID, 0, dateY);

        // 闹钟提示（启用时显示）
        if (alarmEnabled) {
            lv_obj_t *alarmHint = lv_label_create(scr);
            lv_obj_set_style_text_font(alarmHint, &APP_FONT, 0);
            lv_obj_set_style_text_color(alarmHint, lv_color_black(), 0);
            char buf[24];
            snprintf(buf, sizeof(buf), "闹钟 %02d:%02d", alarmHour, alarmMinute);
            lv_label_set_text(alarmHint, buf);
            lv_obj_align(alarmHint, LV_ALIGN_TOP_MID, 0, dateY + LIST_LINE_H + PAGE_PAD);
        }

        // 立即更新一次时间显示
        updateMainPageTime();
    } else {
        // 未配网：提示去设置页面进行 WiFi传输
        hintLabel = lv_label_create(scr);
        lv_obj_set_style_text_font(hintLabel, &APP_FONT, 0);
        lv_obj_set_style_text_color(hintLabel, lv_color_black(), 0);
        lv_obj_set_width(hintLabel, LIST_W);
        lv_label_set_long_mode(hintLabel, LV_LABEL_LONG_WRAP);
        lv_label_set_text(hintLabel,
            "未配网\n"
            "PWR短按 → 选择页\n"
            "选择 设置 → WiFi传输");
        lv_obj_set_style_text_align(hintLabel, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(hintLabel, LV_ALIGN_TOP_MID, 0, LIST_TOP_Y);
    }

    // 电量
    batteryLabel = lv_label_create(scr);
    lv_obj_set_style_text_font(batteryLabel, &APP_FONT, 0);
    lv_label_set_text(batteryLabel, "\u7535\u91cf: --");
    lv_obj_align(batteryLabel, LV_ALIGN_BOTTOM_MID, 0, -FOOTER_MARGIN);

    updateBatteryDisplay();
}

// ========== 主页时间更新 ==========

void updateMainPageTime() {
    if (!timeLabel || !dateLabel) return;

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
    lv_obj_set_style_pad_all(shelfPage, PAGE_PAD, 0);
    lv_obj_set_scroll_dir(shelfPage, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(shelfPage, LV_SCROLLBAR_MODE_ON);

    lv_obj_t *title = lv_label_create(shelfPage);
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_label_set_text(title, "我的书架");
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, TITLE_Y);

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
        lv_obj_set_pos(label, PAGE_PAD, startY + i * lineHeight);
        lv_obj_set_size(label, LIST_W, lineHeight);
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

std::vector<lv_obj_t*> lineLabels;
std::vector<lv_obj_t*> lineLabels2;

void createReaderPage() {
    lineLabels.clear();
    lineLabels2.clear();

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

    lineLabels.resize(nLines, NULL);
    lineLabels2.resize(nLines, NULL);
    for (int i = 0; i < nLines; i++) {
        lineLabels[i] = lv_label_create(readerPage);
        lv_obj_set_style_text_font(lineLabels[i], &APP_FONT, 0);
        lv_obj_set_style_text_color(lineLabels[i], lv_color_black(), 0);
        lv_obj_set_size(lineLabels[i], labelW, fontLH);
        // 排版期已用真实 LVGL lv_txt_get_width 实测每行（含两端对齐间距）<= labelW；
        // CLIP 仅作为控件显示边界，不参与内容裁剪决策
        lv_label_set_long_mode(lineLabels[i], LV_LABEL_LONG_CLIP);
        lv_obj_set_pos(lineLabels[i], LEFT_MARGIN, TOP_MARGIN + i * fontLH);

        lineLabels2[i] = lv_label_create(readerPage);
        lv_obj_set_style_text_font(lineLabels2[i], &APP_FONT, 0);
        lv_obj_set_style_text_color(lineLabels2[i], lv_color_black(), 0);
        lv_obj_set_size(lineLabels2[i], labelW, fontLH);
        lv_label_set_long_mode(lineLabels2[i], LV_LABEL_LONG_CLIP);
        lv_obj_add_flag(lineLabels2[i], LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(lineLabels2[i], LEFT_MARGIN, TOP_MARGIN + i * fontLH);
    }
}

// 使用 CachedPage 数据显示阅读页（逐行实测两端对齐）
void displayReaderPage(const CachedPage& page) {
    if (!readerPage) return;
    int nLines = (int)lineLabels.size();
    int lineStart = 0;
    int totalLen = page.text.length();

    for (int i = 0; i < nLines; i++) {
        if (!lineLabels[i]) continue;
        if (i >= page.lineCount || i >= (int)page.lineLetterSpace.size()) {
            lv_obj_add_flag(lineLabels[i], LV_OBJ_FLAG_HIDDEN);
            if (i < (int)lineLabels2.size() && lineLabels2[i])
                lv_obj_add_flag(lineLabels2[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_clear_flag(lineLabels[i], LV_OBJ_FLAG_HIDDEN);
        if (i < (int)lineLabels2.size() && lineLabels2[i]) {
            lv_obj_add_flag(lineLabels2[i], LV_OBJ_FLAG_HIDDEN);
        }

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

        int16_t ls = page.lineLetterSpace[i];
        uint8_t extraDots = (i < (int)page.lineExtraDots.size()) ? page.lineExtraDots[i] : 0;
        if (extraDots > 0 && i < (int)lineLabels2.size() && lineLabels2[i]) {
            // 精确两端对齐：前 extraDots 个字符间隙 +1px，其余用均匀字距
            int split = 0, chars = 0;
            int len = (int)lineText.length();
            while (split < len && chars < extraDots) {
                uint8_t b = (uint8_t)lineText[split];
                int cl = (b < 0x80) ? 1 : ((b & 0xE0) == 0xC0 ? 2 : ((b & 0xF0) == 0xE0 ? 3 : 4));
                if (split + cl > len) cl = 1;
                split += cl;
                chars++;
            }
            String part1 = lineText.substring(0, split);
            String part2 = lineText.substring(split);
            // lv_draw_label 绘制后仍会步进一个字距，故第二段起点需补回该步进
            int w1 = lv_txt_get_width(part1.c_str(), part1.length(), &APP_FONT,
                                      (lv_coord_t)(ls + 1), LV_TEXT_FLAG_NONE) + (ls + 1);
            int y = TOP_MARGIN + i * reader.getFontLineHeight();
            lv_label_set_text(lineLabels[i], part1.c_str());
            lv_obj_set_style_text_letter_space(lineLabels[i], (lv_coord_t)(ls + 1), 0);
            lv_obj_set_pos(lineLabels[i], LEFT_MARGIN, y);
            lv_label_set_text(lineLabels2[i], part2.c_str());
            lv_obj_set_style_text_letter_space(lineLabels2[i], (lv_coord_t)ls, 0);
            lv_obj_set_pos(lineLabels2[i], LEFT_MARGIN + w1, y);
            lv_obj_clear_flag(lineLabels2[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_label_set_text(lineLabels[i], lineText.c_str());
            lv_obj_set_style_text_letter_space(lineLabels[i], (lv_coord_t)ls, 0);
            lv_obj_set_pos(lineLabels[i], LEFT_MARGIN, TOP_MARGIN + i * reader.getFontLineHeight());
        }
    }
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
        lv_obj_set_pos(opt, LIST_X, LIST_TOP_Y + i * LIST_LINE_H);
        lv_obj_set_size(opt, LIST_W, LIST_LINE_H);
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
    lv_obj_align(info, LV_ALIGN_BOTTOM_LEFT, LIST_X, -FOOTER_MARGIN);

    menuSelectedIndex = 0;
    lv_obj_set_style_bg_color(menuOptionLabels[0], lv_color_black(), 0);
    lv_obj_set_style_bg_opa(menuOptionLabels[0], LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(menuOptionLabels[0], lv_color_white(), 0);
    for (int i = 1; i < 3; i++) {
        lv_obj_set_style_bg_opa(menuOptionLabels[i], LV_OPA_TRANSP, 0);
        lv_obj_set_style_text_color(menuOptionLabels[i], lv_color_black(), 0);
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

bool saveWiFiConfig(const String& ssid, const String& password, int fail) {
    if (!sdMounted) {
        Serial.println("[WIFI] FATAL: saveWiFiConfig SD not mounted");
        return false;
    }
    JsonDocument doc;
    doc["ssid"] = ssid;
    doc["password"] = password;
    doc["fail"] = fail;
    String json;
    serializeJson(doc, json);
    if (!atomicWriteText(WIFI_CONFIG_PATH, json)) {
        Serial.println("[WIFI] FATAL: saveWiFiConfig write failed");
        return false;
    }
    Serial.printf("[WIFI] Config saved: ssid='%s' fail=%d\n", ssid.c_str(), fail);
    return true;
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
    lv_obj_set_style_pad_all(provisioningPage, PAGE_PAD, 0);

    // 引导期 TTF 可能尚未加载，布局行高只能来自引导字体，绝不解引用 APP_FONT
    const int guideLH = BOOT_GUIDE_FONT->line_height;
    const int guideSepY = TITLE_Y + guideLH;
    const int guideTop = guideSepY + SEPARATOR_H + PAGE_PAD;

    lv_obj_t *title = lv_label_create(provisioningPage);
    lv_obj_set_style_text_font(title, BOOT_GUIDE_FONT, 0);
    lv_obj_set_style_text_color(title, lv_color_black(), 0);
    lv_label_set_text(title, "WiFi Setup");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, TITLE_Y);

    lv_obj_t *sep = lv_obj_create(provisioningPage);
    lv_obj_set_size(sep, SEPARATOR_W, SEPARATOR_H);
    lv_obj_set_style_bg_color(sep, lv_color_black(), 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_align(sep, LV_ALIGN_TOP_MID, 0, guideSepY);

    lv_obj_t *line1 = lv_label_create(provisioningPage);
    lv_obj_set_style_text_font(line1, BOOT_GUIDE_FONT, 0);
    lv_obj_set_style_text_color(line1, lv_color_black(), 0);
    lv_label_set_text_fmt(line1, "AP: %s", WIFI_AP_SSID);
    lv_obj_align(line1, LV_ALIGN_TOP_MID, 0, guideTop);

    lv_obj_t *line2 = lv_label_create(provisioningPage);
    lv_obj_set_style_text_font(line2, BOOT_GUIDE_FONT, 0);
    lv_obj_set_style_text_color(line2, lv_color_black(), 0);
    lv_label_set_text(line2, "No password");
    lv_obj_align(line2, LV_ALIGN_TOP_MID, 0, guideTop + guideLH);

    lv_obj_t *line3 = lv_label_create(provisioningPage);
    lv_obj_set_style_text_font(line3, BOOT_GUIDE_FONT, 0);
    lv_obj_set_style_text_color(line3, lv_color_black(), 0);
    lv_label_set_text(line3, "Join AP, then open:");
    lv_obj_align(line3, LV_ALIGN_TOP_MID, 0, guideTop + 2 * guideLH);

    lv_obj_t *ipLine = lv_label_create(provisioningPage);
    lv_obj_set_style_text_font(ipLine, BOOT_GUIDE_FONT, 0);
    lv_obj_set_style_text_color(ipLine, lv_color_black(), 0);
    lv_label_set_text_fmt(ipLine, "http://%s", WIFI_AP_IP);
    lv_obj_align(ipLine, LV_ALIGN_TOP_MID, 0, guideTop + 3 * guideLH);

    lv_obj_t *hint = lv_label_create(provisioningPage);
    lv_obj_set_style_text_font(hint, BOOT_GUIDE_FONT, 0);
    lv_obj_set_style_text_color(hint, lv_color_black(), 0);
    lv_label_set_text(hint, "Hold BOOT to exit");
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -FOOTER_MARGIN);
}

// ========== 首次字体引导页面（全英文，仅 ASCII 字体时亦可清晰显示） ==========

void createFontSetupPage() {
    if (transferPage) {
        lv_obj_clean(transferPage);
    } else {
        transferPage = lv_obj_create(NULL);
    }
    lv_obj_set_size(transferPage, SCREEN_WIDTH, SCREEN_HEIGHT);
    lv_obj_set_style_bg_color(transferPage, lv_color_white(), 0);
    lv_obj_set_style_pad_all(transferPage, PAGE_PAD, 0);

    // 本页出现在首次 TTF 上传之前，布局与字体均显式使用引导字体
    const int guideLH = BOOT_GUIDE_FONT->line_height;
    const int guideSepY = TITLE_Y + guideLH;
    const int guideTop = guideSepY + SEPARATOR_H + PAGE_PAD;

    lv_obj_t *title = lv_label_create(transferPage);
    lv_obj_set_style_text_font(title, BOOT_GUIDE_FONT, 0);
    lv_obj_set_style_text_color(title, lv_color_black(), 0);
    lv_label_set_text(title, "Step 2: Font");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, TITLE_Y);

    lv_obj_t *sep = lv_obj_create(transferPage);
    lv_obj_set_size(sep, SEPARATOR_W, SEPARATOR_H);
    lv_obj_set_style_bg_color(sep, lv_color_black(), 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_align(sep, LV_ALIGN_TOP_MID, 0, guideSepY);

    const char* lines[] = {
        "Upload a .ttf font",
        "Open in browser:"
    };
    for (int i = 0; i < 2; i++) {
        lv_obj_t *lbl = lv_label_create(transferPage);
        lv_obj_set_style_text_font(lbl, BOOT_GUIDE_FONT, 0);
        lv_obj_set_style_text_color(lbl, lv_color_black(), 0);
        lv_label_set_text(lbl, lines[i]);
        lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, guideTop + i * guideLH);
    }

    transferIPLabel = lv_label_create(transferPage);
    lv_obj_set_style_text_font(transferIPLabel, BOOT_GUIDE_FONT, 0);
    lv_obj_set_style_text_color(transferIPLabel, lv_color_black(), 0);
    String url = "http://" + wifiAPIP;
    lv_label_set_text(transferIPLabel, url.c_str());
    lv_obj_align(transferIPLabel, LV_ALIGN_TOP_MID, 0, guideTop + 2 * guideLH);

    lv_obj_t *hint = lv_label_create(transferPage);
    lv_obj_set_style_text_font(hint, BOOT_GUIDE_FONT, 0);
    lv_obj_set_style_text_color(hint, lv_color_black(), 0);
    lv_label_set_text(hint, "Hold BOOT to exit");
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -FOOTER_MARGIN);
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
    lv_obj_set_style_pad_all(transferPage, PAGE_PAD, 0);

    lv_obj_t *title = lv_label_create(transferPage);
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_obj_set_style_text_color(title, lv_color_black(), 0);
    lv_label_set_text(title, "WiFi \u4f20\u8f93");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, TITLE_Y);

    lv_obj_t *sep = lv_obj_create(transferPage);
    lv_obj_set_size(sep, SEPARATOR_W, SEPARATOR_H);
    lv_obj_set_style_bg_color(sep, lv_color_black(), 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_align(sep, LV_ALIGN_TOP_MID, 0, SEPARATOR_Y);

    // WiFi 名称（UTF-8 安全截断：最多 12 个字符避免超宽）
    String displaySSID = utf8TruncateByChars(wifiConfigSSID, 12, true);

    lv_obj_t *wifiLine = lv_label_create(transferPage);
    lv_obj_set_style_text_font(wifiLine, &APP_FONT, 0);
    lv_obj_set_style_text_color(wifiLine, lv_color_black(), 0);
    String wifiText = String("WiFi: ") + displaySSID;
    lv_label_set_text(wifiLine, wifiText.c_str());
    lv_obj_align(wifiLine, LV_ALIGN_TOP_MID, 0, LIST_TOP_Y);

    transferIPLabel = lv_label_create(transferPage);
    lv_obj_set_style_text_font(transferIPLabel, &APP_FONT, 0);
    lv_obj_set_style_text_color(transferIPLabel, lv_color_black(), 0);
    String ipText = (wifiAPIP.length() > 0) ? String("IP: ") + wifiAPIP : "IP: \u83b7\u53d6\u4e2d...";
    lv_label_set_text(transferIPLabel, ipText.c_str());
    lv_obj_align(transferIPLabel, LV_ALIGN_TOP_MID, 0, LIST_TOP_Y + LIST_LINE_H);

    lv_obj_t *fontLine = lv_label_create(transferPage);
    lv_obj_set_style_text_font(fontLine, &APP_FONT, 0);
    lv_obj_set_style_text_color(fontLine, lv_color_black(), 0);
    String fn = settingsFontPath;
    int slash = fn.lastIndexOf('/');
    if (slash >= 0) fn = fn.substring(slash + 1);
    String fontText = "Font: " + utf8TruncateByChars(fn, 12, true);
    lv_label_set_text(fontLine, fontText.c_str());
    lv_obj_align(fontLine, LV_ALIGN_TOP_MID, 0, LIST_TOP_Y + 2 * LIST_LINE_H);

    lv_obj_t *exitHint = lv_label_create(transferPage);
    lv_obj_set_style_text_font(exitHint, &APP_FONT, 0);
    lv_obj_set_style_text_color(exitHint, lv_color_black(), 0);
    lv_label_set_text(exitHint, "BOOT\u957f\u6309\u9000\u51fa");
    lv_obj_align(exitHint, LV_ALIGN_BOTTOM_MID, 0, -FOOTER_MARGIN);
}

// ========== Web 路由注册（仅注册一次） ==========

void ensureWebRoutes() {
    if (webRoutesRegistered) return;
    webRoutesRegistered = true;

    // 根路由：根据状态返回不同页面
    server.on("/", HTTP_GET, []() {
        if (currentState == STATE_PROVISIONING) {
            server.send(200, "text/html", PROVISIONING_HTML);
        } else if (currentState == STATE_FONT_SETUP) {
            server.send(200, "text/html", FONT_SETUP_HTML);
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
            if (ssid == WIFI_AP_SSID) continue;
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
        server.send(uploadWriteFailed ? 500 : 200, "text/plain", uploadWriteFailed ? "SD write failed" : "OK");
    }, handleAlarmUpload);

    // 文件列表（传输模式专用）
    server.on("/list-files", HTTP_GET, []() {
        if (currentState != STATE_TRANSFER) {
            server.send(403, "application/json", "{\"error\":\"Not available\"}");
            return;
        }
        JsonDocument doc;
        doc["sdMounted"] = sdMounted;
        JsonArray files = doc["files"].to<JsonArray>();

        if (SD_MMC.exists(SD_DIR_BOOK)) {
            File root = SD_MMC.open(SD_DIR_BOOK);
            if (root && root.isDirectory()) {
                File entry = root.openNextFile();
                while (entry) {
                    if (!entry.isDirectory()) {
                        JsonObject f = files.add<JsonObject>();
                        f["name"] = String(SD_DIR_BOOK) + "/" + String(entry.name());
                        f["size"] = entry.size();
                    }
                    entry.close();
                    entry = root.openNextFile();
                }
                root.close();
            }
        }

        if (SD_MMC.exists(SD_DIR_MUSIC)) {
            File root = SD_MMC.open(SD_DIR_MUSIC);
            if (root && root.isDirectory()) {
                File entry = root.openNextFile();
                while (entry) {
                    if (!entry.isDirectory()) {
                        JsonObject f = files.add<JsonObject>();
                        f["name"] = String(SD_DIR_MUSIC) + "/" + String(entry.name());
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
        if (!path.startsWith(String(SD_DIR_BOOK) + "/") && !path.startsWith(String(SD_DIR_MUSIC) + "/") && path != ALARM_SOUND_PATH) {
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
        if (ok && path.startsWith(String(SD_DIR_BOOK) + "/")) {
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
    if (!WiFi.softAP(WIFI_AP_SSID)) {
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
    uploadAbort();
    uploadWriteFailed = false;
    Serial.println("[WIFI] WiFi mode stopped");
}

// startWiFiAPAndWebServer / stopWiFiAPAndWebServer 已由
// startProvisioningMode / startTransferMode / stopWiFiMode 替代

static String lastUploadFontPath = "";
static const char* uploadErrorText = "SD write failed";
static size_t uploadBytesReceived = 0;
static size_t uploadMaxBytes = 0;

void handleUploadReply() {
    // RAW 请求没有 HTTPUpload 对象，不能用 upload().status 判定中断
    if (!server.hasRaw() && server.upload().status == UPLOAD_FILE_ABORTED) {
        server.send(500, "text/plain", "Upload Aborted");
    } else if (uploadWriteFailed) {
        server.send(500, "text/plain", uploadErrorText);
    } else if (uploadBytesReceived > 0) {
        server.send(200, "text/plain", "OK");
    } else {
        server.send(500, "text/plain", "Upload Failed");
    }
}

enum UploadStage { US_NONE, US_START, US_WRITE, US_END, US_ABORT };

// 归一化 multipart 与 RAW 两种上传通道的阶段与数据块
static UploadStage uploadStage(const uint8_t*& data, size_t& len, String& filename) {
    if (server.hasRaw()) {
        HTTPRaw& raw = server.raw();
        filename = server.arg("name");
        if (raw.status == RAW_START) return US_START;
        if (raw.status == RAW_WRITE) { data = raw.buf; len = raw.currentSize; return US_WRITE; }
        if (raw.status == RAW_END) return US_END;
        if (raw.status == RAW_ABORTED) return US_ABORT;
        return US_NONE;
    }
    HTTPUpload& upload = server.upload();
    filename = upload.filename;
    if (upload.status == UPLOAD_FILE_START) return US_START;
    if (upload.status == UPLOAD_FILE_WRITE) { data = upload.buf; len = upload.currentSize; return US_WRITE; }
    if (upload.status == UPLOAD_FILE_END) return US_END;
    if (upload.status == UPLOAD_FILE_ABORTED) return US_ABORT;
    return US_NONE;
}

static void handleAlarmUpload() {
    const uint8_t* data = nullptr;
    size_t len = 0;
    String filename;
    const UploadStage stage = uploadStage(data, len, filename);
    if (stage == US_START) {
        server.client().setNoDelay(true);
        if (currentState != STATE_TRANSFER) { uploadWriteFailed = true; return; }
        uploadWriteFailed = false;
        uploadAbort();
        lastUploadPath = "";
        if (!uploadBeginBuf()) { uploadWriteFailed = true; return; }
        // 先写临时文件，完成后替换，避免上传中断破坏已有闹钟音频
        lastUploadPath = String(ALARM_SOUND_PATH) + ".tmp";
        if (SD_MMC.exists(lastUploadPath)) SD_MMC.remove(lastUploadPath);
        uploadFile = SD_MMC.open(lastUploadPath, FILE_WRITE);
        if (!uploadFile) { uploadResetBuf(); uploadWriteFailed = true; return; }
        Serial.println("[ALARM] Uploading alarm.mp3...");
    } else if (stage == US_WRITE) {
        uploadWriteChunk(data, len);
    } else if (stage == US_END) {
        String tmpPath = lastUploadPath;
        lastUploadPath = "";
        bool ok = uploadFinish() && !uploadWriteFailed;
        if (ok) {
            if (SD_MMC.exists(ALARM_SOUND_PATH)) SD_MMC.remove(ALARM_SOUND_PATH);
            ok = SD_MMC.rename(tmpPath.c_str(), ALARM_SOUND_PATH);
        }
        if (ok) {
            Serial.println("[ALARM] alarm.mp3 uploaded");
        } else {
            uploadWriteFailed = true;
            if (!tmpPath.isEmpty()) SD_MMC.remove(tmpPath.c_str());
        }
    } else if (stage == US_ABORT) {
        uploadAbort();
        if (!lastUploadPath.isEmpty()) SD_MMC.remove(lastUploadPath.c_str());
        lastUploadPath = "";
    }
}

static bool uploadStart(const String& rawFilename) {
    const bool fontSetup = (currentState == STATE_FONT_SETUP);
    // 配网模式 AP 为开放热点，禁止上传；仅传输与首次字体引导允许
    if (currentState != STATE_TRANSFER && !fontSetup) {
        uploadWriteFailed = true;
        uploadErrorText = "Not in transfer mode";
        return false;
    }
    uploadWriteFailed = false;
    uploadErrorText = "SD write failed";
    uploadAbort();
    lastUploadPath = "";
    if (!uploadBeginBuf()) { uploadWriteFailed = true; return false; }

    String filename = sanitizeFilename(rawFilename);
    String lowerName = filename;
    lowerName.toLowerCase();
    lastUploadBookPath = "";
    lastUploadFontPath = "";
    uploadBytesReceived = 0;

    const bool isFont = lowerName.endsWith(".ttf") || lowerName.endsWith(".otf") ||
                        lowerName.endsWith(".ttc");
    uploadMaxBytes = isFont ? (24U * 1024U * 1024U) : (32U * 1024U * 1024U);
    if (filename.isEmpty()) {
        uploadWriteFailed = true;
        uploadErrorText = "Empty filename";
        uploadResetBuf();
        return false;
    }
    if (fontSetup && !isFont) {
        uploadWriteFailed = true;
        uploadErrorText = "Please upload a TrueType font (.ttf)";
        uploadResetBuf();
        return false;
    }
    if (lowerName.endsWith(".txt")) {
        if (!SD_MMC.exists(SD_DIR_BOOK)) SD_MMC.mkdir(SD_DIR_BOOK);
        lastUploadBookPath = uniqueFilePath(SD_DIR_BOOK, filename, ".txt");
        lastUploadPath = lastUploadBookPath;
        uploadFile = SD_MMC.open(lastUploadBookPath, FILE_WRITE);
    } else if (lowerName.endsWith(".raw")) {
        // 先写入临时文件，校验长度后再原子替换，避免损坏已有屏保
        lastUploadPath = String(SD_FILE_SCREENSAVER) + ".tmp";
        if (SD_MMC.exists(lastUploadPath)) SD_MMC.remove(lastUploadPath);
        uploadFile = SD_MMC.open(lastUploadPath, FILE_WRITE);
    } else if (lowerName.endsWith(".wav") || lowerName.endsWith(".mp3")) {
        if (!SD_MMC.exists(SD_DIR_MUSIC)) SD_MMC.mkdir(SD_DIR_MUSIC);
        lastUploadPath = uniqueFilePath(SD_DIR_MUSIC, filename, "");
        uploadFile = SD_MMC.open(lastUploadPath, FILE_WRITE);
    } else if (isFont) {
        // 通用字体文件：保留原文件名，同名覆盖；大小硬上限 24MB
        if (!SD_MMC.exists(SD_DIR_FONTS)) SD_MMC.mkdir(SD_DIR_FONTS);
        lastUploadFontPath = String(SD_DIR_FONTS) + "/" + filename;
        lastUploadPath = lastUploadFontPath;
        if (SD_MMC.exists(lastUploadFontPath)) SD_MMC.remove(lastUploadFontPath);
        uploadFile = SD_MMC.open(lastUploadFontPath, FILE_WRITE);
    } else {
        uploadWriteFailed = true;
        uploadErrorText = "Unsupported file type";
        uploadResetBuf();
        return false;
    }
    if (!uploadFile) {
        uploadResetBuf();
        uploadWriteFailed = true;
        uploadErrorText = "SD open failed";
        return false;
    }
    return true;
}

static void uploadWriteData(const uint8_t* data, size_t len) {
    uploadBytesReceived += len;
    if (uploadBytesReceived > uploadMaxBytes) {
        uploadWriteFailed = true;
        uploadErrorText = "File too large";
        uploadAbort();
        if (!lastUploadPath.isEmpty()) SD_MMC.remove(lastUploadPath.c_str());
        lastUploadPath = ""; lastUploadFontPath = ""; lastUploadBookPath = "";
        return;
    }
    uploadWriteChunk(data, len);
}

static void uploadComplete(const String& rawFilename) {
    const bool fontSetup = (currentState == STATE_FONT_SETUP);
    if (!uploadFinish()) {
        if (!lastUploadPath.isEmpty()) SD_MMC.remove(lastUploadPath.c_str());
        lastUploadPath = ""; lastUploadFontPath = ""; lastUploadBookPath = "";
    } else if (!lastUploadFontPath.isEmpty()) {
        String path = lastUploadFontPath;
        lastUploadFontPath = "";
        lastUploadPath = "";
        if (!applyFontFile(path)) {
            uploadWriteFailed = true;
            uploadErrorText = "Unsupported font: TrueType outlines (.ttf) required";
            SD_MMC.remove(path);
            TTFont::scanFonts(availableFonts);
        } else {
            TTFont::scanFonts(availableFonts);
            if (fontSetup) {
                // 首次字体引导完成：立即切换为正式传输模式
                currentState = STATE_TRANSFER;
                Serial.println("[FONT] First-time font setup complete");
            }
            // 设备端屏幕自动刷新，显示已加载字体
            createTransferPage();
            lv_scr_load(transferPage);
            lv_refr_now(NULL);
            lvgl_port_force_full_refresh();
        }
    } else {
        String endLower = rawFilename;
        endLower.toLowerCase();
        if (endLower.endsWith(".txt")) {
            String uploadedPath = lastUploadBookPath;
            lastUploadBookPath = "";
            lastUploadPath = "";
            scanBookshelf();
            if (!uploadedPath.isEmpty()) TextImport::startImport(uploadedPath);
        } else if (endLower.endsWith(".raw")) {
            // 屏保必须正好是一帧完整位图，校验通过后原子替换
            const size_t expected = (size_t)(((EPD_WIDTH * EPD_BPP + 7) / 8) * EPD_HEIGHT);
            String tmpPath = lastUploadPath;
            lastUploadPath = "";
            if (uploadBytesReceived == expected) {
                if (SD_MMC.exists(SD_FILE_SCREENSAVER)) SD_MMC.remove(SD_FILE_SCREENSAVER);
                hasScreenSaver = SD_MMC.rename(tmpPath.c_str(), SD_FILE_SCREENSAVER);
                if (!hasScreenSaver) {
                    uploadWriteFailed = true;
                    uploadErrorText = "Screensaver replace failed";
                }
            } else {
                hasScreenSaver = false;
                uploadWriteFailed = true;
                uploadErrorText = "Screensaver frame size mismatch";
                Serial.printf("[UPLOAD] FATAL: screensaver size %u != %u\n",
                              (unsigned)uploadBytesReceived, (unsigned)expected);
            }
            if (!hasScreenSaver && !tmpPath.isEmpty()) SD_MMC.remove(tmpPath.c_str());
        } else if (endLower.endsWith(".wav") || endLower.endsWith(".mp3")) {
            lastUploadPath = "";
            musicPlayer.scanFolder(SD_DIR_MUSIC);
        } else {
            lastUploadPath = "";
        }
    }
}

static void uploadCancel() {
    uploadAbort();
    if (!lastUploadPath.isEmpty()) SD_MMC.remove(lastUploadPath.c_str());
    lastUploadPath = ""; lastUploadFontPath = ""; lastUploadBookPath = "";
}

void handleFileUpload() {
    const uint8_t* data = nullptr;
    size_t len = 0;
    String filename;
    const UploadStage stage = uploadStage(data, len, filename);
    if (stage == US_START) {
        // RAW 二进制通道关闭 Nagle，减少 TCP 小包等待
        server.client().setNoDelay(true);
        uploadStart(filename);
    } else if (stage == US_WRITE) {
        uploadWriteData(data, len);
    } else if (stage == US_END) {
        uploadComplete(filename);
    } else if (stage == US_ABORT) {
        uploadCancel();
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
    lv_obj_set_style_pad_all(chapterGroupPage, PAGE_PAD, 0);

    lv_obj_t *title = lv_label_create(chapterGroupPage);
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_obj_set_style_text_color(title, lv_color_black(), 0);
    lv_label_set_text(title, "章节跳转 - 选择分组");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, TITLE_Y);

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

        lv_obj_set_pos(item, PAGE_PAD, y);
        lv_obj_set_size(item, LIST_W, LINE_H);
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
// 返回值：true=仅更新高亮，false=页面已重建（调用方需 lv_scr_load）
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
    lv_obj_set_style_pad_all(chapterSelectPage, PAGE_PAD, 0);

    lv_obj_t *title = lv_label_create(chapterSelectPage);
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_obj_set_style_text_color(title, lv_color_black(), 0);
    lv_label_set_text_fmt(title, "章节选择 (组%d)", chapterGroupIndex + 1);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, TITLE_Y);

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

        lv_obj_set_pos(item, PAGE_PAD, y);
        lv_obj_set_size(item, LIST_W, LINE_H);
        y += LINE_H;

        // 缓存 label 指针
        if ((int)i < LIST_LABEL_MAX) {
            chapterSelectLabels[i] = item;
            chapterSelectLabelCount = (int)i + 1;
        }
    }
}

// 仅更新高亮状态，不重建页面
// 返回值：true=仅更新高亮，false=页面已重建（调用方需 lv_scr_load）
bool updateChapterSelectHighlight() {
    if (!chapterSelectPage) return true;

    const int VISIBLE_ITEMS = LIST_VISIBLE_ITEMS;

    // chapterSelectSelected 已由 createChapterSelectPage 钳位；组内无章节时重建空提示
    if (chapterSelectCount == 0) {
        createChapterSelectPage();
        return false;
    }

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
bool saveMusicCache() {
    if (!sdMounted) { Serial.println("[MUSIC] FATAL: SD not mounted"); return false; }
    if (!SD_MMC.exists(SD_DIR_MUSIC)) SD_MMC.mkdir(SD_DIR_MUSIC);
    String tmp = String(MUSIC_CACHE_PATH) + ".tmp";
    File f = SD_MMC.open(tmp.c_str(), FILE_WRITE);
    if (!f) { Serial.println("[MUSIC] FATAL: cache open failed"); return false; }
    int32_t idx = musicPlayer.getCurrentIndex();
    uint8_t vol = musicPlayer.getVolume();
    uint8_t mode = (uint8_t)musicPlayer.getPlayMode();
    uint8_t rec[10];
    memcpy(rec, &idx, 4);
    rec[4] = vol;
    rec[5] = mode;
    memset(rec + 6, 0, 4);
    bool ok = f.write(rec, sizeof(rec)) == sizeof(rec);
    f.flush();
    f.close();
    if (!ok) { SD_MMC.remove(tmp.c_str()); Serial.println("[MUSIC] FATAL: cache write failed"); return false; }
    if (SD_MMC.exists(MUSIC_CACHE_PATH)) SD_MMC.remove(MUSIC_CACHE_PATH);
    if (!SD_MMC.rename(tmp.c_str(), MUSIC_CACHE_PATH)) {
        SD_MMC.remove(tmp.c_str());
        Serial.println("[MUSIC] FATAL: cache rename failed");
        return false;
    }
    return true;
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
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, TITLE_Y);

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
    lv_obj_set_pos(mainOptionLabels[0], LIST_X, LIST_TOP_Y);
    lv_obj_set_size(mainOptionLabels[0], LIST_W, LIST_LINE_H);

    // 选项：全部音乐
    mainOptionLabels[1] = lv_label_create(musicMainPage);
    lv_obj_set_style_text_font(mainOptionLabels[1], &APP_FONT, 0);
    lv_obj_set_style_text_color(mainOptionLabels[1], lv_color_black(), 0);
    lv_label_set_text(mainOptionLabels[1], "  全部音乐  ");
    lv_obj_set_pos(mainOptionLabels[1], LIST_X, LIST_TOP_Y + LIST_LINE_H);
    lv_obj_set_size(mainOptionLabels[1], LIST_W, LIST_LINE_H);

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
            if (i == 0) {
                lv_obj_clear_flag(musicListLabels[i], LV_OBJ_FLAG_HIDDEN);
                lv_label_set_text(musicListLabels[i], "(暂无音乐文件)");
                lv_obj_set_style_bg_opa(musicListLabels[i], LV_OPA_TRANSP, 0);
                lv_obj_set_style_text_color(musicListLabels[i], lv_color_black(), 0);
            } else {
                lv_obj_add_flag(musicListLabels[i], LV_OBJ_FLAG_HIDDEN);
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
        if (!musicListLabels[i]) continue;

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
    lv_obj_set_style_pad_all(musicListPage, PAGE_PAD, 0);

    // 标题（占一个 label 槽位）
    musicListLabels[MUSIC_LIST_VISIBLE] = lv_label_create(musicListPage);
    lv_obj_set_style_text_font(musicListLabels[MUSIC_LIST_VISIBLE], &APP_FONT, 0);
    lv_obj_set_style_text_color(musicListLabels[MUSIC_LIST_VISIBLE], lv_color_black(), 0);
    lv_label_set_text_fmt(musicListLabels[MUSIC_LIST_VISIBLE], "全部音乐 (%d)", musicPlayer.getCount());
    lv_obj_align(musicListLabels[MUSIC_LIST_VISIBLE], LV_ALIGN_TOP_LEFT, 0, TITLE_Y);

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
        lv_obj_set_pos(musicListLabels[i], PAGE_PAD, LIST_TOP + i * LINE_H);
        lv_obj_set_size(musicListLabels[i], LIST_W, LINE_H);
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
    lv_obj_set_style_pad_all(musicPlayPage, PAGE_PAD, 0);

    // 标题
    lv_obj_t *title = lv_label_create(musicPlayPage);
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_obj_set_style_text_color(title, lv_color_black(), 0);
    lv_label_set_text(title, "正在播放");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, TITLE_Y);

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
    lv_obj_set_width(playNameLabel, LIST_W);
    lv_obj_set_pos(playNameLabel, LIST_X, LIST_TOP_Y);
    // 曲名高度不超过进度条上沿，任意字号下不重叠
    const int nameMaxH = MUSIC_BAR_Y - LIST_TOP_Y - PAGE_PAD;
    const int nameH = LIST_LINE_H * MUSIC_NAME_LINES;
    lv_obj_set_height(playNameLabel, nameH < nameMaxH ? nameH : nameMaxH);

    // 进度条（位置与宽度由屏幕尺寸、边距与实测行高派生）
    const int BAR_Y = MUSIC_BAR_Y;
    const int BAR_W = LIST_W - 2 * LIST_X;
    const int BAR_H = MUSIC_BAR_H;

    playProgressBar = lv_obj_create(musicPlayPage);
    lv_obj_set_size(playProgressBar, BAR_W, BAR_H);
    lv_obj_set_pos(playProgressBar, LIST_X, BAR_Y);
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

    // 进度条下方：左时间 | 中符号 | 右时长（按屏幕边缘对齐，不写死像素宽度）
    const int TIME_Y = MUSIC_TIME_Y;

    playCurTimeLabel = lv_label_create(musicPlayPage);
    lv_obj_set_style_text_font(playCurTimeLabel, &APP_FONT, 0);
    lv_obj_set_style_text_color(playCurTimeLabel, lv_color_black(), 0);
    lv_label_set_text(playCurTimeLabel, "00:00");
    lv_obj_align(playCurTimeLabel, LV_ALIGN_TOP_LEFT, LIST_X, TIME_Y);

    playSymbolLabel = lv_label_create(musicPlayPage);
    lv_obj_set_style_text_font(playSymbolLabel, &APP_FONT, 0);
    lv_obj_set_style_text_color(playSymbolLabel, lv_color_black(), 0);
    lv_label_set_text(playSymbolLabel, ">");
    lv_obj_align(playSymbolLabel, LV_ALIGN_TOP_MID, 0, TIME_Y);

    playTotalTimeLabel = lv_label_create(musicPlayPage);
    lv_obj_set_style_text_font(playTotalTimeLabel, &APP_FONT, 0);
    lv_obj_set_style_text_color(playTotalTimeLabel, lv_color_black(), 0);
    lv_label_set_text(playTotalTimeLabel, "00:00");
    lv_obj_align(playTotalTimeLabel, LV_ALIGN_TOP_RIGHT, -LIST_X, TIME_Y);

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
        if (!settingsLabels[i]) continue;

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
    lv_obj_set_style_pad_all(musicSettingsPage, PAGE_PAD, 0);

    // 标题
    lv_obj_t *title = lv_label_create(musicSettingsPage);
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_obj_set_style_text_color(title, lv_color_black(), 0);
    lv_label_set_text(title, "播放设置");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, TITLE_Y);

    // 分割线
    lv_obj_t *sep = lv_obj_create(musicSettingsPage);
    lv_obj_set_size(sep, SEPARATOR_W, SEPARATOR_H);
    lv_obj_set_style_bg_color(sep, lv_color_black(), 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_align(sep, LV_ALIGN_TOP_MID, 0, SEPARATOR_Y);

    // 播放模式 / 音量 / 返回 / 退出播放：Y 坐标基于 LIST_LINE_H 步进
    const int SETTINGS_START_Y = LIST_TOP_Y;
    settingsLabels[0] = lv_label_create(musicSettingsPage);
    lv_obj_set_style_text_font(settingsLabels[0], &APP_FONT, 0);
    lv_obj_set_style_text_color(settingsLabels[0], lv_color_black(), 0);
    lv_label_set_text_fmt(settingsLabels[0], "模式: %s", getPlayModeStr(musicPlayer.getPlayMode()));
    lv_obj_set_pos(settingsLabels[0], LIST_X, SETTINGS_START_Y);
    lv_obj_set_size(settingsLabels[0], LIST_W, LIST_LINE_H);

    // 音量
    settingsLabels[1] = lv_label_create(musicSettingsPage);
    lv_obj_set_style_text_font(settingsLabels[1], &APP_FONT, 0);
    lv_obj_set_style_text_color(settingsLabels[1], lv_color_black(), 0);
    lv_label_set_text_fmt(settingsLabels[1], "音量: %d", musicPlayer.getVolume());
    lv_obj_set_pos(settingsLabels[1], LIST_X, SETTINGS_START_Y + LIST_LINE_H);
    lv_obj_set_size(settingsLabels[1], LIST_W, LIST_LINE_H);

    // 返回
    settingsLabels[2] = lv_label_create(musicSettingsPage);
    lv_obj_set_style_text_font(settingsLabels[2], &APP_FONT, 0);
    lv_obj_set_style_text_color(settingsLabels[2], lv_color_black(), 0);
    lv_label_set_text(settingsLabels[2], "返回");
    lv_obj_set_pos(settingsLabels[2], LIST_X, SETTINGS_START_Y + 2 * LIST_LINE_H);
    lv_obj_set_size(settingsLabels[2], LIST_W, LIST_LINE_H);

    // 退出播放
    settingsLabels[3] = lv_label_create(musicSettingsPage);
    lv_obj_set_style_text_font(settingsLabels[3], &APP_FONT, 0);
    lv_obj_set_style_text_color(settingsLabels[3], lv_color_black(), 0);
    lv_label_set_text(settingsLabels[3], "退出播放");
    lv_obj_set_pos(settingsLabels[3], LIST_X, SETTINGS_START_Y + 3 * LIST_LINE_H);
    lv_obj_set_size(settingsLabels[3], LIST_W, LIST_LINE_H);

    updateMusicSettingsHighlight();
}