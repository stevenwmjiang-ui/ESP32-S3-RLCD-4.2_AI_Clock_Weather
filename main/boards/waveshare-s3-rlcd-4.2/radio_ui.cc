// 网络电台页 —— R0
//
// 400×300 1-bit 反射屏，白底黑字。沿用闹钟页的结构：状态栏不变 + 上 2/3 功能区
// + 下 1/3 AI 框。功能区两态：
//   · 未播放 → 频道列表 + 提示语
//   · 播放中 → 台名(24px) + 类型/直播标记 + 已听时长
//
// ┌──────────────────────────────────────────────┐
// │ 19:43  2026.12.31 周四        [WiFi][🔋]85%   │
// ├──────────────────────────────────────────────┤
// │ 央广 CRI 国际新闻                              │
// │ 新闻 · ● 直播中                                │
// │ 已听 00:12:34                                  │
// │ 说「下一台」切台，「停止播放」关闭              │
// ├──────────────────────────────────────────────┤
// │ AI：好的，正在播放央广国际新闻。                │
// └──────────────────────────────────────────────┘
//
// 控件只创建一次；内容由 DataUpdateTask 每秒调 UpdateRadioPageInternal() 刷新，
// 内部做"值没变不写 label"，避免 RLCD 无谓全帧刷屏。

#include "custom_lcd_display.h"
#include <esp_log.h>

static const char *TAG = "RadioUI";

LV_FONT_DECLARE(alibaba_puhui_16);
LV_FONT_DECLARE(alibaba_puhui_24);
LV_FONT_DECLARE(font_puhui_16_4);

LV_IMAGE_DECLARE(ui_img_wifi_off);
LV_IMAGE_DECLARE(ui_img_battery_low);

void CustomLcdDisplay::SetupRadioUI() {
    DisplayLockGuard lock(this);

    const int SCR_W = 400;
    const int SCR_H = 300;
    const int PAD = 12;

    lv_obj_t *root = lv_screen_active();

    radio_page_ = lv_obj_create(root);
    lv_obj_set_size(radio_page_, SCR_W, SCR_H);
    lv_obj_set_pos(radio_page_, 0, 0);
    lv_obj_set_style_bg_color(radio_page_, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(radio_page_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(radio_page_, 0, 0);
    lv_obj_set_style_pad_all(radio_page_, 0, 0);
    lv_obj_set_style_radius(radio_page_, 0, 0);
    lv_obj_remove_flag(radio_page_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(radio_page_, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *page = radio_page_;

    // ===== 1. 状态栏（与其它页面一致）=====
    radio_time_label_ = lv_label_create(page);
    lv_obj_set_style_text_font(radio_time_label_, &alibaba_puhui_24, 0);
    lv_obj_set_style_text_color(radio_time_label_, lv_color_black(), 0);
    lv_obj_align(radio_time_label_, LV_ALIGN_TOP_LEFT, PAD, 6);
    lv_label_set_text(radio_time_label_, "--:--");

    radio_date_label_ = lv_label_create(page);
    lv_obj_set_style_text_font(radio_date_label_, &alibaba_puhui_16, 0);
    lv_obj_set_style_text_color(radio_date_label_, lv_color_black(), 0);
    lv_obj_align(radio_date_label_, LV_ALIGN_TOP_LEFT, 92, 12);
    lv_label_set_text(radio_date_label_, "----.--.--");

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

    radio_wifi_icon_img_ = lv_image_create(status_group);
    lv_image_set_src(radio_wifi_icon_img_, &ui_img_wifi_off);

    radio_battery_icon_img_ = lv_image_create(status_group);
    lv_image_set_src(radio_battery_icon_img_, &ui_img_battery_low);

    radio_battery_pct_label_ = lv_label_create(status_group);
    lv_obj_set_style_text_font(radio_battery_pct_label_, &alibaba_puhui_16, 0);
    lv_obj_set_style_text_color(radio_battery_pct_label_, lv_color_black(), 0);
    lv_label_set_text(radio_battery_pct_label_, "--%");

    // ===== 2. 功能区（上 2/3）=====
    // 播放中：台名 + 类型/直播 + 已听时长（默认隐藏）
    radio_name_label_ = lv_label_create(page);
    lv_obj_set_style_text_font(radio_name_label_, &alibaba_puhui_24, 0);
    lv_obj_set_style_text_color(radio_name_label_, lv_color_black(), 0);
    lv_obj_set_width(radio_name_label_, SCR_W - PAD * 2);
    lv_label_set_long_mode(radio_name_label_, LV_LABEL_LONG_DOT);
    lv_obj_align(radio_name_label_, LV_ALIGN_TOP_LEFT, PAD, 44);
    lv_label_set_text(radio_name_label_, "网络电台");
    lv_obj_add_flag(radio_name_label_, LV_OBJ_FLAG_HIDDEN);

    radio_meta_label_ = lv_label_create(page);
    lv_obj_set_style_text_font(radio_meta_label_, &font_puhui_16_4, 0);
    lv_obj_set_style_text_color(radio_meta_label_, lv_color_black(), 0);
    lv_obj_set_width(radio_meta_label_, SCR_W - PAD * 2);
    lv_label_set_long_mode(radio_meta_label_, LV_LABEL_LONG_DOT);
    lv_obj_align(radio_meta_label_, LV_ALIGN_TOP_LEFT, PAD, 82);
    lv_label_set_text(radio_meta_label_, "");
    lv_obj_add_flag(radio_meta_label_, LV_OBJ_FLAG_HIDDEN);

    radio_elapsed_label_ = lv_label_create(page);
    lv_obj_set_style_text_font(radio_elapsed_label_, &font_puhui_16_4, 0);
    lv_obj_set_style_text_color(radio_elapsed_label_, lv_color_black(), 0);
    lv_obj_set_width(radio_elapsed_label_, SCR_W - PAD * 2);
    lv_label_set_long_mode(radio_elapsed_label_, LV_LABEL_LONG_DOT);
    lv_obj_align(radio_elapsed_label_, LV_ALIGN_TOP_LEFT, PAD, 110);
    lv_label_set_text(radio_elapsed_label_, "");
    lv_obj_add_flag(radio_elapsed_label_, LV_OBJ_FLAG_HIDDEN);

    // 未播放：频道列表（默认显示）
    radio_list_label_ = lv_label_create(page);
    lv_obj_set_style_text_font(radio_list_label_, &font_puhui_16_4, 0);
    lv_obj_set_style_text_color(radio_list_label_, lv_color_black(), 0);
    lv_obj_set_style_text_line_space(radio_list_label_, 5, 0);
    lv_obj_set_width(radio_list_label_, SCR_W - PAD * 2);
    lv_label_set_long_mode(radio_list_label_, LV_LABEL_LONG_WRAP);
    lv_obj_align(radio_list_label_, LV_ALIGN_TOP_LEFT, PAD, 44);
    lv_label_set_text(radio_list_label_, "频道加载中…");

    radio_hint_label_ = lv_label_create(page);
    lv_obj_set_style_text_font(radio_hint_label_, &font_puhui_16_4, 0);
    lv_obj_set_style_text_color(radio_hint_label_, lv_color_black(), 0);
    lv_obj_set_width(radio_hint_label_, SCR_W - PAD * 2);
    lv_label_set_long_mode(radio_hint_label_, LV_LABEL_LONG_DOT);
    lv_obj_align(radio_hint_label_, LV_ALIGN_TOP_LEFT, PAD, 170);
    lv_label_set_text(radio_hint_label_, "");

    // ===== 3. 分隔线 =====
    lv_obj_t *sep = lv_obj_create(page);
    lv_obj_set_size(sep, SCR_W - PAD * 2, 1);
    lv_obj_set_pos(sep, PAD, 198);
    lv_obj_set_style_bg_color(sep, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(sep, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_set_style_radius(sep, 0, 0);
    lv_obj_remove_flag(sep, LV_OBJ_FLAG_SCROLLABLE);

    // ===== 4. AI 对话框（下 1/3）=====
    const int chat_y = 204;
    const int chat_h = SCR_H - chat_y - 8;
    const int chat_w = SCR_W - PAD * 2;

    radio_chat_scroll_ = lv_obj_create(page);
    lv_obj_set_size(radio_chat_scroll_, chat_w, chat_h);
    lv_obj_set_pos(radio_chat_scroll_, PAD, chat_y);
    lv_obj_set_style_bg_opa(radio_chat_scroll_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(radio_chat_scroll_, 0, 0);
    lv_obj_set_style_radius(radio_chat_scroll_, 0, 0);
    lv_obj_set_style_pad_all(radio_chat_scroll_, 0, 0);
    lv_obj_set_scrollbar_mode(radio_chat_scroll_, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_scroll_dir(radio_chat_scroll_, LV_DIR_VER);
    lv_obj_set_flex_flow(radio_chat_scroll_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(radio_chat_scroll_, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

    radio_chat_label_ = lv_label_create(radio_chat_scroll_);
    lv_obj_set_style_text_font(radio_chat_label_, &font_puhui_16_4, 0);
    lv_obj_set_style_text_color(radio_chat_label_, lv_color_black(), 0);
    lv_obj_set_style_text_align(radio_chat_label_, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_text_line_space(radio_chat_label_, 4, 0);
    lv_obj_set_width(radio_chat_label_, chat_w - 4);
    lv_label_set_long_mode(radio_chat_label_, LV_LABEL_LONG_WRAP);
    lv_label_set_text(radio_chat_label_, "AI 待命");

    ESP_LOGI(TAG, "网络电台页 UI 完成（功能区 160px，AI 框 %dpx ≈ %d 行）", chat_h, chat_h / 21);

}
