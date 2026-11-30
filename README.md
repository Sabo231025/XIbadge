# XI-BADGE 电子吧唧

桌面电子吧唧（圆屏徽章）的完整软硬件工程，包含 **ESP32-S3 固件**与 **Android 配套 App** 两部分，两者通过 BLE 私有协议通信。

设备以 360×360 圆屏为显示核心，支持图片/动图壁纸、相册、视频播放、NFC 卡片触发动作、Wi-Fi 配网与时间同步，以及基于手机端云端 ASR/LLM/TTS 的 AI 语音对话。配套 App 负责图传、语音对话、声音复刻、NFC 读写卡、通知转发与设备设置。

## 功能概览

### 固件（`program/`）

- LVGL 9 圆屏 UI：首页时钟/壁纸、相册、Wi-Fi、设置、视频、NFC、BLE、关于等页面
- JPEG 壁纸与相册、GIF 动态壁纸、MJPEG/AVI 视频播放
- NFC（PN532）读卡与可配置动作映射：换图、播放提示音、跳转页面、播放视频、动作链等
- Wi-Fi STA 扫描/连接、凭据持久化、SNTP 时间同步
- 音频链路：ES8311 Codec + I2S 录音/播放、TTS PCM 下行播放
- BLE 服务：图传、语音对话、媒体控制、Wi-Fi/时间配置、通知、NFC 编辑、设备信息
- AI 伙伴「汐」Live2D 资源与独立 AI 页面
- 背光分级调光、按键/触摸唤醒、闲置与长按深度睡眠
- SD 卡日志（`/sdcard/log/boot.log`）与运行时诊断

### Android App（`Android APP badge/`）

- 图片/GIF 选择、裁剪压缩与 BLE 图传（支持断点续传与 CRC 校验）
- 语音对讲：手机采集上行音频，云端 ASR → LLM → TTS 后回传设备播放
- 通义 DashScope 云端能力接入与声音复刻
- 手机 NFC 读卡/写卡与设备 NFC 规则编辑
- 通知监听与转发到设备
- 设备设置：亮度、音量、调光/熄屏时间、休眠、主题等

## 硬件平台

| 项目 | 规格 |
|---|---|
| 主控 | ESP32-S3（16MB Flash，8MB PSRAM，Quad 40MHz） |
| 屏幕 | ST77916 360×360 圆屏，QSPI 40MHz |
| 触摸 | CST816S（FPC 一体屏，I2C） |
| 音频 | ES8311 Codec + NS4150B 功放（I2S） |
| NFC | PN532（I2C） |
| 存储 | microSD（SPI，FatFS） |
| 电源 | TP4056 充电管理 |

引脚定义以 [pinmap_reference.md](pinmap_reference.md) 与 `program/main/gpio/include/gpio.h` 为准。

## 仓库结构

```
.
├── program/                     # ESP32-S3 固件（ESP-IDF 工程）
│   ├── main/                    # 应用代码：lcd / ble / audio / nfc / pages / power ...
│   │   ├── generated/           # SquareLine Studio 生成的 UI 与图片资源（勿手改）
│   │   └── assets/              # 内置 Live2D 等资源
│   ├── components/              # 自定义 ESP-IDF 组件
│   ├── partitions.csv           # 分区表（单一真源）
│   ├── sdkconfig.defaults       # 配置基线
│   └── README.md                # 固件构建与分区说明
├── Android APP badge/           # Android 配套 App（Kotlin + Jetpack Compose）
│   ├── app/src/main/java/com/btdetails/badge/
│   │   ├── cloud/               # DashScope ASR / LLM / TTS / 声音复刻
│   │   ├── settings/            # 设置页与 NFC 编辑
│   │   ├── notify/              # 通知监听与转发
│   │   └── ui/                  # Compose 页面与主题
│   └── gradle/libs.versions.toml
├── tools/                       # BLE 协议真源与双端代码生成
│   ├── ble_protocol.json        # 协议唯一真源
│   └── gen_ble_protocol.py      # 生成固件头文件与 Kotlin 常量
├── sdcard_assets/               # 示例 SD 卡素材（GIF/WAV/NFC 映射）
├── sdcard_assets_360/           # 360×360 处理后的示例素材
├── pinmap_reference.md          # 引脚映射参考
├── 项目功能参考说明书.md
├── 吧唧程序架构分析_二次开发指南.md
└── .trae/                       # 评审记录与设计文档
```

## 快速开始

### 固件

依赖 **ESP-IDF v5.5.5**（目标 `esp32s3`）。

```bash
cd program
idf.py set-target esp32s3
idf.py build
idf.py -p <PORT> flash monitor
```

说明：

- 分区表以 `partitions.csv` 为准（factory 12MB + coredump 256KB）；OTA 已下线，目前仅支持 USB 烧录。
- 手工调参需同时写入 `sdkconfig` 与 `sdkconfig.defaults`，避免重新 Set Target 时被 IDF 默认值覆盖。
- 首次上电自动生成配置模板；Wi-Fi 凭据保存在设备 NVS 中，不写入源码。

### Android App

依赖 **JDK 17**、**Android SDK 36**，Gradle Wrapper 会自动下载 Gradle 9.4.1。

```bash
cd "Android APP badge"

# macOS / Linux
./gradlew assembleDebug

# Windows
gradlew.bat assembleDebug
```

- 最低支持 Android 9（API 28）。
- DashScope API Key 不落库：可在 App 设置页填写（加密保存），或在构建时通过 Gradle 属性注入：

```bash
./gradlew assembleDebug -PDASHSCOPE_API_KEY=<your-key>
```

### BLE 协议与代码生成

BLE 协议的单一真源是 `tools/ble_protocol.json`，两端常量由脚本生成，禁止手改生成文件。

```bash
python tools/gen_ble_protocol.py          # 重新生成固件 ble_protocol.h 与 App BleProtocolGen.kt
python tools/gen_ble_protocol.py --check  # CI 校验：生成结果与仓库不一致时退出码 1
```

## SD 卡目录约定

| 路径 | 用途 |
|---|---|
| `/sdcard/*.jpg` | 壁纸与相册图片 |
| `/sdcard/*.gif` | 动态壁纸 |
| `/sdcard/*.avi` | MJPEG 视频 |
| `/sdcard/nfc_map.txt` | NFC UID → 动作映射表（CSV，详见 `program/main/nfc_action.h`） |
| `/sdcard/log/boot.log` | 设备运行日志 |

## 隐私与安全

- 仓库不包含任何 API Key、Wi-Fi 密码或账号信息；App 的云端 Key 在设备本地加密存储。
- 以下内容已被 `.gitignore` 排除，请勿手动提交：`local.properties`、构建产物、固件/整片转储（`*.bin`）、串口与 logcat 日志、`tmp/` 调试目录、IDE 与 Gradle 缓存。
- 修改或新增文件后，提交前建议用 `git status` 与 `git diff` 复核，确认没有引入本机路径、账号或密钥。

## 开发文档

- [固件 README](program/README.md) — 构建、烧录、分区与配置约定
- [功能汇总](program/FEATURE_SUMMARY.md) — 固件模块清单与拓展规划
- [Android App 规划](Android%20APP%20badge/ANDROID_APP_PLAN.md) — BLE 协议与 App 功能蓝图
- [二次开发指南](吧唧程序架构分析_二次开发指南.md) — 代码结构与模块职责
- `.trae/reviews/`、`.trae/documents/` — 评审记录与专题设计文档
