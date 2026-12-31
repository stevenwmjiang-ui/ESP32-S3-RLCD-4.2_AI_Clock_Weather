// 数据更新后台任务
//
// 负责周期性更新屏幕上的动态数据：
// - NTP 时间同步 + 时间跳变保护
// - 时钟/日历更新（每分钟）
// - 天气数据更新（每 10 分钟）
// - 温湿度传感器读取
// - 电池状态 / WiFi 图标更新
// - AI 状态文字更新
// - 备忘闹钟检查

#include "custom_lcd_display.h"

#include <cmath>
#include <cstring>
#include <cJSON.h>
#include <sys/time.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_log.h>

#include "application.h"
#include "board.h"
#include "settings.h"
#include "assets/lang_config.h"
#include "managers/sensor_manager.h"
#include "managers/weather_manager.h"
#include "managers/alarm_manager.h"
#include "config.h"              // WEATHER_REFRESH_MIN（端侧天气调度）
#include "secret_config.h"       // 与 sensor_manager 一致，用板级目录内的同一份配置
                                 // （旧写法 "../../secret_config.h" 会指到 main/secret_config.h，
                                 //  两份内容相同但存在漂移风险）

// 声明状态栏图标（DataUpdateTask 需要更新图标）
LV_IMAGE_DECLARE(ui_img_wifi);
LV_IMAGE_DECLARE(ui_img_wifi_low);
LV_IMAGE_DECLARE(ui_img_wifi_off);
LV_IMAGE_DECLARE(ui_img_battery_full);
LV_IMAGE_DECLARE(ui_img_battery_medium);
LV_IMAGE_DECLARE(ui_img_battery_low);
LV_IMAGE_DECLARE(ui_img_battery_charging);

#include <atomic>
#include <cmath>
#include <memory>
#include <vector>
#include "audio_codec.h"

// ===== 合成铃音（决策 3：模仿老式电话铃"叮、叮"，清脆）=====
//
// 为什么不用 ogg 资源：本项目 common 目录下的 popup/vibration/success 都是
// **Ogg-Opus** 容器，AudioService::PlaySound() 按 OggS 分页解出 Opus 包；
// 而开发机上没有 ffmpeg / oggenc / sox，无法现场生成新的 ogg。
// 所以这里直接用 codec->OutputData() 合成波形 —— 零新增资源、不受分区余量限制，
// 而且音色完全可控。
//
// 音色设计：基频 1046.5Hz(C6) + 1.5 倍分音(1570Hz)，3ms 起音后指数衰减，
// 衰减系数越大越"脆"；一次响两声（间隔 130ms）就是"叮-叮"。
static const char *TAG = "DataUpdate";

namespace {

struct BellConfig {
    int dings;
    int on_ms;
    int gap_ms;
    float base_freq;
};

// 同一时刻只允许一路铃声，避免叠音爆音
std::atomic<bool> g_bell_busy{false};

void BellTaskBody(void* arg) {
    std::unique_ptr<BellConfig> cfg(static_cast<BellConfig*>(arg));
    auto codec = Board::GetInstance().GetAudioCodec();
    if (codec == nullptr) {
        g_bell_busy.store(false);
        vTaskDelete(nullptr);
        return;
    }
    int sr = codec->output_sample_rate();
    int ch = codec->output_channels();
    if (sr <= 0) sr = 24000;
    if (ch <= 0) ch = 1;
    if (!codec->output_enabled()) {
        codec->EnableOutput(true);
    }

    for (int d = 0; d < cfg->dings; ++d) {
        const int samples = static_cast<int>((static_cast<int64_t>(sr) * cfg->on_ms) / 1000);
        if (samples <= 0) break;
        std::vector<int16_t> buf(static_cast<size_t>(samples) * ch, 0);
        const float f1 = cfg->base_freq;
        const float f2 = cfg->base_freq * 1.5f;
        for (int i = 0; i < samples; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(sr);
            // 起音 3ms 防爆音，之后快速衰减 -> 清脆
            float env = (t < 0.003f) ? (t / 0.003f) : expf(-7.0f * (t - 0.003f));
            float v = 0.62f * sinf(2.0f * static_cast<float>(M_PI) * f1 * t)
                    + 0.38f * sinf(2.0f * static_cast<float>(M_PI) * f2 * t);
            int32_t s = static_cast<int32_t>(v * env * 19000.0f);
            if (s > 32000) s = 32000;
            if (s < -32000) s = -32000;
            for (int c = 0; c < ch; ++c) {
                buf[static_cast<size_t>(i) * ch + c] = static_cast<int16_t>(s);
            }
        }
        codec->OutputData(buf);
        if (d + 1 < cfg->dings) {
            vTaskDelay(pdMS_TO_TICKS(cfg->gap_ms));
        }
    }
    g_bell_busy.store(false);
    vTaskDelete(nullptr);
}

// 异步播放：另起短任务，避免阻塞 DataUpdateTask 的界面刷新
void PlayBell(int dings, int on_ms, int gap_ms, float base_freq) {
    bool expected = false;
    if (!g_bell_busy.compare_exchange_strong(expected, true)) {
        return;   // 上一声还在放，直接丢弃这次，避免排队堆积
    }
    auto* cfg = new BellConfig{dings, on_ms, gap_ms, base_freq};
    if (xTaskCreate(BellTaskBody, "bell", 3072, cfg, 3, nullptr) != pdPASS) {
        delete cfg;
        g_bell_busy.store(false);
        ESP_LOGW(TAG, "铃声任务创建失败");
    }
}

}  // namespace

void CustomLcdDisplay::StartDataUpdateTask() {
    // 暂时停用板载和风天气 API 配置，改为由 MCP 工具写入天气缓存
    // WeatherManager::getInstance().setApiConfig(
    //     WEATHER_API_KEY,
    //     WEATHER_API_HOST
    // );
    
    // 栈从 16KB 下调到 8KB，给音频/MQTT 留更多 SRAM 余量
    // 优先级保持较低，避免与语音收发实时链路抢占 CPU
    xTaskCreate(DataUpdateTask, "weather_ui_update", 8192, this, 2, &update_task_handle_);
}

void CustomLcdDisplay::DataUpdateTask(void *arg) {
    CustomLcdDisplay *self = (CustomLcdDisplay *)arg;
    bool time_synced = false;
    
    // NTP 指数退避重试参数
    int ntp_retry_count = 0;
    const int NTP_MAX_RETRIES = 5;            // 最多重试 5 次后放弃
    uint32_t ntp_retry_delay_ms = 1000;       // 初始延迟 1 秒，每次翻倍（1s, 2s, 4s, 8s, 16s）
    uint32_t ntp_last_sync_ms = 0;            // 上次 NTP 同步成功的时间（用于 24 小时校准）
    const uint32_t NTP_RESYNC_INTERVAL = 24 * 60 * 60 * 1000;  // 24 小时（毫秒）
    
    // 电池电量变化很慢，降频采样可显著减轻 ADC 和 UI 刷新压力
    const uint32_t BATTERY_POLL_INTERVAL = 10 * 1000;           // 每 10 秒采样一次
    uint32_t last_battery_poll_ms = 0;
    int cached_battery_level = 0;
    bool cached_charging = false, cached_discharging = false;
    bool battery_cached = false;

    // 端侧天气（Open-Meteo）调度状态
    bool weather_synced = false;
    uint32_t weather_last_sync_ms = 0;
    uint32_t weather_last_try_ms = 0;
    uint32_t weather_retry_delay_ms = 0;   // 失败退避，0 = 无需等待
    
    // 等待一会让系统启动完成
    vTaskDelay(pdMS_TO_TICKS(3000));
    
    // 记录进入 idle 的时刻，用于"连续 idle 足够久才发网络请求"的保护
    uint32_t idle_since_ms = 0;
    
    // 初始化活动时间（系统启动算一次活动）
    self->last_activity_ms_ = xTaskGetTickCount() * portTICK_PERIOD_MS;
    
    // 用于备忘闹钟检查的时间信息（在锁外使用）
    struct tm timeinfo;
    
    // 时区设置只需初始化一次，避免每秒 setenv/tzset 带来的系统开销
    setenv("TZ", TIMEZONE_STRING, 1);
    tzset();
    
    while (1) {
        auto& app = Application::GetInstance();
        DeviceState ds = app.GetDeviceState();
        
        // 判断网络是否已连接（必须不是 starting、配网、未知等前期状态）
        bool network_connected = (ds != kDeviceStateStarting && 
                                  ds != kDeviceStateWifiConfiguring &&
                                  ds != kDeviceStateUnknown);
        
        uint32_t now_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
        const bool in_audio_session = (ds == kDeviceStateConnecting ||
                                       ds == kDeviceStateListening ||
                                       ds == kDeviceStateSpeaking);

        // ===== 连续 idle 计时 =====
        // NTP / 天气等网络请求必须在"连续 idle 超过 N 秒"后才发，
        // 防止刚开机或刚结束对话就发 HTTPS 请求，和下一次唤醒撞车导致首句卡顿
        const uint32_t IDLE_GUARD_MS = 5000;  // 连续 idle 至少 5 秒才允许网络请求
        if (ds == kDeviceStateIdle) {
            if (idle_since_ms == 0) {
                idle_since_ms = now_ms;
            }
        } else {
            idle_since_ms = 0;  // 非 idle 立刻重置
        }
        bool idle_long_enough = (idle_since_ms > 0 && (now_ms - idle_since_ms >= IDLE_GUARD_MS));
        
        // ===== NTP 时间同步 =====
        // 仅在连续 idle 足够久后同步，避免与 AI 对话抢网络/内存
        if (network_connected && idle_long_enough) {
            bool should_sync = false;
            
            if (!time_synced && ntp_retry_count < NTP_MAX_RETRIES) {
                // 首次同步：未同步且未超过最大重试次数
                should_sync = true;
            } else if (time_synced && ntp_last_sync_ms > 0 && 
                       (now_ms - ntp_last_sync_ms > NTP_RESYNC_INTERVAL)) {
                // 定期校准：已同步但超过 24 小时，重新同步一次
                ESP_LOGI(TAG, "距上次 NTP 同步已超过 24 小时，重新校准...");
                should_sync = true;
            }
            
            if (should_sync) {
                ESP_LOGI(TAG, "同步 NTP 时间 (第 %d 次)...", ntp_retry_count + 1);
                SensorManager::getInstance().syncNtpTime();
                
                // 检查时间是否合理（年份 > 2024 说明同步成功了）
                time_t now_check;
                struct tm check_info;
                time(&now_check);
                localtime_r(&now_check, &check_info);
                if (check_info.tm_year + 1900 >= 2024) {
                    time_synced = true;
                    ntp_retry_count = 0;           // 重置重试计数
                    ntp_retry_delay_ms = 1000;     // 重置退避延迟
                    ntp_last_sync_ms = now_ms;     // 记录同步成功时间
                    self->last_min_ = -1;          // 强制刷新 UI
                    time(&self->last_valid_epoch_);
                    ESP_LOGI(TAG, "NTP 同步成功: %04d-%02d-%02d %02d:%02d",
                             check_info.tm_year + 1900, check_info.tm_mon + 1, check_info.tm_mday,
                             check_info.tm_hour, check_info.tm_min);
                } else {
                    ntp_retry_count++;
                    ESP_LOGW(TAG, "NTP 同步失败（年份=%d），第 %d/%d 次，%d 秒后重试", 
                             check_info.tm_year + 1900, ntp_retry_count, NTP_MAX_RETRIES,
                             (int)(ntp_retry_delay_ms / 1000));
                    // 指数退避等待后再继续循环
                    vTaskDelay(pdMS_TO_TICKS(ntp_retry_delay_ms));
                    ntp_retry_delay_ms *= 2;  // 下次翻倍：1s → 2s → 4s → 8s → 16s
                    if (ntp_retry_delay_ms > 16000) ntp_retry_delay_ms = 16000;
                    
                    if (ntp_retry_count >= NTP_MAX_RETRIES) {
                        ESP_LOGE(TAG, "NTP 同步已失败 %d 次，放弃重试（使用 RTC 时间）", NTP_MAX_RETRIES);
                    }
                }
            }
        }
        
        // ===== 天气更新（端侧 Open-Meteo，免 Key / 免定位 / 无 gzip）=====
        // 必须在 DisplayLockGuard 之外执行：HTTPS 握手 + 请求可能耗时 1~3 秒，
        // 持锁会卡住 LVGL 任务与语音链路。
        // 复用 NTP 同款“连续 idle >= 5s”保护，避免和对话抢网络/内存。
        if (network_connected && idle_long_enough) {
            const uint32_t weather_interval_ms = (uint32_t)WEATHER_REFRESH_MIN * 60u * 1000u;
            // MCP 换城市会置 refresh 标志，要求立刻重拉（不必等满 30 分钟）
            bool force_refresh = WeatherManager::getInstance().hasRefreshRequest();
            bool should_fetch = force_refresh || (!weather_synced) ||
                (weather_last_sync_ms > 0 && (now_ms - weather_last_sync_ms) > weather_interval_ms);

            if (should_fetch &&
                (weather_retry_delay_ms == 0 || (now_ms - weather_last_try_ms) >= weather_retry_delay_ms)) {
                weather_last_try_ms = now_ms;
                WeatherManager::getInstance().clearRefreshRequest();
                bool ok = WeatherManager::getInstance().updateOpenMeteo();
                if (ok) {
                    weather_synced = true;
                    weather_last_sync_ms = now_ms;
                    weather_retry_delay_ms = 0;
                    // 强制下一轮把新天气写进 label（去抖缓存置脏）
                    self->shown_weather_text_.clear();
                } else {
                    weather_retry_delay_ms = (weather_retry_delay_ms == 0)
                        ? 60u * 1000u : weather_retry_delay_ms * 2u;
                    const uint32_t cap = (uint32_t)WEATHER_REFRESH_MIN * 60u * 1000u;
                    if (weather_retry_delay_ms > cap) weather_retry_delay_ms = cap;
                    ESP_LOGW(TAG, "天气拉取失败，%u 秒后重试", (unsigned)(weather_retry_delay_ms / 1000));
                }
            }
        }
        
        // ===== 时间获取（在锁外也需要用，所以先获取）=====
        time_t now;
        time(&now);
        localtime_r(&now, &timeinfo);
        
        // 记录本轮是否分钟变了（备忘闹钟检查也要用）
        bool minute_changed = (timeinfo.tm_min != self->last_min_);
        
        // ===== UI 更新（每秒）=====
        // 🔑 如果正在显示系统信息滚动，跳过整个 UI 更新块（避免锁竞争）
        if (!self->showing_system_info_) {
            DisplayLockGuard lock(self);
            
            // 时间跳变保护：仅在 NTP 同步成功之后才“武装”（time_synced && last_valid_epoch_>0）。
            // last_valid_epoch_ 每轮跟随 now 重新基准，因此 drift 正常 ≈ 1s（省电模式 ≈5s），
            // 它能抓到的是“两次轮询之间发生的时间跳变”（>2 小时），而不是长期慢漂。
            // 注意：开机阶段 NTP 尚未成功时本保护未生效——历史上那次 +8h 跳变
            // 就发生在这个窗口（来源是 ota.cc 把 timezone_offset 写进了 UTC epoch，
            // 该问题已在 main/ota.cc 修复），所以这里保留为兜底而非主防线。
            if (time_synced && self->last_valid_epoch_ > 0) {
                long drift = (long)(now - self->last_valid_epoch_);
                // 正常每秒循环 drift ≈ 1s，如果绝对值 > 7200s（2小时），肯定异常
                if (drift < -7200 || drift > 7200) {
                    ESP_LOGW(TAG, "系统时间被篡改（偏差 %ld 秒），从 RTC 恢复", drift);
                    // 必须零初始化：getRtcTime() 不填 tm_isdst，
                    // 栈上垃圾值直接进 mktime() 属于未定义行为。
                    struct tm rtc_tm = {};
                    SensorManager::getInstance().getRtcTime(&rtc_tm);
                    rtc_tm.tm_isdst = 0;   // 中国无夏令时，固定 0
                    time_t rtc_epoch = mktime(&rtc_tm);
                    if (rtc_epoch > 1700000000) {
                        struct timeval tv = { .tv_sec = rtc_epoch, .tv_usec = 0 };
                        settimeofday(&tv, NULL);
                        time(&now);
                        localtime_r(&now, &timeinfo);
                        self->last_min_ = -1;
                        minute_changed = true;  // 时间恢复后强制触发
                        ESP_LOGI(TAG, "已从 RTC 恢复: %02d:%02d", timeinfo.tm_hour, timeinfo.tm_min);
                    }
                }
                self->last_valid_epoch_ = now;
            }
            
            // 每分钟或强制刷新时更新 UI
            if (minute_changed) {
                char time_buf[16];
                strftime(time_buf, sizeof(time_buf), "%H:%M", &timeinfo);
                if (self->time_label_) lv_label_set_text(self->time_label_, time_buf);
                if (self->music_time_label_) lv_label_set_text(self->music_time_label_, time_buf);
                if (self->alarm_time_label_) lv_label_set_text(self->alarm_time_label_, time_buf);
                if (self->radio_time_label_) lv_label_set_text(self->radio_time_label_, time_buf);
                // 闹钟/电台页状态栏日期带星期（中文短名，避免依赖 locale 的 %a）
                char adate[32];
                strftime(adate, sizeof(adate), "%Y.%m.%d", &timeinfo);
                {
                    static const char* kWeekCn[7] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};
                    std::string dt = std::string(adate) + " " + kWeekCn[timeinfo.tm_wday % 7];
                    if (self->alarm_date_label_) lv_label_set_text(self->alarm_date_label_, dt.c_str());
                    if (self->radio_date_label_) lv_label_set_text(self->radio_date_label_, dt.c_str());
                }

                // 待机页顶栏日期（UI 01: "2025.12.11"）。
                // 直接由系统本地时间格式化，不再依赖 weather_ui 里的 LVGL 定时器
                // 去“反解”标签文本（旧做法在 newlib C locale 下 strftime("%a")
                // 返回 "Sun"，与硬编码的 "SUN" 比较永远失败 -> 星期恒为“周三”）。
                char date_buf[16];
                strftime(date_buf, sizeof(date_buf), "%Y.%m.%d", &timeinfo);
                if (self->day_label_) lv_label_set_text(self->day_label_, date_buf);

                // 兼容旧日历卡片布局（当前待机页没有该控件，判空自动跳过）
                char day_num_buf[8];
                snprintf(day_num_buf, sizeof(day_num_buf), "%d", timeinfo.tm_mday);
                if (self->date_num_label_) lv_label_set_text(self->date_num_label_, day_num_buf);

                self->last_min_ = timeinfo.tm_min;
                ESP_LOGI(TAG, "时间已更新: %s, %s", time_buf, date_buf);
            }
        }  // DisplayLockGuard 自动释放

        // ===== 闹钟 / 倒计时判定（在锁外做数据计算，只有需要动屏幕时才加锁）=====
        // 注意：备忘的 time 定时提醒已废弃，所有定时提醒统一由闹钟承担，
        // 避免出现两套提醒互相抢屏、互相静音。
        int fired_alarm = -1;
        bool countdown_done = false;
        std::string countdown_label_snapshot;
        auto& alarms = AlarmManager::getInstance();

        // time_synced 门控：开机初期 RTC 可能是旧时间，不拦住就会立刻误响
        if (time_synced) {
            if (minute_changed) {
                fired_alarm = alarms.tickMinute(timeinfo);
            }
            if (alarms.countdownActive()) {
                countdown_label_snapshot = alarms.countdownLabel();
                countdown_done = alarms.countdownDue(now);
            }
        }

        if (fired_alarm >= 0 || countdown_done) {
            DisplayLockGuard alert_lock(self);
            if (fired_alarm >= 0) {
                // 决策 4：最长 60 秒、每 3 秒一组"叮-叮"
                alarms.startRinging(fired_alarm, AlarmManager::kRingSeconds * 1000,
                                    AlarmManager::kRingIntervalMs, AlarmManager::kRingAlarm);
                const std::string what = alarms.ringingText();
                char alert_buf[112];
                snprintf(alert_buf, sizeof(alert_buf), "闹钟 %s · 按 BOOT 或说「停止」关闭",
                         what.c_str());
                ESP_LOGI(TAG, "🔔 闹钟触发，切到闹钟页: %s", what.c_str());
                // 响铃时强制占用闹钟页（决策 6），并取消"对话结束回待机"的待办
                self->display_mode_ = MODE_ALARM;
                self->auto_chat_page_ = false;
                self->NotifyUserActivity();
                self->ApplyDisplayMode();
                self->UpdateAlarmPageInternal();
                // 决策 3：用合成铃音，Alert 不再带 popup.ogg，避免两种声音叠加
                app.Alert("闹钟", alert_buf, "happy", "");
                PlayBell(2, 170, 130, 1046.5f);
            } else {
                // 决策 2：倒计时结束响铃 5 秒（每 800ms 一声）
                alarms.startRinging(-1, AlarmManager::kCountdownRingMs,
                                    AlarmManager::kCountdownBeepMs, AlarmManager::kRingCountdown);
                char alert_buf[112];
                if (!countdown_label_snapshot.empty()) {
                    snprintf(alert_buf, sizeof(alert_buf), "倒计时结束：%s",
                             countdown_label_snapshot.c_str());
                } else {
                    snprintf(alert_buf, sizeof(alert_buf), "倒计时结束");
                }
                ESP_LOGI(TAG, "⏳ 倒计时结束，响铃 5 秒并切到闹钟页");
                self->display_mode_ = MODE_ALARM;
                self->auto_chat_page_ = false;
                self->NotifyUserActivity();
                self->ApplyDisplayMode();
                self->UpdateAlarmPageInternal();
                app.Alert("倒计时", alert_buf, "happy", "");
                PlayBell(2, 170, 130, 1046.5f);
            }
        }

        // ===== 其他 UI 更新（需要重新获取锁）=====
        // 🔑 如果正在显示系统信息滚动，跳过 UI 更新（避免锁竞争）
        if (!self->showing_system_info_) {
            DisplayLockGuard lock(self);
            static uint32_t last_noncritical_ui_update_ms = 0;
            const bool allow_noncritical_update =
                !in_audio_session ||
                last_noncritical_ui_update_ms == 0 ||
                (now_ms - last_noncritical_ui_update_ms >= 5000);

            // 对话期间将非关键 UI/传感器刷新降频到 5 秒一次，避免与语音链路抢占 CPU
            if (allow_noncritical_update) {
                last_noncritical_ui_update_ms = now_ms;

                // 2. 温湿度更新
                SensorData sd = SensorManager::getInstance().getTempHumidity();
                if (sd.valid) {
                    if (fabs(sd.temperature - self->last_temp_) > 0.2f || fabs(sd.humidity - self->last_humi_) > 1.0f) {
                        char buf[32];
                        snprintf(buf, sizeof(buf), "%.1f°C  %.0f%%", sd.temperature, sd.humidity);
                        if (self->sensor_label_) lv_label_set_text(self->sensor_label_, buf);
                        if (self->music_sensor_label_) lv_label_set_text(self->music_sensor_label_, buf);
                        self->last_temp_ = sd.temperature;
                        self->last_humi_ = sd.humidity;
                    }
                }

                // 3. 天气更新（待机页顶栏显示 "晴 8°C"，内容变化时才刷新，避免无效重绘）
                WeatherData wd = WeatherManager::getInstance().getLatestData();
                if (wd.valid && self->weather_label_) {
                    char weather_buf[48];
                    if (wd.text.empty()) {
                        snprintf(weather_buf, sizeof(weather_buf), "%s°C", wd.temp.c_str());
                    } else {
                        snprintf(weather_buf, sizeof(weather_buf), "%s %s°C",
                                 wd.text.c_str(), wd.temp.c_str());
                    }
                    if (self->shown_weather_text_ != weather_buf) {
                        lv_label_set_text(self->weather_label_, weather_buf);
                        self->shown_weather_text_ = weather_buf;
                    }
                }

                // 4. 电池状态更新（采样降频 + 变化更新）
                auto& board = Board::GetInstance();
                if (!battery_cached || last_battery_poll_ms == 0 ||
                    (now_ms - last_battery_poll_ms >= BATTERY_POLL_INTERVAL)) {
                    int level = 0;
                    bool charging = false, discharging = false;
                    if (board.GetBatteryLevel(level, charging, discharging)) {
                        cached_battery_level = level;
                        cached_charging = charging;
                        cached_discharging = discharging;
                        battery_cached = true;
                        last_battery_poll_ms = now_ms;
                    }
                }

                if (battery_cached) {
                    int icon_mode = 2;
                    if (cached_charging) {
                        icon_mode = 3;
                    } else if (cached_battery_level < 20) {
                        icon_mode = 0;
                    } else if (cached_battery_level < 60) {
                        icon_mode = 1;
                    }

                    if (icon_mode != self->shown_battery_icon_) {
                        const void* icon_src = &ui_img_battery_full;
                        if (icon_mode == 3) icon_src = &ui_img_battery_charging;
                        else if (icon_mode == 0) icon_src = &ui_img_battery_low;
                        else if (icon_mode == 1) icon_src = &ui_img_battery_medium;

                        if (self->battery_icon_img_) {
                            lv_image_set_src(self->battery_icon_img_, icon_src);
                        }
                        if (self->music_battery_icon_img_) {
                            lv_image_set_src(self->music_battery_icon_img_, icon_src);
                        }
                        if (self->alarm_battery_icon_img_) {
                            lv_image_set_src(self->alarm_battery_icon_img_, icon_src);
                        }
                        if (self->radio_battery_icon_img_) {
                            lv_image_set_src(self->radio_battery_icon_img_, icon_src);
                        }
                        self->shown_battery_icon_ = icon_mode;
                    }

                    if (cached_battery_level != self->shown_battery_level_) {
                        char bat_buf[16];
                        snprintf(bat_buf, sizeof(bat_buf), "%d%%", cached_battery_level);
                        if (self->battery_pct_label_) lv_label_set_text(self->battery_pct_label_, bat_buf);
                        if (self->music_battery_pct_label_) lv_label_set_text(self->music_battery_pct_label_, bat_buf);
                        if (self->alarm_battery_pct_label_) lv_label_set_text(self->alarm_battery_pct_label_, bat_buf);
                        if (self->radio_battery_pct_label_) lv_label_set_text(self->radio_battery_pct_label_, bat_buf);
                        self->shown_battery_level_ = cached_battery_level;
                    }

                    // 低电量提醒（对齐原版行为）：
                    // - 放电且低于 20% 时显示弹窗并播一次提示音
                    // - 回升到 25% 及以上（或进入充电）后隐藏，避免 19/20% 抖动反复闪烁
                    static bool low_battery_popup_visible = false;
                    const bool should_show_low_battery = (!cached_charging && cached_discharging && cached_battery_level < 20);
                    const bool should_hide_low_battery = (cached_charging || !cached_discharging || cached_battery_level >= 25);
                    if (self->low_battery_popup_) {
                        if (!low_battery_popup_visible && should_show_low_battery) {
                            lv_obj_remove_flag(self->low_battery_popup_, LV_OBJ_FLAG_HIDDEN);
                            app.PlaySound(Lang::Sounds::OGG_LOW_BATTERY);
                            low_battery_popup_visible = true;
                        } else if (low_battery_popup_visible && should_hide_low_battery) {
                            lv_obj_add_flag(self->low_battery_popup_, LV_OBJ_FLAG_HIDDEN);
                            low_battery_popup_visible = false;
                        }
                    }
                }

                // 5. WiFi 图标更新（状态变化时才更新；切页时 shown_wifi_state_ 被置 -1 强制重绘）
                if (static_cast<int>(ds) != self->shown_wifi_state_) {
                    const void* wifi_src = &ui_img_wifi_off;
                    if (ds != kDeviceStateStarting && ds != kDeviceStateWifiConfiguring) {
                        wifi_src = &ui_img_wifi;
                    } else if (ds == kDeviceStateWifiConfiguring) {
                        wifi_src = &ui_img_wifi_low;
                    }
                    if (self->wifi_icon_img_) {
                        lv_image_set_src(self->wifi_icon_img_, wifi_src);
                    }
                    if (self->music_wifi_icon_img_) {
                        lv_image_set_src(self->music_wifi_icon_img_, wifi_src);
                    }
                    if (self->alarm_wifi_icon_img_) {
                        lv_image_set_src(self->alarm_wifi_icon_img_, wifi_src);
                    }
                    if (self->radio_wifi_icon_img_) {
                        lv_image_set_src(self->radio_wifi_icon_img_, wifi_src);
                    }
                    self->shown_wifi_state_ = static_cast<int>(ds);
                }
            }

            // 6. AI 状态更新
            static DeviceState last_ds = kDeviceStateUnknown;
            if (ds != last_ds) {
                // AI 状态发生变化（对话、聆听等），视为用户活动
                if (ds == kDeviceStateListening || ds == kDeviceStateSpeaking || 
                    ds == kDeviceStateConnecting) {
                    self->NotifyUserActivity();
                }

                // 更新左侧表情区域（显示当前状态简称）
                const char* emotion_text = "待命";
                const char* status_text = "";
                switch (ds) {
                    case kDeviceStateConnecting:      emotion_text = "连接"; status_text = "连接中..."; break;
                    case kDeviceStateListening:       emotion_text = "聆听"; status_text = "聆听中..."; break;
                    case kDeviceStateSpeaking:        emotion_text = "说话"; status_text = "说话中..."; break;
                    case kDeviceStateStarting:        emotion_text = "启动"; status_text = "启动中..."; break;
                    case kDeviceStateWifiConfiguring: emotion_text = "配网"; break;   // 详细文案由 Alert() -> SetChatMessage 设置
                    case kDeviceStateUpgrading:       emotion_text = "升级"; status_text = "升级中..."; break;
                    case kDeviceStateActivating:      emotion_text = "激活"; break;   // 详细文案由 Alert() -> SetChatMessage 设置
                    case kDeviceStateFatalError:      emotion_text = "错误"; status_text = "发生错误"; break;
                    case kDeviceStateIdle:            emotion_text = "待命"; break;   // 空闲时表情由 SetEmotion 管理
                    default: break;
                }
                if (self->emotion_label_) {
                    lv_label_set_text(self->emotion_label_, emotion_text);
                }
                if (self->music_emotion_label_) {
                    lv_label_set_text(self->music_emotion_label_, emotion_text);
                }
                // 闹钟响铃期间不覆盖页面文案（响铃视图由 UpdateAlarmPageInternal 独占）
                bool alarm_ringing = AlarmManager::getInstance().isRinging();

                // 问题 1 修正：响铃期间用户一唤醒就立刻静音。
                // 小智没有"常听命令词"，必须靠唤醒词进入会话，所以直接说「停止」是不会被识别的；
                // 与其要求用户"唤醒 + 停止"两步，不如让"唤醒"这个动作本身就把铃声关掉。
                if (alarm_ringing && in_audio_session) {
                    AlarmManager::getInstance().dismiss();
                    alarm_ringing = false;
                    ESP_LOGI(TAG, "🔕 检测到用户唤醒，自动停止响铃");
                    self->UpdateAlarmPageInternal();
                }

                // 非说话/配网/激活状态时更新右侧文字（这些状态由 Alert/SetChatMessage 管理详细信息）
                if (ds != kDeviceStateSpeaking && ds != kDeviceStateWifiConfiguring &&
                    ds != kDeviceStateActivating && self->chat_status_label_ && strlen(status_text) > 0) {
                    // 状态短文案（如“聆听中...”）必须强制不滚动，避免继承上一条长文本动画
                    self->SetShowingSystemInfo(false);
                    lv_anim_delete(self->chat_status_label_, nullptr);
                    lv_label_set_long_mode(self->chat_status_label_, LV_LABEL_LONG_WRAP);
                    lv_obj_align(self->chat_status_label_, LV_ALIGN_LEFT_MID, 64 + 20, 0);
                    lv_label_set_text(self->chat_status_label_, status_text);
                }
                // 对话页顶栏状态文字（UI 02 中 "Listening..." 的位置）。
                // 关键：这里不能再写 music_chat_status_label_ —— 那是正文标签，
                // 被状态短文案覆盖就会出现“正文里混进 聆听中... / 句首出现异常字符”。
                // 统一走 SetDeviceStateText()：音乐覆盖层生效时它只暂存，退出后还原。
                {
                    const char* state_text = (strlen(status_text) > 0) ? status_text : emotion_text;
                    self->SetDeviceStateText(state_text);
                }
                // 闹钟页的 AI 框由 chat_history_ 统一渲染（SetChatMessage / RenderChatHistory），
                // 这里不再单独写状态短文案，避免和正文内容互相覆盖。
                // ===== 对话自动切页 =====
                // 一开始交互就进对话页（music 页已重做为对话页），回到空闲再自动回待机页。
                // 注意：本块已经持有 DisplayLockGuard，esp_lvgl_port 的锁虽然是递归锁，
                // 但这里仍直接改 display_mode_ + 调用无锁版 ApplyDisplayMode()，
                // 避免重复加锁/解锁的开销与歧义。
                {
                    const bool needs_attention = (ds == kDeviceStateWifiConfiguring ||
                                                  ds == kDeviceStateActivating ||
                                                  ds == kDeviceStateFatalError);
                    if ((in_audio_session || needs_attention) && !alarm_ringing) {
                        // ⚠️ 登记"交互结束后要回待机页"必须放在 display_mode_ 判断之外。
                        // 音乐播放时 SwitchToMusicPage() 已经把页面切到对话页，
                        // 若只在"需要切页"的分支里置标志，标志永远是 false ——
                        // 于是「播放中唤醒 → 说停止播放 → 回到空闲」这条路径
                        // 没有任何逻辑把屏幕切回大时钟，一直卡在对话页显示"待命"。
                        self->auto_chat_page_ = true;
                        if (self->display_mode_ != MODE_MUSIC) {
                            self->display_mode_ = MODE_MUSIC;
                            self->ApplyDisplayMode();
                            ESP_LOGI(TAG, "对话开始（状态 %d），自动切换到对话页", static_cast<int>(ds));
                        }
                        // 新一轮聆听开始时清掉上一轮历史（缓冲 + 滚动位置一起复位）
                        if (ds == kDeviceStateListening) {
                            self->ResetChatHistoryInternal();
                        }
                    }
                    // 返回待机页的判定放在下面的每秒分支里（6.6），不在状态跳变边沿做：
                    // 边沿只有一次机会，若那一刻音乐还在播/番茄钟在跑就会错过，
                    // 之后再也没有状态变化把页面切回去。
                }

                last_ds = ds;
            }

            // 6.5 长按系统信息：15 秒展示结束后返回待机页
            //     （只在设备空闲、且没有音乐播放时抢回页面；用有符号差值比较，tick 回绕安全）
            if (self->system_info_until_ms_ != 0) {
                uint32_t tick_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
                if (static_cast<int32_t>(self->system_info_until_ms_ - tick_ms) <= 0) {
                    self->system_info_until_ms_ = 0;
                    if (ds == kDeviceStateIdle && self->display_mode_ == MODE_MUSIC &&
                        !app.IsMusicPlaying()) {
                        self->display_mode_ = MODE_WEATHER;
                        self->ApplyDisplayMode();
                        ESP_LOGI(TAG, "系统信息展示结束，返回待机页");
                    }
                }
            }

            // 6.6 交互/播放结束后返回待机大时钟（每秒判定）
            //     条件全部满足才切，并且不满足时保留待办（不清标志）：
            //       - 设备空闲（不在聆听/说话/连接）
            //       - 当前停在对话页
            //       - 没有音乐在播（刚说"停止播放"时 IsMusicPlaying 已经变 false）
            //       - 番茄钟没在跑（番茄钟页面优先）
            if (self->auto_chat_page_ && ds == kDeviceStateIdle &&
                self->display_mode_ == MODE_MUSIC && !app.IsMusicPlaying() &&
                !AlarmManager::getInstance().isRinging() && !app.IsRadioPlaying()) {
                self->display_mode_ = MODE_WEATHER;
                self->ApplyDisplayMode();
                self->auto_chat_page_ = false;
                ESP_LOGI(TAG, "交互/播放结束，返回待机大时钟页");
            }

            // 7. 对话页慢速滚动驱动（1 行 / 秒）
            //    - 有被节流挡住的更新：先补渲染一次；
            //    - 否则仅在对话页可见、且正文确实溢出可视区时才滚一行；
            //    - 内容不溢出时完全不产生刷屏，避免 RLCD 无谓闪烁。
            if (self->chat_dirty_) {
                self->RenderChatHistory(false);
            } else if (self->IsMusicMode()) {
                self->StepChatScroll();
            }
        }  // DisplayLockGuard 自动释放

        // ===== 闹钟 / 倒计时页刷新 + 响铃驱动 =====
        // 每秒一次：响铃重播提示音、闹钟页内容按需重绘。
        // 放在锁外判断，只有确实需要动屏幕时才加锁，减少与语音链路的锁竞争。
        {
            auto& mgr = AlarmManager::getInstance();
            const uint32_t tick_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;

            // ringTick 内部负责：按各自间隔重播、超时自动停
            if (mgr.ringTick(tick_ms)) {
                // 决策 3：合成"叮-叮"电话铃（每组两声，声间隔 130ms）
                PlayBell(2, 170, 130, 1046.5f);
                ESP_LOGI(TAG, "🔔 响铃中…（剩余 %d 秒）", mgr.ringSecondsLeft(tick_ms));
            }

            // 闹钟页可见时每秒重绘一次功能区（内部有变化检测，值没变不会刷屏）。
            // 响铃超时自动停后，这里也会自然切回列表视图。
            if (self->display_mode_ == MODE_ALARM && !self->showing_system_info_) {
                DisplayLockGuard alarm_lock(self);
                self->UpdateAlarmPageInternal();
            }

            // 电台页：播放中每秒刷新"已听时长"；停止且设备空闲则回待机大时钟
            if (self->display_mode_ == MODE_RADIO && !self->showing_system_info_) {
                DisplayLockGuard radio_lock(self);
                self->UpdateRadioPageInternal();
                if (self->radio_page_engaged_ && ds == kDeviceStateIdle &&
                    !app.IsRadioPlaying() && !app.IsMusicPlaying()) {
                    self->radio_page_engaged_ = false;
                    self->display_mode_ = MODE_WEATHER;
                    self->ApplyDisplayMode();
                    ESP_LOGI(TAG, "电台已停止，返回待机大时钟页");
                }
            }
        }

        // ===== 省电模式检测 =====
        // 5 分钟无活动（无按钮、无 AI 对话）时进入省电模式，降低刷新频率
        // 注意：必须重新取当前时间，因为 NotifyUserActivity() 可能在本轮循环中
        // 被 AI 状态变化触发过，如果用循环开头的 now_ms 会导致 uint32 溢出
        {
            uint32_t check_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
            uint32_t activity_ms = self->last_activity_ms_;
            if (!self->power_saving_ && activity_ms > 0 && check_ms >= activity_ms) {
                if (check_ms - activity_ms > self->IDLE_TIMEOUT_MS) {
                    self->power_saving_ = true;
                    ESP_LOGI(TAG, "⚡ 5 分钟无活动，进入省电模式（刷新间隔 %d 秒 → %d 秒）",
                             self->NORMAL_REFRESH_MS / 1000, self->SAVING_REFRESH_MS / 1000);
                }
            }
        }
        
        // 动态刷新间隔：正常 1 秒，省电 5 秒
        int delay_ms = self->power_saving_ ? self->SAVING_REFRESH_MS : self->NORMAL_REFRESH_MS;
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }
}
