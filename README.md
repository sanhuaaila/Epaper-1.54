# EPaper Clock — 墨水屏电子书阅读器

> 当前版本：**v1.0.1**（启动串口打印 `[FW] EPaper Clock v1.0.1`，与 GitHub Release 一致）

基于 ESP32-S3 + 墨水屏的便携式电子书阅读器。阅读引擎采用 **LVGL 真实字体逐字实测分页**，保证内容 **不裁剪、不丢失、不溢出、页间完整连续**，并实现标点避头尾与精确两端对齐；配合 **O(1) 有界流式 I/O** 与定长章节索引，打开、翻页、跳章耗时与文件大小无关，恒定毫秒级。**中文字体不再编译进固件，而是以通用标准 TrueType 字体（`.ttf`/`.otf`/`.ttc`）存放于 SD 卡**，仅常驻有界 cmap/度量缓存与位图环形缓冲，字形轮廓按需流式读取，单文件支持 7 档字号（14–32px）自由切换。首次启动提供全英文 WiFi 配网与字体上传引导（字体外置与引导思路借鉴自 OnePage Reader，详见[「借鉴与致谢」](#借鉴与致谢)）。手机传书仅发送原始文件，编码检测与转码全部在设备端后台流式完成。**全部第三方库已离线内置，下载即编译，无需再安装任何库。**

---

## 目录

- [硬件平台](#硬件平台)
- [硬件配置与移植](#硬件配置与移植)
- [功能概览](#功能概览)
- [离线构建指南](#离线构建指南)
- [文件结构](#文件结构)
- [按键交互](#按键交互)
- [WiFi 配网与传输](#wifi-配网与传输)
- [阅读器](#阅读器)
- [性能与真实测量验证](#性能与真实测量验证)
- [硬件链路审计与实板验证](#硬件链路审计与实板验证)
- [音乐播放器](#音乐播放器)
- [闹钟](#闹钟)
- [电源管理](#电源管理)
- [NTP 时间同步](#ntp-时间同步)
- [SD 卡目录结构](#sd-卡目录结构)
- [开源许可](#开源许可)
- [借鉴与致谢](#借鉴与致谢)
- [免责声明](#免责声明)
- [版本记录](#版本记录)
- [贡献指南](#贡献指南)

---

## 硬件平台

| 项目 | 规格 |
|------|------|
| MCU | 微雪 ESP32-S3-ePaper-1.54（V1: ESP32-S3FH4R2 4MB Flash + 2MB PSRAM；V2: ESP32-S3-PICO-1-N8R8 8MB Flash + 8MB PSRAM，240MHz，OPI PSRAM） |
| 屏幕 | 1.54″ 黑白墨水屏 GDEY0154D67（SPI, SSD1680/SSD1681 系列驱动, 200×200, 1bpp, 全刷 2s / 局刷 0.3s） |
| 存储 | SD 卡 (SDMMC 1-bit 模式, 40MHz High Speed，与微雪官方一致) |
| 音频 | ES8311 Codec (I2S) + 功放 |
| 电源 | 锂电池 + ADC 电量检测 |
| 按键 | PWR (GPIO18) + BOOT (GPIO0) |

**所有引脚定位、硬件参数与 SD 卡目录布局集中在唯一配置文件 [`pins_config.h`](./pins_config.h)**；换板子、换屏幕或换 SD 目录只需修改这一个文件。[`user_config.h`](./user_config.h) 仅保存软件业务参数，其布局基准全部从屏幕尺寸与运行时字体真实行高派生。

---

## 硬件配置与移植

[`pins_config.h`](./pins_config.h) 是**唯一硬件配置文件**，兼容 C / C++ / 宿主测试（固件编译时使用 ESP-IDF 枚举，宿主测试给出等价数值），覆盖以下全部内容：

| 配置段 | 内容 |
|--------|------|
| 板型 | `BOARD_PROFILE_NAME`、`BOARD_CHIP`、`BOARD_CPU_MHZ` |
| 屏幕 | 驱动型号、`EPD_WIDTH/HEIGHT`、`EPD_BPP`、SPI 主机与 6 根信号线、SPI 时钟、`EPD_BUSY_ACTIVE_LEVEL`、`EPD_BUSY_TIMEOUT_MS`、`EPD_BUFFER_IN_PSRAM` |
| 电源 | `EPD_PWR_PIN` / `AUDIO_PWR_PIN` / `VBAT_PWR_PIN` 及各自有效电平、上电延时 |
| 按键 | PWR/BOOT 引脚、有效电平、长按/双击/消抖/采样周期、深度睡眠唤醒极性 |
| SD 卡 | `SDMMC_CLK/CMD/D0..D3`、挂载点、1-bit 模式、频率、`SD_MAX_OPEN_FILES`、所有目录与文件路径、默认字体路径 |
| 电池 ADC | `BAT_ADC_PIN`、ADC 单元/通道/衰减/位宽、分压比、过采样次数、电量变化阈值、放电曲线表 |
| I2C | 端口、SDA/SCL、毛刺滤波、内部上拉 |
| 音频 | Codec 型号、I2S 五线引脚、功放引脚与增益、MCLK 开关 |
| 系统 | CPU 高/低/锁屏频率、串口波特率、配网 AP 名称与 IP |

音频 Codec 的板级配置文本 [`src/codec_board/board_cfg.h`](./src/codec_board/board_cfg.h) 由本文件宏字符串化自动生成，不存在第二套引脚定义；`i2c_bsp.c`、`audio_bsp.c`、`board_power_bsp.cpp`、`lvgl_port.cpp`、SD 挂载与各业务模块均只引用配置宏。

### 去硬编码原则与必要常量

- **真实测量派生**：阅读器行宽/行高/页容量由 `lv_font_t` 与实际屏幕尺寸逐字实测；UI 标题、分割线、列表起点、行距、可见项数、页脚、进度条与时间标签均由 `APP_FONT.line_height` 与 `SCREEN_WIDTH/HEIGHT` 派生（见 [`user_config.h`](./user_config.h)），任意字号/屏幕下不重叠、不溢出；帮助页等长内容页采用垂直滚动。
- **必要硬编码**：墨水屏控制器命令字节与 LUT 波形表、TrueType/UTF/MP3/WAV 文件协议字段与魔数、编码查表、索引记录头与校验常数、器件初始化时序等属于**协议与器件事实**，不可由运行时测量推导，故保留在各自驱动/引擎内部。
- 业务阈值（7 档字号、音量步进、超时、书签/书架上限、NTP 服务器与时区）统一在 [`user_config.h`](./user_config.h) 中调整。

---

## 功能概览

| 功能 | 说明 |
|------|------|
| 📖 电子书阅读 | TXT 文件，22 种章节格式识别；LVGL 真实字体逐字实测分页，标点避头尾、精确两端对齐、段落缩进，零预测估算，排版优化可开关 |
| 🔤 SD 卡通用字体 | 直接使用标准 TrueType 轮廓 `.ttf` / `.otf` / `.ttc`，存放于 SD 卡 `/fonts/`，单文件 7 档字号（14/17/20/23/26/29/32px）实时光栅化；仅常驻 cmap 与度量/位图缓存，字形轮廓按需流式读取；Flash 占用从 95% 降至 50% |
| ⚡ O(1) 毫秒级引擎 | 单页缓存 + 256B 有界流式读缓冲 + 定长章节索引（80B/条），打开/翻页/跳章耗时与文件大小无关 |
| 🔖 书签 | 每本书最多 50 条书签，FIFO 淘汰，支持文本预览 |
| 📡 WiFi 传书 | 手机/电脑浏览器上传**原始文件**或通用 `.ttf/.otf/.ttc` 字体（自动校验并加载）；ESP32 侧后台流式检测并转码 UTF-8/BOM/UTF-16/GBK/GB18030/Big5 |
| 🎵 音乐播放 | MP3 (minimp3 解码) + WAV (PCM)，顺序/单曲循环/随机三种模式 |
| ⏰ 闹钟 | 独立音频文件，锁屏期间仍可触发，任意按键关闭 |
| ⚡ 电源管理 | 动态调频 (80/240MHz)，三级休眠，自动锁屏/关机 |
| 🕐 NTP 对时 | 开机自动同步，24 小时自动校准，RTC 回退 |
| 📦 离线自包含 | LVGL 8.4.0、ArduinoJson 7.4.3 已内置于 `lib/`，无需再下载任何库 |

---

## 离线构建指南

### 1. 安装开发板支持（仅需一次）

Arduino IDE → 文件 → 首选项 → 附加开发板管理器网址：

```
https://espressif.github.io/arduino-esp32/package_esp32_index.json
```

工具 → 开发板 → 开发板管理器 → 搜索 **esp32** → 安装 **esp32 by Espressif Systems** (3.x)

> **依赖库无需安装**：`lib/lvgl`（8.4.0）与 `lib/ArduinoJson`（7.4.3）已随项目离线固化，Arduino IDE / arduino-cli 可直接识别。

### 2. 开发板设置

工具 → 开发板 → ESP32 Arduino → **ESP32S3 Dev Module**

与微雪官方《ESP32-S3-ePaper-1.54 Arduino 工程参数设置》完全一致：

| 设置项 | 值 |
|--------|-----|
| Flash Mode | **QIO 80MHz** |
| Flash Size | **4MB (32Mb)** |
| Partition Scheme | **Huge APP (3MB No OTA/1MB SPIFFS)** |
| PSRAM | **OPI PSRAM** |
| USB CDC On Boot | **Enabled** |
| CPU Frequency | **240MHz (WiFi)** |

> 4MB `Huge APP` 分区是兼容基线：它在微雪 V1（4MB Flash）、V2（8MB Flash）及 16MB Flash 版本上都能正常烧录启动（固件约 1.58MB < 3MB APP，bootloader 仅使用前 4MB）。如果确认手上是 8MB/16MB Flash 且需要更大的 FATFS 分区，可通过下方 `WAVESHARE_FLASH` 切换，或在 Arduino IDE 中改选对应分区方案。

#### 不确定 Flash 容量时怎么办？

**不需要先确定，直接按上表烧录即可**：`Flash Size = 4MB (32Mb)`、`Partition Scheme = Huge APP (3MB No OTA/1MB SPIFFS)`、`Flash Mode = QIO 80MHz`、`PSRAM = OPI PSRAM`。理由：

- 该分区的 bootloader、分区表与 3MB APP 全部落在前 4MB 地址空间内，任何 ≥4MB 的 Flash 都能容纳；
- 本项目的字体、书籍、屏保、音乐全部存放在 **SD 卡**，不使用片内 SPIFFS / FATFS 分区，所以 4MB 基线不会造成功能缺失；
- 反过来说，在不确定时选 `16MB Flash (3M APP/9.9MB FATFS)` 反而有风险：分区表声明超出 4/8MB 物理容量，可能导致启动校验失败。

烧录后打开 Arduino IDE 串口监视器（115200），第一行会打印实测容量，例如 `[HW] Flash=8MB @ 80MHz, PSRAM=8MB`。也可以不烧本固件，用以下任一方式独立确认：

| 方法 | 操作 | 判读 |
|------|------|------|
| 串口实测 | 上传本固件后看 `[HW] Flash=... PSRAM=...` | 直接给出驱动识别的真实容量 |
| esptool 读 ID | `esptool.py --port <串口> flash_id`（未自动进下载模式时按住 BOOT 再点 RESET） | `Detected flash size: 4MB / 8MB / 16MB`；芯片如 `W25Q32`=4MB、`W25Q64`=8MB、`W25Q128`=16MB |
| 模组丝印 | 看板载 ESP32-S3 模组激光字 | `ESP32-S3FH4R2` = 4MB Flash + 2MB PSRAM；`ESP32-S3-PICO-1-N8R8` = 8MB Flash + 8MB PSRAM |

**两个比容量更容易踩的坑**：

1. `Flash Mode` 必须选 **QIO 80MHz**（普通 QSPI Flash），不要选 OPI Flash 模式；`OPI` 是板载 **PSRAM** 的模式，选错会直接无法启动，与 Flash 容量无关。
2. `PSRAM` 必须选 **OPI PSRAM**，不要选 Disabled；LVGL 80KB RGB565 绘制缓冲优先在 PSRAM 分配，禁用后虽会回退内部内存，但会显著挤压堆空间。

### 3. 编译上传

打开 `EPaper_Clock.ino`，点击上传即可。

### 4. 命令行离线编译（arduino-cli）

```bash
# 默认微雪官方 4MB Huge APP 参数；WAVESHARE_FLASH=8|16 可切换更大分区
/workspace/Epaper-1.54_toolchain/build_firmware.sh
```

等价的 `arduino-cli` 命令：

```bash
arduino-cli compile \
  --fqbn "esp32:esp32:esp32s3:PSRAM=opi,FlashSize=4M,PartitionScheme=huge_app,CPUFreq=240,FlashMode=qio" \
  --build-path ./build \
  .
```

已通过离线交叉编译验证：Flash `1578052 / 3145728 B (50%)`，DRAM `99320 / 327680 B (30%)`；LVGL 绘制缓冲 80KB（RGB565）分配在 PSRAM，EPD 帧缓冲 5KB 固定内部 DMA 内存。

---

## 文件结构

```
EPaper_Clock/
├── EPaper_Clock.ino          # 主程序：setup/loop、按键处理、状态机调度
├── AppUI.h / .cpp            # UI 页面：主界面、书架、阅读器、菜单、WiFi、闹钟、音乐
├── Reader.h / .cpp           # 阅读器核心：真实字体逐字实测分页 + 有界流式读取（O(1) 翻页/跳章）
├── ChapterManager.h / .cpp   # 定长章节索引（80B/条，O(1) 随机读）+ 后台增量构建
├── TextImport.h / .cpp       # 设备端后台流式编码检测与转码（原文件导入）
├── text_encoding_tables.h    # GBK / Big5 / GB18030 精确查表（离线生成并穷举校验）
├── music_player.h / .cpp     # MP3/WAV 播放器（FreeRTOS 任务）
├── board_power_bsp.h / .cpp  # 电源管理、电池 ADC、深度/轻度休眠
├── epaper_driver_bsp.h / .cpp# SSD1680/SSD1681 墨水屏 SPI 驱动（全刷/局部刷新）
├── lvgl_port.h / .cpp        # LVGL 移植层、显示缓冲区
├── audio_bsp.h / .c          # ES8311 音频 Codec 初始化（板型来自 pins_config.h）
├── i2c_bsp.h / .c            # I2C 总线初始化（引脚来自 pins_config.h）
├── TTFont.h / .cpp           # SD 卡通用 TrueType 流式字体加载器（sfnt/cmap/hmtx/glyf + LVGL 回调 + 固定缓存）
├── lv_conf.h                 # LVGL 8.4 唯一配置（1-bit 色深、PSRAM 分配器、仅最小 ASCII 内置字体；lib/lvgl/src/lv_conf.h 转发至此）
├── user_config.h             # 软件业务参数；UI 布局由屏幕尺寸与字体实测行高派生
├── pins_config.h             # 唯一硬件配置：全部引脚、屏幕、SD、I2C/I2S、电源、按键、ADC
├── sd_fonts/                 # SD 卡通用字体文件（拷贝到 /fonts/ 下）
│   └── NotoSansSC-Regular.ttf
├── provisioning_html.h       # 首次启动全英文 WiFi 配网 + 字体上传引导 Web 页面
├── upload_html.h             # WiFi 传书 / 外挂字体上传 Web 页面（零预处理，原文件直传）
├── lib/
│   ├── lvgl/                 # LVGL 8.4.0（离线内置，无需库管理器安装）
│   └── ArduinoJson/          # ArduinoJson 7.4.3（离线内置）
├── tools/                    # 字体/资源辅助脚本
└── src/
    ├── minimp3.h             # MP3 解码器（Public Domain）
    ├── codec_board/          # Espressif Codec 板级配置
    └── esp_codec_dev/        # Espressif Codec 设备驱动
```

### 依赖关系

| 依赖 | 许可证 | 位置 / 获取方式 |
|------|--------|-----------------|
| LVGL 8.4.0 | MIT | 内置 `lib/lvgl/`（离线自包含） |
| ArduinoJson 7.4.3 | MIT | 内置 `lib/ArduinoJson/`（离线自包含） |
| minimp3 | CC0 (Public Domain) | 内置 `src/minimp3.h` |
| esp_codec_dev | Apache 2.0 | 内置 `src/esp_codec_dev/` |
| codec_board | Espressif Modified MIT | 内置 `src/codec_board/` |
| Noto Sans SC | SIL OFL 1.1 | SD 卡通用 `sd_fonts/NotoSansSC-Regular.ttf`（不编译进固件） |
| ESP32 Arduino Core 3.x | LGPL | 仅需安装开发板支持（非项目库） |

---

## 按键交互

设备仅有两个按键：**PWR**（主按键）和 **BOOT**（副按键）。每个按键支持三种触发方式：短按、长按、双击。优先级：双击 > 长按 > 短按。

### PWR 键

| 状态 | 短按 | 长按 | 双击 |
|------|------|------|------|
| 主界面 | 功能选择 | 关机 | 帮助 |
| 功能选择 | 向下切换 | 进入功能 | — |
| 书架 | 下一本 | 打开书籍 | — |
| 阅读器 | 下一页 | 菜单 | 添加书签 |
| 菜单 | 下一项 | 确认 | — |
| 章节分组/选择 | 向下切换 | 进入/跳转 | — |
| 书签管理 | 切换书签 | 跳转到书签 | — |
| 设置 | 向下切换 | 打开选项弹窗 | — |
| 选项弹窗 | 向下选择 | 确认所选 | — |
| 闹钟设置 | 切换项 | 打开选项弹窗 | — |
| 闹钟响铃 | 关闭回主页 | 关闭回主页 | — |
| 音乐列表 | 切换曲目 | 播放选中 | — |
| 播放器 | 暂停/播放 | 设置 | — |
| 音乐设置 | 切换焦点 | 打开选项弹窗 | — |
| 锁屏 | 唤醒回主页 | — | — |

### BOOT 键

| 状态 | 短按 | 长按 |
|------|------|------|
| 主界面 | 锁屏（需屏保文件） | — |
| 功能选择 | 向上切换 | 返回主页 |
| 书架 | 上一本 | 返回功能选择 |
| 阅读器 | 上一页 | 关闭回书架 |
| 菜单 | 上一项 | 返回阅读器 |
| 章节分组/选择 | 向上切换 | 返回上一级 |
| 书签管理 | 切换书签 | 双击删除书签 |
| 设置 | 向上切换 | 返回功能选择 |
| 选项弹窗 | 向上选择 | 取消并返回 |
| 闹钟设置 | 切换项 | 返回设置 |
| 播放器 | 下一曲 | 上一曲 |
| 音乐设置 | 向上切换 | 返回音乐列表 |
| 配网/传输 | — | 退出回设置 |

### 选项弹窗（开关 / 选项类统一交互）

所有开关类、数值类与选择类设置均遵循同一套交互：**长按进入弹窗 → 弹窗内短按选择 → 长按 PWR 确定 / 长按 BOOT 取消**。字体文件、字号（7 档：14–32px）、排版优化开关、闹钟开关与时分、音乐模式与音量均在此弹窗内完成，避免误触直接改动设置。

设置页共 8 项：关机、锁屏、字体、字号、排版优化、同步时间、WiFi 传输、闹钟。字体列表由扫描 `/fonts/*.ttf|otf|ttc` 得到；切换字体或字号时重新加载当前字体并刷新设备端全部 UI，同时保持当前阅读位置；字体上传后设备端屏幕立即重建并显示当前字体名。

---

## WiFi 配网与传输

### 配网模式（首次使用）

```
设备创建热点 "ePaper-Config"（无密码，全英文页面 STEP 1 / 2）
       ↓
手机连接该热点 → 浏览器访问 192.168.4.1
       ↓
扫描 WiFi → 选择网络 → 输入密码
       ↓
自动连接 STA；若 SD 卡尚无可用字体 → 进入全英文字体引导页（STEP 2 / 2）
       ↓
手机在浏览器选择标准 TrueType 字体（.ttf/.otf/.ttc）上传至 /upload；设备端自动校验、加载并刷新屏幕，进入正式传输页
       ↓
ESP32 校验 sfnt 表目录并自动加载 → 正式传输模式 / 主界面
```

- 连续 3 次连接失败 → 自动重新进入配网模式
- 密码错误 → 立即提示并重新配网

### 传输模式（日常使用）

- 设备连接到已配置的 WiFi 路由器，屏幕显示局域网 IP
- 手机/电脑浏览器访问该 IP，可上传和删除文件
- **RAW 二进制直传**：所有上传改用 HTTP RAW 字节流（`x.send(file)` + `Content-Length`，文件名经 `?name=` 传递），绕过 `WebServer` multipart 的逐字节 `client.read()` 解析；后端按 1436B 块 `readBytes()` 收包并累积到 32KB PSRAM 缓冲后写 SD，关闭 TCP Nagle
- **TXT 原文件直传**：手机端不做任何编码检测、格式化或转码，直接以原始字节 POST 到设备；ESP32-S3 收到后在后台以 8KB 分片流式检测编码并转换为 UTF-8，采用原子替换（`tmp → rename backup → rename final → delete backup`）保证文件完整性
- 支持编码：UTF-8 / UTF-8 BOM / UTF-16LE / UTF-16BE / GBK / GB18030 / Big5；编码检测采样上限 64KB，耗时与文件大小无关
- 支持的文件类型：
  - `.txt` → 上传到 `/book/`，后台完成编码转换与章节索引
  - `.mp3` / `.wav` → 上传到 `/music/`
  - `.raw` → 屏保文件 `/screensaver.raw`
  - `.mp3`（闹钟专用） → `/alarm.mp3`

---

## 阅读器

### 章节识别

识别采用**先采样、后单格式锁定**：先从书首 256KB（必要时扩展至 1MB）采样统计各标题格式的命中数与章号唯一率，锁定得分最高的**唯一一种**标题格式；全量扫描只用这一种格式判定，正文里偶发的其它形式不会误判为章节。可识别的格式族包括：

| 类别 | 示例 |
|------|------|
| 第X章 | 第一章、第1051章 |
| 第X回/节/话/集/篇 | 第三回、第二节 |
| 第X卷/部/书 | 第二卷、第三部 |
| 序章/楔子/引子 | 序章、楔子 |
| 尾声/后记/结语 | 尾声、后记 |
| 番外/外传/特别篇 | 番外、IF线 |
| 附录/预告/间章 | 附录、下集预告 |
| 英文格式 | Chapter 1, Section B |
| 括号格式 | 【第一章】、(一) |
| 纯数字 | 1, 001 |

### 实测分页排版引擎

对标成熟商业阅读器，全链路 **不使用字符宽度预测或估算**，一切行切分与对齐均由真实字体实测决定：

| 机制 | 实现 |
|------|------|
| 逐字实测换行 | 对每个候选字符调用真实 LVGL `lv_txt_get_width()`，结合 SD 卡通用 TrueType 字体逐字判定，保证行宽 ≤ 可视宽度 |
| 段首缩进 / 段间空行 | 由源文件位置确定性推导，排版层统一注入，不依赖页内上下文；排版优化关闭时全部禁用 |
| CJK 避头尾 | 三级实测策略：① 负 `letter_space` 标点挤压；② 行尾开括号/开引号携带；③ 挤压容量耗尽时将行尾标点串连同前一个正文字符整体回退到下一行，保证行首不出现禁则标点；超现实连续标点堆积时优先保证不溢出、不丢字 |
| 精确两端对齐 | 真实测量行基础宽度后，将余量拆成 `(字符数-1) × 均匀字距 + 前 N 个间隙 +1px`，阅读页以双段 label 渲染，满行实测宽度精确等于版心宽度且绝不溢出；短行填充率 < 55% 不强拉 |
| SD 页边界索引与无界往返 | 正向每翻一页把真实页起点与章号追加到 `/cache/<book>/pages.idx`（16B 头 + 8B/页定长记录）；反向定点读取上一页起点并用同一 `preparePage()` 真实重排，内存仅常驻 64 项热栈。无章长上限、无行网格假设、无预测估算，从第一页翻到最后一页再逐页回翻到第一页全程连续一致 |
| 零丢失保证 | 页结束偏移取「最后一个已输出行的起点」，行尾回退携带的已消费字节完整留给下一页；正向全本逐页拼接可 100% 字节还原正文；`LV_LABEL_LONG_CLIP` 仅作为控件显示边界 |

### O(1) 按需单页引擎

已移除旧的整章序列化缓存模块，改为与文件大小无关的有界 I/O 模型：

- 256B 流式有界 UTF-8 读缓冲 `Utf8Stream`，单页字节上界控制读取量
- 单页缓存 + 有界前后页预取 + 固定 64 项页起点热栈（约 512B）+ SD 定长页边界索引（8B/页），打开/翻页/跳章均只读取当前页附近必要字节，内存与文件大小无关
- 通用 TrueType 字体仅常驻有界 cmap 与 512 项步长/度量缓存 + 32 槽 × 384B 位图环形缓冲；字形轮廓临时解析缓冲位于类成员，避免 ESP32 8KB 栈溢出
- 定长章节索引（80B/条）由后台任务增量构建，独立文件句柄、8KB 分片让出 CPU、`esp_task_wdt_reset()` 喂狗、零 LVGL 调用
- `ReaderCache.h/.cpp` 已删除，不再生成 `reader_cache.bin`

### 书签

- 阅读时双击 PWR 添加书签
- 每本书最多 50 条书签，超出时自动淘汰最早的书签（FIFO）
- 书签页显示原文前 8 个汉字的预览

---

## 性能与真实测量验证

测试套件与产品源码完全隔离（不在本仓库内），基于完整 LVGL 8.4 + SD 卡通用 `NotoSansSC-Regular.ttf` 构建；宿主侧开启 ASan + UBSan（8 套回归：分页全本、多编码导入、极小分片、排版 7 档字号、字体引导、50MB vs 5KB 压力与全程往返、MP3/WAV 真实解码、任意真实字体 × 7 档字号 × 排版开关边界），目标机侧以 `xtensa-esp32s3-elf-g++` 交叉编译并在 Espressif QEMU `-M esp32s3`（Xtensa LX7）上运行，用 `rsr.ccount` 读取真实 CPU 周期按 240MHz 折算。

| 场景 | 结果 |
|------|------|
| 2.5MB / 300 章（真实识别 234 章）正向全本 | 17334 页、3666731B 字节 **100% 还原**，最大实测行宽 ≤ 190/190 |
| 反向连续 40 页 vs 正向 | **40/40 一致**，回正 offset `9960 → 9960`，耗时 7ms |
| 打开书籍 / 跳章 / 翻页 | open `1ms`（读 29683B）；跳章 avg `0.28ms`，翻页 avg `0.11ms`；单次最大读 11818B、平均 3521B |
| 27MB 大文件 | open 仍为 `0ms`（读 15609B）；后台索引 192ms / 234 章，跳章 30 次 avg `0.33ms`，最大读 11247B |
| 7 种编码导入 + 分页 | UTF-8 / BOM / UTF-16LE / UTF-16BE / GBK / GB18030 / Big5 检测与转码逐字节一致，转换后分页 100% 还原、实测行宽 190/190 |
| 极小分片 / EOF 截断压力 | `READ_CHUNK=3B`、`WRITE_FLUSH=4B` 共 12 项全通过，无死循环、无内存错误 |
| 7 档字号 / 排版优化专项 | 14 / 17 / 20 / 23 / 26 / 29 / 32px × 正常/极端语料 + 开关对照：字节 100% 还原、反向 0 不一致、正常语料避头尾 0 违例、精确两端对齐满行 190/190 |
| 50MB vs 5KB 真实压力（50MB / 5000 章单一 `【第N章】` 格式 + 异格式干扰） | 5KB：5/5 章、open `2.0ms`、翻页 avg `0.19ms`、跳章 avg `0.32ms`；50MB：5000/5000 章 0 误判、open `1.2ms`、翻页 avg `0.21ms`、跳章 avg `0.29ms`、进度写读 `0.36ms`、章节索引 `324ms`；6 种主格式各 100 章单格式锁定 6/6 通过 |
| 全程无界往返（第一页 → 最后一页 → 第一页） | 5KB：40 页正向 + 39 页回翻逐页一致；50MB：**270000 页正向 + 269999 页回翻 + 重开后 269999 页回翻**全部逐页一致，正向 avg `0.207ms`、回翻 avg `0.204ms`，与 5KB 同等毫秒级 |
| 任意真实字体 × 7 档字号 × 排版开关 | Noto Sans SC / DejaVu Sans Mono / Liberation Serif Bold / Noto Naskh Arabic × 14–32px 7 档 × 优化开/关共 **56 组合 / 2733 页**：每组合从书首全本字节 100% 覆盖、最大实测行宽 190/190、回翻回正 0 不一致 |
| MP3 / WAV 真实解码 | 真实 22050Hz WAV/MP3 解码 PCM 6616B / 10368B、损坏索引拒绝与原子重建、闹钟循环与有界停止、损坏音频零帧拒绝，全部通过 |
| ESP32-S3 目标机（240MHz 周期折算） | 903 页 + 7 编码 `failures=0`；检测 avg `0.442ms`；导入 avg `3.888ms`；单页实测 avg `0.013ms`（max `0.063ms`）；硬件配置一致性 23 引脚全通过；导入取消后原文件不变、无临时残留；主循环栈高水位 `1756B` |
| 像素级真机渲染（7 档字号 × 排版开/关，14 组） | 真实 LVGL 8.4 + 真实 TTF + 官方 RGB565→1bpp flush：逐页黑像素最右 `≤194/194`、最下 `≤194/199`、无右侧溢出裁剪、无空行字形缺失、字节 100% 连续还原 |
| 固件体积 | Flash `1578052B (50%)` / 3MB APP，DRAM `99320B (30%)` / 320KB（字体迁出后由 95% 降至 50%） |
| 离线编译 | `unshare -n` 断网编译成功，无需下载任何库 |

> **边界说明**：QEMU 精确模拟 Xtensa 指令与 FreeRTOS 调度，但不模拟物理 OPI PSRAM、SDMMC 卡与 240MHz PLL/Flash 等待态；物理量产的 PSRAM/SDMMC 吞吐仍需在真实 ESP32-S3 硬件上最终确认。

---

## 硬件链路审计与实板验证

针对「所有功能实际在硬件上正常运行」的目标，对 GPIO、屏幕、SD 卡、字体、排版、章节索引、音频、电源、按键、电池 ADC、锁屏/关机/唤醒、上传与任务生命周期做了全链路审计与修复。所有硬件定位参数仍然**只来自 [`pins_config.h`](./pins_config.h)**，不引入第二套引脚定义。

### 关键修复

| 链路 | 问题 | 修复 |
|------|------|------|
| 配置一致性 | 硬件参数散落、`src/codec_board/codec_init.c` 与 `board_cfg.h` 独立定义；存在引脚越界/冲突风险 | 23 个 GPIO 与屏幕/SD/I2C/I2S/ADC 参数集中到 `pins_config.h`；`EPaper_Clock.ino` 加编译期 `static_assert`，QEMU 目标机测试逐项比对 `board_cfg_data` |
| EPD 显示 | `EPD_SetWindows()` 参数维度与面板扫描方向错位；BUSY 有效电平与超时未真正驱动等待；帧缓冲从 PSRAM 分配可能被 SPI DMA 拒绝 | `EPD_SetWindows(0, Height - 1, Width - 1, 0)`（与微雪官方 `SetWindows(0, Width-1, Height-1, 0)` 在 200×200 等价）；`EPD_BUSY_ACTIVE_LEVEL` / `EPD_BUSY_TIMEOUT_MS` 接入 `read_busy()`；帧缓冲固定内部 DMA 内存 `MALLOC_CAP_INTERNAL \| MALLOC_CAP_DMA \| MALLOC_CAP_8BIT`，LVGL 绘制缓冲按 `EPD_BUFFER_IN_PSRAM` 分配 |
| 电源与 ADC | 低有效电源轨在 `gpio_config` 后默认低电平，构造期提前上电；ADC 校准失败 `ESP_ERROR_CHECK` 直接 abort；电量正好落在放电表下界时返回 0% | 构造时显式 `POWER_EPD_OFF()` / `POWER_Audio_OFF()` / `VBAT_POWER_ON()`；ADC 校准失败直接报告不可用，不做比例估算；百分比比较改为 `>=` |
| SD 生命周期 | 默认 `maxOpenFiles=5` 不足（书籍、章节索引、页索引、字体、上传、音乐、配置可同时打开）；锁屏/关机卸载 FATFS 前未取消后台任务与文件句柄 | `SD_MAX_OPEN_FILES 16`；新增 `enterLockScreen()` / `resumeFromLockScreen()` / `performShutdown()` 按序停止音乐、取消 `TextImport`、关闭 Reader、卸载 `TTFont`、最后 `SD_MMC.end()`；打开书籍前等待同文件后台转码完成 |
| 任务与栈 | `TextImport::detect()` 64KB 采样缓冲与读写缓冲占用主循环栈；`ChapterManager` 取消等待过短且采样循环无取消点 | 主循环栈 `SET_LOOP_TASK_STACK_SIZE(16 * 1024)`；大缓冲改 PSRAM 优先 + 堆回退；新增 `TextImport::cancelImport()` / `isRunning()` / `currentPath()`，后台索引取消等待 5s 并在采样与 8KB 分片循环插入取消点 |
| 音频 / I2C | `audio_bsp_init()` 的 `ESP_ERROR_CHECK` + `assert(playback != NULL)` 与 `i2c_master_Init()` abort 会导致非核心外设异常整机崩溃 | 改为 `bool` 返回与错误日志；`MusicPlayer::init()` 透传真实结果，失败自动关闭音频电源并禁用音乐，不影响阅读 |
| 上传原子性 | 上传中断或长度不符会破坏原屏保/闹钟文件，异常路径残留半写文件 | 屏保 `.raw` 校验长度后原子替换，闹钟音频写 `.tmp` 后替换；异常/超限/ABORTED 清理半写文件与路径状态 |
| 上传吞吐 | `multipart/form-data` 逐字节解析 + SD 20MHz + 8KB 缓冲导致十几 MB 文件耗时数分钟 | 前端切至 RAW 二进制直传（`client.readBytes()` 块读，无边界状态机）；SD 按微雪官方 40MHz High Speed 1-bit 挂载（不格式化、无降频兜底）；32KB PSRAM 写入缓冲、`setNoDelay(true)` |
| LVGL 配置 | 根目录 `lv_conf.h` 与 `lib/lvgl/src/lv_conf.h` 两份配置不一致，实际编译未使用根目录修改；`lvgl_custom_realloc()` 扩容失败时按新 size 拷贝旧指针越界读 | `lib/lvgl/src/lv_conf.h` 转发至根目录唯一配置；`realloc` 按 `heap_caps_get_allocated_size()` 取旧大小按 `min(old, new)` 拷贝，释放改用 `heap_caps_free` |

### 验证方式与结果

当前沙箱**无物理串口与板卡**（`/dev/ttyUSB*`、`/dev/ttyACM*` 均不存在），因此采用三层可复现验证代替实板上电：

1. **离线固件编译**：`arduino-cli` 交叉编译通过，Flash `1578052B (50%)` / 3MB APP，DRAM `99320B (30%)`。
2. **宿主回归**：9 套 ASan + UBSan 全通过（分页全本、多编码导入、极小分片、7 档字号排版、字体引导、50MB 压力与往返、MP3/WAV 解码、任意真实字体 × 7 档字号、**真机像素级渲染与 flush**）。
3. **QEMU ESP32-S3 目标机**：真实 Xtensa LX7 + FreeRTOS + LVGL 8.4 + 真实字库，`HWCFG board_cfg=PASS pins=23`、`CANCEL running=1 wait=6ms temp_clean=PASS`、`STACK hwm=1964`、`S3TEST RESULT=PASS`，7 种编码逐页实测 `maxW=190/190 recon=PASS`。

### 微雪真机核对与「显示/换行/截断」根因修复

对照微雪官方文档、原理图（`ESP32-S3-PICO-1-N8R8`）、官方 `09_LVGL_V8_Test` 示例与 `Tools Configuration.png` 逐项核对，确认 `pins_config.h` 的全部 23 个 GPIO（EPD 8/9/10/11/12/13 + PWR 6、SD 39/41/40、I2C 47/48、I2S 14/15/16/38/45、PA 42/46、BAT ADC 4、BAT Control 17、PWR/BOOT 18/0）与真实硬件一致，BUSY 高有效、EPD_PWR 低有效、PA_EN 低有效、电池 200k/200k 分压比 2.0 也全部吻合。

在此基础上修复了三类会导致**真机显示异常**的根因：

| 根因 | 现象 | 修复 |
|------|------|------|
| `TTFont::readGlyphData()` 读取 `glyf` 轮廓后**漏回填 `len`** | `buildOutline()` 永远认为字形长度为 0，所有字形 `box_w=box_h=0`，LVGL 不绘制任何笔画；因 `adv_w`（来自 `hmtx`）仍正确，仅测 `lv_txt_get_width` 的回归全部通过，真机却白屏/内容看似丢失 | 回填 `len = (uint16_t)glen`，并新增**真实 LVGL 绘制 + 1bpp flush 的像素级回归**（7 档字号 × 排版开/关共 14 组，逐页检查黑像素边界与页间连续性） |
| LVGL 色深与官方示例不一致 | 固件 `LV_COLOR_DEPTH=1`，官方 `09_LVGL_V8_Test` 与宿主回归均为 `16`（RGB565）；1bpp 与 16bpp 绘制路径不同，导致测试与真机结果不一致 | 固件统一 `LV_COLOR_DEPTH 16`，`lvgl_port.cpp` flush 按官方阈值 `< 0x7FFF` 判黑转换为 1bpp 帧缓冲（MSB first），并按 `area` 做边界裁剪 |
| 工程 Flash/分区参数与微雪不匹配 | 原按 `FlashSize=16M` + `app3M_fat9M_16MB` + `FlashMode=opi` 编译，而官方参数为 `QIO 80MHz` / `4MB` / `Huge APP (3MB No OTA/1MB SPIFFS)` / `OPI PSRAM`；在 4MB/8MB 板上无法正常烧录启动 | 默认切换为官方 4MB Huge APP 参数（全容量兼容），构建脚本支持 `WAVESHARE_FLASH=8\|16` 一键切换 |

像素级回归覆盖全部 7 档字号与排版开关，逐页验证真实绘制的最右黑像素 `≤194/194`、最下 `≤194/199`、非空行必有笔画、无右侧溢出裁剪、页间文本 100% 连续还原。

### 需在真实硬件上最终确认的项目

| 项目 | 确认内容 |
|------|----------|
| 屏幕 | 物理显示方向、BUSY 时序与 5s 超时、全刷/局刷残影与 `EPD_BUSY_ACTIVE_LEVEL` |
| SD 卡 | 40MHz High Speed / 1-bit 模式在真实卡上的稳定性、16 个并发文件句柄上限 |
| 音频 | ES8311 实际 I2C 地址、NS4168 使能时序、I2S 引脚与音量 |
| 电池 | ADC GPIO4 分压比 `BAT_VOLTAGE_DIVIDER=2.0f` 与放电曲线实测校准 |
| 按键与唤醒 | PWR/BOOT 长按、双击、深度睡眠唤醒，以及锁屏唤醒后 EPD 重新初始化 |

---

## 音乐播放器

- **格式**：MP3（minimp3 解码）+ WAV（PCM 直出）
- **模式**：顺序播放、单曲循环、随机播放
- **架构**：独立 FreeRTOS 任务运行于 Core 0，与 UI 主循环（Core 1）不竞争
- **进度**：实时码率检测 + 字节进度 → 时间显示
- **音量**：0–100 可调，步进 10
- 音乐文件存放在 SD 卡 `/music/` 目录，开机自动扫描建立索引

---

## 闹钟

- 设置时（0–23）和分（0–59），独立开关
- 闹钟音频为 SD 卡根目录的 `/alarm.mp3`（与音乐库分离）
- 锁屏期间闹钟正常触发（自动唤醒 EPD、SD 卡、音频硬件）
- 防重复触发：同一分钟内不会重复响铃
- 时间合理性检查：年份 < 2024 认为时间未同步，跳过闹钟检测

---

## 电源管理

| 状态 | CPU | EPD | Audio | 说明 |
|------|-----|-----|-------|------|
| 活跃 | 240MHz | ON | ON | 阅读/播放音乐时 |
| 空闲 | 80MHz | ON | ON | 主界面等待 |
| 锁屏 | 80MHz | OFF | OFF | 空闲超时自动进入 |
| 关机 | — | OFF | OFF | Deep Sleep，PWR 唤醒 |

- 电池电量：ADC 采样 + 16 样本滑动窗口滤波 + 电压分段线性映射；ADC 初始化/校准失败时退化为线性估算，不 abort
- 电压范围校验：超出 2.5V–5.0V 视为读数异常，保持上次有效显示
- 锁屏/关机资源释放：先停音乐、取消后台编码转换与章节索引、关闭 Reader 与字体文件句柄，再卸载 SD 卡；锁屏进入后不再刷新旧 LVGL 界面，避免覆盖屏保或对断电的 EPD 写 SPI

---

## NTP 时间同步

- **开机同步**：已配网时静默连接 WiFi → 同步 NTP → 断开 WiFi，失败不回退显示 toast
- **定时校准**：每 24 小时自动静默同步一次
- **手动同步**：设置 → 同步时间（显示成功/失败 toast）
- **降级策略**：同步失败时使用 ESP32 RTC 时间（深度休眠期间保持走时）
- NTP 服务器：阿里云、腾讯云、pool.ntp.org

---

## SD 卡目录结构

```
SD 卡根目录/
├── book/              # TXT 电子书
│   └── *.txt
├── music/             # 音乐文件
│   ├── *.mp3
│   ├── *.wav
│   └── .index         # 音乐索引文件（自动生成）
├── alarm.mp3          # 闹钟音频（可选）
├── screensaver.raw    # 屏保图片（可选，200×200 像素原始位图）
├── fonts/             # SD 卡通用 TrueType 字体（必需；首次启动会引导上传）
│   └── NotoSansSC-Regular.ttf      # 也可通过 WiFi 传书页上传任意 .ttf/.otf/.ttc（TrueType 轮廓）
├── cache/             # 章节索引与阅读进度（自动生成）
│   └── <书名>/
│       ├── chapters.idx
│       ├── version.dat
│       └── progress.offset
├── bookmark/           # 书签数据（自动生成）
│   └── <书名>_bmk.dat
├── wifi_config.json    # WiFi 配置（自动生成）
├── alarm.json          # 闹钟配置（自动生成）
├── settings.json       # 系统设置（自动生成）
└── music/
    └── .music_cache.dat# 音乐播放缓存（自动生成）
```

---

## 开源许可

### 本项目代码

本项目原创代码使用 **MIT License**。详见 [LICENSE](./LICENSE)。

### 第三方组件许可

| 组件 | 许可证 | 位置 |
|------|--------|------|
| LVGL 8.4.0 | [MIT](https://github.com/lvgl/lvgl/blob/master/LICENCE.txt) | `lib/lvgl/`（离线内置） |
| ArduinoJson 7.4.3 | [MIT](https://github.com/bblanchon/ArduinoJson/blob/master/LICENSE.txt) | `lib/ArduinoJson/`（离线内置） |
| minimp3 | [CC0 1.0](https://creativecommons.org/publicdomain/zero/1.0/) | `src/minimp3.h` |
| esp_codec_dev | [Apache 2.0](https://www.apache.org/licenses/LICENSE-2.0) | `src/esp_codec_dev/` |
| codec_board | [Espressif Modified MIT](src/codec_board/LICENSE) | `src/codec_board/` |
| Noto Sans SC | [SIL OFL 1.1](https://openfontlicense.org/) | `sd_fonts/NotoSansSC-Regular.ttf`（SD 卡外挂） |

#### ⚠️ codec_board 限制

`src/codec_board/` 使用 Espressif 修改版 MIT 许可证，**仅限 Espressif 芯片平台使用**。移植到非 Espressif 硬件时必须移除或替换该组件。

#### ⚠️ 字体文件

`sd_fonts/NotoSansSC-Regular.ttf` 来自 [Google Fonts Noto Sans SC](https://fonts.google.com/noto/specimen/Noto+Sans+SC)，将可变字体固定为 `wght=400` 的静态标准 TrueType 轮廓文件，遵循 SIL OFL 1.1。字体文件可随软件分发但不得单独出售；商业产品中使用请自行确认符合 OFL 1.1 条款。

---

## 借鉴与致谢

### 借鉴来源：OnePage Reader（及其上游 CrossPoint Reader）

本项目在**架构思路与部分工程机制**上借鉴了 [OnePage Reader](https://github.com/MoveCall/onepage-reader) 及其固件仓库 [crosspoint-onepage](https://github.com/MoveCall/crosspoint-onepage)；其上游为 [CrossPoint Reader](https://github.com/crosspoint-reader/crosspoint-reader)。相关固件以 **MIT License** 发布，版权归 **Dave Allie（CrossPoint Reader，2025）** 与 **MoveCall（OnePage，2026）** 所有，许可原文见 [firmware/LICENSE](https://github.com/MoveCall/onepage-reader/blob/main/firmware/LICENSE)。

本项目**未包含上述仓库的任何源码文件**，下列借鉴均为设计思路/机制参考，具体实现是基于 Arduino for ESP32-S3 + LVGL 8.4 独立编写的：

| 借鉴点 | OnePage 中的对应实现 | 本项目的实现与差异 |
|--------|----------------------|--------------------|
| **字体外置到 SD 卡、不编译进固件** | `SdCardFontSystem` / `CjkUiFontSystem` / `FontInstaller`：SD 卡字体注册、发现、选择与按需字形加载 | `TTFont` 直接流式解析标准 `.ttf/.otf/.ttc` 的 `cmap/hmtx/loca/glyf` 轮廓并实时光栅化接入 LVGL；**不使用** OnePage 的 `.cpfont` 私有预栅格化格式与 `cpfont` 在线子集化工具 |
| **首次启动英文 WiFi 配网 + 字体上传引导** | `CrossPointWebServer`、`network/html/FontsPage.html`、`WifiSelectionActivity` 的 AP 配网与网页字体管理流程 | `provisioning_html.h` / `upload_html.h` 与 `AppUI.cpp` 的首次英文配网页、强制 TTF 上传页；上传后校验 sfnt 表目录并扫描 `/fonts/` |
| **网页文件上传的路径穿越/魔数校验、缓冲写入与失败清理** | `FontInstaller::isValidCpfontFilename()`、`validateCpfontFile()` 与 `CrossPointWebServer` 上传状态机 | `AppUI.cpp` 文件名与 `sfnt` 合法性校验、`.tmp` 原子替换、失败清理；传输通道改为 **RAW 二进制直传**（非 multipart），32KB PSRAM 写缓冲 + 40MHz 1-bit SDMMC |
| **按字体真实字宽逐字测量换行，而非按字符数估算** | `TxtReaderActivity` 使用 `getTextAdvanceX()` 逐字实测并回退断行 | `Reader.cpp` 使用 LVGL `lv_txt_get_width()` 逐字实测，另实现标点避头尾、精确两端对齐、页起点字节索引与页间连续性重建 |
| **阅读进度 `.tmp` 写入后替换的原子保存，防止断电半写** | `activities/reader/ProgressFile.h` 的 `progress.bin.tmp` → `progress.bin` 替换 | `Reader.cpp` 采用 12B 定长记录（magic/offset/checksum）+ `progress.tmp` 原子替换 |
| **后台任务分片处理、取消与资源有序释放的工程思路** | 阅读器 / Web 服务的任务生命周期与资源清理机制 | `TextImport` / `ChapterManager` 使用独立 File 句柄、分片处理、有界取消与原子提交；取消超时直接重启以保护 SD 卡 |

**独立实现、未借鉴 OnePage 的部分**：多编码检测与后台转码（`TextImport` + 由 Python 标准编解码器离线生成的 `text_encoding_tables.h`）、章节指纹与定长索引（`ChapterManager`）、LVGL 16bpp→1bpp flush 与全刷/局刷、电源与按键调度、电池 ADC 采样、ES8311 音频与 MP3/WAV 播放、闹钟与 NTP 同步、微雪硬件引脚集中配置（`pins_config.h`）。

> 商标与非固件资料说明：**OnePage** 名称与 Logo 为 MoveCall 保留商标，本项目不使用其名称、Logo 或硬件/3D 设计文件。OnePage 仓库的硬件文档与原理图采用 CC-BY-SA-4.0（电子设计可能附加 CERN-OHL-S），3D 外壳为 MakerWorld 专有许可；本项目未复制这些资料。

### 其他开源组件与致谢

内置第三方组件及其许可见[「第三方组件许可」](#第三方组件许可)：LVGL 8.4（MIT）、ArduinoJson（MIT）、minimp3（CC0 1.0）、esp_codec_dev（Apache 2.0）、codec_board（Espressif Modified MIT）、Noto Sans SC（SIL OFL 1.1）。同时感谢 Espressif ESP32 Arduino Core / ESP-IDF 与微雪电子（Waveshare）提供的硬件资料与官方参考示例。

---

## 免责声明

**使用本项目即表示你已阅读、理解并同意以下所有条款。**

### 软件免责

本软件按"原样"提供，不提供任何明示或暗示的担保，包括但不限于适销性、特定用途适用性和非侵权性担保。作者或版权持有人不对因使用本软件产生的任何索赔、损害或其他责任负责。

### 硬件安全

本项目的硬件设计（电池充放电、电源管理、休眠唤醒逻辑）可能导致以下风险：

- **电池损坏或安全隐患**：不当的放电截止电压可能导致锂电池过放损坏，甚至引发火灾
- **硬件损坏**：不正确的引脚配置或电压设置可能损坏 MCU 或外设
- **数据丢失**：SD 卡文件系统错误可能导致数据永久丢失

**你必须自行验证所有电气参数是否符合你的硬件规格。作者不对任何硬件损坏、数据丢失、人身伤害或财产损失承担责任。**

### WiFi 安全

配网模式使用**无密码开放热点**，在信号范围内的任何设备均可连接。文件上传使用 HTTP 明文传输，不加密。建议仅在受信任的网络环境中使用 WiFi 功能。

### 功能可靠性

- **闹钟**：不保证在深度休眠期间能可靠唤醒。请勿依赖本设备作为唯一闹钟
- **阅读进度**：12B magic/offset/checksum 定长记录 + `.tmp` 原子替换，每次翻页/跳章立即落盘；断电窗口最多保留完整旧进度或完整新进度
- **文件上传**：大文件上传可能因 SD 卡空间不足失败，断电可能导致文件损坏

### 第三方组件

项目中包含的第三方组件（LVGL、minimp3、esp_codec_dev、codec_board、思源黑体）均由各自版权持有人授权。作者不对这些组件的内容、功能、安全性或合法性提供担保。

### 合规声明

使用本项目可能受当地法律法规约束，包括无线电法规、电子产品安全规范、版权法。你有责任确保你的使用方式符合所有适用的法律和规定。

---

## 版本记录

### v1.0.1（2026-12-31）

- **清除逻辑级隐性兜底**：按真实执行流逐文件通读并移除运行时降级，失败路径显式报 `FATAL` 或停机
  - 编译期 `BOARD_HAS_PSRAM` 决定 LVGL / 排版 / 导入 / 章节索引的大缓冲分配，不再 PSRAM 失败回退内部堆
  - 未加载 TTF 时 `appFont()` 返回 `nullptr`，仅在英文引导与硬件故障页使用内置 `BOOT_GUIDE_FONT`
  - ADC 采样、音频 Codec/I2S、配置与缓存保存、屏保上传、书签预览、索引写入失败均不再静默沿用旧值或假装成功
  - 后台文本导入与章节索引取消超时直接 `esp_restart()` 保护 SD 卡，不再继续卸载 FATFS
  - 致命硬件故障（SD 挂载 / 锁屏恢复失败）进入英文错误页并停机，长按 BOOT 显式重启
- **启动串口输出 fw 版本与实测 Flash / PSRAM 容量**（`APP_VERSION` 定义在 `user_config.h`）
- **新增「借鉴与致谢」章节与 `LICENSE` 归因说明**：逐条列明借鉴自 OnePage Reader / CrossPoint Reader（MIT）的设计思路与实现差异
- 完整回归：固件编译、宿主 9 套（含 56 字体×字号组合与真机像素级渲染）、QEMU ESP32-S3 目标机全部通过

### v1.0.0

- 微雪 ESP32-S3 1.54 墨水屏电子书阅读器首个正式版本：LVGL 真实字体逐字实测分页、SD 卡通用 TrueType 字体、RAW 二进制高速上传、40MHz 1-bit SDMMC、音乐与闹钟

---

## 贡献指南

欢迎提交 Issue 和 Pull Request。

### 代码规范

1. **遵循现有代码风格**：C++11/14，LVGL 8.4 API，中文注释，英文标识符
2. **硬件修改集中在 `pins_config.h`**：所有 GPIO 和外设定义集中在该文件
3. **UI 配置集中在 `user_config.h`**：布局参数通过宏定义，避免硬编码
4. **PSRAM 编译期决策**：大块内存按 `BOARD_HAS_PSRAM` 编译期分配，真机不做运行时回退
5. **SD 卡写入：原子替换**：写入 `.tmp` 后 `rename()` 原子替换，避免半写损坏；不用 `FILE_WRITE` 直接覆盖
6. **LVGL 对象安全**：删除前检查 `lv_obj_is_valid()` 和 `lv_scr_act()`，页面导航使用 `safeNavLoad()`

### 许可证兼容

- ✅ **允许引入**：MIT、Apache 2.0、BSD、CC0、SIL OFL
- ❌ **禁止引入**：GPL（任何版本）、AGPL
- ⚠️ **需评估**：LGPL（逐案审查）

### 字体更换

直接将任意标准 TrueType 轮廓字体（`.ttf` / `.otf` / `.ttc`，支持 `cmap` format 4/12；CFF/OTTO 轮廓明确拒绝）放入 SD 卡 `/fonts/`，或在 WiFi 传输页上传至设备自动校验并加载：

- 无需预生成多字号：单个字体文件支持 7 档（14/17/20/23/26/29/32px）实时缩放与光栅化
- 上传后校验 sfnt 版本、表目录边界与必需表（`head/hhea/maxp/hmtx/loca/glyf/cmap`），失败给出明确英文错误并自动清理
- 设置页「字体」可在已扫描的字体文件间切换，「字号」可上下调节 7 档，切换后设备端自动重新排版并保持阅读位置
