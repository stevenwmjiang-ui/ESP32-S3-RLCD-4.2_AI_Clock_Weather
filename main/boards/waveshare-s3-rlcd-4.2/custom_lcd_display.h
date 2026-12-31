#ifndef __CUSTOM_LCD_DISPLAY_H__
#define __CUSTOM_LCD_DISPLAY_H__

#include <atomic>
#include <string>
#include <driver/gpio.h>
#include "lcd_display.h"
#include "rlcd_driver.h"
#include "managers/sensor_manager.h"
#include "managers/weather_manager.h"

// 天气站 + AI 混合显示
// 
// 屏幕布局 (400x300, 1-bit 单色 RLCD)：
// ┌──────────────────┬──────────────────┐
// │   时钟卡片(248x128) │  日历卡片(130x128) │
// │    "14:30"        │   TUE / 15      │
// │                   │   晴 25°C       │
// ├──────────────────┼──────────────────┤
// │   AI 对话(252x122) │  备忘录(126x122)  │
// │  "聆听中..."      │   MEMO          │
// └──────────────────┴──────────────────┘
// 状态栏浮在右上角（WiFi + 电池 + 温湿度）
//
// 代码拆分为多个文件：
//   rlcd_driver.h/cc      - RLCD 硬件驱动层（SPI、像素映射、初始化命令）
//   weather_ui.cc          - 天气站 UI 布局（SetupWeatherUI）
//   music_ui.cc            - 音乐页 UI 布局（SetupMusicUI）
//   pomodoro_ui.cc         - 番茄钟 UI 布局（SetupPomodoroUI）
//   data_update_task.cc    - 后台数据更新任务（时间/天气/传感器/电池/WiFi/AI状态/闹钟/倒计时）
//   custom_lcd_display.cc  - 核心类（构造/析构/AI适配/备忘录/基类重写）
class CustomLcdDisplay : public LcdDisplay {
private:
    enum DisplayMode {
        MODE_WEATHER = 0,
        MODE_MUSIC = 1,
        MODE_ALARM = 2,
        MODE_RADIO = 3,
    };
    DisplayMode display_mode_ = MODE_WEATHER;

    // 是否因为“对话开始”被自动切到对话页。
    // 只有该标志为 true 时，回到空闲才会自动切回待机页；
    // 用户手动按 KEY 切页（或语音切页）会清掉它，避免和用户的主动选择打架。
    bool auto_chat_page_ = false;

    // RLCD 硬件驱动（独立模块，负责 SPI 通信和像素操作）
    RlcdDriver *rlcd_ = nullptr;
    lv_obj_t *weather_page_ = nullptr;
    lv_obj_t *music_page_ = nullptr;
    lv_obj_t *alarm_page_ = nullptr;
    lv_obj_t *radio_page_ = nullptr;

    // ===== 天气站 UI 组件 =====
    // 状态栏（右上角浮动胶囊）
    lv_obj_t *sensor_label_ = nullptr;      // 左上角温湿度标签
    
    // 时钟卡片（左上）
    lv_obj_t *time_label_ = nullptr;        // 大字时钟 "14:30"
    
    // 日历卡片（右上）
    lv_obj_t *day_label_ = nullptr;         // 星期 "TUE"
    lv_obj_t *date_num_label_ = nullptr;    // 日期 "15"
    lv_obj_t *weather_label_ = nullptr;     // 天气 "晴 25°C"
    
    // AI 对话卡片（左下）
    lv_obj_t *chat_card_ = nullptr;         // AI 卡片容器
    lv_obj_t *chat_status_label_ = nullptr; // AI 对话文字（右侧）
    lv_obj_t *emotion_label_ = nullptr;     // 表情文字（左侧下方）
    lv_obj_t *emotion_img_ = nullptr;       // 表情图片（左侧上方，小智自带 emoji）

    // 备忘录卡片（右下）
    lv_obj_t *memo_list_label_ = nullptr;     // 多行备忘列表文字
    lv_obj_t *music_title_label_ = nullptr;   // 音乐页面：歌名
    lv_obj_t *music_artist_label_ = nullptr;  // 音乐页面：歌手
    lv_obj_t *music_lyric_prev_label_ = nullptr;  // 音乐页面：上一句歌词（淡色）
    lv_obj_t *music_lyric_label_ = nullptr;       // 音乐页面：当前歌词（醒目）
    lv_obj_t *music_lyric_next_label_ = nullptr;  // 音乐页面：下一句歌词（淡色）
    lv_obj_t *music_progress_bar_ = nullptr;  // 音乐页面：进度条
    lv_obj_t *music_progress_label_ = nullptr; // 音乐页面：进度文本
    lv_obj_t *music_time_label_ = nullptr;    // 音乐页面：左上角时钟
    lv_obj_t *music_sensor_label_ = nullptr;  // 音乐页面：左上角温湿度
    lv_obj_t *music_chat_status_label_ = nullptr; // 音乐页面：小智状态文案
    lv_obj_t *music_emotion_label_ = nullptr; // 音乐页面：小智情绪标签
    lv_obj_t *music_emotion_img_ = nullptr;   // 音乐页面：小智表情图片（和天气页 emotion_img_ 对应）
    lv_obj_t *music_state_label_ = nullptr;   // 对话页：顶部居中的设备状态文字（聆听中.../说话中...）
    lv_obj_t *music_chat_scroll_ = nullptr;   // 对话页：正文滚动容器（长文本底部不被裁切）

    // ===== 音乐覆盖层（U1：没有独立音乐页，借用对话页显示歌名与歌词）=====
    // 当前固件的 music_page_ 已被改造成对话页，SetMusicInfo/SetMusicLyric 若继续
    // 写 music_title_label_/music_lyric_label_ 这些不存在的控件，播放时就只有声音
    // 没有任何界面反馈。这里把歌名压进顶栏状态位、歌词放进正文区，播放结束还原。
    bool music_overlay_ = false;        // true = 对话页正在显示音乐信息而非聊天内容
    std::string music_caption_;         // "♪ 歌名 - 歌手"
    std::string device_state_text_;     // 设备状态文案，覆盖层退出时用于还原顶栏

    // ===== 闹钟 / 倒计时页 UI 组件（取代原番茄钟）=====
    lv_obj_t *alarm_time_label_ = nullptr;       // 状态栏：页面时钟 HH:MM
    lv_obj_t *alarm_date_label_ = nullptr;       // 状态栏：日期 + 星期
    lv_obj_t *alarm_wifi_icon_img_ = nullptr;    // 状态栏：WiFi 图标
    lv_obj_t *alarm_battery_icon_img_ = nullptr; // 状态栏：电池图标
    lv_obj_t *alarm_battery_pct_label_ = nullptr;// 状态栏：电量百分比
    lv_obj_t *alarm_next_label_ = nullptr;       // 功能区：下一个闹钟一行
    lv_obj_t *alarm_list_label_ = nullptr;       // 功能区：闹钟列表（多行）
    lv_obj_t *alarm_big_label_ = nullptr;        // 功能区：倒计时/响铃大字
    lv_obj_t *alarm_info_label_ = nullptr;       // 功能区：副信息
    lv_obj_t *alarm_progress_bar_ = nullptr;     // 功能区：倒计时进度条
    lv_obj_t *alarm_chat_scroll_ = nullptr;      // AI 框滚动容器
    lv_obj_t *alarm_chat_label_ = nullptr;       // AI 框正文

    // 功能区已经刷过的内容，用来避免"值没变也写 label"造成无谓全帧刷屏
    std::string shown_alarm_next_;
    std::string shown_alarm_list_;
    std::string shown_alarm_big_;
    std::string shown_alarm_info_;
    int shown_alarm_progress_ = -1000;
    int alarm_view_mode_ = -1;      // -1 未初始化 / 0 闹钟列表 / 1 倒计时 / 2 响铃

    // ===== 网络电台页 =====
    lv_obj_t *radio_time_label_ = nullptr;
    lv_obj_t *radio_date_label_ = nullptr;
    lv_obj_t *radio_wifi_icon_img_ = nullptr;
    lv_obj_t *radio_battery_icon_img_ = nullptr;
    lv_obj_t *radio_battery_pct_label_ = nullptr;
    lv_obj_t *radio_name_label_ = nullptr;     // 当前台名（24px）
    lv_obj_t *radio_meta_label_ = nullptr;     // 类型 / 直播状态
    lv_obj_t *radio_elapsed_label_ = nullptr;  // 已听时长
    lv_obj_t *radio_list_label_ = nullptr;     // 未播放时的频道列表
    lv_obj_t *radio_hint_label_ = nullptr;     // 操作提示
    lv_obj_t *radio_chat_scroll_ = nullptr;
    lv_obj_t *radio_chat_label_ = nullptr;
    std::string shown_radio_name_;
    std::string shown_radio_meta_;
    std::string shown_radio_elapsed_;
    std::string shown_radio_list_;
    std::string shown_radio_hint_;
    bool radio_page_engaged_ = false;   // true = 因播放电台而停在电台页

    // 图片图标（不能用基类的 label，因为我们用 lv_image 而不是 Font Awesome 文字）
    lv_obj_t *wifi_icon_img_ = nullptr;
    lv_obj_t *battery_icon_img_ = nullptr;
    lv_obj_t *battery_pct_label_ = nullptr;  // 电池百分比文字
    lv_obj_t *music_wifi_icon_img_ = nullptr;     // 音乐页面状态栏 WiFi 图标
    lv_obj_t *music_battery_icon_img_ = nullptr;  // 音乐页面状态栏电池图标
    lv_obj_t *music_battery_pct_label_ = nullptr; // 音乐页面状态栏电量文字

    // 数据更新任务句柄
    TaskHandle_t update_task_handle_ = nullptr;
    
    // 系统信息滚动标志（为 true 时暂停 DataUpdateTask 更新，避免锁竞争）
    std::atomic<bool> showing_system_info_{false};
    
    // 省电模式：5 分钟无活动后降低刷新频率（1秒 → 5秒）
    std::atomic<bool> power_saving_{false};     // 是否处于省电模式
    uint32_t last_activity_ms_ = 0;             // 上次用户活动的时间（tick 毫秒）
    static const uint32_t IDLE_TIMEOUT_MS = 5 * 60 * 1000;  // 5 分钟无活动进入省电
    static const int NORMAL_REFRESH_MS = 1000;  // 正常刷新间隔 1 秒
    static const int SAVING_REFRESH_MS = 5000;  // 省电刷新间隔 5 秒

    // ===== 对话页正文缓冲 / 节流 / 慢速滚动 =====
    // RLCD 每写一次 label 就等于一次全帧 SPI 推送，流式逐字刷新会把屏幕刷爆。
    // 因此：SetChatMessage 只改缓冲 + 置脏，真正的 label 写入按 kChatRenderMinMs 节流，
    // 剩余内容交给 DataUpdateTask 的 1 秒节拍做“一行一步”的慢速滚动。
    static const uint32_t kChatRenderMinMs  = 700;    // 两次真实渲染的最小间隔

    // 长按 KEY 显示系统信息的停留时长，以及到点时刻（0 = 未在展示）
    static const uint32_t kSystemInfoHoldMs = 15 * 1000;
    uint32_t system_info_until_ms_ = 0;
    static const size_t   kChatMaxChars     = 1000;   // 历史总字节上限（按整行裁剪）
    static const int      kChatMaxLines     = 24;     // 历史最大行数
    static const size_t   kChatMaxMsgChars  = 300;    // 单条消息最大字符数
    static const int      kChatScrollStepPx = 25;     // 慢速滚动步长 = 1 行（line_height 20 + 5）
    std::string chat_history_;                        // 多轮对话累积文本
    bool     chat_dirty_ = false;                     // 有尚未渲染的新内容
    uint32_t chat_last_render_ms_ = 0;                // 上次真正写 label 的时刻
    int      chat_scroll_y_ = 0;                      // 我们自己维护的滚动位置

    // 以下三个方法都要求调用者已持有 DisplayLock
    void AppendChatLine(const char* role, const std::string& text);
    void RenderChatHistory(bool jump_to_bottom);
    void StepChatScroll();
    void ResetChatHistoryInternal();
    
    // 上次更新的值（用于避免不必要的 UI 刷新）
    int last_min_ = -1;
    time_t last_valid_epoch_ = 0;  // NTP 同步后记录正确的 epoch，用于检测时间被外部篡改
    float last_temp_ = -99.0f;
    float last_humi_ = -99.0f;

    // 已经渲染到屏幕上的状态值。
    // 之前这些是 DataUpdateTask 里的函数内 static 变量：三套页面共用一份缓存，
    // 切到新页面时因为"值没变"而跳过写 label，新页面控件永远停在占位符
    // （待机页电池图标不更新、音乐页一直显示 --% 都是这个根因）。
    // 现在改成成员变量，ApplyDisplayMode() 切页时统一置脏。
    int shown_battery_level_ = -1;   // 已显示的电量百分比
    int shown_battery_icon_ = -1;    // 已显示的电池图标档位 0=low 1=medium 2=full 3=charging
    int shown_wifi_state_ = -1;      // 已显示的 WiFi 档位（按 DeviceState 映射）
    std::string shown_weather_text_; // 已显示的天气文本

    // LVGL flush 回调（将 RGB565 转换为 1-bit 并刷新到 RLCD）
    static void Lvgl_flush_cb(lv_display_t * disp, const lv_area_t * area, uint8_t * color_p);

    // UI 创建（实现在 weather_ui.cc / music_ui.cc / alarm_ui.cc / radio_ui.cc）
    void SetupWeatherUI();
    void SetupMusicUI();
    void SetupAlarmUI();
    void SetupRadioUI();
    void ApplyDisplayMode();

    // 给基类创建隐藏的占位控件（status_label_ / notification_label_ /
    // container_ / low_battery_popup_ / emoji_* / chat_message_label_ ...），
    // 否则基类的 SetStatus()/ShowNotification() 会因判空而静默丢弃提示。
    void SetupBasePlaceholders();
    
    // 备忘录
    void LoadMemoFromNvs();   // 从 NVS 加载备忘录到 UI

    // 把规范化后的 AI 文本写入对话标签，并把滚动容器拉到底部（保证长文本底部可见）
    void UpdateConversationLabel(lv_obj_t* label, lv_obj_t* scroll, const std::string& text);
    
    // 数据更新任务（实现在 data_update_task.cc）
    static void DataUpdateTask(void *arg);

public:
    CustomLcdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel,
                  int width, int height, int offset_x, int offset_y,
                  bool mirror_x, bool mirror_y, bool swap_xy, spi_display_config_t spiconfig, spi_host_device_t spi_host = SPI3_HOST);
    ~CustomLcdDisplay();

    // 获取 RLCD 驱动（供外部调用硬件方法，如对比度调节）
    RlcdDriver* rlcd() const { return rlcd_; }
    
    // 获取 AI 对话标签（供 CustomBoard 设置滚动模式显示系统信息等）
    lv_obj_t* GetChatStatusLabel() const { return chat_status_label_; }
    
    // 系统信息滚动控制（供 CustomBoard 设置标志，避免 DataUpdateTask 锁竞争）
    void SetShowingSystemInfo(bool showing) { showing_system_info_ = showing; }

    // 长按 KEY：把系统信息写到对话页正文区，并在 kSystemInfoHoldMs 后自动返回待机页。
    // 要求调用方已完成数据采集，这里只负责上屏（内部自行加锁）。
    void ShowSystemInfoText(const char* text);

    // 对话页顶栏状态文字的唯一写入口（聆听中.../说话中.../待命）。
    // 音乐覆盖层生效时只暂存不写 label，退出覆盖层后自动还原。
    void SetDeviceStateText(const char* text);
    
    // 省电模式：记录用户活动，唤醒省电模式
    void NotifyUserActivity();
    bool IsPowerSaving() const { return power_saving_; }
    
    // 重写小智的 AI 显示方法，适配到左下角卡片
    virtual void SetChatMessage(const char* role, const char* content) override;
    virtual void SetEmotion(const char* emotion) override;
    virtual void ClearChatMessages() override;
    
    // 重写状态栏更新（我们用图片图标，不用 Font Awesome 文字）
    virtual void UpdateStatusBar(bool update_all = false) override;
    
    // 重写主题切换（RLCD 单色屏不需要主题切换，避免基类操作不存在的控件导致崩溃）
    virtual void SetTheme(Theme* theme) override;
    virtual void SetMusicInfo(const char* title, const char* artist) override;
    virtual void SetMusicLyric(const char* lyric) override;
    virtual void SetMusicProgress(uint32_t current_ms, uint32_t total_ms) override;
    virtual void SwitchToMusicPage() override;
    virtual void SwitchToWeatherPage() override;
    
    // 启动数据更新任务（需要在网络连接后调用）
    void StartDataUpdateTask();
    
    // 刷新右下角备忘录列表显示（从 NVS 读取后格式化显示）
    void RefreshMemoDisplay();           // 自动获取锁（外部调用用这个）
    void RefreshMemoDisplayInternal();   // 不获取锁（已持锁时用这个，避免死锁）
    void CycleDisplayMode();
    bool IsMusicMode() const { return display_mode_ == MODE_MUSIC; }
    bool IsAlarmMode() const { return display_mode_ == MODE_ALARM; }
    void SwitchToAlarmPage();

    // 闹钟 / 倒计时页刷新（要求调用者已持有 DisplayLock，由 DataUpdateTask 每秒调用）
    void UpdateAlarmPageInternal();

    bool IsRadioMode() const { return display_mode_ == MODE_RADIO; }
    void SwitchToRadioPage();
    // 电台页刷新（同样要求已持锁）
    void UpdateRadioPageInternal();
};

#endif
