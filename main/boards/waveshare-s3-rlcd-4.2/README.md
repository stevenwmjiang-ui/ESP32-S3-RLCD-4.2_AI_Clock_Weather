# Waveshare ESP32-S3-RLCD-4.2 板级实现说明

本文是 `main/boards/waveshare-s3-rlcd-4.2/` 的**实现与维护文档**，记录显示子系统、后台刷新任务、天气链路和 MCP 工具的落地细节与踩坑点。

产品层面的功能介绍见仓库根目录：[README_zh.md](../../../README_zh.md) / [README.md](../../../README.md)。

---

## 一、文件职责

| 文件 | 职责 |
|---|---|
| `waveshare-s3-rlcd-4.2.cc` | 板级入口：I2C / 传感器 / SD 卡 / 按键初始化，13 个 MCP 工具，ADC 电量算法，`DECLARE_BOARD(CustomBoard)` |
| `custom_lcd_display.h/.cc` | 显示核心类：LVGL 初始化、`Lvgl_flush_cb`、AI 消息适配（缓冲+节流+滚动）、页面切换、基类占位控件、备忘录渲染 |
| `weather_ui.cc` | 待机页（大时钟）控件创建 + `SetupBasePlaceholders()` |
| `music_ui.cc` | 对话页（顶栏状态 + 正文滚动区）控件创建 |
| `pomodoro_ui.cc` | 番茄钟页控件创建 |
| `rlcd_driver.h/.cc` | 面板驱动：SPI 总线、1-bit 帧缓冲、像素映射 LUT、初始化命令序列、VCOM 对比度 |
| `data_update_task.cc` | 后台任务（1s / 省电 5s）：NTP、天气、温湿度、电量、WiFi 图标、设备状态、对话自动切页、备忘闹钟、省电判定 |
| `managers/weather_manager.*` | Open-Meteo 拉取、WMO 天气码中文化、NVS 定位持久化、外部回写 |
| `managers/sensor_manager.*` | SHTC3 温湿度、PCF85063 RTC 读写、NTP 同步、时区设置 |
| `managers/pomodoro_manager.*` | 番茄钟状态机与白噪音播放（依赖 SD） |
| `managers/sdcard_manager.*` | SDMMC 1-bit 挂载 `/sdcard`、目录扫描 |
| `assets/fonts`、`assets/icons` | 16/24/48/64/200px 字体、WiFi 与电池图标（RGB565 `lv_image_dsc_t`） |
| `config.h` | 引脚、屏幕尺寸、**默认天气经纬度与刷新间隔** |

## 二、显示子系统

### 1. 构造顺序（`CustomLcdDisplay::CustomLcdDisplay`）

1. `new RlcdDriver(...)` → SPI 总线 + `esp_lcd_panel_io_spi` + 复位脚 + 1-bit 帧缓冲 + 像素 LUT；
2. `lv_init()` → `lvgl_port_init()`（`task_priority=2`，`timer_period_ms=50`）；
3. 创建 RGB565 画布缓冲（PSRAM，`LV_DISPLAY_RENDER_MODE_PARTIAL`）并挂 `Lvgl_flush_cb`；
4. `rlcd_->RLCD_Init()` 发送面板初始化命令序列；
5. `SetupWeatherUI()` → `SetupMusicUI()` → `SetupPomodoroUI()`；
6. `setup_ui_called_ = true`（否则基类 `SetStatus/ShowNotification` 会误判"UI 未就绪"）；
7. `ApplyDisplayMode()` 显示默认页；
8. `LoadMemoFromNvs()`。

### 2. RLCD 驱动要点

- 面板 400×300 **1-bit**，帧缓冲 `400*300/8 = 15000` 字节，放 PSRAM。
- 像素映射用两张 LUT（`PixelIndexLUT` / `PixelBitLUT`），横屏模式下 Y 轴取反并按 4 像素一组打包；`RLCD_SetPixel()` 只做查表 + 位操作。
- `RLCD_Display()` 设置列/行窗口（`0x2A`/`0x2B`）后用 `0x2C` 一次性推 15000 字节，SPI 时钟 40MHz。
- `SetContrast()` 写 `0xC0`（VCOM）。实测 `0x11` 为最佳默认值，`<0x0C` 或 `>0x16` 都会变淡，可用范围 `0x0D~0x15`。

### 3. 刷新链路与"为什么必须节流"

```
LVGL 9 (esp_lvgl_port, 50ms tick)
   └─ 脏区 flush 回调 Lvgl_flush_cb
        ├─ 逐像素：RGB565 < 0x7FFF ? 黑 : 白   → 写入 1-bit 帧缓冲
        └─ RLCD_Display()                     → 全帧 SPI 推送（15000B）
```

关键事实：**一次 label 写入 ≈ 一次全帧 SPI 推送**。流式逐字刷新会把屏幕刷爆并与音频线程抢 CPU，因此：

- 对话文本先进 `chat_history_` 缓冲，真实渲染按 `kChatRenderMinMs = 700ms` 节流；
- 剩余内容交给 DataUpdateTask 的 1 秒节拍，按 `kChatScrollStepPx = 25px`（1 行）步进滚动；
- 天气/温湿度/电量/WiFi 全部"值变化才写"，并按各自周期（见下）降频。

### 4. 基类占位控件（`SetupBasePlaceholders()`，必须保留）

`LvglDisplay::SetStatus()` / `ShowNotification()` 在 `status_label_` / `notification_label_` 为 `nullptr` 时**直接 return**，`low_battery_popup_` 为空则低电量弹窗永远弹不出来。因此创建一组 1×1 + `HIDDEN` 的占位控件：`container_`、`network_label_`、`battery_label_`、`status_label_`、`notification_label_`、`mute_label_`、`emoji_label_`、`emoji_image_`、`low_battery_popup_` + `low_battery_label_`。

### 5. 三条禁忌（都是历史 bug）

1. **创建后不得再把控件指针置 NULL**（例如 `wifi_icon_img_ = NULL;`）——所有更新点都是 `if (ptr)` 判空，置空等于静默失效。
2. **不要把基类的 `status_bar_` 指向自绘顶栏容器**——基类分支给它加 `HIDDEN` 会让整条顶栏凭空消失。
3. **不要在持有 `DisplayLockGuard` 时发 HTTP 请求**——`esp_http_client_perform()` 可能阻塞十秒级，会把语音链路和 LVGL 一起卡死。天气请求统一放在锁外，锁内只做 `lv_label_set_text`。

> 补充：`esp_lvgl_port` 的 `lvgl_mux` 是**递归互斥锁**（`xSemaphoreCreateRecursiveMutex`），同任务嵌套加锁不会死锁；但嵌套仍然增加锁持有时间，代码里优先使用"已持锁"的无锁内部版本（如 `ApplyDisplayMode()`、`RefreshMemoDisplayInternal()`）。

---

## 三、页面 ↔ 控件成员映射

| 成员 | 所在页 | 写入者 | 频率 |
|---|---|---|---|
| `time_label_` | 待机 | DataUpdateTask | 每分钟 |
| `day_label_` | 待机 | DataUpdateTask（`strftime("%Y.%m.%d")`） | 每分钟 |
| `weather_label_` | 待机 | DataUpdateTask（`"<天气> <最低>~<最高>°C"`） | 变化时（≤5s） |
| `sensor_label_` | 待机 | DataUpdateTask（SHTC3） | 温变 >0.2°C 或湿变 >1% |
| `wifi_icon_img_` / `battery_icon_img_` / `battery_pct_label_` | 待机 | DataUpdateTask | 状态变化时 |
| `music_state_label_` | 对话 | DataUpdateTask（"聆听中..."/"说话中..."/"待命"） | 设备状态变化时 |
| `music_chat_status_label_` + `music_chat_scroll_` | 对话 | `SetChatMessage` → `chat_history_` → 节流渲染 | 700ms 节流 + 1 行/秒滚动 |
| `music_wifi_icon_img_` / `music_battery_icon_img_` / `music_battery_pct_label_` | 对话 | DataUpdateTask | 状态变化时 |
| `pomo_*` | 番茄钟 | DataUpdateTask + `UpdatePomodoroDisplay()` | 每秒（运行时） |
| `chat_status_label_` / `emotion_label_` / `memo_list_label_` / `date_num_label_` | **当前页面未创建** | 保留成员与判空分支，兼容旧布局 | — |

> 待机页刻意做成极简大时钟：不放 AI 卡片、备忘卡片和表情。需要看对话时由"对话自动切页"把用户带到对话页。

## 四、DataUpdateTask 节拍

单任务栈 8KB、优先级 2（低于音频链路）。每轮先取 `DeviceState`，再按下面顺序执行：

| 步骤 | 条件 / 周期 |
|---|---|
| NTP 同步 | 首次未同步或距上次 >24h，且**连续 idle ≥ 5s**；失败指数退避 1→16s，最多 5 次 |
| 时间跳变保护 | epoch 相对上次有效值偏差 >2h → 从 RTC 恢复 |
| 时钟 / 日期 | 分钟变化时写 `time_label_` / `day_label_` |
| 备忘闹钟 | 分钟变化且已同步时间 → 读 NVS 比对 `HH:MM`，命中则 `Alert()` + 提示音 + 删除该条（**在锁外执行**） |
| 天气 | 每 `WEATHER_REFRESH_MIN` 分钟，或 MCP `requestRefresh()`；只在连续 idle ≥5s 的窗口发请求 |
| 温湿度 / 电量 / WiFi 图标 | 对话期间降频到 5s；电量 ADC 采样本身 10s 一次 |
| 设备状态文案 + 自动切页 | 状态跳变边沿 |
| 省电 | 5 分钟无活动 → 循环延时 1s → 5s |

**去抖缓存是成员变量而不是函数内 `static`**：`shown_battery_level_` / `shown_battery_icon_` / `shown_wifi_state_` / `shown_weather_text_` / `last_min_`。`ApplyDisplayMode()` 在切页时统一置脏，否则新页面会永远停在 `--%`、空电池框这类占位值（这是历史上"切页后电量不动"的根因）。

## 五、天气实现（Open-Meteo）

```
GET https://api.open-meteo.com/v1/forecast
      ?latitude=<lat>&longitude=<lon>
      &current_weather=true
      &daily=temperature_2m_min,temperature_2m_max
      &forecast_days=1&timezone=Asia/Shanghai
```

- 选它的原因：**免 API Key、不需要 IP 定位、响应不压缩（不需要 zlib）、单请求**；配合 `esp_crt_bundle_attach` 做 TLS 校验。
- `timezone` 参数是必须的：不带时 `forecast_days=1` 取的是 UTC 日，会把昨天和今天的温度混在一起。
- 显示口径优先"今日最低~最高"（`14~19`），拿不到 `daily` 时退回当前温度；全程 `RoundCelsius()` 取整后用 `%d`，**不依赖 `%f`**（工程开启 `CONFIG_NEWLIB_NANO_FORMAT=y`，`%f` 行为受限）。
- 天气描述由 `openMeteoWeatherText()` 把 WMO weathercode 映射成中文（晴/多云/小雨/雷阵雨/雪…）。
- 经纬度是**字符串**存 NVS（命名空间 `weather`，键 `city` / `lat` / `lon`），首次运行回落到 `config.h` 的 `WEATHER_LAT_STR` / `WEATHER_LON_STR`（默认深圳）。
- ⚠️ Open-Meteo 不用城市名定位，`city` 只是标签。改城市必须同时改经纬度（用 `self.weather.location`）。
- MCP 工具里**不直接发请求**，只调用 `requestRefresh()` 置标志，由 DataUpdateTask 在 idle 窗口执行。
- 仍保留 `updateFromExternal()`：云端 AI 查好天气后可直接回写 `city/text/temp`。

## 六、时间与 RTC

- `setenv("TZ", TIMEZONE_STRING, 1); tzset();` 只做一次（任务启动时），避免每秒调用的开销。
- `getRtcTime()` 读 PCF85063 的 BCD 寄存器；调用方**必须零初始化 `struct tm`**，且 `getRtcTime()` 内部显式 `tm_isdst = 0`（中国无夏令时）。未初始化值进 `mktime()` 属于未定义行为。
- `syncNtpTime()` 成功后把**本地时间**写回 RTC（断电后仍是本地时间基准，启动时再用同一时区 `mktime()` 还原，语义自洽）。
- 已知遗留：RTC 采用"本地时间"存储，如果 RTC 被外部工具写成 UTC 值，会出现稳定 +8 小时偏差；相关加固（统一存 UTC / 读时判 VBSD 停表标志）尚未做，属于待定项。

## 七、对话缓冲与滚动

```cpp
kChatRenderMinMs = 700;    // 两次真实渲染的最小间隔
kChatMaxChars    = 1000;   // 历史总字节上限（按整行裁剪）
kChatMaxLines    = 24;     // 历史最大行数
kChatMaxMsgChars = 300;    // 单条消息最大字符数（UTF-8 边界安全截断）
kChatScrollStepPx= 25;     // 慢速滚动步长 = 1 行（line_height 20 + line_space 5）
```

- `SetChatMessage(role, content)` 流程：`NormalizeChatText()` → 角色前缀（`我：` / `AI：` / `系统：`）→ `Utf8Truncate()` → 追加进 `chat_history_` → 超限时**从最旧整行丢弃** → 置 `chat_dirty_`。
- `NormalizeChatText()` 解决服务端文本的排版问题：折叠连续空白与 `\r\n`、去首尾空白；英文标点 `, ; : ! ? .` 后若紧跟 ASCII 字母则补一个空格（中文多字节之间不补、`3.5` 不拆）。
- `RenderChatHistory(jump_to_bottom)` 受 700ms 节流；`StepChatScroll()` 在内容超出可视高度时按 1 行步进，让长回答能自己"走"完。
- 待机页的 `chat_status_label_` 分支保留（含超长内容动画滚动），但当前布局未创建该控件，走判空跳过。

---

## 八、MCP 工具实现要点

| 工具 | 注意点 |
|---|---|
| `self.system.info` | 纯读，返回自然语言串供 TTS 播报 |
| `self.weather.update` | 只写缓存 + 置脏，不发网络请求 |
| `self.weather.location` | 校验经纬度字符串范围后写 NVS(`weather`)，失败不改动原配置 |
| `self.disp.switch` | `toggle` / `weather` / `music` / `pomodoro`；会先 `NotifyUserActivity()` |
| `self.disp.network` | 调 `EnterWifiConfigMode()` |
| `self.pomodoro.start` | 参数是 `minutes`(1-120) 与 `white_noise`(bool)；**没有** `focus_min/break_min`。成功即 `SwitchToPomodoroPage()` |
| `self.pomodoro.pause/stop/status` | 单例 `PomodoroManager`，`stop` 会切回待机页 |
| `self.memo.add/list/done/clear` | `time` 必须是严格 `HH:MM`（`IsValidMemoTimeLabel` 校验），否则直接返回错误提示；上限 10 条；写完调用 `RefreshMemoDisplay()` |

工具描述（description 字符串）会原样交给大模型，**写法直接影响调用成功率**：都保留了"用户可能怎么说"的示例句与参数枚举，改动时请保持这个格式。

## 九、按键

| 按键 | 回调 | 行为 |
|---|---|---|
| BOOT (GPIO0) | `OnClick` | 开机阶段 → `EnterWifiConfigMode()`；其余 → `Application::ToggleChatState()` |
| KEY (GPIO18) | `OnClick` | `NotifyUserActivity()` + `CycleDisplayMode()`（待机→对话→番茄钟） |
| | `OnDoubleClick` | `RefreshAllData()`：NTP 同步 + 请求天气刷新 + 屏幕提示 |
| | `OnLongPress` | `ShowSystemInfo()`：目标控件 `GetChatStatusLabel()` 当前未创建，因此只输出串口日志 |

## 十、NVS 键

| 命名空间 | 键 | 内容 |
|---|---|---|
| `nvs.net80211` | — | WiFi 凭据（上游配网模块写入） |
| `memo` | `items` | JSON 数组 `[{"t":"15:00","c":"开会"}, ...]`，上限 10 条 |
| `weather` | `city` / `lat` / `lon` | 天气定位（字符串经纬度），重启仍生效 |
| `settings` | 各工具自用键 | 音量、服务器等（上游） |

## 十一、构建配置

- 板型已在 `sdkconfig` 中钉住：`CONFIG_BOARD_TYPE_WAVESHARE_S3_RLCD_4_2=y`（`main/Kconfig.projbuild` 第 320 行）。
- `config.json`（CI 用）：`target=esp32s3`，附加 `CONFIG_USE_DEVICE_AEC=y`、`CONFIG_USE_WECHAT_MESSAGE_STYLE=n`。
- 其他关键项：`CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y`、`CONFIG_LANGUAGE_ZH_CN=y`、`CONFIG_USE_AFE_WAKE_WORD=y`、`CONFIG_USE_AUDIO_PROCESSOR=y`、`CONFIG_NEWLIB_NANO_FORMAT=y`、`CONFIG_OTA_URL=https://api.tenclass.net/xiaozhi/ota/`。
- 编译参数含 `-Wall -Wextra -Werror=all`：**未使用的局部变量会直接编译失败**（`-Wno-unused-parameter` 已开，形参可留空）。`LV_FONT_DECLARE` / `LV_IMAGE_DECLARE` 未使用不会报警，可按需保留。
- 产物：`build/xiaozhi.bin` 约 4.8MB，app 分区剩余约 8%；另有 `build/generated_assets.bin`（字体/表情资源）烧在 `0xa00000`。

```bash
source $HOME/esp/v5.5.2/esp-idf/export.sh
idf.py build
idf.py -p /dev/tty.usbmodemXXXX flash monitor
```

## 十二、故障排查

**屏幕全无显示**
1. 看串口是否有 `初始化 RLCD 屏幕` 与三页创建日志（构造函数末尾会打印三页指针）；
2. 确认 SPI 引脚（MOSI=12 / SCK=11 / DC=5 / CS=40 / RST=41）；
3. 检查是否有控件在创建后又被置 `NULL`；
4. 反射屏无背光——环境全黑时看起来像"没显示"，打光确认。

**日期 / 星期不对**
- 现在只有一个写入者（DataUpdateTask 每分钟 `strftime`）。若仍不对，先确认 NTP 是否成功（日志 `NTP 同步成功`）；
- 不要再往 UI 文件里加 `lv_timer` 写同一个 label——双写者会互相覆盖并造成抖动。

**电量一直是 `--%` 或图标不变**
1. 确认 `battery_pct_label_` / `music_battery_pct_label_` 真的被创建（不是 nullptr）；
2. 确认切页时 `ApplyDisplayMode()` 把 `shown_*` 置了脏；
3. ADC 读数可用 `self.system.info` 语音查询对比。

**天气不更新**
1. 日志找 `Open-Meteo 拉取天气` / `Open-Meteo 天气更新成功`；
2. 请求只在连续 idle ≥5s 时发出——正在对话时不会刷新；
3. 温度不对先查经纬度（NVS `weather` 或 `config.h`），不要看城市名；
4. 首次失败会指数退避，双击 KEY 可立即重试。

**对话页不出现 / 不回到待机**
- 自动切页在设备状态**跳变边沿**触发；番茄钟运行中或音乐播放时刻意不抢页面；
- 手动按 KEY 切页会取消"自动回待机"的待办，这是设计行为。

**备忘不提醒**
- `time` 必须是 `HH:MM`；确认系统时间已同步；日志关键字 `触发备忘闹钟`。

## 十三、待定与后续

| 项 | 说明 |
|---|---|
| 本地 MP3 / 白噪音 | 代码链路（SDMMC 挂载 → 目录扫描 → 播放）已存在，但样机无 MicroSD 卡，且"SD 本地文件 vs 网络流"方案未定案，暂不列入产品能力 |
| RTC 时区语义 | 计划统一为存 UTC，并在读取时判定 PCF85063 的 VBSD/OF 停表标志 |
| 屏幕系统信息 / 备忘卡片 | 视待机页最终形态决定是否恢复 |
| 渲染性能 | 脏矩形窗口化重传（只推变化区域）、像素 LUT 线性化或搬入 SRAM，可显著降低单次刷新耗时 |
| 深度睡眠 | 未实现 |

---

**最后更新：** 2026-12-30


