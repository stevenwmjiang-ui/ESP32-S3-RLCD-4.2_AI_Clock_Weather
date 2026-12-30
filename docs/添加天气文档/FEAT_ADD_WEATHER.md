# feat/add-weather 分支说明

> ⚠️ **历史存档（2026-12-30）**：本文描述的是早期的 2×2 卡片天气站方案，界面与天气链路均已重构
> （现为「待机大时钟 / 对话页 / 番茄钟页」三页面 + 端侧 Open-Meteo 天气）。
> 当前实现请以 [板级实现说明](../../main/boards/waveshare-s3-rlcd-4.2/README.md) 与
> [产品文档](../../README_zh.md) 为准，本文仅保留作设计演进记录。

## 目标

将 [MyWeatherStation](../../MyWeatherStation) 项目的天气站 UI 移植到 [xiaozhi-esp32](https://github.com/78/xiaozhi-esp32) 项目中，实现 **天气站 + AI 助手** 的融合方案。

在 Waveshare ESP32-S3-RLCD-4.2 这块 400x300 的 1-bit 反射式 LCD 上，实现以下 2x2 卡片布局：

```
┌──────────────────┬──────────────────┐
│                  │                  │
│   时钟卡片        │    日历卡片       │
│  (时间/日期)      │  (月历/农历)      │
│                  │                  │
├──────────────────┼──────────────────┤
│                  │                  │
│   AI 对话区域     │    天气/传感器     │
│  (小智接管这里)   │  (温湿度/天气)    │
│                  │                  │
└──────────────────┴──────────────────┘
```

- **左下角 AI 区域**（约 200x150 像素）：由小智的 `Display` 抽象层驱动，显示对话状态、聊天文字、表情等
- **其余三个卡片**：保留 MyWeatherStation 的天气站 UI

## 硬件信息

| 参数 | 值 |
|---|---|
| 芯片 | ESP32-S3 (带 PSRAM) |
| 屏幕 | 4.2 英寸反射式 LCD，400x300，1-bit 黑白 |
| 屏幕接口 | SPI |
| 音频 | ES8311 (播放) + ES7210 (录音)，I2S 接口 |
| 传感器 | SHTC3 (温湿度)，PCF85063 (RTC 时钟) |
| 电池 | ADC 检测电压，通过 ADC_CHANNEL_3 |
| 按钮 | BOOT 键 (GPIO 0) |

## 当前进度

### ✅ 已完成

1. **新板子注册**
   - `main/Kconfig.projbuild` — 添加 `CONFIG_BOARD_TYPE_WAVESHARE_S3_RLCD_4_2` 选项
   - `main/CMakeLists.txt` — 添加板子类型映射和编译规则

2. **基础板子实现** (`main/boards/waveshare-s3-rlcd-4.2/`)
   - `config.h` — GPIO 引脚定义、RLCD 尺寸、I2C/SPI/音频配置
   - `config.json` — 编译配置元数据
   - `waveshare-s3-rlcd-4.2.cc` — 板子主实现，继承 `WifiBoard`，集成 I2C、按钮、音频、电池检测
   - `custom_lcd_display.h / .cc` — RLCD 显示驱动，继承 `LcdDisplay`
     - SPI 通信初始化
     - RLCD 硬件重置和命令序列
     - RGB565 → 1-bit 黑白转换（LVGL flush 回调中实现）
     - 像素查找表 (LUT) 优化，支持横屏/竖屏两种模式
   - `README.md` — 编译说明

3. **ESP-IDF 5.5.2 开发环境**
   - 手动安装 xtensa-esp-elf 工具链 (`esp-14.2.0_20251107`)
   - 手动安装 riscv32-esp-elf 工具链
   - Python 虚拟环境和所有依赖包

### 🔲 待完成

4. **编译验证** — 确保基础板子代码能编译通过

5. **天气站 UI 移植** — 从 MyWeatherStation 移植以下模块：
   - [ ] `display_manager` — 2x2 卡片布局管理
   - [ ] `weather_manager` — 和风天气 API 集成（IP 定位 + 天气查询 + GZIP 解压）
   - [ ] `sensor_manager` — SHTC3 温湿度传感器 + PCF85063 RTC + NTP 校时
   - [ ] `power_manager` — 电池监控 + 低电量警告
   - [ ] 字体资源 — 阿里巴巴普惠体 (16/24/48px) + 黑体 (64px)
   - [ ] 图标资源 — WiFi 信号、电池状态图标

6. **AI 区域适配** — 让小智的 Display 抽象层只驱动左下角区域：
   - [ ] 重写 `SetupUI()` 方法，将 `chat_message_label_` 等 UI 元素限制在左下角卡片内
   - [ ] 处理表情/状态图标在小区域内的显示（可能需要缩放或简化）
   - [ ] 确保小智的状态文字（"正在聆听..."、"正在思考..."）正确显示

7. **数据更新任务** — 集成 FreeRTOS 定时任务：
   - [ ] 天气同步任务（每 30 分钟）
   - [ ] UI 刷新任务（每分钟更新时钟）
   - [ ] 传感器读取任务

## 架构设计

```
CustomBoard (WifiBoard)
  ├── BoxAudioCodec         # 音频编解码
  ├── CustomLcdDisplay      # RLCD 显示驱动
  │     ├── LcdDisplay      # 小智的 LCD 抽象（AI 区域）
  │     └── 2x2 卡片 UI    # 天气站 UI（待实现）
  ├── WeatherManager        # 天气数据获取（待移植）
  ├── SensorManager         # 传感器管理（待移植）
  └── Button                # 按键处理
```

**关键设计决策：**

- `CustomLcdDisplay` 继承自小智的 `LcdDisplay`，保留 AI 对话功能
- RLCD 是 1-bit 屏幕，所有颜色在 LVGL flush 回调中转换：`RGB565 > 0x7FFF` 为白色，否则为黑色
- 像素排列使用预计算的 LUT 查找表，避免每次刷新时重复计算
- 天气站 UI 使用 LVGL 原生控件，与小智的 UI 共享同一个 LVGL 实例

## 编译方法

### 前提条件

- **ESP-IDF v5.5.2**：xiaozhi-esp32 项目要求的 ESP-IDF 版本
- **macOS / Linux**：推荐开发环境

### 第一步：安装 ESP-IDF 5.5.2

如果你还没有安装 ESP-IDF 5.5.2，按以下步骤操作：

```bash
# 克隆 ESP-IDF v5.5.2（大约 1GB，需要一些时间）
git clone -b v5.5.2 --depth 1 --recursive --shallow-submodules https://github.com/espressif/esp-idf.git ~/.espressif/v5.5.2/esp-idf

# 安装 ESP32-S3 所需的工具链和 Python 依赖
# 国内用户建议设置镜像加速：export IDF_GITHUB_ASSETS="dl.espressif.cn/github_assets"
cd ~/.espressif/v5.5.2/esp-idf
./install.sh esp32s3
```

> **网络问题提示**：如果 GitHub 下载缓慢，可以设置 Git 镜像加速：
> ```bash
> git config --global url."https://ghfast.top/https://github.com/".insteadOf "https://github.com/"
> ```
> 用完后取消：`git config --global --unset url."https://ghfast.top/https://github.com/".insteadOf`

### 第二步：激活 ESP-IDF 环境

**每次打开新终端都需要执行这一步**，它会把编译器、Python 虚拟环境等工具加入到当前终端的 PATH 中：

```bash
. ~/.espressif/v5.5.2/esp-idf/export.sh
```

成功后会看到 `Done! You can now compile ESP-IDF projects.` 的提示。

可以验证一下：

```bash
idf.py --version
# 应输出：ESP-IDF v5.5.2
```

### 第三步：设置目标芯片

```bash
cd xiaozhi-esp32
idf.py set-target esp32s3
```

这一步告诉编译系统我们的芯片是 ESP32-S3（而不是 ESP32 或 ESP32-C3 等其他型号）。

### 第四步：选择板子类型（menuconfig）

```bash
idf.py menuconfig
```

这会打开一个终端菜单界面（类似于 Linux 内核配置的那种），因为 xiaozhi-esp32 支持几十种不同的开发板，每块板子的屏幕、音频芯片、引脚定义都不一样，所以需要在编译前告诉它"我要用哪块板子"。

**操作步骤：**

1. 用 **↑↓方向键** 移动到 `Xiaozhi Assistant` → 按 **Enter** 进入
2. 找到 `Board Type` → 按 **Enter** 进入
3. 用方向键找到 `Waveshare ESP32-S3-RLCD-4.2` → 按 **空格键** 选中（前面会出现 `(X)` 标记）
4. 按 **ESC** 退回上一层，连续按 **ESC** 直到提示是否保存
5. 选择 **Yes** 保存退出

> **说明**：选好之后配置会保存到项目根目录的 `sdkconfig` 文件中，下次编译不需要再选了。
> 如果你只是想编译而不改配置，直接跳过这步即可。

### 第五步：编译

```bash
idf.py build
```

首次编译大约需要 5-10 分钟，后续增量编译会快很多。

### 第六步：烧录和调试

```bash
# 烧录固件到开发板（需要用 USB 数据线连接）
idf.py flash

# 烧录并同时打开串口监视器（查看运行日志）
idf.py flash monitor

# 如果只想看日志（不重新烧录）
idf.py monitor
```

> **串口监视器快捷键**：按 `Ctrl+]` 退出 monitor。

### 快速上手（一键操作）

如果你已经安装好 ESP-IDF 5.5.2，以下命令可以一键完成环境激活 + 编译：

```bash
. ~/.espressif/v5.5.2/esp-idf/export.sh && cd xiaozhi-esp32 && idf.py build
```

## 与 MyWeatherStation 的区别

| 对比项 | MyWeatherStation | xiaozhi-esp32 (本分支) |
|---|---|---|
| 支持板子数 | 1 块（硬编码） | 几十块（Kconfig 选择） |
| 编译配置 | 不需要，直接编译 | 需要 `menuconfig` 选板子 |
| ESP-IDF 版本 | v5.4 | v5.5.2 |
| 构建系统 | CMake（简单） | CMake + Kconfig（复杂但灵活） |
| UI 框架 | LVGL（自定义布局） | LVGL（统一抽象层 + 板子适配） |
| 网络功能 | WiFi + HTTP | WiFi + WebSocket + MQTT + OTA |

## 参考资源

- [微雪 ESP32-S3-RLCD-4.2 产品页](https://www.waveshare.net/shop/ESP32-S3-RLCD-4.2.htm)
- [xiaozhi-esp32 项目](https://github.com/78/xiaozhi-esp32)
- [MyWeatherStation 原项目](../../MyWeatherStation)
- [ESP-IDF 编程指南](https://docs.espressif.com/projects/esp-idf/zh_CN/v5.5.2/)
- [LVGL 文档](https://docs.lvgl.io/)
- [Kconfig 配置系统说明](https://docs.espressif.com/projects/esp-idf/zh_CN/v5.5.2/esp32s3/api-reference/kconfig.html)
