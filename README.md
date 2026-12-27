# EPaper Clock — 墨水屏电子书阅读器

基于 ESP32-S3 + 墨水屏的便携式电子书阅读器。阅读引擎采用 **LVGL 真实字体逐字实测分页**，保证内容 **不裁剪、不丢失、不溢出、页间完整连续**，并实现标点避头尾与精确两端对齐；配合 **O(1) 有界流式 I/O** 与定长章节索引，打开、翻页、跳章耗时与文件大小无关，恒定毫秒级。**中文字体不再编译进固件，而是以 `.sfnt` 外挂文件存放于 SD 卡**，仅常驻区间表与度量表，字形位图按需读取，支持 12–32px 字号自由切换。手机传书仅发送原始文件，编码检测与转码全部在设备端后台流式完成。**全部第三方库已离线内置，下载即编译，无需再安装任何库。**

---

## 目录

- [硬件平台](#硬件平台)
- [功能概览](#功能概览)
- [离线构建指南](#离线构建指南)
- [文件结构](#文件结构)
- [按键交互](#按键交互)
- [WiFi 配网与传输](#wifi-配网与传输)
- [阅读器](#阅读器)
- [性能与真实测量验证](#性能与真实测量验证)
- [音乐播放器](#音乐播放器)
- [闹钟](#闹钟)
- [电源管理](#电源管理)
- [NTP 时间同步](#ntp-时间同步)
- [SD 卡目录结构](#sd-卡目录结构)
- [开源许可](#开源许可)
- [免责声明](#免责声明)
- [贡献指南](#贡献指南)

---

## 硬件平台

| 项目 | 规格 |
|------|------|
| MCU | ESP32-S3 (240MHz, 16MB Flash, OPI PSRAM) |
| 屏幕 | 墨水屏 (SPI, SSD1681 驱动) |
| 存储 | SD 卡 (SDMMC 1-bit 模式) |
| 音频 | ES8311 Codec (I2S) |
| 电源 | 锂电池 + ADC 电量检测 |
| 按键 | PWR (GPIO18) + BOOT (GPIO0) |

所有引脚和外设配置集中在 [`pins_config.h`](./pins_config.h)，换板子或换屏幕只需修改该文件。屏幕分辨率和 UI 布局参数在 [`user_config.h`](./user_config.h) 中配置。

---

## 功能概览

| 功能 | 说明 |
|------|------|
| 📖 电子书阅读 | TXT 文件，22 种章节格式识别；LVGL 真实字体逐字实测分页，标点避头尾、精确两端对齐、段落缩进，零预测估算，排版优化可开关 |
| 🔤 SD 卡外挂字体 | 字体以 `.sfnt` 存放于 SD 卡 `/fonts/`，12–32px 字号实时切换；仅一份字号常驻 PSRAM，字形位图经 16 槽 × 128B 环形缓冲按需读取；Flash 占用从 95% 降至 49% |
| ⚡ O(1) 毫秒级引擎 | 单页缓存 + 256B 有界流式读缓冲 + 定长章节索引（80B/条），打开/翻页/跳章耗时与文件大小无关 |
| 🔖 书签 | 每本书最多 50 条书签，FIFO 淘汰，支持文本预览 |
| 📡 WiFi 传书 | 手机/电脑浏览器上传**原始文件**或 `.sfnt` 外挂字体；ESP32 侧后台流式检测并转码 UTF-8/BOM/UTF-16/GBK/GB18030/Big5 |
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

| 设置项 | 值 |
|--------|-----|
| Flash Size | **16MB (128Mb)** |
| PSRAM | **OPI PSRAM** |
| Partition Scheme | **16M Flash (3M APP/9.9MB FATFS)** |
| USB CDC On Boot | **Enabled** |
| CPU Frequency | **240MHz (WiFi)** |

### 3. 编译上传

打开 `EPaper_Clock.ino`，点击上传即可。

### 4. 命令行离线编译（arduino-cli）

```bash
arduino-cli compile \
  --fqbn "esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,PartitionScheme=app3M_fat9M_16MB,CPUFreq=240,FlashMode=opi" \
  --build-path ./build \
  .
```

已通过 `unshare -n` 完全断网命名空间验证：Flash `2991124 / 3145728 B (95%)`，DRAM `51272 / 327680 B (15%)`。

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
├── epaper_driver_bsp.h / .cpp# SSD1681 墨水屏 SPI 驱动（全刷/局部刷新）
├── lvgl_port.h / .cpp        # LVGL 移植层、显示缓冲区
├── audio_bsp.h / .c          # ES8311 音频 Codec 初始化
├── i2c_bsp.h / .c            # I2C 总线初始化
├── SDFont.h / .cpp           # SD 卡外挂字体加载器（.sfnt v1 + LVGL 字体回调 + 恒定位图缓冲）
├── lv_conf.h                 # LVGL 8.4 配置（1-bit 色深、PSRAM 分配器、仅最小 ASCII 内置字体）
├── user_config.h             # UI 布局、阈值等软件配置（字体运行时由 appFont() 提供）
├── pins_config.h             # GPIO、外设、屏幕尺寸等硬件配置
├── sd_fonts/                 # SD 卡外挂字体文件（拷贝 /fonts/ 下，14/17/20/24px）
│   └── siyuan_hei_<size>.sfnt
├── provisioning_html.h       # WiFi 配网 Web 页面
├── upload_html.h             # WiFi 传书 / 外挂字体上传 Web 页面（零预处理，原文件直传）
├── lib/
│   ├── lvgl/                 # LVGL 8.4.0（离线内置，无需库管理器安装）
│   └── ArduinoJson/          # ArduinoJson 7.4.3（离线内置）
├── tools/
│   ├── gen_sd_font.py        # 外挂 .sfnt 字体生成（从原 C 字库或 TTF/OTF/TTC 生成多字号）
│   └── gen_font.py           # 旧版 LVGL C 字库生成脚本（仅作参考）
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
| 思源黑体 (Source Han Sans) | SIL OFL 1.1 | SD 卡外挂 `sd_fonts/*.sfnt`（不编译进固件） |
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

所有开关类、数值类与选择类设置均遵循同一套交互：**长按进入弹窗 → 弹窗内短按选择 → 长按 PWR 确定 / 长按 BOOT 取消**。字号（12–32px）、排版优化开关、闹钟开关与时分、音乐模式与音量均在此弹窗内完成，避免误触直接改动设置。

设置页共 7 项：关机、锁屏、字号、排版优化、同步时间、WiFi 传输、闹钟。字号列表由扫描 `/fonts/siyuan_hei_<size>.sfnt` 自动得到；切换字号时卸载旧字号度量表、加载新字号并刷新全部 UI，同时保持当前阅读位置。

---

## WiFi 配网与传输

### 配网模式（首次使用）

```
设备创建热点 "ePaper-Config"（无密码）
       ↓
手机连接该热点
       ↓
浏览器访问 192.168.4.1
       ↓
扫描 WiFi → 选择网络 → 输入密码
       ↓
自动连接 → 切换到传输模式
```

- 连续 3 次连接失败 → 自动重新进入配网模式
- 密码错误 → 立即提示并重新配网

### 传输模式（日常使用）

- 设备连接到已配置的 WiFi 路由器，屏幕显示局域网 IP
- 手机/电脑浏览器访问该 IP，可上传和删除文件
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

引擎内置 22 种中文章节格式识别：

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
| 逐字实测换行 | 对每个候选字符调用真实 LVGL `lv_txt_get_width()`，结合 SD 卡外挂 `.sfnt` 字体逐字判定，保证行宽 ≤ 可视宽度 |
| 段首缩进 / 段间空行 | 由源文件位置确定性推导，排版层统一注入，不依赖页内上下文；排版优化关闭时全部禁用 |
| CJK 避头尾 | 三级实测策略：① 负 `letter_space` 标点挤压；② 行尾开括号/开引号携带；③ 挤压容量耗尽时将行尾标点串连同前一个正文字符整体回退到下一行，保证行首不出现禁则标点；超现实连续标点堆积时优先保证不溢出、不丢字 |
| 精确两端对齐 | 真实测量行基础宽度后，将余量拆成 `(字符数-1) × 均匀字距 + 前 N 个间隙 +1px`，阅读页以双段 label 渲染，满行实测宽度精确等于版心宽度且绝不溢出；短行填充率 < 55% 不强拉 |
| 确定性全局行网格 | 正向 `layoutLines()` 与反向 `fillPrevBatch()` 共用同一套行切分；反向翻页按全局行号 `(k-1) * pageLines` 锚定，保证 `prev → next` 回到完全相同的页边界 |
| 零丢失保证 | 页结束偏移取「最后一个已输出行的起点」，行尾回退携带的已消费字节完整留给下一页；正向全本逐页拼接可 100% 字节还原正文；`LV_LABEL_LONG_CLIP` 仅作为控件显示边界 |

### O(1) 按需单页引擎

已移除旧的整章序列化缓存模块，改为与文件大小无关的有界 I/O 模型：

- 256B 流式有界 UTF-8 读缓冲 `Utf8Stream`，单页字节上界控制读取量
- 单页缓存 + 有界前/后页缓存（反向批次 ≤ 8 页、反向扫描 ≤ 4096 行），打开/翻页/跳章均只读取当前页附近必要字节
- SD 外挂字体仅一份字号常驻 PSRAM（区间表 8B/条 + 度量表 10B/条），字形位图通过 16 槽 × 128B 固定环形缓冲按需从 SD 读取
- 定长章节索引（80B/条）由后台任务增量构建，独立文件句柄、8KB 分片让出 CPU、`esp_task_wdt_reset()` 喂狗、零 LVGL 调用
- `ReaderCache.h/.cpp` 已删除，不再生成 `reader_cache.bin`

### 书签

- 阅读时双击 PWR 添加书签
- 每本书最多 50 条书签，超出时自动淘汰最早的书签（FIFO）
- 书签页显示原文前 8 个汉字的预览

---

## 性能与真实测量验证

测试套件与产品源码完全隔离（不在本仓库内），基于完整 LVGL 8.4 + SD 卡外挂 `.sfnt` 字体构建；宿主侧开启 ASan + UBSan，目标机侧以 `xtensa-esp32s3-elf-g++` 交叉编译并在 Espressif QEMU `-M esp32s3`（Xtensa LX7）上运行，用 `rsr.ccount` 读取真实 CPU 周期按 240MHz 折算。

| 场景 | 结果 |
|------|------|
| 2.5MB / 300 章（真实识别 234 章）正向全本 | 21260 页、3666731B 字节 **100% 还原**，最大实测行宽 ≤ 190/190 |
| 反向连续 40 页 vs 正向 | **40/40 一致**，回正 offset `8207 → 8207` |
| 打开书籍 / 跳章 / 翻页 | open `1ms`（读 9816B）；跳章 avg `0.22ms`，翻页 avg `0.07ms`；单次最大读 995B、平均 478B |
| 27MB 大文件 | open 仍为 `1ms`（读 9816B）；跳章 30 次 avg `0.20ms`，最大读 996B |
| 7 种编码导入 + 分页 | UTF-8 / BOM / UTF-16LE / UTF-16BE / GBK / GB18030 / Big5 检测与转码逐字节一致，转换后分页 100% 还原、实测行宽 190/190 |
| 极小分片 / EOF 截断压力 | `READ_CHUNK=3B`、`WRITE_FLUSH=4B` 共 12 项全通过，无死循环、无内存错误 |
| 多字号 / 排版优化专项 | 14 / 17 / 20 / 24px × 正常/极端语料 + 开关对照：字节 100% 还原、反向 0 不一致、正常语料避头尾 0 违例、精确两端对齐满行 190/190 |
| ESP32-S3 目标机（240MHz 周期折算） | 903 页 + 7 编码 `failures=0`；检测 avg `0.436ms`；20KB 流式导入 avg `3.900ms`；单页实测 avg `0.012ms`（max `0.157ms`） |
| 固件体积 | Flash `1568264B (49%)` / 3MB，DRAM `53552B (16%)` / 320KB（字体迁出后由 95% 降至 49%） |
| 离线编译 | `unshare -n` 断网编译成功，无需下载任何库 |

> **边界说明**：QEMU 精确模拟 Xtensa 指令与 FreeRTOS 调度，但不模拟物理 OPI PSRAM、SDMMC 卡与 240MHz PLL/Flash 等待态；物理量产的 PSRAM/SDMMC 吞吐仍需在真实 ESP32-S3 硬件上最终确认。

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

- 电池电量：ADC 采样 + 16 样本滑动窗口滤波 + 电压分段线性映射
- 电压范围校验：超出 2.5V–5.0V 视为读数异常，保持上次有效显示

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
├── fonts/             # SD 卡外挂字体（必需，至少放一个字号）
│   ├── siyuan_hei_14.sfnt
│   ├── siyuan_hei_17.sfnt
│   ├── siyuan_hei_20.sfnt
│   └── siyuan_hei_24.sfnt
│   └── siyuan_hei_<12..32>.sfnt   # 可通过 WiFi 传书页上传任意支持字号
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
| 思源黑体 | [SIL OFL 1.1](https://openfontlicense.org/) | `sd_fonts/siyuan_hei_<size>.sfnt`（SD 卡外挂） |

#### ⚠️ codec_board 限制

`src/codec_board/` 使用 Espressif 修改版 MIT 许可证，**仅限 Espressif 芯片平台使用**。移植到非 Espressif 硬件时必须移除或替换该组件。

#### ⚠️ 字体文件

`sd_fonts/*.sfnt` 是 [思源黑体 (Source Han Sans)](https://github.com/adobe-fonts/source-han-sans) 位图字库的 `.sfnt v1` 外挂格式衍生品，原始字体版权 © Adobe 和 Google，遵循 SIL OFL 1.1。字体文件可随软件分发但不得单独出售。修改后的字体已改名满足 OFL 要求。商业产品中使用该字体请自行确认符合 OFL 1.1 条款。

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
- **阅读进度**：极端情况下（突然断电、SD 卡写保护）可能丢失进度
- **文件上传**：大文件上传可能因 SD 卡空间不足失败，断电可能导致文件损坏

### 第三方组件

项目中包含的第三方组件（LVGL、minimp3、esp_codec_dev、codec_board、思源黑体）均由各自版权持有人授权。作者不对这些组件的内容、功能、安全性或合法性提供担保。

### 合规声明

使用本项目可能受当地法律法规约束，包括无线电法规、电子产品安全规范、版权法。你有责任确保你的使用方式符合所有适用的法律和规定。

---

## 贡献指南

欢迎提交 Issue 和 Pull Request。

### 代码规范

1. **遵循现有代码风格**：C++11/14，LVGL 8.4 API，中文注释，英文标识符
2. **硬件修改集中在 `pins_config.h`**：所有 GPIO 和外设定义集中在该文件
3. **UI 配置集中在 `user_config.h`**：布局参数通过宏定义，避免硬编码
4. **PSRAM 优先**：大块内存优先从 PSRAM 分配，DRAM 作为回退
5. **SD 卡写入：先删后写**：ESP32 Arduino core 的 `FILE_WRITE` 可能等效 `O_APPEND`，覆盖前先 `SD_MMC.remove()`
6. **LVGL 对象安全**：删除前检查 `lv_obj_is_valid()` 和 `lv_scr_act()`，页面导航使用 `safeNavLoad()`

### 许可证兼容

- ✅ **允许引入**：MIT、Apache 2.0、BSD、CC0、SIL OFL
- ❌ **禁止引入**：GPL（任何版本）、AGPL
- ⚠️ **需评估**：LGPL（逐案审查）

### 字体修改

如需新增字号或更换字体，使用 `tools/gen_sd_font.py` 生成 `.sfnt` 文件并放入 SD 卡 `/fonts/`（文件名严格为 `siyuan_hei_<12..32>.sfnt`），也可通过 WiFi 传书页直接上传：

```bash
# 从原 17px LVGL C 字库精确转换
python3 tools/gen_sd_font.py --from-c siyuan_hei_17.c --out sd_fonts/siyuan_hei_17.sfnt

# 从 TTF/OTF/TTC 生成指定字号（例如 Noto Sans CJK SC）
python3 tools/gen_sd_font.py --ttf NotoSansCJKsc-Regular.otf --index 2 --size 18 --out sd_fonts/siyuan_hei_18.sfnt
```

外挂格式 `.sfnt v1`：32B 头 + 8B/条码点区间表 + 10B/条字形度量表 + 连续 1bpp 位图；LVGL 通过 `lv_font_t` 回调实时取字形，不占用固件 Flash。
