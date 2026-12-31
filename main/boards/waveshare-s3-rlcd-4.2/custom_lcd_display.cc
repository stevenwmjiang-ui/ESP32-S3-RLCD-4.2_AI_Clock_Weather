// CustomLcdDisplay 核心类
//
// 负责：
// - 构造/析构（初始化 RLCD 驱动 + LVGL + 创建 UI）
// - LVGL flush 回调（RGB565 → 1-bit 转换）
// - AI 消息适配（重写小智的 SetChatMessage / SetEmotion / ClearChatMessages）
// - 备忘录功能（加载/刷新备忘录列表）
// - 基类方法重写（UpdateStatusBar / SetTheme）
//
// 其他功能拆分到独立文件：
//   rlcd_driver.cc        - RLCD 硬件驱动
//   weather_ui.cc          - 天气站 UI 布局
//   music_ui.cc            - 音乐页 UI 布局
//   data_update_task.cc    - 后台数据更新任务

#include <vector>
#include <string>
#include <cstring>
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_log.h>
#include <esp_err.h>
#include <esp_heap_caps.h>
#include "custom_lcd_display.h"
#include "lcd_display.h"
#include "esp_lvgl_port.h"
#include "settings.h"
#include "config.h"
#include "board.h"
#include "application.h"
#include "lvgl_theme.h"
#include "managers/alarm_manager.h"

static const char *TAG = "CustomDisplay";

// ===== LVGL flush 回调 =====

void CustomLcdDisplay::Lvgl_flush_cb(lv_display_t * disp, const lv_area_t * area, uint8_t * color_p)
{
    assert(disp != NULL);
    CustomLcdDisplay *self = (CustomLcdDisplay *)lv_display_get_user_data(disp);
    RlcdDriver *rlcd = self->rlcd_;
    uint16_t *buffer = (uint16_t *)color_p;
    for(int y = area->y1; y <= area->y2; y++)
    {
        for(int x = area->x1; x <= area->x2; x++) 
        {
            uint8_t color = (*buffer < 0x7fff) ? ColorBlack : ColorWhite;
            rlcd->RLCD_SetPixel(x, y, color);
            buffer++;
        }
    }
    rlcd->RLCD_Display();
    lv_disp_flush_ready(disp);
}

// ===== 构造 / 析构 =====

CustomLcdDisplay::CustomLcdDisplay(esp_lcd_panel_io_handle_t panel_io,
    esp_lcd_panel_handle_t panel,
    int width, int height, int offset_x, int offset_y,
    bool mirror_x, bool mirror_y, bool swap_xy,
    spi_display_config_t spiconfig,
    spi_host_device_t spi_host) : LcdDisplay(panel_io, panel, width, height)
{
    // 1. 初始化 RLCD 硬件驱动
    rlcd_ = new RlcdDriver(spiconfig, width, height, spi_host);

    // 2. 初始化 LVGL
    ESP_LOGI(TAG, "初始化 LVGL");
    lv_init();
    lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    port_cfg.task_priority = 2;
    port_cfg.timer_period_ms = 50;
    lvgl_port_init(&port_cfg);
    lvgl_port_lock(0);

    int transfer = width * height;
    display_ = lv_display_create(width, height);
    lv_display_set_flush_cb(display_, Lvgl_flush_cb);
    lv_display_set_user_data(display_, this);
    size_t lvgl_buffer_size = LV_COLOR_FORMAT_GET_SIZE(LV_COLOR_FORMAT_RGB565) * transfer;
    uint8_t *lvgl_buffer1 = (uint8_t *)heap_caps_malloc(lvgl_buffer_size, MALLOC_CAP_SPIRAM);
    assert(lvgl_buffer1);
    lv_display_set_buffers(display_, lvgl_buffer1, NULL, lvgl_buffer_size, LV_DISPLAY_RENDER_MODE_PARTIAL);

    // 3. 初始化 RLCD 屏幕
    ESP_LOGI(TAG, "初始化 RLCD 屏幕");
    rlcd_->RLCD_Init();

    lvgl_port_unlock();
    if (display_ == nullptr) {
        // 这条 return 会让所有 UI 控件都不被创建（三页全隐藏 -> 屏幕纯白），
        // 且不会崩溃、不会触发 WDT。必须把失败原因（内部堆余量）打进日志，
        // 否则现场只能看到“黑屏/白屏 + 后端正常”，无法二分定位。
        ESP_LOGE(TAG, "显示初始化失败: lv_display_create 返回 NULL, 内部空闲堆=%uKB 内部最大块=%uKB PSRAM空闲=%uKB",
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                 (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
        return;
    }

    // 4. 创建天气页 + 对话页 + 闹钟/倒计时页 + 电台页 UI
    ESP_LOGI(TAG, "创建天气页 + 对话页 + 闹钟/倒计时页 + 电台页 UI");
    SetupWeatherUI();
    SetupMusicUI();
    SetupAlarmUI();
    SetupRadioUI();
    // 告诉显示框架：当前自定义 UI 已经初始化完成
    // 否则基类的 SetStatus/ShowNotification 会一直误判为“UI 未准备好”
    setup_ui_called_ = true;
    // 基类的 chat_message_label_ 指向对话页正文（必须在 SetupMusicUI 之后赋值）
    chat_message_label_ = music_chat_status_label_;
    ApplyDisplayMode();

    // 5. 启动时从 NVS 加载上次保存的备忘录
    LoadMemoFromNvs();

    // 6. 上电强制刷一帧（止血 + 自检锚点）
    //    只要这行日志出现而屏幕仍无任何变化，就能把问题锁定在 RLCD 刷屏通路
    //    （SPI / GRAM 窗口 / 对比度），而不是 LVGL 侧的 UI 树。
    lvgl_port_lock(0);
    lv_obj_invalidate(lv_screen_active());
    lv_refr_now(display_);
    lvgl_port_unlock();
    ESP_LOGI(TAG, "首帧强制刷新完成: mode=%d weather=%p music=%p alarm=%p radio=%p",
             static_cast<int>(display_mode_), (void*)weather_page_,
             (void*)music_page_, (void*)alarm_page_, (void*)radio_page_);
}

CustomLcdDisplay::~CustomLcdDisplay() {
    if (update_task_handle_) {
        vTaskDelete(update_task_handle_);
    }
    delete rlcd_;
}

// ===== 备忘录功能 =====

void CustomLcdDisplay::LoadMemoFromNvs() {
    // 直接调用 RefreshMemoDisplay 从 NVS 读取并更新 UI
    RefreshMemoDisplay();
}

// 内部版本：不获取锁（调用者必须已持有 DisplayLock）
void CustomLcdDisplay::RefreshMemoDisplayInternal() {
    if (!memo_list_label_) return;

    // 从 NVS 读取 JSON 数组
    Settings settings("memo", false);
    std::string json_str = settings.GetString("items", "");

    if (json_str.empty()) {
        lv_label_set_text(memo_list_label_, "暂无待办");
        return;
    }

    cJSON *arr = cJSON_Parse(json_str.c_str());
    if (!arr || !cJSON_IsArray(arr)) {
        lv_label_set_text(memo_list_label_, "暂无待办");
        if (arr) cJSON_Delete(arr);
        return;
    }

    // 格式化每条备忘为一行: "时间 内容"
    // 卡片高度约 90px，16px 字体每行约 18px，最多显示约 5 行
    std::string display_text;
    int count = cJSON_GetArraySize(arr);
    for (int i = 0; i < count && i < 5; i++) {
        cJSON *item = cJSON_GetArrayItem(arr, i);
        cJSON *t = cJSON_GetObjectItem(item, "t");
        cJSON *c = cJSON_GetObjectItem(item, "c");

        if (i > 0) display_text += "\n";

        // 格式：[时间] 内容  或  · 内容（无时间时）
        if (t && cJSON_IsString(t) && strlen(t->valuestring) > 0) {
            display_text += t->valuestring;
            display_text += " ";
        } else {
            display_text += "· ";
        }
        if (c && cJSON_IsString(c)) {
            display_text += c->valuestring;
        }
    }

    // 如果超过 5 条，提示还有更多
    if (count > 5) {
        display_text += "\n...还有" + std::to_string(count - 5) + "条";
    }

    cJSON_Delete(arr);
    lv_label_set_text(memo_list_label_, display_text.c_str());
    ESP_LOGI(TAG, "备忘列表已刷新，共 %d 条", count);
}

// 外部版本：自动获取锁（供 MCP 工具等外部调用）
void CustomLcdDisplay::RefreshMemoDisplay() {
    DisplayLockGuard lock(this);
    RefreshMemoDisplayInternal();
}

// ===== AI 文本规范化 =====
//
// 服务端下发的 TTS/STT 文本常见两类问题，直接丢给 LVGL 会表现为
// “英文挤成一团、标点后没有空格、换行位置怪异”（见问题3）：
//   "Yes,I can hear you clearly!Let's speak English then.What would you like"
// 这里做两件事：
//   1. 折叠连续空白（\r\n / 多个空格），去掉首尾空白；
//   2. 英文标点后如果紧跟 ASCII 字母，补一个空格。
//      只在“下一个字符是 ASCII 字母”时补，因此：
//        - 中文（多字节）之间不会被塞空洞；
//        - "3.5" 这类小数不会被拆开。
static std::string NormalizeChatText(const char* src) {
    std::string out;
    if (src == nullptr) {
        return out;
    }
    const size_t n = strlen(src);
    out.reserve(n + 16);

    bool pending_space = false;
    for (size_t i = 0; i < n; i++) {
        char c = src[i];
        if (c == ' ' || c == '\t' || c == '\r') {
            pending_space = !out.empty();
            continue;
        }
        if (c == '\n') {
            out.push_back('\n');
            pending_space = false;
            continue;
        }
        if (pending_space) {
            out.push_back(' ');
            pending_space = false;
        }
        out.push_back(c);

        if (c == ',' || c == ';' || c == ':' || c == '!' || c == '?' || c == '.') {
            if (i + 1 < n) {
                unsigned char nx = static_cast<unsigned char>(src[i + 1]);
                if ((nx >= 'A' && nx <= 'Z') || (nx >= 'a' && nx <= 'z')) {
                    pending_space = true;
                }
            }
        }
    }

    while (!out.empty() &&
           (out.back() == ' ' || out.back() == '\n' || out.back() == '\t' || out.back() == '\r')) {
        out.pop_back();
    }
    return out;
}

// 写入正文标签；如果给了滚动容器，则刷新布局后滚到底部，
// 保证长回答的最后一行不会被容器下沿裁掉（见问题3“底部被裁切”）。
void CustomLcdDisplay::UpdateConversationLabel(lv_obj_t* label, lv_obj_t* scroll, const std::string& text) {
    if (label == nullptr) {
        return;
    }
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_label_set_text(label, text.c_str());
    if (scroll != nullptr) {
        // 只在对话页真正可见时才做同步布局：
        // application.cc 在启动极早期就会调 SetChatMessage()，
        // 那时强制 lv_obj_update_layout() 会从 app 任务触发一次同步渲染 + 全帧 SPI，
        // 属于“画面还没起来就先抢渲染”的风险点。页面不可见时直接跳过即可。
        if (lv_obj_is_visible(scroll)) {
            lv_obj_update_layout(scroll);
        }
        lv_obj_scroll_to_y(scroll, LV_COORD_MAX, LV_ANIM_OFF);
    }
}

// ===== 对话页：历史累积 + 节流渲染 + 慢速滚动 =====
//
// 设计要点（针对 400x300 1-bit RLCD：每次 label 变化 = 一次全帧 SPI 推送）
//   1. SetChatMessage 不再直接覆写 label，而是把 (role, text) 追加进 chat_history_；
//   2. 真正的 lv_label_set_text 由 kChatRenderMinMs 节流，流式高频回包会被合并；
//   3. 溢出部分交给 DataUpdateTask 的 1 秒节拍做“一行一步”慢速滚动，
//      既能边听边读历史，也不会出现逐帧抖动；
//   4. 缓冲区有字符/行数双上限，且一律按整行裁剪 —— 不会切出半个 UTF-8 汉字；
//   5. 全部调用点都在 DisplayLockGuard 内，LVGL 线程安全由基类锁保证。
static const char* ChatRolePrefix(const char* role) {
    if (role == nullptr) return "系统：";
    if (strcmp(role, "user") == 0) return "我：";
    if (strcmp(role, "assistant") == 0) return "AI：";
    return "系统：";
}

// 按 UTF-8 边界安全截断，最多保留 max_chars 个字符
static std::string Utf8Truncate(const std::string& s, size_t max_chars) {
    size_t cut = 0;
    size_t chars = 0;
    while (cut < s.size() && chars < max_chars) {
        unsigned char c = static_cast<unsigned char>(s[cut]);
        size_t step = 1;
        if      ((c & 0x80) == 0x00) step = 1;
        else if ((c & 0xE0) == 0xC0) step = 2;
        else if ((c & 0xF0) == 0xE0) step = 3;
        else if ((c & 0xF8) == 0xF0) step = 4;
        else step = 1;   // 非法续字节，按 1 处理避免死循环
        if (cut + step > s.size()) break;
        cut += step;
        ++chars;
    }
    return s.substr(0, cut);
}

void CustomLcdDisplay::AppendChatLine(const char* role, const std::string& text) {
    if (music_chat_status_label_ == nullptr) {
        return;   // 对话页未创建，直接放弃（待机页有自己的分支）
    }

    std::string line(ChatRolePrefix(role));
    line += Utf8Truncate(text, kChatMaxMsgChars);

    if (!chat_history_.empty()) {
        chat_history_ += "\n";
    }
    chat_history_ += line;

    // 行数上限：从最旧的一行开始丢
    int lines = 1;
    for (char ch : chat_history_) {
        if (ch == '\n') ++lines;
    }
    while (lines > kChatMaxLines) {
        size_t nl = chat_history_.find('\n');
        if (nl == std::string::npos) break;
        chat_history_.erase(0, nl + 1);
        --lines;
    }
    // 字节上限：同样按整行丢，保证不会截出半个汉字
    while (chat_history_.size() > kChatMaxChars) {
        size_t nl = chat_history_.find('\n');
        if (nl == std::string::npos) {
            chat_history_.erase(0, chat_history_.size() - kChatMaxChars);
            break;
        }
        chat_history_.erase(0, nl + 1);
    }

    chat_dirty_ = true;

    // 节流：距上次真实渲染足够久就立刻渲染，否则等 DataUpdateTask 的下一拍
    uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;
    if (chat_last_render_ms_ == 0 || (now - chat_last_render_ms_) >= kChatRenderMinMs) {
        RenderChatHistory(false);
    }
}

void CustomLcdDisplay::RenderChatHistory(bool jump_to_bottom) {
    if (music_chat_status_label_ == nullptr) {
        return;
    }
    lv_label_set_long_mode(music_chat_status_label_, LV_LABEL_LONG_WRAP);
    lv_label_set_text(music_chat_status_label_, chat_history_.c_str());
    chat_dirty_ = false;
    chat_last_render_ms_ = xTaskGetTickCount() * portTICK_PERIOD_MS;

    if (music_chat_scroll_ != nullptr) {
        lv_obj_update_layout(music_chat_scroll_);
        if (jump_to_bottom) {
            lv_obj_scroll_to_y(music_chat_scroll_, LV_COORD_MAX, LV_ANIM_OFF);
        } else {
            lv_obj_scroll_to_y(music_chat_scroll_, chat_scroll_y_, LV_ANIM_OFF);
        }
        int y = lv_obj_get_scroll_y(music_chat_scroll_);
        chat_scroll_y_ = (y > 0) ? y : 0;
    }

    // 闹钟页与电台页的 AI 框同步渲染（都只有约 4 行，直接贴底保证最新可见）
    if (alarm_chat_label_ != nullptr) {
        lv_label_set_long_mode(alarm_chat_label_, LV_LABEL_LONG_WRAP);
        lv_label_set_text(alarm_chat_label_, chat_history_.c_str());
        if (alarm_chat_scroll_ != nullptr) {
            lv_obj_update_layout(alarm_chat_scroll_);
            lv_obj_scroll_to_y(alarm_chat_scroll_, LV_COORD_MAX, LV_ANIM_OFF);
        }
    }
    if (radio_chat_label_ != nullptr) {
        lv_label_set_long_mode(radio_chat_label_, LV_LABEL_LONG_WRAP);
        lv_label_set_text(radio_chat_label_, chat_history_.c_str());
        if (radio_chat_scroll_ != nullptr) {
            lv_obj_update_layout(radio_chat_scroll_);
            lv_obj_scroll_to_y(radio_chat_scroll_, LV_COORD_MAX, LV_ANIM_OFF);
        }
    }
}

void CustomLcdDisplay::StepChatScroll() {
    if (music_chat_scroll_ == nullptr || music_chat_status_label_ == nullptr) {
        return;
    }
    // 有被节流挡住的更新，先补渲染
    if (chat_dirty_) {
        RenderChatHistory(false);
        return;
    }
    // 内容没有溢出可视区就不滚动，也完全不产生新的刷屏
    int remain = lv_obj_get_scroll_bottom(music_chat_scroll_);
    if (remain <= 0) {
        return;
    }
    int step = (remain >= kChatScrollStepPx) ? kChatScrollStepPx : remain;
    chat_scroll_y_ += step;
    lv_obj_scroll_to_y(music_chat_scroll_, chat_scroll_y_, LV_ANIM_OFF);
}

void CustomLcdDisplay::ResetChatHistoryInternal() {
    chat_history_.clear();
    chat_dirty_ = false;
    chat_scroll_y_ = 0;
    if (music_chat_status_label_ != nullptr) {
        lv_label_set_text(music_chat_status_label_, "");
    }
    if (music_chat_scroll_ != nullptr) {
        lv_obj_scroll_to_y(music_chat_scroll_, 0, LV_ANIM_OFF);
    }
    if (alarm_chat_label_ != nullptr) {
        lv_label_set_text(alarm_chat_label_, "");
    }
    if (alarm_chat_scroll_ != nullptr) {
        lv_obj_scroll_to_y(alarm_chat_scroll_, 0, LV_ANIM_OFF);
    }
    if (radio_chat_label_ != nullptr) {
        lv_label_set_text(radio_chat_label_, "");
    }
    if (radio_chat_scroll_ != nullptr) {
        lv_obj_scroll_to_y(radio_chat_scroll_, 0, LV_ANIM_OFF);
    }
}

// ===== 长按 KEY：系统信息上屏 =====
//
// 旧实现依赖 GetChatStatusLabel() 返回的 chat_status_label_，但当前三页面里
// 没有任何一处创建该控件（待机页按 UI 01 移除了 AI 对话卡），
// if (chat_label) 恒为假 → 整段被跳过，只剩末尾的 ESP_LOGI，
// 表现就是「长按 KEY 屏幕毫无反应，只有串口打印」。
//
// 新实现复用对话页正文区（高 252px，约 10 行）：
//   - 切到对话页后直接写正文 label；
//   - 内容溢出时由 DataUpdateTask 已有的「1 行 / 秒」慢滚机制自然滚动，
//     不再挂鱼咬尾动画（那个动画用 lv_obj_set_y 改绝对坐标，
//     会被 flex 布局重算覆盖，且会污染对话 label 的对齐方式）；
//   - 15 秒后自动返回待机页，判定逻辑见 data_update_task.cc 的超时分支。
void CustomLcdDisplay::ShowSystemInfoText(const char* text) {
    if (text == nullptr || music_chat_status_label_ == nullptr) {
        ESP_LOGW(TAG, "系统信息无法上屏：对话页正文控件未创建");
        return;
    }

    DisplayLockGuard lock(this);
    NotifyUserActivity();

    // 切到对话页。注意不改 auto_chat_page_：它表示「因对话而临时切页」，
    // 若置 true，下一轮 idle 的自动回待机逻辑会和这里的 15 秒超时抢页面。
    if (display_mode_ != MODE_MUSIC) {
        display_mode_ = MODE_MUSIC;
        ApplyDisplayMode();
    }

    lv_label_set_long_mode(music_chat_status_label_, LV_LABEL_LONG_WRAP);
    lv_label_set_text(music_chat_status_label_, text);

    // 游标复位到第一行；清 dirty，避免下一拍被旧的对话缓冲覆盖
    chat_dirty_ = false;
    chat_scroll_y_ = 0;
    if (music_chat_scroll_ != nullptr) {
        lv_obj_update_layout(music_chat_scroll_);
        lv_obj_scroll_to_y(music_chat_scroll_, 0, LV_ANIM_OFF);
    }

    system_info_until_ms_ = xTaskGetTickCount() * portTICK_PERIOD_MS + kSystemInfoHoldMs;
    ESP_LOGI(TAG, "系统信息已上屏（对话页正文区），%d 秒后自动返回待机页",
             static_cast<int>(kSystemInfoHoldMs / 1000));
}

// ===== AI 消息适配（重写小智的方法，只更新左下角卡片）=====

void CustomLcdDisplay::SetChatMessage(const char* role, const char* content) {
    DisplayLockGuard lock(this);
    if (chat_status_label_ == nullptr && music_chat_status_label_ == nullptr &&
        alarm_chat_label_ == nullptr && radio_chat_label_ == nullptr) return;
    if (!content || strlen(content) == 0) return;

    const std::string text = NormalizeChatText(content);
    if (text.empty()) return;

    // 有新消息说明设备正在交互，退出省电模式
    NotifyUserActivity();

    // 双保险：真实对话内容进来时先退出音乐覆盖层，
    // 正常路径是停音乐时 SetMusicLyric("") 已经退出，这里防止覆盖层残留挡住聊天。
    if (music_overlay_) {
        music_overlay_ = false;
        if (music_state_label_ != nullptr && !device_state_text_.empty()) {
            lv_label_set_text(music_state_label_, device_state_text_.c_str());
        }
    }

    // 【核心修复】：单独包裹天气页的 AI 对话控件，防止因为它被隐藏而引发空指针死锁
    if (chat_status_label_ != nullptr) {
        // 停止可能正在运行的滚动动画（系统信息或之前的 AI 滚动）
        lv_anim_delete(chat_status_label_, nullptr);
        
        // 停止系统信息滚动，恢复 DataUpdateTask 更新
        SetShowingSystemInfo(false);
        
        // 设置文本内容
        lv_label_set_text(chat_status_label_, text.c_str());
        lv_label_set_long_mode(chat_status_label_, LV_LABEL_LONG_WRAP);
        
        // 先恢复居中对齐（正常模式），计算内容高度
        lv_obj_align(chat_status_label_, LV_ALIGN_LEFT_MID, 64 + 20, 0);
        
        // 检查内容是否超出父容器（chat_inner）的可见高度
        lv_obj_update_layout(chat_status_label_);
        int label_h = lv_obj_get_height(chat_status_label_);
        
        lv_obj_t *parent = lv_obj_get_parent(chat_status_label_);
        int visible_h = parent ? lv_obj_get_content_height(parent) : 108;
        
        if (label_h > visible_h) {
            // 超长内容：切换到 TOP_LEFT 绝对定位后启用滚动
            const int text_x = 64 + 20;
            lv_obj_align(chat_status_label_, LV_ALIGN_TOP_LEFT, text_x, 0);
            
            lv_anim_t a;
            lv_anim_init(&a);
            lv_anim_set_var(&a, chat_status_label_);
            lv_anim_set_values(&a, 0, -(label_h - visible_h));  // 从顶部滚到底部
            lv_anim_set_delay(&a, 1500);  // 开始前停顿 1.5 秒
            lv_anim_set_duration(&a, (label_h - visible_h) * 50);  // 速度：每像素 50ms
            lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
            lv_anim_set_repeat_delay(&a, 2000);  // 滚完后暂停 2 秒再重新开始
            lv_anim_set_exec_cb(&a, [](void *obj, int32_t v) {
                lv_obj_set_y((lv_obj_t *)obj, v);
            });
            lv_anim_start(&a);
            
            ESP_LOGI("CustomLcdDisplay", "AI 回答过长（%dpx > %dpx），启用慢速滚动", label_h, visible_h);
        }
    } else {
        // 即便控件不存在，也需要复位标志位，保障后台其他更新任务不卡顿
        SetShowingSystemInfo(false);
    }

    // 对话页：累积进历史缓冲 + 节流渲染（不再逐条覆写、不再瞬间跳到底部）
    AppendChatLine(role, text);
    // 番茄钟页仍是单条状态文案，直接更新
    // 闹钟/倒计时页的 AI 框（同样复用历史缓冲，保证三页内容一致）
    UpdateConversationLabel(alarm_chat_label_, alarm_chat_scroll_, text);
    // 电台页的 AI 框
    UpdateConversationLabel(radio_chat_label_, radio_chat_scroll_, text);
}

void CustomLcdDisplay::SetEmotion(const char* emotion) {
    DisplayLockGuard lock(this);
    
    // 1. 更新左侧文字（完整映射小智所有 21 种表情 + 额外状态）
    const char* text = "待命";
    if (strcmp(emotion, "neutral") == 0)         text = "待命";
    else if (strcmp(emotion, "happy") == 0)      text = "开心";
    else if (strcmp(emotion, "laughing") == 0)   text = "大笑";
    else if (strcmp(emotion, "funny") == 0)      text = "搞笑";
    else if (strcmp(emotion, "sad") == 0)        text = "难过";
    else if (strcmp(emotion, "angry") == 0)      text = "生气";
    else if (strcmp(emotion, "crying") == 0)     text = "哭泣";
    else if (strcmp(emotion, "loving") == 0)     text = "喜爱";
    else if (strcmp(emotion, "embarrassed") == 0) text = "害羞";
    else if (strcmp(emotion, "surprised") == 0)  text = "惊讶";
    else if (strcmp(emotion, "shocked") == 0)    text = "震惊";
    else if (strcmp(emotion, "thinking") == 0)   text = "思考";
    else if (strcmp(emotion, "winking") == 0)    text = "眨眼";
    else if (strcmp(emotion, "cool") == 0)       text = "耍酷";
    else if (strcmp(emotion, "relaxed") == 0)    text = "放松";
    else if (strcmp(emotion, "delicious") == 0)  text = "好吃";
    else if (strcmp(emotion, "kissy") == 0)      text = "亲亲";
    else if (strcmp(emotion, "confident") == 0)  text = "自信";
    else if (strcmp(emotion, "sleepy") == 0)     text = "犯困";
    else if (strcmp(emotion, "silly") == 0)      text = "调皮";
    else if (strcmp(emotion, "confused") == 0)   text = "困惑";
    // 额外状态
    else if (strcmp(emotion, "fear") == 0)       text = "害怕";
    else if (strcmp(emotion, "disgusted") == 0)  text = "嫌弃";
    else if (strcmp(emotion, "microchip_ai") == 0) text = "就绪";
    // 未知情绪也显示中文，不显示英文原文
    else                                         text = "待命";
    
    if (emotion_label_) {
        lv_label_set_text(emotion_label_, text);
    }
    if (music_emotion_label_) {
        lv_label_set_text(music_emotion_label_, text);
    }
    
    // 2. 加载表情图片（待机页 + 对话页同步更新）
    //    优先用主题（assets 资源包）里的 emoji；取不到时回退到固件内置的 Twemoji64
    //    （xiaozhi-fonts 组件里已编译进 flash，不依赖 assets 分区是否打包 emoji）。
    //    旧实现只在 current_theme_ 非空时取图，而 assets 包不含 emoji 时
    //    emoji_collection() 返回 nullptr -> 表情永远不显示，
    //    这就是对话界面看不到笑脸的根因。
    const LvglImage* image = nullptr;
    if (emotion != nullptr) {
        if (current_theme_) {
            auto emoji_collection = static_cast<LvglTheme*>(current_theme_)->emoji_collection();
            if (emoji_collection) {
                image = emoji_collection->GetEmojiImage(emotion);
            }
        }
        static Twemoji64 builtin_emoji;   // 懒加载，只构造一次
        if (image == nullptr) {
            image = builtin_emoji.GetEmojiImage(emotion);
        }
        // 未知情绪（如 microchip_ai）也给一张脸，保证对话页顶部始终有表情图标
        if (image == nullptr) {
            image = builtin_emoji.GetEmojiImage("neutral");
        }
    }
    const bool has_image = (image != nullptr && !image->IsGif());
    const lv_image_dsc_t* image_dsc = has_image ? image->image_dsc() : nullptr;

    // 待机页 emoji
    if (emotion_img_) {
        if (has_image) {
            lv_image_set_src(emotion_img_, image_dsc);
            lv_obj_remove_flag(emotion_img_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(emotion_img_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    // 对话页 emoji（顶部居中，对齐 UI 02）
    if (music_emotion_img_) {
        if (has_image) {
            lv_image_set_src(music_emotion_img_, image_dsc);
            lv_obj_remove_flag(music_emotion_img_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(music_emotion_img_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    // 番茄钟页已下线；闹钟/倒计时页不放表情，控件保持 nullptr
}

void CustomLcdDisplay::ClearChatMessages() {
    DisplayLockGuard lock(this);
    if (chat_status_label_) lv_label_set_text(chat_status_label_, "");
    // 对话页：连同历史缓冲与滚动位置一起复位（否则脏缓冲会在下一拍又被渲染出来）
    ResetChatHistoryInternal();
}

// ===== 重写状态栏更新（禁用基类的 Font Awesome 文字更新）=====

void CustomLcdDisplay::UpdateStatusBar(bool update_all) {
    // 不调用基类实现！
    // 基类会尝试用 lv_label_set_text 更新 network_label_ 和 battery_label_，
    // 但那些是隐藏的占位标签。我们自己的图片图标由 DataUpdateTask 管理。
}

// ===== 重写主题切换 =====

void CustomLcdDisplay::SetTheme(Theme* theme) {
    // RLCD 是 1-bit 单色屏，只有黑白两色，不需要主题切换。
    // 基类的 SetTheme 会操作 container_、content_、top_bar_ 等控件，
    // 我们的天气站 UI 没有创建这些，直接跳过避免崩溃。
    
    // 但需要保存 theme 指针，SetEmotion 需要用它来加载 emoji 图片
    current_theme_ = theme;
    ESP_LOGI(TAG, "RLCD 单色屏，跳过主题切换（已保存 theme 指针）");
}

void CustomLcdDisplay::ApplyDisplayMode() {
    // 切页即置脏：DataUpdateTask 用“值没变就不写 label”的去抖来减少刷屏，
    // 但去抖缓存是全局的，新页面的控件还是初始占位值（--%、空电池图标）。
    // 这里把缓存清空，下一轮（<=1s）就会把真实电量/WiFi/天气/时间刷到新页。
    shown_battery_level_ = -1;
    shown_battery_icon_ = -1;
    shown_wifi_state_ = -1;
    shown_weather_text_.clear();
    last_min_ = -1;

    // 先隐藏所有页面
    if (weather_page_) lv_obj_add_flag(weather_page_, LV_OBJ_FLAG_HIDDEN);
    if (music_page_) lv_obj_add_flag(music_page_, LV_OBJ_FLAG_HIDDEN);
    if (alarm_page_) lv_obj_add_flag(alarm_page_, LV_OBJ_FLAG_HIDDEN);
    if (radio_page_) lv_obj_add_flag(radio_page_, LV_OBJ_FLAG_HIDDEN);

    // 显示当前页面
    switch (display_mode_) {
        case MODE_WEATHER:
            if (weather_page_) lv_obj_remove_flag(weather_page_, LV_OBJ_FLAG_HIDDEN);
            break;
        case MODE_MUSIC:
            if (music_page_) lv_obj_remove_flag(music_page_, LV_OBJ_FLAG_HIDDEN);
            break;
        case MODE_ALARM:
            if (alarm_page_) {
                lv_obj_remove_flag(alarm_page_, LV_OBJ_FLAG_HIDDEN);
                // 切页后强制重画功能区
                shown_alarm_next_.clear();
                shown_alarm_list_.clear();
                shown_alarm_big_.clear();
                shown_alarm_info_.clear();
                shown_alarm_progress_ = -1000;
                alarm_view_mode_ = -1;
            }
            break;
        case MODE_RADIO:
            if (radio_page_) {
                lv_obj_remove_flag(radio_page_, LV_OBJ_FLAG_HIDDEN);
                shown_radio_name_.clear();
                shown_radio_meta_.clear();
                shown_radio_elapsed_.clear();
                shown_radio_list_.clear();
                shown_radio_hint_.clear();
            }
            break;
    }
}

void CustomLcdDisplay::CycleDisplayMode() {
    DisplayLockGuard lock(this);
    // 用户手动切页 = 显式意图，取消「系统信息展示结束后回待机」的待办
    system_info_until_ms_ = 0;
    // 用户手动切页 = 显式意图，取消“对话结束后自动回待机”的待办，
    // 否则下一轮空闲就会把用户手动选的页面抢回去。
    auto_chat_page_ = false;
    radio_page_engaged_ = false;
    // 四页循环：待机大时钟 → 对话 → 闹钟/倒计时 → 电台 → 待机
    switch (display_mode_) {
        case MODE_WEATHER:  display_mode_ = MODE_MUSIC; break;
        case MODE_MUSIC:    display_mode_ = MODE_ALARM; break;
        case MODE_ALARM:    display_mode_ = MODE_RADIO; break;
        case MODE_RADIO:    display_mode_ = MODE_WEATHER; break;
    }
    ApplyDisplayMode();
    const char* name = "未知";
    switch (display_mode_) {
        case MODE_WEATHER:  name = "待机大时钟"; break;
        case MODE_MUSIC:    name = "对话页"; break;
        case MODE_ALARM:    name = "闹钟/倒计时"; break;
        case MODE_RADIO:    name = "网络电台"; break;
    }
    ESP_LOGI(TAG, "页面切换: %s", name);
}

// 对话页顶栏状态文字的唯一写入口。
// 音乐覆盖层生效时只把文案暂存到 device_state_text_，不写 label
// （顶栏要让位给 "♪ 歌名 - 歌手"）；覆盖层退出时再用暂存值还原，
// 避免播放期间的状态跳变把歌名冲掉、或播放结束后顶栏停在旧文案。
void CustomLcdDisplay::SetDeviceStateText(const char* text) {
    if (text == nullptr) {
        return;
    }
    DisplayLockGuard lock(this);
    device_state_text_ = text;
    if (music_overlay_ || music_state_label_ == nullptr) {
        return;
    }
    lv_label_set_text(music_state_label_, device_state_text_.c_str());
}

// ===== 音乐覆盖层（U1）=====
//
// 顶栏：♪ 歌名 - 歌手      （复用 music_state_label_，播放结束后还原成状态文字）
// 正文：上一句 / 当前句 / 下一句（复用 music_chat_status_label_，不污染 chat_history_）
//
// 为什么不做进度条：RLCD 一次 label 写入 = 一次全帧 SPI 推送，
// 逐秒刷新进度会让屏幕在播放期间持续闪烁并抢占 CPU；
// 播放进度改由语音查询（self.music.* / self.system.info）提供。
void CustomLcdDisplay::SetMusicInfo(const char* title, const char* artist) {
    DisplayLockGuard lock(this);

    std::string t = (title && strlen(title) > 0) ? title : "未知歌曲";
    std::string a = (artist && strlen(artist) > 0) ? artist : "未知歌手";
    music_caption_ = "\xE2\x99\xAA " + t + " - " + a;   // ♪ (U+266A)
    music_overlay_ = true;

    if (music_state_label_ != nullptr) {
        lv_label_set_text(music_state_label_, music_caption_.c_str());
    }
    if (music_chat_status_label_ != nullptr) {
        lv_label_set_long_mode(music_chat_status_label_, LV_LABEL_LONG_WRAP);
        lv_label_set_text(music_chat_status_label_, "歌词加载中…");
    }
    ESP_LOGI(TAG, "音乐覆盖层开启: %s", music_caption_.c_str());
}

void CustomLcdDisplay::SetMusicLyric(const char* lyric) {
    DisplayLockGuard lock(this);

    // 空歌词 = 播放被停止/自然结束（application.cc 的 StopMusicPlayback 会传 ""）
    if (lyric == nullptr || lyric[0] == '\0') {
        if (!music_overlay_) {
            return;
        }
        // ⚠️ 启动序列里 SetMusicInfo(...) 之后紧跟一次 SetMusicLyric("")
        // （见 application.cc PlayMusicFromUrlInternal 的 Schedule 块）。
        // 若在这里直接退出覆盖层，刚显示的歌名 10ms 后就被冲掉
        // —— 真机日志表现为「音乐覆盖层开启」紧接「音乐覆盖层退出」。
        // 所以只有"确实没在播了"才退出，否则只清歌词区。
        if (Application::GetInstance().IsMusicPlaying()) {
            if (music_chat_status_label_ != nullptr) {
                lv_label_set_long_mode(music_chat_status_label_, LV_LABEL_LONG_WRAP);
                lv_label_set_text(music_chat_status_label_, "歌词加载中…");
            }
            return;
        }
        music_overlay_ = false;
        if (music_state_label_ != nullptr && !device_state_text_.empty()) {
            lv_label_set_text(music_state_label_, device_state_text_.c_str());
        }
        // 把对话历史重新画回正文区
        RenderChatHistory(true);
        ESP_LOGI(TAG, "音乐覆盖层退出");
        return;
    }

    // application.cc 传入格式："上一句\n当前句\n下一句"；
    // 没有换行说明是单行提示（如"播放失败：…"），直接显示。
    std::string text(lyric);
    std::string prev_line, curr_line, next_line;
    size_t first_nl = text.find('\n');
    if (first_nl != std::string::npos) {
        prev_line = text.substr(0, first_nl);
        size_t second_nl = text.find('\n', first_nl + 1);
        if (second_nl != std::string::npos) {
            curr_line = text.substr(first_nl + 1, second_nl - first_nl - 1);
            next_line = text.substr(second_nl + 1);
        } else {
            curr_line = text.substr(first_nl + 1);
        }
    } else {
        curr_line = text;
    }

    // 1-bit 屏没有灰度，用缩进区分主次：当前句顶格，上一句/下一句缩进两格。
    // 空句直接跳过，避免留下空白行。
    std::vector<std::string> lines = {
        prev_line.empty() ? std::string() : "  " + prev_line,
        curr_line,
        next_line.empty() ? std::string() : "  " + next_line,
    };
    std::string body;
    for (const auto& ln : lines) {
        if (ln.empty()) {
            continue;
        }
        if (!body.empty()) {
            body += "\n";
        }
        body += ln;
    }

    if (music_chat_status_label_ != nullptr) {
        lv_label_set_long_mode(music_chat_status_label_, LV_LABEL_LONG_WRAP);
        lv_label_set_text(music_chat_status_label_, body.c_str());
    }
}

void CustomLcdDisplay::SetMusicProgress(uint32_t current_ms, uint32_t total_ms) {
    DisplayLockGuard lock(this);
    // U1 方案不显示进度条/进度文字（见 SetMusicLyric 上方注释：
    // 逐秒刷新会让 1-bit 屏持续全帧重绘）。播放任务仍会调用到这里，
    // 直接返回即可，进度数据保留在 Application 里供 MCP 查询。
    (void)current_ms;
    (void)total_ms;
    if (music_progress_bar_ == nullptr || music_progress_label_ == nullptr) {
        return;
    }

    if (total_ms > 0) {
        // 有总时长（来自歌词）：正常显示进度条和 "当前 / 总时长"
        if (current_ms > total_ms) {
            current_ms = total_ms;
        }
        lv_bar_set_range(music_progress_bar_, 0, static_cast<int32_t>(total_ms));
        lv_bar_set_value(music_progress_bar_, static_cast<int32_t>(current_ms), LV_ANIM_OFF);

        char progress_text[32];
        snprintf(progress_text, sizeof(progress_text), "%02lu:%02lu / %02lu:%02lu",
                 static_cast<unsigned long>(current_ms / 60000),
                 static_cast<unsigned long>((current_ms / 1000) % 60),
                 static_cast<unsigned long>(total_ms / 60000),
                 static_cast<unsigned long>((total_ms / 1000) % 60));
        lv_label_set_text(music_progress_label_, progress_text);
    } else {
        // 无总时长（没有歌词）：进度条不动，只显示已播放时间
        char progress_text[32];
        snprintf(progress_text, sizeof(progress_text), "%02lu:%02lu",
                 static_cast<unsigned long>(current_ms / 60000),
                 static_cast<unsigned long>((current_ms / 1000) % 60));
        lv_label_set_text(music_progress_label_, progress_text);
    }
}

void CustomLcdDisplay::SwitchToMusicPage() {
    DisplayLockGuard lock(this);
    if (display_mode_ != MODE_MUSIC) {
        display_mode_ = MODE_MUSIC;
        ApplyDisplayMode();
        ESP_LOGI(TAG, "自动切换到音乐页");
    }
}

void CustomLcdDisplay::SwitchToWeatherPage() {
    DisplayLockGuard lock(this);
    auto_chat_page_ = false;   // 显式回到待机页，取消自动回退待办
    if (display_mode_ != MODE_WEATHER) {
        display_mode_ = MODE_WEATHER;
        ApplyDisplayMode();
        ESP_LOGI(TAG, "自动切换到天气页");
    }
}

// ===== 闹钟 / 倒计时页面方法 =====

void CustomLcdDisplay::SwitchToAlarmPage() {
    DisplayLockGuard lock(this);
    // 闹钟页由用户按键或响铃显式控制，不参与"对话结束自动回待机"的抢占
    auto_chat_page_ = false;
    if (display_mode_ != MODE_ALARM) {
        display_mode_ = MODE_ALARM;
        ApplyDisplayMode();
        ESP_LOGI(TAG, "切换到闹钟/倒计时页");
    }
}

// 功能区三态：0=闹钟列表 1=倒计时 2=响铃。只在状态真的变化时才切可见性，
// 避免 RLCD 每拍都产生无谓的失效区域（一次 label 写入 = 一次全帧推送）。
void CustomLcdDisplay::UpdateAlarmPageInternal() {
    auto& mgr = AlarmManager::getInstance();
    time_t now_epoch = time(nullptr);
    struct tm now = {};
    localtime_r(&now_epoch, &now);

    const uint32_t now_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;

    int mode = 0;
    if (mgr.isRinging()) {
        mode = 2;
    } else if (mgr.countdownActive()) {
        mode = 1;
    }

    if (mode != alarm_view_mode_) {
        alarm_view_mode_ = mode;
        const bool show_list = (mode == 0);
        const bool show_big = (mode != 0);
        if (alarm_next_label_) {
            show_list ? lv_obj_remove_flag(alarm_next_label_, LV_OBJ_FLAG_HIDDEN)
                      : lv_obj_add_flag(alarm_next_label_, LV_OBJ_FLAG_HIDDEN);
        }
        if (alarm_list_label_) {
            show_list ? lv_obj_remove_flag(alarm_list_label_, LV_OBJ_FLAG_HIDDEN)
                      : lv_obj_add_flag(alarm_list_label_, LV_OBJ_FLAG_HIDDEN);
        }
        if (alarm_big_label_) {
            show_big ? lv_obj_remove_flag(alarm_big_label_, LV_OBJ_FLAG_HIDDEN)
                     : lv_obj_add_flag(alarm_big_label_, LV_OBJ_FLAG_HIDDEN);
        }
        if (alarm_info_label_) {
            show_big ? lv_obj_remove_flag(alarm_info_label_, LV_OBJ_FLAG_HIDDEN)
                     : lv_obj_add_flag(alarm_info_label_, LV_OBJ_FLAG_HIDDEN);
        }
        if (alarm_progress_bar_) {
            // 进度条只在倒计时时出现（响铃没有"进度"可言）
            (mode == 1) ? lv_obj_remove_flag(alarm_progress_bar_, LV_OBJ_FLAG_HIDDEN)
                        : lv_obj_add_flag(alarm_progress_bar_, LV_OBJ_FLAG_HIDDEN);
        }
        // 切态后强制刷新一次全部字段
        shown_alarm_next_.clear();
        shown_alarm_list_.clear();
        shown_alarm_big_.clear();
        shown_alarm_info_.clear();
        shown_alarm_progress_ = -1000;
    }

    if (mode == 2) {
        // ── 响铃中 ──
        const bool from_countdown = (mgr.ringKind() == AlarmManager::kRingCountdown);
        const std::string text = from_countdown ? "时间到" : mgr.ringingText();
        if (alarm_big_label_ && shown_alarm_big_ != text) {
            lv_label_set_text(alarm_big_label_, text.c_str());
            shown_alarm_big_ = text;
        }
        char info[128];
        snprintf(info, sizeof(info), "%s · 按 BOOT 或说「停止」关闭 · 剩余 %d 秒",
                 from_countdown ? "倒计时结束" : "闹钟",
                 mgr.ringSecondsLeft(now_ms));
        if (alarm_info_label_ && shown_alarm_info_ != info) {
            lv_label_set_text(alarm_info_label_, info);
            shown_alarm_info_ = info;
        }
        return;
    }

    if (mode == 1) {
        // ── 倒计时中 ──
        const int left = mgr.countdownRemainingSec(now_epoch);
        const int total = mgr.countdownTotalSec();
        char big[16];
        snprintf(big, sizeof(big), "%02d:%02d", left / 60, left % 60);
        if (alarm_big_label_ && shown_alarm_big_ != big) {
            lv_label_set_text(alarm_big_label_, big);
            shown_alarm_big_ = big;
        }
        char info[64];
        if (mgr.countdownLabel()[0] != '\0') {
            snprintf(info, sizeof(info), "设定 %d 分钟 · %s",
                     total / 60, mgr.countdownLabel());
        } else {
            snprintf(info, sizeof(info), "设定 %d 分钟", total / 60);
        }
        if (alarm_info_label_ && shown_alarm_info_ != info) {
            lv_label_set_text(alarm_info_label_, info);
            shown_alarm_info_ = info;
        }
        int permille = 0;
        if (total > 0) {
            permille = ((total - left) * 1000) / total;
            if (permille > 1000) permille = 1000;
        }
        if (alarm_progress_bar_ && shown_alarm_progress_ != permille) {
            lv_bar_set_value(alarm_progress_bar_, permille, LV_ANIM_OFF);
            shown_alarm_progress_ = permille;
        }
        return;
    }

    // ── 常规：下一个闹钟 + 列表 ──
    const int next_idx = mgr.nextIndex(now);
    std::string next_line;
    if (next_idx < 0) {
        next_line = (mgr.count() == 0)
            ? "暂无闹钟，说「7点叫我起床」添加"
            : "闹钟都已关闭，说「打开第1个闹钟」启用";
    } else {
        const int mins = mgr.minutesToNext(now);
        char tail[32];
        if (mins >= 60) {
            snprintf(tail, sizeof(tail), "还有 %d 小时 %d 分", mins / 60, mins % 60);
        } else {
            snprintf(tail, sizeof(tail), "还有 %d 分钟", mins);
        }
        next_line = "下一个 " + mgr.describe(next_idx) + "（" + tail + "）";
    }
    if (alarm_next_label_ && shown_alarm_next_ != next_line) {
        lv_label_set_text(alarm_next_label_, next_line.c_str());
        shown_alarm_next_ = next_line;
    }

    std::string list;
    const int shown = (mgr.count() < 5) ? mgr.count() : 5;
    for (int i = 0; i < shown; ++i) {
        if (i > 0) {
            list += "\n";
        }
        list += std::to_string(i + 1) + ". " + mgr.describe(i);
    }
    if (mgr.count() > shown) {
        list += "\n… 共 " + std::to_string(mgr.count()) + " 个";
    }
    if (list.empty()) {
        list = "说「每天7点叫我起床」或「倒计时15分钟」";
    }
    if (alarm_list_label_ && shown_alarm_list_ != list) {
        lv_label_set_long_mode(alarm_list_label_, LV_LABEL_LONG_WRAP);
        lv_label_set_text(alarm_list_label_, list.c_str());
        shown_alarm_list_ = list;
    }
}

// ===== 网络电台页 =====

void CustomLcdDisplay::SwitchToRadioPage() {
    DisplayLockGuard lock(this);
    // 电台页由播放动作显式进入，不参与"对话结束自动回待机"的抢占
    auto_chat_page_ = false;
    radio_page_engaged_ = true;
    if (display_mode_ != MODE_RADIO) {
        display_mode_ = MODE_RADIO;
        ApplyDisplayMode();
        ESP_LOGI(TAG, "切换到网络电台页");
    }
}

// 要求调用者已持有 DisplayLock。两态：播放中显示台名/类型/已听时长，
// 未播放显示频道列表。所有写入都带"值没变不重绘"判断。
void CustomLcdDisplay::UpdateRadioPageInternal() {
    auto& app = Application::GetInstance();
    const bool playing = app.IsRadioPlaying();

    if (radio_name_label_) {
        playing ? lv_obj_remove_flag(radio_name_label_, LV_OBJ_FLAG_HIDDEN)
                : lv_obj_add_flag(radio_name_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (radio_meta_label_) {
        playing ? lv_obj_remove_flag(radio_meta_label_, LV_OBJ_FLAG_HIDDEN)
                : lv_obj_add_flag(radio_meta_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (radio_elapsed_label_) {
        playing ? lv_obj_remove_flag(radio_elapsed_label_, LV_OBJ_FLAG_HIDDEN)
                : lv_obj_add_flag(radio_elapsed_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (radio_list_label_) {
        playing ? lv_obj_add_flag(radio_list_label_, LV_OBJ_FLAG_HIDDEN)
                : lv_obj_remove_flag(radio_list_label_, LV_OBJ_FLAG_HIDDEN);
    }

    int n = 0;
    const auto* st = Application::RadioStations(n);
    const int idx = app.RadioIndex();

    if (playing && idx >= 0 && idx < n) {
        const std::string name = st[idx].name;
        if (radio_name_label_ && shown_radio_name_ != name) {
            lv_label_set_text(radio_name_label_, name.c_str());
            shown_radio_name_ = name;
        }
        char meta[64];
        snprintf(meta, sizeof(meta), "%s · ● 直播中", st[idx].genre);
        if (radio_meta_label_ && shown_radio_meta_ != meta) {
            lv_label_set_text(radio_meta_label_, meta);
            shown_radio_meta_ = meta;
        }
        char el[48];
        snprintf(el, sizeof(el), "已听 %s", app.RadioElapsedText().c_str());
        if (radio_elapsed_label_ && shown_radio_elapsed_ != el) {
            lv_label_set_text(radio_elapsed_label_, el);
            shown_radio_elapsed_ = el;
        }
        const char* hint = "说「下一台」切台 · 「停止播放」关闭";
        if (radio_hint_label_ && shown_radio_hint_ != hint) {
            lv_label_set_text(radio_hint_label_, hint);
            shown_radio_hint_ = hint;
        }
        return;
    }

    // 未播放：列频道（最多 6 行，超出提示总数）
    std::string list;
    const int shown = (n < 6) ? n : 6;
    for (int i = 0; i < shown; ++i) {
        if (i > 0) {
            list += "\n";
        }
        list += std::to_string(i + 1) + ". " + st[i].name + "（" + st[i].genre + "）";
    }
    if (n > shown) {
        list += "\n… 共 " + std::to_string(n) + " 个频道";
    }
    if (radio_list_label_ && shown_radio_list_ != list) {
        lv_label_set_long_mode(radio_list_label_, LV_LABEL_LONG_WRAP);
        lv_label_set_text(radio_list_label_, list.c_str());
        shown_radio_list_ = list;
    }
    const char* hint = playing ? "" : "说「播放电台」开始收听";
    if (radio_hint_label_ && shown_radio_hint_ != hint) {
        lv_label_set_text(radio_hint_label_, hint);
        shown_radio_hint_ = hint;
    }
}

// ===== 省电模式 =====

void CustomLcdDisplay::NotifyUserActivity() {
    last_activity_ms_ = xTaskGetTickCount() * portTICK_PERIOD_MS;
    if (power_saving_) {
        power_saving_ = false;
        ESP_LOGI(TAG, "用户活动检测到，退出省电模式");
    }
}
