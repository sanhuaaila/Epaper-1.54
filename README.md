# EPaper Clock — 墨水屏电子书阅读器

基于 ESP32-S3 + 墨水屏的便携式电子书阅读器，支持 TXT 文件阅读（章节识别、CJK 禁则排版、两端对齐）、书签、WiFi 无线传书、MP3/WAV 音乐播放、闹钟等功能。

---

## 目录

- [硬件平台](#硬件平台)
- [功能概览](#功能概览)
- [Arduino IDE 构建指南](#arduino-ide-构建指南)
- [文件结构](#文件结构)
- [按键交互](#按键交互)
- [WiFi 配网与传输](#wifi-配网与传输)
- [阅读器](#阅读器)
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
| 📖 电子书阅读 | TXT 文件，22 种章节格式识别，CJK 禁则排版，段落缩进，两端对齐 |
| 🔖 书签 | 每本书最多 50 条书签，FIFO 淘汰，支持文本预览 |
| 📡 WiFi 传书 | 手机/电脑浏览器上传书籍、音乐、屏保、闹钟音频 |
| 🎵 音乐播放 | MP3 (minimp3 解码) + WAV (PCM)，顺序/单曲循环/随机三种模式 |
| ⏰ 闹钟 | 独立音频文件，锁屏期间仍可触发，任意按键关闭 |
| ⚡ 电源管理 | 动态调频 (80/240MHz)，三级休眠，自动锁屏/关机 |
| 🕐 NTP 对时 | 开机自动同步，24 小时自动校准，RTC 回退 |
| 💾 章节缓存 | PSRAM 三章内存缓存 + SD 卡二级 LRU 缓存，切章秒开 |

---

## Arduino IDE 构建指南

### 1. 安装开发板支持

Arduino IDE → 文件 → 首选项 → 附加开发板管理器网址：

```
https://espressif.github.io/arduino-esp32/package_esp32_index.json
```

工具 → 开发板 → 开发板管理器 → 搜索 **esp32** → 安装 **esp32 by Espressif Systems** (3.x)

### 2. 安装依赖库

工具 → 管理库 → 搜索并安装：

- **lvgl** by kisvegabor (版本 8.4.x)
- **ArduinoJson** by Benoit Blanchon (版本 7.x)

### 3. 开发板设置

工具 → 开发板 → ESP32 Arduino → **ESP32S3 Dev Module**

| 设置项 | 值 |
|--------|-----|
| Flash Size | **16MB (128Mb)** |
| PSRAM | **OPI PSRAM** |
| Partition Scheme | **16M Flash (3M APP/9.9MB FATFS)** |
| USB CDC On Boot | **Enabled** |
| CPU Frequency | **240MHz (WiFi)** |

### 4. 编译上传

打开 `EPaper_Clock.ino`，点击上传即可。

---

## 文件结构

```
EPaper_Clock/
├── EPaper_Clock.ino          # 主程序：setup/loop、按键处理、状态机调度
├── AppUI.h / .cpp            # UI 页面：主界面、书架、阅读器、菜单、WiFi、闹钟、音乐
├── Reader.h / .cpp           # 阅读器核心：TXT 解析、排版引擎、三章缓存
├── ReaderCache.h / .cpp      # SD 卡二级章节缓存（单文件 8 槽 LRU）
├── ChapterManager.h / .cpp   # 章节识别引擎（22 种格式）+ 索引构建
├── music_player.h / .cpp     # MP3/WAV 播放器（FreeRTOS 任务）
├── board_power_bsp.h / .cpp  # 电源管理、电池 ADC、深度/轻度休眠
├── epaper_driver_bsp.h / .cpp# SSD1681 墨水屏 SPI 驱动（全刷/局部刷新）
├── lvgl_port.h / .cpp        # LVGL 移植层、显示缓冲区
├── audio_bsp.h / .c          # ES8311 音频 Codec 初始化
├── i2c_bsp.h / .c            # I2C 总线初始化
├── lv_conf.h                 # LVGL 8.4 配置（1-bit 色深、PSRAM 分配器）
├── user_config.h             # UI 布局、字体、阈值等软件配置
├── pins_config.h             # GPIO、外设、屏幕尺寸等硬件配置
├── siyuan_hei_17.c           # 思源黑体 17px 位图字体（1bpp）
├── provisioning_html.h       # WiFi 配网 Web 页面
├── upload_html.h             # WiFi 传书 Web 页面
├── tools/
│   └── gen_font.py           # 字体生成脚本（OTF → LVGL 字体 C 文件）
└── src/
    ├── minimp3.h             # MP3 解码器（Public Domain）
    ├── codec_board/          # Espressif Codec 板级配置
    └── esp_codec_dev/        # Espressif Codec 设备驱动
```

### 依赖关系

| 依赖 | 许可证 | 获取方式 |
|------|--------|----------|
| LVGL 8.4 | MIT | Arduino 库管理器 |
| ArduinoJson 7.x | MIT | Arduino 库管理器 |
| minimp3 | CC0 (Public Domain) | 内置 `src/minimp3.h` |
| esp_codec_dev | Apache 2.0 | 内置 `src/esp_codec_dev/` |
| codec_board | Espressif Modified MIT | 内置 `src/codec_board/` |
| 思源黑体 (Source Han Sans) | SIL OFL 1.1 | 内置 `siyuan_hei_17.c` |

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
| 设置 | 向下切换 | 确认/调节 | — |
| 闹钟设置 | 切换项 | 调节数值 | — |
| 闹钟响铃 | 关闭回主页 | 关闭回主页 | — |
| 音乐列表 | 切换曲目 | 播放选中 | — |
| 播放器 | 暂停/播放 | 设置 | — |
| 音乐设置 | 切换焦点 | 确认 | — |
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
| 闹钟设置 | 切换项 | 数值递减/返回 |
| 播放器 | 下一曲 | 上一曲 |
| 音乐设置 | 向上切换 | 音量减/返回 |
| 配网/传输 | — | 退出回设置 |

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
- 支持的文件类型：
  - `.txt` → 上传到 `/book/`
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

### 排版引擎

- **运行时字体测量**：逐字查询 LVGL glyph 描述符获取精确像素宽度
- **CJK 禁则处理**：行首禁止句读号、右引号、右括号；行尾禁止左引号、左括号
- **段落缩进**：自动检测并注入段首双全角空格缩进
- **两端对齐**：计算字符间 `letter_space`，行宽不足时自动拉伸
- **溢出保护**：二分搜索校正 letter_space，最后一道防线使用像素级 CLIP 裁剪（不替换为 "..."，保证内容不丢失）

### 书签

- 阅读时双击 PWR 添加书签
- 每本书最多 50 条书签，超出时自动淘汰最早的书签（FIFO）
- 书签页显示原文前 8 个汉字的预览

### 章节缓存

```
PSRAM 三章缓存（槽位 0/1/2 = 前/当前/后章）
        ↓ 未命中
SD 卡二级缓存（单文件 8 槽 LRU，256KB/槽）
        ↓ 未命中
重新排版（layoutPage）
        ↓ 完成后
写入 SD 卡二级缓存
```

- 切章时优先从 PSRAM 读取（即时光标定位），再查 SD 缓存（反序列化，秒级），最后重新排版
- bookHash 混入屏幕尺寸、字体行高、边距、文件大小指纹，换屏/换字体/换书后自动失效旧缓存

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
├── cache/             # 章节缓存（自动生成）
│   └── <书名>/
│       ├── chapters.idx
│       ├── version.dat
│       └── progress.offset
├── bookmark/           # 书签数据（自动生成）
│   └── <书名>_bmk.dat
├── reader_cache.bin    # SD 卡二级章节缓存（自动生成）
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
| LVGL | [MIT](https://github.com/lvgl/lvgl/blob/master/LICENCE.txt) | Arduino 库管理器 |
| ArduinoJson | [MIT](https://github.com/bblanchon/ArduinoJson/blob/master/LICENSE.txt) | Arduino 库管理器 |
| minimp3 | [CC0 1.0](https://creativecommons.org/publicdomain/zero/1.0/) | `src/minimp3.h` |
| esp_codec_dev | [Apache 2.0](https://www.apache.org/licenses/LICENSE-2.0) | `src/esp_codec_dev/` |
| codec_board | [Espressif Modified MIT](src/codec_board/LICENSE) | `src/codec_board/` |
| 思源黑体 | [SIL OFL 1.1](https://openfontlicense.org/) | `siyuan_hei_17.c` |

#### ⚠️ codec_board 限制

`src/codec_board/` 使用 Espressif 修改版 MIT 许可证，**仅限 Espressif 芯片平台使用**。移植到非 Espressif 硬件时必须移除或替换该组件。

#### ⚠️ 字体文件

`siyuan_hei_17.c` 是 [思源黑体 (Source Han Sans)](https://github.com/adobe-fonts/source-han-sans) 的位图子集衍生品，原始字体版权 © Adobe 和 Google，遵循 SIL OFL 1.1。字体文件可随软件分发但不得单独出售。修改后的字体已改名满足 OFL 要求。商业产品中使用该字体请自行确认符合 OFL 1.1 条款。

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

如需更换字体或调整大小，使用 `tools/gen_font.py` 从 OTF 文件重新生成，不要手动编辑 `siyuan_hei_17.c`。
