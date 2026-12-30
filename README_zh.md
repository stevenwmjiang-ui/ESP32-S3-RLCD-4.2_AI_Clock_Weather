# 小智 AI 天气时钟 · Waveshare ESP32-S3-RLCD-4.2

（中文 | [English](README.md) | [日本語](README_ja.md)）

一台基于 **Waveshare ESP32-S3-RLCD-4.2** 的桌面 AI 终端：4.2 英寸 400×300 **反射式单色液晶屏（RLCD）**、双麦克风 + 设备端回声消除的语音链路、离线语音唤醒，把「AI 语音助手 + 天气时钟 + 室内温湿度 + 番茄钟 + 备忘录」做进一块**不需要背光、阳光下可读**的屏幕里。

本项目是 [xiaozhi-esp32](https://github.com/78/xiaozhi-esp32) 的产品化分支，只保留并维护 `waveshare-s3-rlcd-4.2` 这一款硬件；上游的通用能力（Websocket / MQTT+UDP、OPUS 流式音频、OTA、云端 MCP、自定义唤醒词与字库）全部继承可用。

---

## 一、功能总览

| 类别 | 能力 |
|---|---|
| AI 语音 | 离线唤醒「你好小智」+ BOOT 键对讲；流式 ASR → LLM → TTS；设备端 AEC 回声消除 |
| 显示 | 400×300 1-bit RLCD，LVGL 9 渲染；待机 / 对话 / 番茄钟三页面自动切换 |
| 天气 | **端侧直连 Open-Meteo**（免 API Key、免 IP 定位），显示天气状况 + 今日最低~最高温 |
| 时钟 | NTP 联网校时 + PCF85063 RTC 断电保持 + 每 24 小时自动校准 + 时间跳变保护 |
| 环境 | SHTC3 温湿度传感器，实时显示室内温度 / 湿度 |
| 电量 | ADC 采样 + EMA 滤波 + 抛物线拟合；图标分档 + 低电量弹窗与提示音 |
| 备忘 | 语音增删查改，NVS 掉电保存，`HH:MM` 定时提醒（到点播报 + 提示音 + 自动清除） |
| 番茄钟 | 1~120 分钟倒计时、暂停 / 恢复 / 停止 / 状态查询，自动切页 |
| 音乐 | **在线 MP3 流** + **TF 卡本地播放**：播放队列、自动续播、语音切歌、同名 `.lrc` 同步歌词 |
| MCP | 设备端 22 个工具，语音即可查询系统信息、刷新天气、更换城市、切页、配网、点歌 |
| 续航 | 5 分钟无活动自动进入省电（刷新 1s → 5s） |

---

## 二、三个页面

### 1. 待机页（默认页面）

```
┌──────────────────────────────────────────────┐
│ Weather  15~22°C   2026.12.30   [WiFi][电池]85%│ ← 顶栏
│                                              │
│                    18:07                     │ ← 200px 大时钟（全页唯一时间）
│                                              │
│                 24.5°C  68%                  │ ← 室内温湿度（SHTC3）
└──────────────────────────────────────────────┘
```

- 顶栏从左到右：`Weather` 标题、天气状况与温度、日期 `YYYY.MM.DD`、WiFi 图标、电池图标、电量百分比。
- 中央为 `ui_font_Clock_Big_200` 大时钟，每分钟刷新一次；顶栏不再出现重复的小时间。
- 反射屏特性：静止画面不耗电，环境越亮越清晰，无背光。

### 2. 对话页

```
┌──────────────────────────────────────────────┐
│ [WiFi]      聆听中...          [电池] 85%     │ ← 顶栏（状态文字居中）
│ 我：今天天气怎么样                            │
│ AI：深圳今天晴，15 到 22 摄氏度，              │ ← 多轮历史，约 10 行可见
│     室内 24.5°C，湿度 68%，适合开窗通风。      │
└──────────────────────────────────────────────┘
```

- 正文区高 252px（约 10 行），行距 5px，使用小智 **7415 常用汉字全字库** `font_puhui_16_4`，中文不缺字。
- **多轮累积**：按角色加前缀 `我：` / `AI：` / `系统：`，不再互相覆盖；上限 24 行 / 1000 字节，按整行裁剪（不会截出半个汉字）。
- **针对 1-bit RLCD 的刷屏优化**：RLCD 每写一次 label 等于一次全帧 SPI 推送，因此流式文本只更新缓冲，真实渲染按 **700ms** 节流，超出部分交给 1 秒节拍做「一行一步」慢速滚动，新消息自动贴底。
- **英文排版修正**：服务端下发的 `Yes,I can hear you clearly!Let's...` 会自动规范为 `Yes, I can hear you clearly! Let's ...`（标点后补空格、折叠多余空白、按单词换行）。

### 3. 番茄钟页

```
┌──────────────────────────────────────────────┐
│ 14:30 24.5°C 68%        [WiFi][电池] 85%     │
│              番茄钟 · 专注中                  │
│                   20:35                      │ ← 大号倒计时
│  ━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━      │ ← 进度条
│              共 25 分钟                       │
│  [emoji] 专注 │ 专注进行中                   │ ← AI 状态卡
└──────────────────────────────────────────────┘
```

---

## 三、按键与自动切页

| 按键 | 操作 | 功能 |
|---|---|---|
| **BOOT**（GPIO0） | 单击 | 开始 / 结束语音对话 |
| | 单击（开机阶段） | 进入配网模式 |
| **KEY**（GPIO18） | 单击 | 待机 → 对话 → 番茄钟 循环切页 |
| | 双击 | 立即刷新：NTP 校时 + 请求天气刷新 + 重绘屏幕 |
| | 长按 | 输出系统信息（当前仅串口日志，见「已知限制」） |

**对话自动切页规则**

- 进入 `连接中 / 聆听中 / 说话中`，以及 `配网 / 激活 / 致命错误` 这些需要看文字的状态 → 自动切到对话页；
- 回到 `空闲` → 自动切回待机页；
- 例外：番茄钟运行中或音乐播放中**不抢页面**；用户手动切页会取消「自动回待机」的待办，尊重手动选择。

---

## 四、端侧天气（Open-Meteo）

天气**不依赖云端 MCP 回传**，设备自己拉取，断网时沿用上一次的数据。

| 项目 | 说明 |
|---|---|
| 数据源 | `api.open-meteo.com`，免 API Key、返回未压缩 JSON、单次 HTTPS GET（不需要 zlib） |
| 定位方式 | **完全由经纬度决定**，Open-Meteo 不使用城市名定位；城市名只是界面/日志标签 |
| 默认城市 | 深圳 `22.5431, 114.0579`（`main/boards/waveshare-s3-rlcd-4.2/config.h`） |
| 自动刷新 | 每 `WEATHER_REFRESH_MIN`（默认 30）分钟一次 |
| 请求时机 | 只在「连续空闲 ≥ 5 秒」的窗口发起，失败按指数退避重试，**不占用语音链路** |
| 显示口径 | 今日**最低~最高**温（如 `15~22°C`），URL 带 `timezone` 参数避免跨 UTC 日取错区间 |
| 换城市 | 说「把天气城市改成北京」→ `self.weather.location`，坐标写入 NVS，重启仍生效 |
| 外部回写 | 仍保留 `self.weather.update`，可由云端 MCP / AI 直接写入天气文本与温度 |

> 排查提示：如果温度明显不对，先确认经纬度而不是城市名——历史上就出现过「标签写深圳、坐标是苏州」导致显示 7°C 而实测 14°C 的情况。

## 五、时间与 RTC

- **NTP**：默认 `ntp.aliyun.com`（`secret_config.h` 中 `NTP_SERVER`），联网后自动同步；最多 5 次指数退避重试，之后回退使用 RTC 时间。
- **RTC**：PCF85063 断电保持，NTP 成功后写回 RTC；每 24 小时重新校准一次。
- **时区**：`TIMEZONE_STRING`（默认 `CST-8`）。`tm_isdst` 显式置 0（中国无夏令时），避免栈上垃圾值进入 `mktime()`。
- **时间跳变保护**：系统 epoch 相对上次有效值偏差超过 2 小时时，从 RTC 恢复并打印告警。

## 六、电量与省电

- 采样：ADC1_CH3（GPIO4），10 次平均 + EMA（α=0.1）+ 抛物线拟合电压→百分比。
- 图标分档：`<20%` 空框、`20~59%` 半格、`≥60%` 满格；百分比文字与图标同步，切页后 1 秒内即为真实值。
- 低电量：放电且 `<20%` 弹出「电量低，请尽快充电」并播一次提示音，回升到 `≥25%` 自动收起（避免 19/20% 抖动闪烁）。
- 省电：5 分钟无按键、无对话 → 后台刷新从 1 秒降到 5 秒；任何按键或状态变化都会唤醒。

## 七、备忘录

- 语音：「提醒我下午 3 点开会」「记住买牛奶」「第一条做完了」「看看备忘」「清空备忘」。
- 存储：NVS 命名空间 `memo`，JSON 数组 `[{"t":"15:00","c":"开会"}, ...]`，上限 10 条。
- 定时提醒：`t` 必须是严格 `HH:MM`（24 小时制）才会触发；到点 `Alert` 播报 + 提示音 + 自动删除该条。
- 相对时间（「5 分钟后」）由大模型换算成 `HH:MM` 后再调用工具，设备端不接受自然语言时间。

## 八、番茄钟

- 语音：「开始番茄钟」「专注 45 分钟」「暂停番茄钟」「继续番茄钟」「停止番茄钟」「还剩多少时间」。
- 时长 1~120 分钟，倒计时 + 进度条 + 状态文字，启动即自动切到番茄钟页。
- **白噪音依赖 MicroSD 卡**（`/sdcard/white-noise/*.mp3`，SDMMC：CLK=GPIO38 / CMD=GPIO21 / D0=GPIO39）。当前样机**未插卡**，因此白噪音与本地 MP3 播放属于「硬件预留、方案待定」，详见「已知限制」。

## 九、音乐播放（在线流 + TF 卡）

设备端**不做搜索**：搜索由云端（xiaozhi.me Agent / 自建 server）完成，设备只负责播放与控制。

### 两条播放通路，共用同一套队列

| 通路 | 来源 | 说明 |
|---|---|---|
| 在线流 | `https` MP3 直链 | 云端搜到后下发；边下边播，容忍网络空读 |
| TF 卡 | `/sdcard/music/*.mp3` | 本地文件，不受网络影响，读到文件尾即播完 |

两条路由同一个 `MusicStream` 抽象承载，因此**队列、自动续播、切歌、状态查询、界面显示完全一致**。

### 语音怎么用

- 「播放卡里的音乐」「放本地音乐」「播放晴天」 → 设备扫描 TF 卡、按关键词匹配、建队列播放
- 「播放周杰伦的晴天」 → 云端搜索后调用 `self.music.playlist` / `play_url`
- 「下一首」「上一首」「这是什么歌」「还剩多久」「停止播放」 → 对应 `next / prev / status / stop`

### 界面（对话页覆盖层）

播放时对话页被临时借给音乐：顶栏显示 `♪ [2/3] 歌名 - 歌手`，正文区显示三行歌词（当前句顶格、上下句缩进）。停止或播完后自动还原聊天内容并返回待机大时钟。

**不显示进度条**：RLCD 一次 label 写入等于一次全帧 SPI 推送，逐秒刷新进度会让屏幕持续闪烁并抢占 CPU；进度改由语音查询。

### TF 卡准备要求

| 要求 | 说明 |
|---|---|
| 文件系统 | **FAT32**（exFAT / NTFS 不支持；64GB 卡常默认 exFAT，需强制格式化为 FAT32） |
| 目录 | 所有 mp3 **平铺在同一个目录**，推荐 `/sdcard/music/`（依次回退 `Music` / `MUSIC` / 根目录）。**当前不支持子目录递归** |
| 文件名 | `歌手 - 歌名.mp3`（也接受 `01 - 歌手 - 歌名.mp3`、`歌名.mp3`）；中文文件名已支持 |
| 格式 | 仅 **MP3**（解码器固定 `ESP_AUDIO_SIMPLE_DEC_TYPE_MP3`），flac / m4a / aac / wav 不支持 |
| 歌词 | 同目录同名 `.lrc` 自动配对，**必须是 UTF-8 编码**（GBK 会被跳过并打日志，音频不受影响） |
| 数量 | 索引上限 **100 首**，按文件名排序截断；超出部分不会被索引（详见「已知限制」） |

### 一个必须知道的坑：播放期间 WiFi 不能进省电档

播放期间会把 WiFi 强制设为高性能（`PS_NONE`），**本地文件也不例外**。曾按"本地文件不联网"跳过这一步，结果 WiFi 停在 `MAX_MODEM`，modem 省电窗口周期性打断 PSRAM/flash 访问，而 esp-sr 的唤醒推理正好依赖这些内存 —— 表现为**播放音乐时唤醒词完全失灵**（真机日志 56 秒零触发），只能按键交互。

## 十、设备端 MCP 工具（22 个）

| 工具 | 作用 | 主要参数 |
|---|---|---|
| `self.system.info` | 查询 CPU / 运行时长 / SRAM / PSRAM / 电量 / WiFi | — |
| `self.weather.update` | 由 AI 侧写入天气数据 | `city` `text` `temp` `update_time?` |
| `self.weather.location` | 更换天气定位并持久化 | `city` `latitude` `longitude` |
| `self.disp.network` | 重新进入配网模式 | — |
| `self.disp.switch` | 语音切页 | `mode`: `toggle`/`music`/`weather`/`pomodoro` |
| `self.pomodoro.start` | 启动番茄钟 | `minutes`(1-120) `white_noise` |
| `self.pomodoro.pause` | 暂停 / 恢复 | — |
| `self.pomodoro.status` | 查询剩余时间与状态 | — |
| `self.pomodoro.stop` | 停止并返回待机页 | — |
| `self.memo.add` | 新增备忘 | `content` `time?`(HH:MM) |
| `self.memo.list` | 列出全部备忘 | — |
| `self.memo.done` | 完成 / 删除某条 | `index`(1-10) |
| `self.memo.clear` | 清空全部备忘 | — |
| `self.music.playlist` | **云端下发多首建队列**（点播主路径） | `tracks`(JSON 数组) `start_index` |
| `self.music.play_url` | 播放单曲在线 MP3 直链 | `url` `title` `artist` `lyric` `lyric_url` |
| `self.music.next` / `prev` | 队列内切歌 | — |
| `self.music.status` | 当前曲目 / 队列位置 / 进度 / 总时长 | — |
| `self.music.stop` | 停止播放并清空队列 | — |
| `self.sd_music.list` | 列出 TF 卡曲库 | — |
| `self.sd_music.play` | 播放卡内歌曲（关键词匹配） | `keyword` `limit`(1-20) |
| `self.sd_music.rescan` | 换卡 / 加歌后重新挂载扫描 | — |

> 另有上游通用工具：`self.get_device_status`、`self.audio_speaker.set_volume`、`self.screen.*`、`self.reboot` 等。
> `self.music.search`（设备端自带搜索）默认**不注册**：实测国内网络下 archive.org 等免费音源不可达，注册它反而会把模型从可用的 `playlist/play_url` 引向死路；需要时用 `-DMUSIC_ENABLE_DEVICE_SEARCH` 打开。

工具协议与实现方式见上游文档：[MCP 交互流程](docs/mcp-protocol.md)、[MCP 用法](docs/mcp-usage.md)。

---

## 十一、硬件规格

| 模块 | 器件 / 参数 |
|---|---|
| 主控 | ESP32-S3-WROOM-1-N16R8（双核 LX7 @240MHz，16MB Flash + 8MB PSRAM） |
| 显示 | 4.2 英寸 RLCD，400×300，1-bit 单色（黑/白），SPI @40MHz，无背光 |
| 屏接口 | MOSI=GPIO12，SCK=GPIO11，DC=GPIO5，CS=GPIO40，RST=GPIO41，TE=GPIO6 |
| 音频 | ES8311（DAC）+ ES7210（4 通道 ADC，双麦 + 回声参考）+ MAX98357A 功放，24kHz，PA=GPIO46 |
| I2S | MCLK=16，WS=45，BCLK=9，DOUT=8，DIN=10 |
| I2C | I2C0：SDA=13，SCL=14（挂 ES8311 / ES7210 / SHTC3 / PCF85063） |
| 环境 | SHTC3 温湿度（±0.2°C / ±2%RH） |
| 时钟 | PCF85063 RTC，纽扣电池备份 |
| 电源 | USB-C 充电 + 锂电池，ADC1_CH3（GPIO4）电量检测，3:1 分压 |
| 存储 | MicroSD 卡槽（SDMMC 1-bit：CLK=38 / CMD=21 / D0=39，挂载 `/sdcard`，**需 FAT32**） |
| 按键 | BOOT=GPIO0，KEY=GPIO18 |

## 十二、快速开始

### 1. 环境

- ESP-IDF **v5.5.2**（`sdkconfig` 已按该版本生成）
- macOS / Linux 均可；本项目使用 Google C++ 代码风格

```bash
source $HOME/esp/v5.5.2/esp-idf/export.sh
```

### 2. 配置

板型已钉在 `sdkconfig` 中（`CONFIG_BOARD_TYPE_WAVESHARE_S3_RLCD_4_2=y`），无需手动选择。

天气 / NTP / 时区等非敏感参数在 `main/boards/waveshare-s3-rlcd-4.2/config.h`；
如需自定义 API Key 等敏感项，复制模板：

```bash
cp main/boards/waveshare-s3-rlcd-4.2/secret_config.h.example \
   main/boards/waveshare-s3-rlcd-4.2/secret_config.h
```

### 3. 编译与烧录

```bash
idf.py build                 # 零 warning（工程启用 -Wall -Wextra -Werror=all）
idf.py -p /dev/tty.usbmodemXXXX flash monitor
```

### 4. 配网

1. 开机阶段单击 BOOT（或说「重新配网」触发 `self.disp.network`）；
2. 手机连接热点 `Xiaozhi-XXXX`，浏览器打开 `http://192.168.4.1` 填入 WiFi 信息；
   或使用 **EspBlufi** App 走蓝牙配网（两种方式的 menuconfig 开关互斥）。

## 十三、代码结构

```
main/boards/waveshare-s3-rlcd-4.2/
├── waveshare-s3-rlcd-4.2.cc   板级入口：引脚/按键/13 个 MCP 工具/电量 ADC
├── custom_lcd_display.h/.cc   显示核心：LVGL 初始化、RGB565→1-bit flush、
│                              对话缓冲与节流、页面切换、AI 消息适配
├── weather_ui.cc              待机页（大时钟）+ 基类占位控件
├── music_ui.cc                对话页（顶栏状态 + 多轮正文滚动区）
├── pomodoro_ui.cc             番茄钟页
├── rlcd_driver.h/.cc          RLCD 硬件驱动：SPI、像素 LUT、初始化命令、对比度
├── data_update_task.cc        后台 1s 任务：NTP、天气、温湿度、电量、WiFi、
│                              设备状态、对话自动切页、备忘闹钟、省电
├── managers/
│   ├── weather_manager.*      Open-Meteo 拉取 + NVS 定位持久化 + 外部回写
│   ├── sensor_manager.*       SHTC3 温湿度、PCF85063 RTC、NTP 同步
│   ├── pomodoro_manager.*     番茄钟状态机 + 白噪音播放
│   ├── sdcard_manager.*       SDMMC 挂载 /sdcard、目录扫描、开机后重挂载
│   └── sd_music_library.*     TF 卡曲库：扫描、歌手/歌名解析、关键词搜索
├── assets/fonts|icons/        16/24/48/64/200px 字体与 WiFi/电池图标
└── config.h / config.json     引脚、天气城市与刷新间隔、CI 构建参数
```

显示链路：LVGL 9（`esp_lvgl_port`，50ms 节拍）→ RGB565 画布 → 阈值 `0x7FFF` 二值化 → 1-bit 帧缓冲（15000 字节）→ 全帧 SPI 推送。

## 十四、已知限制与待定项

| 项目 | 现状 |
|---|---|
| **TF 卡曲库上限 100 首** | 扫描按文件名排序后截断，超出部分不会被索引（受内部 RAM 限制：空闲 SRAM 仅约 60KB，每条曲目约 250~300 字节）。要覆盖整卡需改为"目录即分类"或"PC 预生成 index.json"，尚未实施 |
| **TF 卡不支持子目录** | 只扫描单个目录（`/sdcard/music` → `Music` → `MUSIC` → 根目录，先命中者生效），不递归。建子目录会导致一首都找不到 |
| **`.lrc` 必须 UTF-8** | 国内下载的歌词常是 GBK；设备会做 UTF-8 校验，不合格则跳过歌词（音频不受影响） |
| **长按 KEY 系统信息** | 已修复：显示在对话页正文区，15 秒后自动返回待机页 |
| **深度睡眠** | 未实现，仅有「降低刷新率」的软省电 |
| **表情图标** | 对话页为给正文多留 4 行空间已移除表情；番茄钟页仍保留 |
| **充电状态检测** | 当前 ADC 方案无法区分充电/放电，充电图标暂不会触发 |
| **设备端音乐搜索** | 未启用（见上一章说明）。在线播放依赖云端给出国内可达的 mp3 直链 |

## 十五、更多文档

- [自定义开发板指南](docs/custom-board.md)
- [MCP 协议交互流程](docs/mcp-protocol.md) / [MCP 用法](docs/mcp-usage.md)
- [Websocket 协议](docs/websocket.md) / [MQTT+UDP 协议](docs/mqtt-udp.md)
- [BluFi 配网](docs/blufi.md) / [代码风格](docs/code_style.md)
- 板级实现细节见 [main/boards/waveshare-s3-rlcd-4.2/README.md](main/boards/waveshare-s3-rlcd-4.2/README.md)

## 十六、许可与致谢

- 固件基于 [78/xiaozhi-esp32](https://github.com/78/xiaozhi-esp32)（MIT），感谢虾哥与社区。
- 硬件资料参考 [Waveshare ESP32-S3-RLCD-4.2 Wiki](https://www.waveshare.com/wiki/ESP32-S3-RLCD-4.2)。
- 天气数据由 [Open-Meteo](https://open-meteo.com/) 提供（非商业使用免费）。
- AI 能力默认接入 [xiaozhi.me](https://xiaozhi.me) 官方服务器，可在控制台自定义角色、模型与云端 MCP。


