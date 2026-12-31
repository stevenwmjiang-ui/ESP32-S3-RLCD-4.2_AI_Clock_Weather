// 闹钟 / 倒计时页 —— 取代原番茄钟页
//
// 400×300 1-bit 反射屏，白底黑字。布局按产品决策：
//   状态栏不变（时间 + 日期 + WiFi + 电池 + 百分比）
//   上 2/3 = 功能区（闹钟列表 / 倒计时大字 / 响铃提示，三态共用同一组控件）
//   下 1/3 = AI 对话框（4 行，超出在框内滚动）
//
// ┌──────────────────────────────────────────────┐
// │ 19:43  2026.12.31 周四        [WiFi][🔋]85%   │  y=8..32
// ├──────────────────────────────────────────────┤
// │ 下一个 07:00 每天 · 起床（还有 11 小时 17 分）  │  y=40
// │ 1. 07:00 每天 · 起床                          │
// │ 2. 12:30 一次性 · 吃饭                        │  功能区 y=38..196
// │ 3. 周一三五 21:00 · 跑步                      │
// │        ── 倒计时/响铃时切成大字 ──             │
// │             24:59            (64px)           │
// │        设定 30 分钟 · 煮面                     │
// │     ▓▓▓▓▓▓▓▓▓░░░░░░░░░░░░░░                   │
// ├──────────────────────────────────────────────┤  y=198 分隔线
// │ AI：好的，已经设好明天 7 点的闹钟。            │  AI 框 y=204..292
// │     要不要再加一个午休提醒？                   │  （16px，约 4 行，框内滚动）
// └──────────────────────────────────────────────┘
//
// 本文件只负责创建控件；数据由 DataUpdateTask 通过 UpdateAlarmPage() 每秒刷新。

#include "custom_lcd_display.h"
#include <esp_log.h>

static const char *TAG = "AlarmUI";

LV_FONT_DECLARE(alibaba_puhui_16);    // 16px 日期 / 副信息
LV_FONT_DECLARE(alibaba_puhui_24);    // 24px 页面时钟
LV_FONT_DECLARE(alibaba_black_64);    // 64px 倒计时大字
LV_FONT_DECLARE(font_puhui_16_4);     // 16px 完整汉字库（列表 / AI 框）

LV_IMAGE_DECLARE(ui_img_wifi);
LV_IMAGE_DECLARE(ui_img_wifi_off);
LV_IMAGE_DECLARE(ui_img_battery_low);

void CustomLcdDisplay::SetupAlarmUI() {
    DisplayLockGuard lock(this);

    const int SCR_W = 400;
    const int SCR_H = 300;
    const int PAD = 12;

    lv_obj_t *root = lv_screen_active();

    // ===== 页面容器（全屏白底，初始隐藏）=====
    alarm_page_ = lv_obj_create(root);
    lv_obj_set_size(alarm_page_, SCR_W, SCR_H);
    lv_obj_set_pos(alarm_page_, 0, 0);
    lv_obj_set_style_bg_color(alarm_page_, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(alarm_page_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(alarm_page_, 0, 0);
    lv_obj_set_style_pad_all(alarm_page_, 0, 0);
    lv_obj_set_style_radius(alarm_page_, 0, 0);
    lv_obj_remove_flag(alarm_page_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(alarm_page_, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *page = alarm_page_;

    // ===== 1. 状态栏（与其它页面同款）=====
    alarm_time_label_ = lv_label_create(page);
    lv_obj_set_style_text_font(alarm_time_label_, &alibaba_puhui_24, 0);
    lv_obj_set_style_text_color(alarm_time_label_, lv_color_black(), 0);
    lv_obj_align(alarm_time_label_, LV_ALIGN_TOP_LEFT, PAD, 6);
    lv_label_set_text(alarm_time_label_, "--:--");

    alarm_date_label_ = lv_label_create(page);
    lv_obj_set_style_text_font(alarm_date_label_, &alibaba_puhui_16, 0);
    lv_obj_set_style_text_color(alarm_date_label_, lv_color_black(), 0);
    lv_obj_align(alarm_date_label_, LV_ALIGN_TOP_LEFT, 92, 12);
    lv_label_set_text(alarm_date_label_, "----.--.--");

    lv_obj_t *status_group = lv_obj_create(page);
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

    alarm_wifi_icon_img_ = lv_image_create(status_group);
    lv_image_set_src(alarm_wifi_icon_img_, &ui_img_wifi_off);

    alarm_battery_icon_img_ = lv_image_create(status_group);
    lv_image_set_src(alarm_battery_icon_img_, &ui_img_battery_low);

    alarm_battery_pct_label_ = lv_label_create(status_group);
    lv_obj_set_style_text_font(alarm_battery_pct_label_, &alibaba_puhui_16, 0);
    lv_obj_set_style_text_color(alarm_battery_pct_label_, lv_color_black(), 0);
    lv_label_set_text(alarm_battery_pct_label_, "--%");

    // ===== 2. 功能区（上 2/3）=====
    // 常规视图：下一行 + 列表
    alarm_next_label_ = lv_label_create(page);
    lv_obj_set_style_text_font(alarm_next_label_, &font_puhui_16_4, 0);
    lv_obj_set_style_text_color(alarm_next_label_, lv_color_black(), 0);
    lv_obj_set_width(alarm_next_label_, SCR_W - PAD * 2);
    lv_label_set_long_mode(alarm_next_label_, LV_LABEL_LONG_DOT);
    lv_obj_align(alarm_next_label_, LV_ALIGN_TOP_LEFT, PAD, 40);
    lv_label_set_text(alarm_next_label_, "暂无闹钟，说「7点叫我起床」添加");

    alarm_list_label_ = lv_label_create(page);
    lv_obj_set_style_text_font(alarm_list_label_, &font_puhui_16_4, 0);
    lv_obj_set_style_text_color(alarm_list_label_, lv_color_black(), 0);
    lv_obj_set_style_text_line_space(alarm_list_label_, 5, 0);
    lv_obj_set_width(alarm_list_label_, SCR_W - PAD * 2);
    lv_label_set_long_mode(alarm_list_label_, LV_LABEL_LONG_WRAP);
    lv_obj_align(alarm_list_label_, LV_ALIGN_TOP_LEFT, PAD, 66);
    lv_label_set_text(alarm_list_label_, "最多可设 8 个闹钟");

    // 倒计时 / 响铃视图：大字 + 副信息 + 进度条（默认隐藏）
    alarm_big_label_ = lv_label_create(page);
    lv_obj_set_style_text_font(alarm_big_label_, &alibaba_black_64, 0);
    lv_obj_set_style_text_color(alarm_big_label_, lv_color_black(), 0);
    lv_obj_set_style_text_align(alarm_big_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(alarm_big_label_, LV_ALIGN_TOP_MID, 0, 52);
    lv_label_set_text(alarm_big_label_, "00:00");
    lv_obj_add_flag(alarm_big_label_, LV_OBJ_FLAG_HIDDEN);

    alarm_info_label_ = lv_label_create(page);
    lv_obj_set_style_text_font(alarm_info_label_, &font_puhui_16_4, 0);
    lv_obj_set_style_text_color(alarm_info_label_, lv_color_black(), 0);
    lv_obj_set_style_text_align(alarm_info_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(alarm_info_label_, SCR_W - PAD * 2);
    lv_label_set_long_mode(alarm_info_label_, LV_LABEL_LONG_DOT);
    lv_obj_align(alarm_info_label_, LV_ALIGN_TOP_MID, 0, 132);
    lv_label_set_text(alarm_info_label_, "");
    lv_obj_add_flag(alarm_info_label_, LV_OBJ_FLAG_HIDDEN);

    const int bar_w = SCR_W - PAD * 2 - 40;
    alarm_progress_bar_ = lv_bar_create(page);
    lv_obj_set_size(alarm_progress_bar_, bar_w, 12);
    lv_obj_set_pos(alarm_progress_bar_, (SCR_W - bar_w) / 2, 164);
    lv_bar_set_range(alarm_progress_bar_, 0, 1000);
    lv_bar_set_value(alarm_progress_bar_, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(alarm_progress_bar_, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(alarm_progress_bar_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(alarm_progress_bar_, 1, 0);
    lv_obj_set_style_border_color(alarm_progress_bar_, lv_color_black(), 0);
    lv_obj_set_style_radius(alarm_progress_bar_, 6, 0);
    lv_obj_set_style_pad_all(alarm_progress_bar_, 2, 0);
    lv_obj_set_style_bg_color(alarm_progress_bar_, lv_color_black(), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(alarm_progress_bar_, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(alarm_progress_bar_, 4, LV_PART_INDICATOR);
    lv_obj_add_flag(alarm_progress_bar_, LV_OBJ_FLAG_HIDDEN);

    // ===== 3. 分隔线 =====
    lv_obj_t *sep = lv_obj_create(page);
    lv_obj_set_size(sep, SCR_W - PAD * 2, 1);
    lv_obj_set_pos(sep, PAD, 198);
    lv_obj_set_style_bg_color(sep, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(sep, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_set_style_radius(sep, 0, 0);
    lv_obj_remove_flag(sep, LV_OBJ_FLAG_SCROLLABLE);

    // ===== 4. AI 对话框（下 1/3，约 4 行，框内滚动）=====
    const int chat_y = 204;
    const int chat_h = SCR_H - chat_y - 8;
    const int chat_w = SCR_W - PAD * 2;

    alarm_chat_scroll_ = lv_obj_create(page);
    lv_obj_set_size(alarm_chat_scroll_, chat_w, chat_h);
    lv_obj_set_pos(alarm_chat_scroll_, PAD, chat_y);
    lv_obj_set_style_bg_opa(alarm_chat_scroll_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(alarm_chat_scroll_, 0, 0);
    lv_obj_set_style_radius(alarm_chat_scroll_, 0, 0);
    lv_obj_set_style_pad_all(alarm_chat_scroll_, 0, 0);
    lv_obj_set_scrollbar_mode(alarm_chat_scroll_, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_scroll_dir(alarm_chat_scroll_, LV_DIR_VER);
    lv_obj_set_flex_flow(alarm_chat_scroll_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(alarm_chat_scroll_, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

    alarm_chat_label_ = lv_label_create(alarm_chat_scroll_);
    lv_obj_set_style_text_font(alarm_chat_label_, &font_puhui_16_4, 0);
    lv_obj_set_style_text_color(alarm_chat_label_, lv_color_black(), 0);
    lv_obj_set_style_text_align(alarm_chat_label_, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_text_line_space(alarm_chat_label_, 4, 0);
    lv_obj_set_width(alarm_chat_label_, chat_w - 4);
    lv_label_set_long_mode(alarm_chat_label_, LV_LABEL_LONG_WRAP);
    lv_label_set_text(alarm_chat_label_, "AI 待命");

    ESP_LOGI(TAG, "闹钟/倒计时页 UI 完成（功能区 160px，AI 框 %dpx ≈ %d 行）",
             chat_h, chat_h / 21);

}
