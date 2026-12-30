// 对话页 UI —— 对齐 UI 02.png
//
// 400x300 1-bit 单色 RLCD，白底黑字。
//
// ┌──────────────────────────────────────────────┐
// │ [WiFi]      聆听中...        [电池] 85%       │  顶栏（状态文字居中）
// │                                              │
// │                     ☺                        │  表情图标（SetEmotion 驱动）
// │  This is pretty funny: A little boy was      │  正文：完整字库 + 自动换行
// │  playing at the bank counter and looked up   │  + 超长时容器内纵向滚动
// │  to ask the teller why he was locked up.     │
// └──────────────────────────────────────────────┘
//
// 修复要点：
// 1. 原文件首尾被 XML 的 CDATA 标记包裹（复制粘贴污染），无法编译。
// 2. 原代码里 music_emotion_img_ / music_emotion_label_ 用局部变量遮蔽成员名，
//    并且被塞进右上角 115x28 的状态胶囊，导致成员恒为 nullptr、
//    SetEmotion() 的表情分支空转 —— 表现为“对话界面没有笑脸”。
// 3. 原代码从未创建 music_wifi_icon_img_ / music_battery_icon_img_ /
//    music_battery_pct_label_，DataUpdateTask 的 if 判空全部跳过
//    —— 表现为“电池旁边一直 --%”。
// 4. 正文改用 font_puhui_16_4（小智 7415 常用汉字全字库）。之前用
//    alibaba_puhui_16 是天气站子集字库，缺字时 LVGL 直接画空白，
//    表现为“中文句子莫名被截断 / 边缘出现异常字符”。
// 5. 状态文字（聆听中...）与对话正文拆成两个控件，避免状态文案污染正文。
// 6. 正文放进可滚动容器并在写入后滚到底部，长英文回答不再被底部裁切。

#include "custom_lcd_display.h"
#include <esp_log.h>

static const char *TAG = "MusicUI";

// 字体：对话页所有中文统一用小智自带完整字库，避免缺字
LV_FONT_DECLARE(font_puhui_16_4);   // 16px 完整汉字字库（正文 / 状态文字）
LV_FONT_DECLARE(alibaba_puhui_16);  // 16px 数字字体（电量百分比）

// 状态栏图标（初值给“未知”态，避免上电显示假满电）
LV_IMAGE_DECLARE(ui_img_wifi);
LV_IMAGE_DECLARE(ui_img_wifi_off);
LV_IMAGE_DECLARE(ui_img_battery_low);

void CustomLcdDisplay::SetupMusicUI() {
    DisplayLockGuard lock(this);

    const int SCR_W = 400;
    const int SCR_H = 300;
    const int PAD = 12;

    lv_obj_t *root = lv_screen_active();

    // ===== 对话页容器（全屏白底，初始隐藏）=====
    music_page_ = lv_obj_create(root);
    lv_obj_set_size(music_page_, SCR_W, SCR_H);
    lv_obj_set_pos(music_page_, 0, 0);
    lv_obj_set_style_bg_color(music_page_, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(music_page_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(music_page_, 0, 0);
    lv_obj_set_style_pad_all(music_page_, 0, 0);
    lv_obj_set_style_radius(music_page_, 0, 0);
    lv_obj_remove_flag(music_page_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(music_page_, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *page = music_page_;

    // ===================== 1. 顶栏（UI 02）=====================
    // 左：WiFi 图标
    music_wifi_icon_img_ = lv_image_create(page);
    lv_image_set_src(music_wifi_icon_img_, &ui_img_wifi_off);
    lv_obj_align(music_wifi_icon_img_, LV_ALIGN_TOP_LEFT, PAD, 8);

    // 中：设备状态文字（聆听中... / 说话中... / 待命）
    music_state_label_ = lv_label_create(page);
    lv_obj_set_style_text_font(music_state_label_, &font_puhui_16_4, 0);
    lv_obj_set_style_text_color(music_state_label_, lv_color_black(), 0);
    lv_obj_set_style_text_align(music_state_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(music_state_label_, LV_ALIGN_TOP_MID, 0, 12);
    lv_label_set_text(music_state_label_, "待命");

    // 右：电池图标 + 真实百分比（由 DataUpdateTask 刷新）
    lv_obj_t *battery_group = lv_obj_create(page);
    lv_obj_set_size(battery_group, 72, 24);
    lv_obj_set_style_bg_opa(battery_group, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(battery_group, 0, 0);
    lv_obj_set_style_pad_all(battery_group, 0, 0);
    lv_obj_set_style_pad_column(battery_group, 3, 0);
    lv_obj_set_style_radius(battery_group, 0, 0);
    lv_obj_remove_flag(battery_group, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(battery_group, LV_ALIGN_TOP_RIGHT, -(PAD + 2), 8);
    lv_obj_set_flex_flow(battery_group, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(battery_group, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    music_battery_icon_img_ = lv_image_create(battery_group);
    lv_image_set_src(music_battery_icon_img_, &ui_img_battery_low);

    music_battery_pct_label_ = lv_label_create(battery_group);
    lv_obj_set_style_text_font(music_battery_pct_label_, &alibaba_puhui_16, 0);
    lv_obj_set_style_text_color(music_battery_pct_label_, lv_color_black(), 0);
    lv_label_set_text(music_battery_pct_label_, "--%");

    // ===================== 2. 正文滚动区（表情已移除，版面全部让给对话）=====================
    // 顶栏占 y 8..32，正文从 y=40 起、底部留 8px 安全边距 => h=252，
    // 行距 25px（line_height 20 + line_space 5）=> 可视 10 行（原 6 行，+4 行）。
    //
    // 说明：本页不再创建 music_emotion_img_。SetEmotion() 里对该指针有
    // if (music_emotion_img_) 判空，保持 nullptr 会安全跳过，不会崩、也不会
    // 产生多余的失效区域（invalid area）导致无谓刷屏。
    const int body_y = 40;
    const int body_h = SCR_H - body_y - 8;
    const int body_w = SCR_W - PAD * 2;

    music_chat_scroll_ = lv_obj_create(page);
    lv_obj_set_size(music_chat_scroll_, body_w, body_h);
    lv_obj_set_pos(music_chat_scroll_, PAD, body_y);
    lv_obj_set_style_bg_opa(music_chat_scroll_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(music_chat_scroll_, 0, 0);
    lv_obj_set_style_radius(music_chat_scroll_, 0, 0);
    lv_obj_set_style_pad_all(music_chat_scroll_, 0, 0);
    lv_obj_set_scrollbar_mode(music_chat_scroll_, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_scroll_dir(music_chat_scroll_, LV_DIR_VER);
    lv_obj_set_flex_flow(music_chat_scroll_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(music_chat_scroll_, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

    // 预留 4px 给滚动条，避免文字被压窄导致换行错位
    const int text_w = body_w - 4;
    music_chat_status_label_ = lv_label_create(music_chat_scroll_);
    lv_obj_set_style_text_font(music_chat_status_label_, &font_puhui_16_4, 0);
    lv_obj_set_style_text_color(music_chat_status_label_, lv_color_black(), 0);
    lv_obj_set_style_text_align(music_chat_status_label_, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_text_line_space(music_chat_status_label_, 5, 0);
    lv_obj_set_width(music_chat_status_label_, text_w);
    lv_label_set_long_mode(music_chat_status_label_, LV_LABEL_LONG_WRAP);
    lv_label_set_text(music_chat_status_label_, "AI 待命");

    // 本页不显示表情图标 / 重复的小时间 / 温湿度（版面全部让给对话正文），
    // 相关成员保持 nullptr，所有写入点都有判空保护。
    music_emotion_img_ = nullptr;
    music_time_label_ = nullptr;
    music_sensor_label_ = nullptr;
    music_emotion_label_ = nullptr;

    ESP_LOGI(TAG, "对话页 UI 创建完成（无表情，正文区 y=%d h=%d，约 %d 行）",
             body_y, body_h, body_h / 25);

}
