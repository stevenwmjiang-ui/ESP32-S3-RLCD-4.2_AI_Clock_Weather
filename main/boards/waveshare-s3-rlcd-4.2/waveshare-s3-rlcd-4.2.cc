#include <esp_lcd_panel_vendor.h>
#include <driver/i2c_master.h>
#include <driver/spi_common.h>
#include <esp_log.h>
#include <esp_system.h>
#include <string>
#include <soc/rtc.h>
#include "custom_lcd_display.h"
#include "wifi_board.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "codecs/box_audio_codec.h"
#include "wifi_station.h"
#include "mcp_server.h"
#include "settings.h"
#include <cJSON.h>
#include "lvgl.h"
#include "managers/sensor_manager.h"
#include "managers/sdcard_manager.h"
#include "managers/alarm_manager.h"
#include "managers/sd_music_library.h"

// 声明小智字体（用于系统信息显示时临时切换字体大小）
LV_FONT_DECLARE(font_puhui_14_1);
LV_FONT_DECLARE(font_puhui_16_4);
#include "managers/weather_manager.h"

#define TAG "waveshare_rlcd_4_2"

class CustomBoard : public WifiBoard {
private:
    i2c_master_bus_handle_t i2c_bus_;
    Button boot_button_;
    Button user_button_;  // GPIO18 用户按键
    CustomLcdDisplay *display_;
    adc_oneshot_unit_handle_t adc1_handle;
    adc_cali_handle_t cali_handle;

    // 校验时间标签是否为 HH:MM（24 小时制）
    bool IsValidMemoTimeLabel(const std::string& time_str) {
        if (time_str.empty()) {
            return true;  // 允许无时间备忘
        }
        if (time_str.size() != 5 || time_str[2] != ':') {
            return false;
        }
        if (time_str[0] < '0' || time_str[0] > '9' ||
            time_str[1] < '0' || time_str[1] > '9' ||
            time_str[3] < '0' || time_str[3] > '9' ||
            time_str[4] < '0' || time_str[4] > '9') {
            return false;
        }
        int hh = (time_str[0] - '0') * 10 + (time_str[1] - '0');
        int mm = (time_str[3] - '0') * 10 + (time_str[4] - '0');
        return (hh >= 0 && hh <= 23 && mm >= 0 && mm <= 59);
    }

    void InitializeI2c() {
        // I2C 总线初始化
        // 这条 I2C 总线被多个设备共享：
        // - ES8311 音频解码器
        // - ES7210 音频编码器
        // - SHTC3 温湿度传感器
        // - PCF85063 RTC 时钟
        i2c_master_bus_config_t i2c_bus_cfg = {};
        i2c_bus_cfg.i2c_port = ESP32_I2C_HOST;
        i2c_bus_cfg.sda_io_num = AUDIO_CODEC_I2C_SDA_PIN;
        i2c_bus_cfg.scl_io_num = AUDIO_CODEC_I2C_SCL_PIN;
        i2c_bus_cfg.clk_source = I2C_CLK_SRC_DEFAULT;
        i2c_bus_cfg.glitch_ignore_cnt = 7;
        i2c_bus_cfg.intr_priority = 0;
        i2c_bus_cfg.trans_queue_depth = 0;
        i2c_bus_cfg.flags.enable_internal_pullup = 1;
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &i2c_bus_));
    }

    void InitializeSensors() {
        // 初始化传感器（使用同一条 I2C 总线）
        SensorManager::getInstance().init(i2c_bus_);
        ESP_LOGI(TAG, "传感器初始化完成");
    }

    void InitializeSdcard() {
        // 初始化 SD 卡（SDMMC 模式，板载 SD 卡槽默认引脚）
        bool ok = SdcardManager::getInstance().init();
        if (ok) {
            ESP_LOGI(TAG, "SD 卡初始化成功");
        } else {
            ESP_LOGW(TAG, "SD 卡初始化失败（可能未插卡），白噪音功能不可用");
        }
    }

    void InitializeButtons() { 
        // BOOT 按钮（GPIO0）- 主要交互按键
        boot_button_.OnClick([this]() {

            // 决策 1：闹钟响铃期间 BOOT 优先"关闭闹钟"，而不是开始对讲。
            // 否则用户想关掉铃声必须先唤醒再说话，铃声会一直响。
            auto& alarms = AlarmManager::getInstance();
            if (alarms.isRinging()) {
                alarms.dismiss();
                ESP_LOGI(TAG, "BOOT 单击：关闭闹钟响铃");
                if (display_) {
                    // UpdateAlarmPageInternal 要求调用者持有 DisplayLock
                    DisplayLockGuard lock(display_);
                    display_->UpdateAlarmPageInternal();
                }
                return;
            }
            if (display_) display_->NotifyUserActivity();  // 记录用户活动
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });

        // USER 按钮（GPIO18）- 辅助功能按键
        user_button_.OnClick([this]() {
            if (display_) display_->NotifyUserActivity();  // 记录用户活动
            if (display_) {
                display_->CycleDisplayMode();
            }
            ESP_LOGI(TAG, "USER 按钮单击：切换天气页/音乐页");
        });

        user_button_.OnDoubleClick([this]() {
            if (display_) display_->NotifyUserActivity();  // 记录用户活动
            // 双击：刷新所有数据（天气、传感器、时间）
            RefreshAllData();
        });

        user_button_.OnLongPress([this]() {
            if (display_) display_->NotifyUserActivity();  // 记录用户活动
            // 长按：显示系统信息
            ShowSystemInfo();
        });
    }

    // USER 按钮功能实现
    void ShowSystemInfo() {
        // 显示详细系统信息到 AI 对话区（启用多行滚动）
        char info[512];
        
        // 内存信息
        size_t free_heap = esp_get_free_heap_size();
        size_t total_heap = heap_caps_get_total_size(MALLOC_CAP_8BIT);
        size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        size_t total_psram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
        
        // CPU 信息
        rtc_cpu_freq_config_t cpu_freq_conf;
        rtc_clk_cpu_freq_get_config(&cpu_freq_conf);
        uint32_t cpu_freq_mhz = cpu_freq_conf.freq_mhz;
        
        // 电池信息
        int battery_level = 0;
        bool charging = false, discharging = false;
        GetBatteryLevel(battery_level, charging, discharging);
        
        // WiFi 信息
        auto& app = Application::GetInstance();
        const char* wifi_status = "未连接";
        if (app.GetDeviceState() != kDeviceStateStarting && 
            app.GetDeviceState() != kDeviceStateWifiConfiguring) {
            wifi_status = "已连接";
        }
        
        // 运行时间
        uint64_t uptime_sec = esp_timer_get_time() / 1000000;
        uint32_t uptime_hours = uptime_sec / 3600;
        uint32_t uptime_mins = (uptime_sec % 3600) / 60;
        
        // 计算百分比
        int heap_percent = (int)(((total_heap - free_heap) * 100.0f) / total_heap);
        int psram_percent = total_psram > 0 ? 
                           (int)(((total_psram - free_psram) * 100.0f) / total_psram) : 0;
        
        // 精简到 7 行：对话页正文区高 252px（约 10 行），一屏放得下，
        // 不再需要鱼咬尾动画。格式串的占位符顺序/个数必须与下面的实参保持一致。
        snprintf(info, sizeof(info),
                 "=== 系统信息 ===\n"
                 "CPU %luMHz 运行 %luh%lumin\n"
                 "SRAM %d/%dKB (%d%%)\n"
                 "PSRAM %d/%dMB (%d%%)\n"
                 "电池 %d%% %s\n"
                 "WiFi %s\n"
                 "================",
                 cpu_freq_mhz,
                 uptime_hours, uptime_mins,
                 (total_heap - free_heap) / 1024, total_heap / 1024, heap_percent,
                 (total_psram - free_psram) / 1024 / 1024, total_psram / 1024 / 1024, psram_percent,
                 battery_level, charging ? "充电中" : "放电中",
                 wifi_status);

        // 上屏交给 CustomLcdDisplay::ShowSystemInfoText()。
        // 旧实现取 GetChatStatusLabel() -> chat_status_label_，而当前三页面
        // 从未创建该控件，if (chat_label) 恒为假，长按只剩串口日志。
        if (display_) {
            display_->ShowSystemInfoText(info);
        }
        
        ESP_LOGI(TAG, "系统信息: CPU=%luMHz, 运行=%luh%lumin, SRAM=%d%%, PSRAM=%d%%, 电量=%d%%", 
                 cpu_freq_mhz, uptime_hours, uptime_mins, heap_percent, psram_percent, battery_level);
    }

    void RefreshAllData() {
        ESP_LOGI(TAG, "手动刷新所有数据...");
        
        // 暂时停用板载和风天气拉取，天气请通过 MCP 工具 self.weather.update 刷新
        // WeatherManager::getInstance().update();
        
        // 重新同步 NTP 时间
        SensorManager::getInstance().syncNtpTime();
        
        // 强制刷新屏幕显示
        if (display_) {
            display_->SetChatMessage("system", "正在刷新数据...\n时间已更新，天气等待 MCP 同步");
        }
        
        ESP_LOGI(TAG, "数据刷新完成");
    }

    void InitializeTools() {
        auto& mcp_server = McpServer::GetInstance();
        
        // ===== 系统信息工具 =====
        mcp_server.AddTool("self.system.info",
            "Get device system information (CPU, memory, battery, WiFi status).\n"
            "Use when user asks: '系统信息', 'CPU频率', '内存使用情况', '电量多少', 'system status', 'how much RAM'",
            PropertyList(),
            [this](const PropertyList&) -> ReturnValue {
                // 收集系统信息
                size_t free_heap = esp_get_free_heap_size();
                size_t total_heap = heap_caps_get_total_size(MALLOC_CAP_8BIT);
                size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
                size_t total_psram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
                
                rtc_cpu_freq_config_t cpu_freq_conf;
                rtc_clk_cpu_freq_get_config(&cpu_freq_conf);
                uint32_t cpu_freq_mhz = cpu_freq_conf.freq_mhz;
                
                int battery_level = 0;
                bool charging = false, discharging = false;
                GetBatteryLevel(battery_level, charging, discharging);
                
                auto& app = Application::GetInstance();
                const char* wifi_status = "未连接";
                if (app.GetDeviceState() != kDeviceStateStarting && 
                    app.GetDeviceState() != kDeviceStateWifiConfiguring) {
                    wifi_status = "已连接";
                }
                
                uint64_t uptime_sec = esp_timer_get_time() / 1000000;
                uint32_t uptime_hours = uptime_sec / 3600;
                uint32_t uptime_mins = (uptime_sec % 3600) / 60;
                
                int heap_percent = (int)(((total_heap - free_heap) * 100.0f) / total_heap);
                int psram_percent = total_psram > 0 ? 
                                   (int)(((total_psram - free_psram) * 100.0f) / total_psram) : 0;
                
                // 格式化为自然语言（AI 容易读出来）
                char info[512];
                snprintf(info, sizeof(info),
                         "系统运行正常。CPU频率%luMHz，已运行%lu小时%lu分钟。"
                         "内存方面，SRAM使用了%dKB，占总量%dKB的%d%%；"
                         "PSRAM使用了%dMB，占总量%dMB的%d%%。"
                         "电池电量%d%%，当前%s。WiFi%s。",
                         cpu_freq_mhz, uptime_hours, uptime_mins,
                         (total_heap - free_heap) / 1024, total_heap / 1024, heap_percent,
                         (total_psram - free_psram) / 1024 / 1024, total_psram / 1024 / 1024, psram_percent,
                         battery_level, charging ? "正在充电" : "使用电池供电",
                         wifi_status);
                
                ESP_LOGI(TAG, "AI查询系统信息");
                return std::string(info);
            });

        // ===== 天气写入工具（由 AI 侧 MCP 查询后回写到设备）=====
        mcp_server.AddTool("self.weather.update",
            "Write weather data to the device screen cache.\n"
            "Use this after AI gets weather from an external MCP/weather source.\n"
            "Args:\n"
            "  `city`: City name (e.g. '苏州')\n"
            "  `text`: Weather text (e.g. '晴', '多云', '小雨')\n"
            "  `temp`: Temperature string without unit (e.g. '5', '-2', '26')\n"
            "  `update_time`: Optional time text (e.g. '2026-02-11 23:45')",
            PropertyList({
                Property("city", kPropertyTypeString),
                Property("text", kPropertyTypeString),
                Property("temp", kPropertyTypeString),
                Property("update_time", kPropertyTypeString, std::string(""))
            }),
            [](const PropertyList& properties) -> ReturnValue {
                auto city = properties["city"].value<std::string>();
                auto text = properties["text"].value<std::string>();
                auto temp = properties["temp"].value<std::string>();
                auto update_time = properties["update_time"].value<std::string>();

                bool ok = WeatherManager::getInstance().updateFromExternal(city, text, temp, update_time);
                if (!ok) {
                    return std::string("天气写入失败：请检查 city/text/temp 是否为空");
                }

                ESP_LOGI(TAG, "AI写入天气成功: %s %s %s°C", city.c_str(), text.c_str(), temp.c_str());
                return std::string("天气已更新：") + city + " " + text + " " + temp + "°C";
            });

        // ===== 天气城市切换（写入 NVS，重启仍生效）=====
        mcp_server.AddTool("self.weather.location",
            "Change the city used for the on-device weather display. Coordinates are persisted to NVS and survive reboot.\n"
            "Use when user says: '把天气城市改成北京', '天气定位换成上海', 'change weather city to Guangzhou'.\n"
            "Args:\n"
            "  `city`: display name, e.g. '深圳'\n"
            "  `latitude`: decimal degrees as text, e.g. '22.5431'\n"
            "  `longitude`: decimal degrees as text, e.g. '114.0579'\n"
            "You MUST supply real coordinates for that city. Examples:\n"
            "  Shenzhen 22.5431/114.0579, Beijing 39.9042/116.4074,\n"
            "  Shanghai 31.2304/121.4737, Guangzhou 23.1291/113.2644,\n"
            "  Hangzhou 30.2741/120.1551, Chengdu 30.5728/104.0668",
            PropertyList({
                Property("city", kPropertyTypeString),
                Property("latitude", kPropertyTypeString),
                Property("longitude", kPropertyTypeString)
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                auto city = properties["city"].value<std::string>();
                auto lat = properties["latitude"].value<std::string>();
                auto lon = properties["longitude"].value<std::string>();

                if (!WeatherManager::getInstance().setLocation(city, lat, lon)) {
                    return std::string("设置失败：latitude/longitude 必须是十进制度数文本，"
                                       "例如 latitude=22.5431、longitude=114.0579");
                }
                // 绝不能在 MCP 回调里同步发 HTTPS（会阻塞主循环与语音链路），
                // 这里只置刷新标志，由 DataUpdateTask 在“连续 idle”窗口立刻去拉。
                WeatherManager::getInstance().requestRefresh();
                if (display_) {
                    display_->NotifyUserActivity();
                }
                ESP_LOGI(TAG, "天气城市已切换为 %s (%s, %s)", city.c_str(), lat.c_str(), lon.c_str());
                return std::string("天气城市已改为") + city + "，稍后自动刷新";
            });
        
        // ===== 配网工具 =====
        mcp_server.AddTool("self.disp.network", "重新配网", PropertyList(),
        [this](const PropertyList&) -> ReturnValue {
            EnterWifiConfigMode();
            return true;
        });

        // ===== 屏幕切换工具（语音可调用）=====
        mcp_server.AddTool(
            "self.disp.switch",
            "Switch display page between standby clock, conversation, alarm/countdown, and radio.\n"
            "Use when user says: '切到音乐页', '打开天气页', '切换屏幕', '打开闹钟页面', '看看倒计时', "
            "'打开电台页面', 'switch screen'.\n"
            "Args:\n"
            "  `mode`: 'toggle' | 'music' | 'weather' | 'alarm' | 'radio' (default: 'toggle')",
            PropertyList({
                Property("mode", kPropertyTypeString, std::string("toggle"))
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                if (!display_) {
                    return std::string("显示器未初始化，暂时无法切换页面");
                }

                auto mode = properties["mode"].value<std::string>();

                // 统一小写判断
                for (auto& ch : mode) {
                    if (ch >= 'A' && ch <= 'Z') {
                        ch = static_cast<char>(ch - 'A' + 'a');
                    }
                }

                display_->NotifyUserActivity();

                if (mode == "toggle") {
                    display_->CycleDisplayMode();
                } else if (mode == "music") {
                    display_->SwitchToMusicPage();
                } else if (mode == "weather") {
                    display_->SwitchToWeatherPage();
                } else if (mode == "alarm") {
                    display_->SwitchToAlarmPage();
                } else if (mode == "radio") {
                    display_->SwitchToRadioPage();
                } else {
                    return std::string("参数 mode 无效，请使用 toggle/music/weather/alarm/radio");
                }

                if (display_->IsMusicMode()) return std::string("已切换到对话页");
                if (display_->IsAlarmMode()) return std::string("已切换到闹钟/倒计时页");
                if (display_->IsRadioMode()) return std::string("已切换到网络电台页");
                return std::string("已切换到天气页");
            }
        );

        // ===== 闹钟工具（取代原番茄钟）=====
        mcp_server.AddTool("self.alarm.add",
            "Create an alarm on the device. It rings at the given time and shows on the alarm page.\n"
            "Use when user says: '7点叫我起床', '每天7点半提醒我', '每周一三五晚上9点提醒我跑步', "
            "'set an alarm for 7am'.\n"
            "Args:\n"
            "  `time`: strict HH:MM in 24-hour format, e.g. '07:30', '21:00'.\n"
            "  `label`: short text shown on screen, e.g. '起床', '跑步'.\n"
            "  `repeat`: 'once' (default) | 'daily' | 'weekly'.\n"
            "  `weekdays`: only for repeat='weekly', comma separated 1-7 where 1=Monday, e.g. '1,3,5'.\n"
            "You MUST convert relative expressions to HH:MM first: '5分钟后' -> '21:18', '晚上8点' -> '20:00'.",
            PropertyList({
                Property("time", kPropertyTypeString),
                Property("label", kPropertyTypeString, std::string("")),
                Property("repeat", kPropertyTypeString, std::string("once")),
                Property("weekdays", kPropertyTypeString, std::string(""))
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                auto time_str = properties["time"].value<std::string>();
                auto label = properties["label"].value<std::string>();
                auto repeat = properties["repeat"].value<std::string>();
                auto weekdays = properties["weekdays"].value<std::string>();

                std::string err;
                if (!AlarmManager::getInstance().add(time_str, label, repeat, weekdays, err)) {
                    return err;
                }
                if (display_) {
                    display_->NotifyUserActivity();
                }
                return std::string("闹钟已设置：") + time_str + " " +
                       (repeat.empty() ? "一次性" : repeat) +
                       (label.empty() ? "" : (" · " + label));
            });

        mcp_server.AddTool("self.alarm.list",
            "List all alarms on the device with their index, time, repeat rule and label.\n"
            "Use when user asks: '我有哪些闹钟', '看看闹钟', 'list my alarms'.",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                return AlarmManager::getInstance().listText();
            });

        mcp_server.AddTool("self.alarm.delete",
            "Delete one alarm by its 1-based index (see self.alarm.list).\n"
            "Use when user says: '删掉第2个闹钟', '取消起床闹钟'.",
            PropertyList({
                Property("index", kPropertyTypeInteger, 1, 1, 8)
            }),
            [](const PropertyList& properties) -> ReturnValue {
                int idx = properties["index"].value<int>();
                auto& mgr = AlarmManager::getInstance();
                std::string err;
                if (!mgr.removeAt(idx - 1, err)) {
                    return err;
                }
                return std::string("已删除第 ") + std::to_string(idx) + " 个闹钟，剩余 " +
                       std::to_string(mgr.count()) + " 个";
            });

        mcp_server.AddTool("self.alarm.toggle",
            "Enable or disable one alarm by its 1-based index without deleting it.\n"
            "Use when user says: '把第1个闹钟关掉', '重新打开闹钟'.",
            PropertyList({
                Property("index", kPropertyTypeInteger, 1, 1, 8),
                Property("on", kPropertyTypeBoolean)
            }),
            [](const PropertyList& properties) -> ReturnValue {
                int idx = properties["index"].value<int>();
                bool on = properties["on"].value<bool>();
                std::string err;
                if (!AlarmManager::getInstance().setEnabled(idx - 1, on, err)) {
                    return err;
                }
                return std::string(on ? "已启用闹钟 " : "已关闭闹钟 ") + std::to_string(idx);
            });

        // ===== 倒计时工具（取代原番茄钟）=====
        mcp_server.AddTool("self.countdown.start",
            "Start a plain countdown on the device (replaces the old Pomodoro).\n"
            "It shows a big MM:SS on the alarm page with a progress bar and alerts when done.\n"
            "Use when user says: '倒计时15分钟', '10分钟后提醒我', 'start a 5 minute timer'.\n"
            "Args:\n"
            "  `minutes`: 1-1440\n"
            "  `label`: optional short text, e.g. '煮面'",
            PropertyList({
                Property("minutes", kPropertyTypeInteger, 1, 1, 1440),
                Property("label", kPropertyTypeString, std::string(""))
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                int minutes = properties["minutes"].value<int>();
                auto label = properties["label"].value<std::string>();

                std::string err;
                if (!AlarmManager::getInstance().startCountdown(minutes, label, err)) {
                    return err;
                }
                if (display_) {
                    display_->NotifyUserActivity();
                    display_->SwitchToAlarmPage();
                }
                char buf[96];
                std::string suffix = label.empty() ? "" : ("（" + label + "）");
                snprintf(buf, sizeof(buf), "倒计时已启动：%d 分钟%s", minutes, suffix.c_str());
                return std::string(buf);
            });

        mcp_server.AddTool("self.countdown.stop",
            "Cancel the running countdown.\n"
            "Use when user says: '取消倒计时', '停止倒计时', 'cancel the timer'.",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                auto& mgr = AlarmManager::getInstance();
                if (!mgr.countdownActive()) {
                    return std::string("当前没有倒计时在运行");
                }
                mgr.stopCountdown();
                return std::string("倒计时已取消");
            });

        mcp_server.AddTool("self.radio.play",
            "Play an internet radio station from the built-in list on the device.\\n"
            "Use when user says: '播放电台', '听广播', '放央广新闻', '播放第3个电台'.\\n"
            "Args:\\n"
            "  `keyword`: station name or genre substring (e.g. '新闻', '古典', 'BBC'); empty = current.\\n"
            "  `index`: 1-based channel number; 0 means unused (default 0).\\n"
            "If keyword is given and index is 0, the built-in list is matched by name/genre.",
            PropertyList({
                Property("keyword", kPropertyTypeString, std::string("")),
                Property("index", kPropertyTypeInteger, 0, 0, 16)
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                auto keyword = properties["keyword"].value<std::string>();
                int index = properties["index"].value<int>();

                int n = 0;
                const auto* st = Application::RadioStations(n);
                int pick = -1;
                if (index > 0) {
                    if (index > n) {
                        return std::string("频道序号超出范围，共 " + std::to_string(n) + " 个");
                    }
                    pick = index - 1;
                } else if (!keyword.empty()) {
                    for (int i = 0; i < n; ++i) {
                        if (std::string(st[i].name).find(keyword) != std::string::npos ||
                            std::string(st[i].genre).find(keyword) != std::string::npos) {
                            pick = i;
                            break;
                        }
                    }
                    if (pick < 0) {
                        return std::string("内置电台里没有匹配「") + keyword + "」的频道，可先问「有哪些电台」";
                    }
                } else {
                    pick = -1;   // 重播当前台
                }

                std::string err;
                if (!Application::GetInstance().RadioPlay(pick, err)) {
                    return err;
                }
                if (display_) {
                    display_->NotifyUserActivity();
                    display_->SwitchToRadioPage();
                }
                const int shown = (pick >= 0) ? pick : Application::GetInstance().RadioIndex();
                std::string nm = (shown >= 0 && shown < n) ? st[shown].name : "电台";
                return std::string("正在播放：") + nm;
            });

        mcp_server.AddTool("self.radio.next",
            "Switch to the next radio station in the built-in list.\\n"
            "Use when user says: '下一台', '换个台', '换台'.",
            PropertyList(),
            [this](const PropertyList&) -> ReturnValue {
                std::string err;
                if (!Application::GetInstance().RadioNext(err)) {
                    return err;
                }
                if (display_) display_->SwitchToRadioPage();
                int n = 0;
                const auto* st = Application::RadioStations(n);
                int idx = Application::GetInstance().RadioIndex();
                return std::string("已切到：") + ((idx >= 0 && idx < n) ? st[idx].name : "电台");
            });

        mcp_server.AddTool("self.radio.prev",
            "Switch to the previous radio station in the built-in list.\\n"
            "Use when user says: '上一台', '回到上一个台'.",
            PropertyList(),
            [this](const PropertyList&) -> ReturnValue {
                std::string err;
                if (!Application::GetInstance().RadioPrev(err)) {
                    return err;
                }
                if (display_) display_->SwitchToRadioPage();
                int n = 0;
                const auto* st = Application::RadioStations(n);
                int idx = Application::GetInstance().RadioIndex();
                return std::string("已切到：") + ((idx >= 0 && idx < n) ? st[idx].name : "电台");
            });

        mcp_server.AddTool("self.radio.stop",
            "Stop internet radio playback.\\n"
            "Use when user says: '停止电台', '别放电台了', '关掉广播', 'stop radio'.",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                auto& app = Application::GetInstance();
                if (!app.IsRadioPlaying()) {
                    return std::string("电台当前没有在播放");
                }
                app.RadioStop();
                return std::string("电台已停止");
            });

        mcp_server.AddTool("self.radio.list",
            "List the built-in radio stations with index and genre.\\n"
            "Use when user asks: '有哪些电台', '电台列表', '能听什么广播'.",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                return Application::GetInstance().RadioListText();
            });

        mcp_server.AddTool("self.radio.status",
            "Get what radio station is playing and how long.\\n"
            "Use when user asks: '现在放的什么电台', '这是哪个台'.",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                return Application::GetInstance().RadioStatusText();
            });

        // ===== 备忘录工具（多条列表模式）=====
        // NVS key "items" 存储 JSON 数组: [{"t":"15:00","c":"开会"}, ...]

        // 添加一条备忘
        mcp_server.AddTool("self.memo.add",
            "Add a memo / todo item (text only, NO reminder). It is stored on the device and survives reboot.\n"
            "Use when user says: '记住买牛奶', '待办写周报', '帮我记一下...'.\n"
            "Args:\n"
            "  `content`: Short memo text (max ~8 Chinese chars for best display on the small screen)\n"
            "  `time`: DEPRECATED and ignored. Timed reminders are now handled by self.alarm.add "
            "(supports once / daily / weekly). If the user asks to be reminded at a certain time, "
            "call self.alarm.add instead — do not rely on this field.",
            PropertyList({
                Property("content", kPropertyTypeString),
                Property("time", kPropertyTypeString, std::string(""))
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                auto content = properties["content"].value<std::string>();
                auto time_str = properties["time"].value<std::string>();
                if (!IsValidMemoTimeLabel(time_str)) {
                    return std::string("时间格式无效：请使用 HH:MM（24小时制），例如 07:30、15:00；不要传“5分钟后”这类自然语言");
                }

                // 读取现有列表
                std::string json_str;
                {
                    Settings settings("memo", false);
                    json_str = settings.GetString("items", "[]");
                }

                cJSON *arr = cJSON_Parse(json_str.c_str());
                if (!arr) arr = cJSON_CreateArray();

                // 限制最多 10 条
                if (cJSON_GetArraySize(arr) >= 10) {
                    cJSON_Delete(arr);
                    return std::string("备忘已满（最多10条），请先完成或清除一些");
                }

                // 追加新条目
                cJSON *item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "t", time_str.c_str());
                cJSON_AddStringToObject(item, "c", content.c_str());
                cJSON_AddItemToArray(arr, item);

                // 写回 NVS
                char *new_json = cJSON_PrintUnformatted(arr);
                {
                    Settings settings("memo", true);
                    settings.SetString("items", new_json);
                }
                int count = cJSON_GetArraySize(arr);
                cJSON_free(new_json);
                cJSON_Delete(arr);

                // 刷新屏幕
                if (display_) display_->RefreshMemoDisplay();
                ESP_LOGI(TAG, "备忘已添加: 内容=%s, 时间=%s",
                         content.c_str(), time_str.c_str());
                return std::string("已添加备忘: ") + content + "（共" + std::to_string(count) + "条）" + (time_str.empty() ? "" : "。注意：备忘不再支持定时提醒，已忽略 time，请用 self.alarm.add");
            });

        // 查看所有备忘
        mcp_server.AddTool("self.memo.list",
            "List all memos / reminders / todos on the device.\n"
            "Use when user asks: '我有什么待办', '看看备忘', 'what do I need to do'",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                Settings settings("memo", false);
                std::string json_str = settings.GetString("items", "[]");

                cJSON *arr = cJSON_Parse(json_str.c_str());
                if (!arr || cJSON_GetArraySize(arr) == 0) {
                    if (arr) cJSON_Delete(arr);
                    return std::string("当前没有备忘");
                }

                std::string result = "当前备忘列表:\n";
                int count = cJSON_GetArraySize(arr);
                for (int i = 0; i < count; i++) {
                    cJSON *item = cJSON_GetArrayItem(arr, i);
                    cJSON *t = cJSON_GetObjectItem(item, "t");
                    cJSON *c = cJSON_GetObjectItem(item, "c");
                    result += std::to_string(i + 1) + ". ";
                    if (t && strlen(t->valuestring) > 0) {
                        result += "[";
                        result += t->valuestring;
                        result += "] ";
                    }
                    if (c) result += c->valuestring;
                    result += "\n";
                }
                cJSON_Delete(arr);
                return result;
            });

        // 完成/删除某条备忘（按序号）
        mcp_server.AddTool("self.memo.done",
            "Mark a memo as done and remove it from the list.\n"
            "Use when user says: '第一条做完了', '删掉买牛奶那条', '完成了开会'\n"
            "Args:\n"
            "  `index`: 1-based index of the memo to remove. If unsure, call self.memo.list first.",
            PropertyList({
                Property("index", kPropertyTypeInteger, 1, 10)
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                int idx = properties["index"].value<int>();

                std::string json_str;
                {
                    Settings settings("memo", false);
                    json_str = settings.GetString("items", "[]");
                }

                cJSON *arr = cJSON_Parse(json_str.c_str());
                if (!arr) return std::string("备忘列表为空");

                int count = cJSON_GetArraySize(arr);
                if (idx < 1 || idx > count) {
                    cJSON_Delete(arr);
                    return std::string("序号无效，当前共") + std::to_string(count) + "条备忘";
                }

                // 获取被删除条目的内容用于反馈
                cJSON *removed = cJSON_GetArrayItem(arr, idx - 1);
                cJSON *c = cJSON_GetObjectItem(removed, "c");
                std::string removed_text = (c && c->valuestring) ? c->valuestring : "";

                cJSON_DeleteItemFromArray(arr, idx - 1);

                // 写回 NVS
                char *new_json = cJSON_PrintUnformatted(arr);
                {
                    Settings settings("memo", true);
                    settings.SetString("items", new_json);
                }
                cJSON_free(new_json);
                cJSON_Delete(arr);

                // 刷新屏幕
                if (display_) display_->RefreshMemoDisplay();
                ESP_LOGI(TAG, "备忘已完成: %s", removed_text.c_str());
                return std::string("已完成: ") + removed_text;
            });

        // 清空所有备忘
        mcp_server.AddTool("self.memo.clear",
            "Clear ALL memos / reminders / todos.\n"
            "Use when user says: '清空备忘', '全部删掉', 'clear all memos'",
            PropertyList(),
            [this](const PropertyList&) -> ReturnValue {
                {
                    Settings settings("memo", true);
                    settings.EraseKey("items");
                }
                if (display_) display_->RefreshMemoDisplay();
                ESP_LOGI(TAG, "所有备忘已清除");
                return std::string("所有备忘已清除");
            });

        // ===== TF 卡本地音乐（P1）=====
        // 播放/队列/切歌/停止/状态全部复用 self.music.* 那一套：
        // SdMusicLibrary 给出 /sdcard/... 路径，播放任务识别为本地文件源，
        // 因此 next / prev / stop / status 对卡里的歌同样生效。

        mcp_server.AddTool("self.sd_music.list",
            "List what is stored on the inserted TF (microSD) card: track count and the first track names. "
            "Use when the user asks '卡里有什么歌', 'TF 卡里有多少首歌', '看看本地歌单'.",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                auto& lib = SdMusicLibrary::getInstance();
                std::string status = lib.statusText();
                if (lib.count() == 0) {
                    return status;
                }
                std::string out = status + "。曲目：";
                const int total = lib.count();
                const int shown_max = (total < 10) ? total : 10;
                for (int i = 0; i < shown_max; ++i) {
                    const SdTrack& t = lib.at(i);
                    if (i > 0) {
                        out += "；";
                    }
                    out += (t.artist[0] != '\0') ? (std::string(t.artist) + " - " + t.title)
                                                 : std::string(t.title);
                }
                if (lib.count() > shown_max) {
                    out += " …";
                }
                return out;
            });

        mcp_server.AddTool("self.sd_music.play",
            "Play MP3 files stored on the TF (microSD) card. "
            "Use when the user says '播放卡里的歌', '放本地音乐', '放点音乐'（卡已插入时优先这条，最稳）, "
            "or names a song that exists on the card.\n"
            "Args:\n"
            "  `keyword`: artist / title / file-name substring; empty means queue the whole card.\n"
            "  `limit`: max tracks to queue, 1-20 (default 10).",
            PropertyList({
                Property("keyword", kPropertyTypeString, std::string("")),
                Property("limit", kPropertyTypeInteger, 10, 1, 20)
            }),
            [](const PropertyList& properties) -> ReturnValue {
                auto keyword = properties["keyword"].value<std::string>();
                int limit = properties["limit"].value<int>();

                auto& lib = SdMusicLibrary::getInstance();
                std::string err;
                // 开机后才插卡 / 之前没扫过 -> 这里现场挂载并扫描
                if (lib.count() == 0 && !lib.rescan(err)) {
                    return err;
                }

                std::vector<uint16_t> hits;
                lib.search(keyword, limit, hits);
                if (hits.empty()) {
                    char msg[192];
                    snprintf(msg, sizeof(msg), "TF 卡里没有匹配「%s」的曲目（卡上一共 %d 首）",
                             keyword.c_str(), lib.count());
                    return std::string(msg);
                }

                std::vector<Application::MusicTrack> tracks;
                for (uint16_t idx : hits) {
                    const SdTrack& t = lib.at(idx);
                    Application::MusicTrack mt;
                    mt.url = t.path;   // 以 '/' 开头 → 播放任务走本地文件源
                    mt.title = t.title;
                    mt.artist = t.artist;
                    // 同名 .lrc 自动配对（UTF-8 才会被使用，GBK 会被跳过并打日志）
                    mt.lyric_url = SdMusicLibrary::LrcPathFor(t.path);
                    tracks.push_back(std::move(mt));
                }
                if (!Application::GetInstance().PlayMusicPlaylist(tracks, 0)) {
                    return std::string("本地播放启动失败：音频输出可能被占用");
                }

                const auto& first = tracks[0];
                std::string label = first.artist.empty()
                    ? first.title : (first.artist + " - " + first.title);
                char msg[224];
                snprintf(msg, sizeof(msg), "正在播放 TF 卡：%s（已排入 %d 首，"
                         "可用 self.music.next 切歌、self.music.stop 停止）",
                         label.c_str(), static_cast<int>(tracks.size()));
                ESP_LOGI(TAG, "SD 卡播放: %s", label.c_str());
                return std::string(msg);
            });

        mcp_server.AddTool("self.sd_music.rescan",
            "Re-mount and re-scan the TF card. Use after the user swaps the card, adds files to it, "
            "or when self.sd_music.list says the card is not detected but the user just inserted it.",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                auto& lib = SdMusicLibrary::getInstance();
                std::string err;
                if (!lib.rescan(err)) {
                    return err;
                }
                char msg[128];
                snprintf(msg, sizeof(msg), "已重新扫描 TF 卡，共 %d 首，目录 %s",
                         lib.count(), lib.scannedDir().c_str());
                return std::string(msg);
            });
    }

    void InitializeLcdDisplay() {
        spi_display_config_t spi_config = {};
        spi_config.mosi = RLCD_MOSI_PIN;
        spi_config.scl = RLCD_SCK_PIN;
        spi_config.dc = RLCD_DC_PIN;
        spi_config.cs = RLCD_CS_PIN;
        spi_config.rst = RLCD_RST_PIN;
        display_ = new CustomLcdDisplay(NULL, NULL, RLCD_WIDTH, RLCD_HEIGHT,
            DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y,
            DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY, spi_config);
        
        // 启动天气站数据更新任务
        display_->StartDataUpdateTask();
    }

    uint16_t BatterygetVoltage(void) {
        static bool initialized = false;
        static adc_oneshot_unit_handle_t adc_handle;
        static adc_cali_handle_t cali_handle = NULL;
        if (!initialized) {
            adc_oneshot_unit_init_cfg_t init_config = {
                .unit_id = ADC_UNIT_1,
            };
            adc_oneshot_new_unit(&init_config, &adc_handle);
    
            adc_oneshot_chan_cfg_t ch_config = {
                .atten = ADC_ATTEN_DB_12,
                .bitwidth = ADC_BITWIDTH_12,
            };
            adc_oneshot_config_channel(adc_handle, ADC_CHANNEL_3, &ch_config);
    
            adc_cali_curve_fitting_config_t cali_config = {
                .unit_id = ADC_UNIT_1,
                .atten = ADC_ATTEN_DB_12,
                .bitwidth = ADC_BITWIDTH_12,
            };
            if (adc_cali_create_scheme_curve_fitting(&cali_config, &cali_handle) == ESP_OK) {
                initialized = true;
            }
        }

        if (initialized) {
            int raw_value = 0;
            int raw_voltage = 0;
            int voltage = 0;
            adc_oneshot_read(adc_handle, ADC_CHANNEL_3, &raw_value);
            adc_cali_raw_to_voltage(cali_handle, raw_value, &raw_voltage);
            voltage = raw_voltage * 3;  // 分压电阻比例
            return (uint16_t)voltage;
        }
        return 0;
    }

    uint8_t BatterygetPercent() {
        // 静态变量用于指数移动平均（EMA）滤波，消除 ADC 噪声导致的电量漂移
        static float ema_voltage = 0.0f;    // 平滑后的电压值
        static bool ema_initialized = false;
        const float alpha = 0.1f;           // 平滑系数：越小越平滑（0.1 ≈ 约 10 次采样才能跟上真实变化）

        // 采样 10 次取平均（减少瞬时噪声）
        int voltage = 0;
        for (uint8_t i = 0; i < 10; i++) {
            voltage += BatterygetVoltage();
        }
        voltage /= 10;

        // EMA 滤波：new_value = alpha * 当前值 + (1-alpha) * 历史值
        if (!ema_initialized) {
            ema_voltage = (float)voltage;
            ema_initialized = true;
        } else {
            ema_voltage = alpha * (float)voltage + (1.0f - alpha) * ema_voltage;
        }

        int smoothed = (int)(ema_voltage + 0.5f);  // 四舍五入
        // 电压→百分比映射（抛物线拟合）
        int percent = (-1 * smoothed * smoothed + 9016 * smoothed - 19189000) / 10000;
        percent = (percent > 100) ? 100 : (percent < 0) ? 0 : percent;
        return (uint8_t)percent;
    }

public:
    CustomBoard() : boot_button_(BOOT_BUTTON_GPIO), user_button_(USER_BUTTON_GPIO) {    
        InitializeI2c();
        InitializeSensors();  // 在 I2C 初始化后立即初始化传感器
        InitializeSdcard();   // SD 卡初始化（本地音乐播放需要）

        // 载入闹钟与倒计时（NVS 持久化，断电不丢）
        AlarmManager::getInstance().load();
        // 说明：原番茄钟的白噪音是外部音频的第二路，番茄钟下线后
        // 只剩音乐一路写 codec，Application::ExternalAudio 仲裁仍保留，
        // 便于以后重新引入第二路音频时直接复用。

        InitializeButtons();     
        InitializeTools();
        InitializeLcdDisplay();
    }

    virtual AudioCodec* GetAudioCodec() override {
        static BoxAudioCodec audio_codec(
            i2c_bus_, 
            AUDIO_INPUT_SAMPLE_RATE, 
            AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_MCLK, 
            AUDIO_I2S_GPIO_BCLK, 
            AUDIO_I2S_GPIO_WS, 
            AUDIO_I2S_GPIO_DOUT, 
            AUDIO_I2S_GPIO_DIN,
            AUDIO_CODEC_PA_PIN, 
            AUDIO_CODEC_ES8311_ADDR, 
            AUDIO_CODEC_ES7210_ADDR, 
            AUDIO_INPUT_REFERENCE);
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }

    virtual bool GetBatteryLevel(int &level, bool& charging, bool& discharging) override {
        charging = false;
        discharging = !charging;
        level = (int)BatterygetPercent();
        return true;
    }
};

DECLARE_BOARD(CustomBoard);
