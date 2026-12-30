// 待机页（大时钟）—— 对齐 UI 01.png
//
// 400x300 1-bit 单色 RLCD，白底黑字。
//
// ┌──────────────────────────────────────────────┐
// │ Weather  晴 8°C   2025.12.11  [WiFi][电池]85% │  顶栏
// │                                              │
// │                   18:07                      │  大时钟（页面唯一时间显示）
// │                                              │
// │                24.5°C  68%                   │  室内温湿度（SHTC3）
// └──────────────────────────────────────────────┘
//
// 设计约束（重要）：
// 1. 本文件只负责“创建控件”，所有动态数据（日期/天气/温湿度/电量/WiFi）
//    统一由 data_update_task.cc 的 DataUpdateTask 每分钟/每 5 秒写入。
//    这里不再挂任何 lv_timer —— 之前的 format_date_timer_cb 每 500ms 和
//    DataUpdateTask 抢写同一个 day_label_，既造成刷屏抖动，又因为
//    strftime("%a") 在 newlib C locale 下返回 "Sun" 而 strcmp 比 "SUN"
//    永远不相等，最终回落到硬编码的“周三”，导致日期/星期显示错误。
// 2. 创建出来的图标/文本控件指针（wifi_icon_img_ / battery_icon_img_ /
//    battery_pct_label_ / weather_label_）绝不能再被置 NULL，否则
//    DataUpdateTask 的更新分支被 if 判空跳过，屏幕永远停在初始占位值。

#include "custom_lcd_display.h"
#include <esp_log.h>

static const char *TAG = "WeatherUI";

// 字体
LV_FONT_DECLARE(ui_font_Clock_Big_200);   // 大时钟（line_height = 181）
LV_FONT_DECLARE(alibaba_puhui_16);        // 16px：日期 / 温湿度 / 电量百分比
LV_FONT_DECLARE(alibaba_puhui_24);        // 24px：天气温度

// 顶栏图标（初值一律给“未知/最低”态，避免上电瞬间显示假满电）
LV_IMAGE_DECLARE(ui_img_wifi);
LV_IMAGE_DECLARE(ui_img_wifi_off);
LV_IMAGE_DECLARE(ui_img_battery_low);

void CustomLcdDisplay::SetupWeatherUI() {
    DisplayLockGuard lock(this);

    lv_obj_t *root = lv_scr_act();
    lv_obj_set_style_bg_color(root, lv_color_white(), 0);

    weather_page_ = lv_obj_create(root);
    lv_obj_set_size(weather_page_, 400, 300);
    lv_obj_set_pos(weather_page_, 0, 0);
    lv_obj_set_style_bg_color(weather_page_, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(weather_page_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(weather_page_, 0, 0);
    lv_obj_set_style_pad_all(weather_page_, 0, 0);
    lv_obj_set_style_radius(weather_page_, 0, 0);
    lv_obj_remove_flag(weather_page_, LV_OBJ_FLAG_SCROLLABLE);

    // ===================== 顶栏（UI 01）=====================
    // 左侧静态标题 "Weather"
    lv_obj_t *weather_title = lv_label_create(weather_page_);
    lv_obj_set_style_text_font(weather_title, &alibaba_puhui_16, 0);
    lv_obj_set_style_text_color(weather_title, lv_color_black(), 0);
    lv_obj_align(weather_title, LV_ALIGN_TOP_LEFT, 12, 12);
    lv_label_set_text(weather_title, "Weather");

    // 天气状况 + 温度（DataUpdateTask 写入，形如 "晴 8°C"）
    weather_label_ = lv_label_create(weather_page_);
    lv_obj_set_style_text_font(weather_label_, &alibaba_puhui_24, 0);
    lv_obj_set_style_text_color(weather_label_, lv_color_black(), 0);
    lv_obj_align(weather_label_, LV_ALIGN_TOP_LEFT, 84, 6);
    lv_label_set_text(weather_label_, "--°C");

    // 日期（DataUpdateTask 每分钟写入，形如 "2025.12.11"）
    day_label_ = lv_label_create(weather_page_);
    lv_obj_set_style_text_font(day_label_, &alibaba_puhui_16, 0);
    lv_obj_set_style_text_color(day_label_, lv_color_black(), 0);
    lv_obj_align(day_label_, LV_ALIGN_TOP_LEFT, 212, 12);
    lv_label_set_text(day_label_, "----.--.--");

    // 右侧状态组：WiFi + 电池图标 + 百分比（无边框，去掉“跑道框”）
    lv_obj_t *status_group = lv_obj_create(weather_page_);
    lv_obj_set_size(status_group, 92, 24);
    lv_obj_set_style_bg_opa(status_group, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(status_group, 0, 0);
    lv_obj_set_style_pad_all(status_group, 0, 0);
    lv_obj_set_style_pad_column(status_group, 3, 0);
    lv_obj_set_style_radius(status_group, 0, 0);
    lv_obj_remove_flag(status_group, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(status_group, LV_ALIGN_TOP_RIGHT, -10, 8);
    lv_obj_set_flex_flow(status_group, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(status_group, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    wifi_icon_img_ = lv_image_create(status_group);
    lv_image_set_src(wifi_icon_img_, &ui_img_wifi_off);

    battery_icon_img_ = lv_image_create(status_group);
    lv_image_set_src(battery_icon_img_, &ui_img_battery_low);

    battery_pct_label_ = lv_label_create(status_group);
    lv_obj_set_style_text_font(battery_pct_label_, &alibaba_puhui_16, 0);
    lv_obj_set_style_text_color(battery_pct_label_, lv_color_black(), 0);
    lv_label_set_text(battery_pct_label_, "--%");

    // 注意：基类的 status_bar_ 绝不能指向我们的顶栏容器！
    // 任何基类分支给它加 HIDDEN / 改样式，整条顶栏就会凭空消失。
    // 这里留 nullptr，由 SetupBasePlaceholders() 统一管理占位控件。

    // ===================== 大时钟（唯一时间）=====================
    time_label_ = lv_label_create(weather_page_);
    lv_obj_set_style_text_color(time_label_, lv_color_black(), 0);
    lv_obj_set_style_text_font(time_label_, &ui_font_Clock_Big_200, 0);
    lv_obj_align(time_label_, LV_ALIGN_CENTER, 0, 0);
    lv_label_set_text(time_label_, "--:--");

    // ===================== 室内温湿度（底部）=====================
    sensor_label_ = lv_label_create(weather_page_);
    lv_obj_set_style_text_font(sensor_label_, &alibaba_puhui_16, 0);
    lv_obj_set_style_text_color(sensor_label_, lv_color_black(), 0);
    lv_obj_align(sensor_label_, LV_ALIGN_BOTTOM_MID, 0, -8);
    lv_label_set_text(sensor_label_, "--.-C --.%");

    // 待机页不再放置 AI 对话卡 / 备忘录卡（对齐 UI 01 的极简大时钟）。
    // 这些成员保持 nullptr，DataUpdateTask / SetChatMessage 侧都有判空保护。

    // ===================== 基类占位控件（止血必需）=====================
    SetupBasePlaceholders();

    ESP_LOGI(TAG, "待机页 UI 创建完成（顶栏：天气/温度/日期/电量，无重复小时间）");
}

// 给基类创建“隐藏的 1x1 占位控件”。
//
// 为什么必须有：LvglDisplay::SetStatus()/ShowNotification() 在
// status_label_/notification_label_ == nullptr 时会直接 return（lvgl_display.cc:77/99），
// 于是开机阶段的“注册网络 / 激活 / 配网 / 音乐播放结束”等提示全部被静默丢弃；
// low_battery_popup_ 为空则低电量弹窗永远弹不出来。
// 这些控件全部 1x1 + HIDDEN，不参与实际画面，只为让基类分支安全通过。
void CustomLcdDisplay::SetupBasePlaceholders() {
    lv_obj_t *screen = lv_screen_active();

    container_ = lv_obj_create(screen);
    lv_obj_set_size(container_, 1, 1);
    lv_obj_add_flag(container_, LV_OBJ_FLAG_HIDDEN);

    network_label_ = lv_label_create(screen);
    lv_label_set_text(network_label_, "");
    lv_obj_add_flag(network_label_, LV_OBJ_FLAG_HIDDEN);

    battery_label_ = lv_label_create(screen);
    lv_label_set_text(battery_label_, "");
    lv_obj_add_flag(battery_label_, LV_OBJ_FLAG_HIDDEN);

    status_label_ = lv_label_create(screen);
    lv_label_set_text(status_label_, "");
    lv_obj_add_flag(status_label_, LV_OBJ_FLAG_HIDDEN);

    notification_label_ = lv_label_create(screen);
    lv_label_set_text(notification_label_, "");
    lv_obj_add_flag(notification_label_, LV_OBJ_FLAG_HIDDEN);

    mute_label_ = lv_label_create(screen);
    lv_label_set_text(mute_label_, "");
    lv_obj_add_flag(mute_label_, LV_OBJ_FLAG_HIDDEN);

    emoji_label_ = lv_label_create(screen);
    lv_label_set_text(emoji_label_, "");
    lv_obj_add_flag(emoji_label_, LV_OBJ_FLAG_HIDDEN);

    emoji_image_ = lv_img_create(screen);
    lv_obj_add_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN);

    // 低电量弹窗：挂在 screen 上（三页共用），默认隐藏
    low_battery_popup_ = lv_obj_create(screen);
    lv_obj_set_scrollbar_mode(low_battery_popup_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_size(low_battery_popup_, 320, 42);
    lv_obj_align(low_battery_popup_, LV_ALIGN_BOTTOM_MID, 0, -10);
    lv_obj_set_style_bg_color(low_battery_popup_, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(low_battery_popup_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(low_battery_popup_, 2, 0);
    lv_obj_set_style_border_color(low_battery_popup_, lv_color_black(), 0);
    lv_obj_set_style_radius(low_battery_popup_, 12, 0);
    lv_obj_set_style_pad_all(low_battery_popup_, 6, 0);
    lv_obj_remove_flag(low_battery_popup_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(low_battery_popup_, LV_OBJ_FLAG_HIDDEN);

    low_battery_label_ = lv_label_create(low_battery_popup_);
    lv_obj_set_style_text_font(low_battery_label_, &alibaba_puhui_16, 0);
    lv_obj_set_style_text_color(low_battery_label_, lv_color_black(), 0);
    lv_obj_set_style_text_align(low_battery_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(low_battery_label_, 300);
    lv_obj_center(low_battery_label_);
    lv_label_set_text(low_battery_label_, "电量低，请尽快充电");

    // 基类的 chat_message_label_ 由构造函数在 SetupMusicUI() 之后统一赋值，
    // 这里不提前指向（此时对话页正文控件还不存在）。
}
