#ifndef _BOARD_CONFIG_H_
#define _BOARD_CONFIG_H_

#include <driver/gpio.h>

#define ESP32_I2C_HOST      I2C_NUM_0
#define ESP32_LCD_HOST      SPI3_HOST

#define AUDIO_INPUT_SAMPLE_RATE  24000
#define AUDIO_OUTPUT_SAMPLE_RATE 24000

#define AUDIO_INPUT_REFERENCE    true

#define AUDIO_I2S_GPIO_MCLK  GPIO_NUM_16
#define AUDIO_I2S_GPIO_WS    GPIO_NUM_45
#define AUDIO_I2S_GPIO_BCLK  GPIO_NUM_9
#define AUDIO_I2S_GPIO_DIN   GPIO_NUM_10
#define AUDIO_I2S_GPIO_DOUT  GPIO_NUM_8

#define AUDIO_CODEC_PA_PIN       GPIO_NUM_46
#define AUDIO_CODEC_I2C_SDA_PIN  GPIO_NUM_13
#define AUDIO_CODEC_I2C_SCL_PIN  GPIO_NUM_14
#define AUDIO_CODEC_ES8311_ADDR  ES8311_CODEC_DEFAULT_ADDR
#define AUDIO_CODEC_ES7210_ADDR  ES7210_CODEC_DEFAULT_ADDR

#define BOOT_BUTTON_GPIO        GPIO_NUM_0
#define USER_BUTTON_GPIO        GPIO_NUM_18  // 用户按键（屏幕右侧 KEY 按钮）


#define RLCD_DC_PIN    GPIO_NUM_5  
#define RLCD_CS_PIN    GPIO_NUM_40
#define RLCD_SCK_PIN   GPIO_NUM_11
#define RLCD_MOSI_PIN  GPIO_NUM_12
#define RLCD_RST_PIN   GPIO_NUM_41
#define RLCD_TE_PIN    GPIO_NUM_6

#define RLCD_WIDTH   400
#define RLCD_HEIGHT  300

// ===== 端侧天气（Open-Meteo，免 Key / 无 gzip / 单请求）=====
// 经纬度与城市名不属于敏感信息，放在 config.h 而不是 secret_config.h，
// 避免 main/secret_config.h 与板级 secret_config.h 两份配置漂移。
//
// ⚠️ 天气数据完全由下面这对经纬度决定，Open-Meteo 不使用城市名做定位；
//    WEATHER_CITY_NAME 只是给 UI/日志用的标签，写错不会影响取数，但会误导排查
//    （曾经写死 31.23/120.62 = 苏州，导致在深圳显示 7°C 而实际 14°C）。
//
// 经纬度用字符串而不是浮点宏：工程开启了 CONFIG_NEWLIB_NANO_FORMAT=y，
// newlib-nano 下 printf 家族的 %f 行为受限，用 %s 拼 URL 更稳也更省 flash。
//
// 默认城市：深圳（市民中心 22.5431, 114.0579）
#define WEATHER_CITY_NAME   "深圳"
#define WEATHER_LAT_STR     "22.5431"
#define WEATHER_LON_STR     "114.0579"
// 自动拉取间隔（分钟）。DataUpdateTask 只在“连续 idle >= 5s”时才发请求。
#define WEATHER_REFRESH_MIN 30

#define DISPLAY_MIRROR_X false
#define DISPLAY_MIRROR_Y false
#define DISPLAY_SWAP_XY  false

#define DISPLAY_OFFSET_X  0
#define DISPLAY_OFFSET_Y  0

#endif 
