# XiaoZhi AI Weather Clock · Waveshare ESP32-S3-RLCD-4.2

([中文](README_zh.md) | English | [日本語](README_ja.md))

A desktop AI terminal built on the **Waveshare ESP32-S3-RLCD-4.2**: a 4.2" 400×300 **reflective monochrome LCD (RLCD)**, a dual-microphone voice chain with device-side echo cancellation, and offline wake-word detection. It combines an AI voice assistant, a weather clock, indoor temperature/humidity, a Pomodoro timer and a memo list in a display that needs **no backlight and stays readable in sunlight**.

This is a product-focused fork of [xiaozhi-esp32](https://github.com/78/xiaozhi-esp32) that maintains a single board target, `waveshare-s3-rlcd-4.2`. All upstream capabilities (Websocket / MQTT+UDP, OPUS streaming audio, OTA, cloud MCP, custom wake words and fonts) are inherited.

---

## 1. Feature overview

| Area | Capability |
|---|---|
| AI voice | Offline wake word ("ni hao xiao zhi") plus push-to-talk on the BOOT button; streaming ASR → LLM → TTS; device-side AEC |
| Display | 400×300 1-bit RLCD rendered with LVGL 9; three pages (standby / conversation / Pomodoro) with automatic switching |
| Weather | **On-device Open-Meteo client** (no API key, no IP geolocation); shows condition plus today's low~high temperature |
| Time | NTP sync + PCF85063 RTC backup + recalibration every 24 h + time-jump protection |
| Environment | SHTC3 temperature/humidity sensor, live indoor reading |
| Battery | ADC sampling + EMA filter + parabolic voltage→percentage curve; icon tiers, low-battery popup and alert sound |
| Memo | Voice CRUD, persisted in NVS, `HH:MM` reminders (spoken alert + sound + auto-remove) |
| Pomodoro | 1–120 min countdown, pause/resume/stop/status, auto page switch |
| Music | **Online MP3 streaming** + **TF-card local playback**: queue, auto-advance, voice skipping, sibling `.lrc` synced lyrics |
| MCP | 22 device-side tools: system info, weather refresh, city change, page switch, re-provisioning, Pomodoro, memos, music |
| Power | Idle for 5 min drops the refresh rate from 1 s to 5 s |

---

## 2. The three pages

### Standby page (default)

```
┌──────────────────────────────────────────────┐
│ Weather  15~22°C   2026.12.30   [WiFi][bat]85%│ ← top bar
│                                              │
│                    18:07                     │ ← 200 px clock (only time shown)
│                                              │
│                 24.5°C  68%                  │ ← indoor temp/humidity (SHTC3)
└──────────────────────────────────────────────┘
```

Top bar, left to right: `Weather` caption, condition and temperature, `YYYY.MM.DD` date, WiFi icon, battery icon, battery percentage. The 200 px clock in the middle is the only time display and updates once per minute.

### Conversation page

```
┌──────────────────────────────────────────────┐
│ [WiFi]      Listening...       [bat] 85%     │ ← top bar (status centered)
│ Me: what's the weather today                 │
│ AI: Sunny in Shenzhen, 15 to 22 °C,          │ ← multi-turn history, ~10 lines
│     indoor 24.5 °C, humidity 68%.            │
└──────────────────────────────────────────────┘
```

- Body area is 252 px tall (about 10 lines) with 5 px line spacing, rendered with `font_puhui_16_4` — the full 7415-glyph CJK font, so Chinese never drops characters.
- **Multi-turn buffer**: each line is prefixed by role (`Me:` / `AI:` / `System:`) instead of overwriting the previous message; capped at 24 lines / 1000 bytes and trimmed line-by-line so a UTF-8 sequence is never cut in half.
- **Tuned for a 1-bit panel**: every label write equals one full-frame SPI transfer, so streaming text only updates the buffer; real renders are throttled to **700 ms**, and overflow is scrolled one line per second, auto-pinned to the bottom.
- **Latin text cleanup**: `Yes,I can hear you clearly!Let's...` from the server is normalized to `Yes, I can hear you clearly! Let's ...` (space after punctuation, collapsed whitespace, word-based wrapping).

### Pomodoro page

```
┌──────────────────────────────────────────────┐
│ 14:30 24.5°C 68%        [WiFi][bat] 85%     │
│           Pomodoro · Focusing                │
│                   20:35                      │ ← large countdown
│  ━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━      │ ← progress bar
│              25 min total                    │
│  [emoji] Focus │ White noise playing         │
└──────────────────────────────────────────────┘
```

---

## 3. Buttons and automatic page switching

| Button | Gesture | Action |
|---|---|---|
| **BOOT** (GPIO0) | Single click | Start / stop a voice conversation |
| | Single click (boot stage) | Enter provisioning mode |
| **KEY** (GPIO18) | Single click | Cycle standby → conversation → Pomodoro |
| | Double click | Refresh now: NTP + weather request + redraw |
| | Long press | Emit system info (serial log only today, see limitations) |

Automatic switching: entering `connecting / listening / speaking`, or a state that needs to be read (`provisioning / activating / fatal error`), switches to the conversation page; returning to `idle` switches back to standby. It never steals the page while a Pomodoro is running or music is playing, and a manual page switch cancels the pending "return to standby".

---

## 4. On-device weather (Open-Meteo)

Weather is fetched by the device itself; the last good reading is kept when offline.

| Item | Detail |
|---|---|
| Source | `api.open-meteo.com` — no API key, uncompressed JSON, one HTTPS GET (no zlib needed) |
| Location | Driven **purely by latitude/longitude**; Open-Meteo does not resolve city names, the name is only a UI/log label |
| Default | Shenzhen `22.5431, 114.0579` (in `main/boards/waveshare-s3-rlcd-4.2/config.h`) |
| Auto refresh | Every `WEATHER_REFRESH_MIN` minutes (default 30) |
| Scheduling | Only issued inside a "continuous idle ≥ 5 s" window, with exponential backoff, so it never competes with the voice path |
| Display | Today's **low~high** (e.g. `15~22°C`); the URL carries a `timezone` argument so the day boundary is local |
| Change city | "Set the weather city to Beijing" → `self.weather.location`, persisted in NVS across reboots |
| External write | `self.weather.update` remains available for cloud-MCP-driven writes |

> If the temperature looks wrong, check the coordinates rather than the city name — a stale `31.23/120.62` (Suzhou) once showed 7 °C while Shenzhen was 14 °C.

## 5. Time and RTC

- **NTP**: `ntp.aliyun.com` by default (`NTP_SERVER` in `secret_config.h`); up to 5 retries with exponential backoff, then falls back to RTC.
- **RTC**: PCF85063 keeps time without power and is written back after a successful NTP sync; recalibrated every 24 h.
- **Timezone**: `TIMEZONE_STRING` (default `CST-8`). `tm_isdst` is forced to 0 (China has no DST) so garbage stack values can never reach `mktime()`.
- **Time-jump protection**: if the system epoch drifts more than 2 h from the last valid value, time is restored from RTC and a warning is logged.

## 6. Battery and power saving

- Sampling: ADC1_CH3 (GPIO4), 10-sample average + EMA (α = 0.1) + parabolic voltage→percentage mapping.
- Icon tiers: `<20%` empty, `20~59%` half, `≥60%` full; the percentage text follows the same cache and is correct within one second after a page switch.
- Low battery: shown while discharging below 20% with a single alert sound, hidden again at 25% or above (no flicker around the threshold).
- Power save: 5 minutes without a button press or conversation slows the background refresh from 1 s to 5 s; any interaction wakes it.

## 7. Memos

- Voice: "remind me at 3 pm", "note down: buy milk", "the first one is done", "show my memos", "clear all memos".
- Storage: NVS namespace `memo`, JSON array `[{"t":"15:00","c":"meeting"}, ...]`, up to 10 entries.
- Reminders fire only for a strict `HH:MM` (24-hour) value: spoken alert + prompt sound + the entry is removed.
- Relative times ("in 5 minutes") must be converted to `HH:MM` by the model; the device rejects natural-language times.

## 8. Pomodoro

- Voice: "start a Pomodoro", "focus for 45 minutes", "pause", "resume", "stop", "how much time is left".
- 1–120 minutes, countdown + progress bar + state text, page switches automatically on start.
- **White noise requires a microSD card** (`/sdcard/white-noise/*.mp3`, SDMMC CLK=GPIO38 / CMD=GPIO21 / D0=GPIO39). The current prototype has **no card inserted**, so local MP3 playback is "hardware reserved, design pending" — see limitations.

## 9. Music playback (streaming + TF card)

The device does **not** search for music. Searching is done by the cloud agent (xiaozhi.me / self-hosted server); the device only plays and controls.

### Two sources, one queue

| Source | Where it comes from | Notes |
|---|---|---|
| Online stream | `https` MP3 direct link | handed over by the cloud after it searches; plays while downloading, tolerates empty reads |
| TF card | `/sdcard/music/*.mp3` | local files, independent of the network; ends at EOF |

Both go through the same `MusicStream` abstraction, so **queueing, auto-advance, skipping, status and the on-screen overlay behave identically**.

### Voice usage

- "play something from the card", "play 晴天" → the device scans the card, matches keywords, queues and plays
- "play Jay Chou's 晴天" → the cloud searches, then calls `self.music.playlist` / `play_url`
- "next", "previous", "what song is this", "how much time is left", "stop" → `next / prev / status / stop`

### UI (conversation-page overlay)

While playing, the conversation page is temporarily borrowed by music: the top bar shows `♪ [2/3] title - artist` and the body shows three lyric lines (current line flush left, neighbours indented). When playback stops or ends, the chat view and the standby clock are restored automatically.

**No progress bar**: one label write on the RLCD equals one full-frame SPI transfer; refreshing progress every second would keep the panel flickering and steal CPU. Progress is available by voice instead.

### TF card requirements

| Requirement | Detail |
|---|---|
| File system | **FAT32** (exFAT / NTFS unsupported; 64 GB cards often default to exFAT) |
| Layout | all mp3 files **flat in one folder**, `/sdcard/music/` recommended (falls back to `Music` / `MUSIC` / root). **Sub-directories are not scanned** |
| File name | `artist - title.mp3` (also accepts `01 - artist - title.mp3`, `title.mp3`); Chinese names supported |
| Format | **MP3 only** (`ESP_AUDIO_SIMPLE_DEC_TYPE_MP3`); flac / m4a / aac / wav unsupported |
| Lyrics | a sibling `.lrc` is auto-paired and **must be UTF-8** (GBK files are skipped with a log line; audio is unaffected) |
| Count | index capped at **100 tracks**, truncated by file name order; anything beyond is not indexed |

### A pitfall worth knowing: WiFi must stay at full power during playback

Playback forces `PowerSaveLevel::PERFORMANCE` (`PS_NONE`) — **including local files**. Skipping it for local files (because "no network is needed") left WiFi in `MAX_MODEM`; the modem-sleep windows repeatedly stall PSRAM/flash access, which is exactly what the esp-sr wake-word inference relies on. Symptom on real hardware: **the wake word never fired for 56 s while music played**.

## 10. Device-side MCP tools (22)

| Tool | Purpose | Arguments |
|---|---|---|
| `self.system.info` | CPU / uptime / SRAM / PSRAM / battery / WiFi | — |
| `self.weather.update` | Write weather from the AI side | `city` `text` `temp` `update_time?` |
| `self.weather.location` | Change and persist weather coordinates | `city` `latitude` `longitude` |
| `self.disp.network` | Re-enter provisioning mode | — |
| `self.disp.switch` | Switch page | `mode`: `toggle`/`music`/`weather`/`pomodoro` |
| `self.pomodoro.start` | Start timer | `minutes` (1-120) `white_noise` |
| `self.pomodoro.pause` | Pause / resume | — |
| `self.pomodoro.status` | Remaining time and state | — |
| `self.pomodoro.stop` | Stop and return to standby | — |
| `self.memo.add` | Add memo | `content` `time?` (HH:MM) |
| `self.memo.list` | List memos | — |
| `self.memo.done` | Remove one memo | `index` (1-10) |
| `self.memo.clear` | Remove all memos | — |
| `self.music.playlist` | **Queue several tracks** (main playback path) | `tracks` (JSON array) `start_index` |
| `self.music.play_url` | Play one online MP3 direct link | `url` `title` `artist` `lyric` `lyric_url` |
| `self.music.next` / `prev` | Skip within the queue | — |
| `self.music.status` | Current track, queue position, elapsed / total | — |
| `self.music.stop` | Stop playback and clear the queue | — |
| `self.sd_music.list` | List what is on the TF card | — |
| `self.sd_music.play` | Play from the card by keyword | `keyword` `limit` (1-20) |
| `self.sd_music.rescan` | Re-mount and re-scan the card | — |

> Upstream tools also exist: `self.get_device_status`, `self.audio_speaker.set_volume`, `self.screen.*`, `self.reboot`, …
> `self.music.search` (device-side search) is **not registered by default**: free overseas sources (archive.org, Jamendo audio hosts, SomaFM streams) proved unreachable from the tested network, and advertising the tool steers the model away from the working `playlist/play_url` path. Enable it with `-DMUSIC_ENABLE_DEVICE_SEARCH`.

Protocol details: [MCP flow](docs/mcp-protocol.md), [MCP usage](docs/mcp-usage.md).

---

## 11. Hardware

| Block | Part / parameters |
|---|---|
| MCU | ESP32-S3-WROOM-1-N16R8 (dual-core LX7 @ 240 MHz, 16 MB flash, 8 MB PSRAM) |
| Display | 4.2" RLCD, 400×300, 1-bit monochrome, SPI @ 40 MHz, no backlight |
| Display pins | MOSI=GPIO12, SCK=GPIO11, DC=GPIO5, CS=GPIO40, RST=GPIO41, TE=GPIO6 |
| Audio | ES8311 (DAC) + ES7210 (4-ch ADC, 2 mics + echo reference) + MAX98357A amp, 24 kHz, PA=GPIO46 |
| I2S | MCLK=16, WS=45, BCLK=9, DOUT=8, DIN=10 |
| I2C | I2C0 SDA=13, SCL=14 (ES8311 / ES7210 / SHTC3 / PCF85063) |
| Environment | SHTC3 (±0.2 °C / ±2 %RH) |
| RTC | PCF85063 with coin-cell backup |
| Power | USB-C charging + Li-po, ADC1_CH3 (GPIO4) fuel gauge, 3:1 divider |
| Storage | microSD slot (SDMMC 1-bit: CLK=38 / CMD=21 / D0=39, mounted at `/sdcard`) — **FAT32 required** |
| Buttons | BOOT=GPIO0, KEY=GPIO18 |

## 12. Getting started

```bash
# 1. Environment: ESP-IDF v5.5.2
source $HOME/esp/v5.5.2/esp-idf/export.sh

# 2. Secrets (optional; weather / NTP / timezone live in the board config.h)
cp main/boards/waveshare-s3-rlcd-4.2/secret_config.h.example \
   main/boards/waveshare-s3-rlcd-4.2/secret_config.h

# 3. Build and flash — the board target is pinned in sdkconfig:
#    CONFIG_BOARD_TYPE_WAVESHARE_S3_RLCD_4_2=y
idf.py build          # clean build: -Wall -Wextra -Werror=all
idf.py -p /dev/tty.usbmodemXXXX flash monitor
```

Provisioning: single-click BOOT during the boot stage (or say "re-provision" → `self.disp.network`), then join the `Xiaozhi-XXXX` hotspot and open `http://192.168.4.1`, or use the **EspBlufi** app for Bluetooth provisioning (the two modes are mutually exclusive in `menuconfig`).

## 13. Source layout

```
main/boards/waveshare-s3-rlcd-4.2/
├── waveshare-s3-rlcd-4.2.cc   Board entry: pins, buttons, 13 MCP tools, fuel gauge
├── custom_lcd_display.h/.cc   Display core: LVGL init, RGB565→1-bit flush,
│                              chat buffer/throttling, page switching, AI adapters
├── weather_ui.cc              Standby page (big clock) + base-class placeholders
├── music_ui.cc                Conversation page (top bar + scrolling body)
├── pomodoro_ui.cc             Pomodoro page
├── rlcd_driver.h/.cc          Panel driver: SPI, pixel LUT, init sequence, contrast
├── data_update_task.cc        1 s background task: NTP, weather, sensors, battery,
│                              WiFi, device state, auto page switch, memo alarms
├── managers/                  weather / sensor / pomodoro / sdcard managers
├── assets/fonts|icons/        16/24/48/64/200 px fonts, WiFi and battery icons
└── config.h / config.json     Pins, default city, refresh interval, CI build flags
```

Render path: LVGL 9 (`esp_lvgl_port`, 50 ms tick) → RGB565 canvas → threshold `0x7FFF` → 1-bit framebuffer (15000 bytes) → full-frame SPI push.

## 14. Known limitations

| Item | Status |
|---|---|
| **TF-card index cap** | 100 tracks, truncated by file-name order, because free internal RAM is only ~60 KB and each entry costs ~250–300 bytes. Covering a full card needs either "directory = category" scanning or a pre-generated `index.json`; not implemented yet |
| **No sub-directories on the card** | Only one folder is scanned (`/sdcard/music` → `Music` → `MUSIC` → root, first non-empty wins); it does not recurse, so nested folders yield nothing |
| **`.lrc` must be UTF-8** | GBK lyric files (common from Chinese sites) are detected and skipped; audio playback is unaffected |
| **Long-press system info** | Fixed: shown in the conversation-page body, auto-returns to standby after 15 s |
| **Deep sleep** | Not implemented; only refresh-rate throttling |
| **Emoji on conversation page** | Removed to gain four extra text lines; the Pomodoro page still shows emoji |
| **Charge-state detection** | The ADC scheme cannot distinguish charging from discharging, so the charging icon never triggers |
| **Device-side music search** | Disabled (see section 9). Online playback relies on the cloud providing reachable MP3 links |

## 15. Further reading

[Custom board guide](docs/custom-board.md) · [MCP flow](docs/mcp-protocol.md) · [MCP usage](docs/mcp-usage.md) · [Websocket](docs/websocket.md) · [MQTT+UDP](docs/mqtt-udp.md) · [BluFi](docs/blufi.md) · [Code style](docs/code_style.md) · [Board notes](main/boards/waveshare-s3-rlcd-4.2/README.md)

## 16. License and credits

- Firmware based on [78/xiaozhi-esp32](https://github.com/78/xiaozhi-esp32) (MIT).
- Hardware reference: [Waveshare ESP32-S3-RLCD-4.2 Wiki](https://www.waveshare.com/wiki/ESP32-S3-RLCD-4.2).
- Weather data by [Open-Meteo](https://open-meteo.com/) (free for non-commercial use).
- AI services default to the [xiaozhi.me](https://xiaozhi.me) platform, where the agent, model and cloud MCP tools can be configured.


