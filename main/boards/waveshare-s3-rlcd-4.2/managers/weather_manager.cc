#include "weather_manager.h"
#include "esp_log.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "cJSON.h"
#include "zlib.h"
#include "settings.h"
#include "../config.h"   // WEATHER_LAT_STR / WEATHER_LON_STR / WEATHER_CITY_NAME
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <cctype>

static const char *TAG = "WeatherManager";

// HTTP 响应缓冲区（分配在 SPIRAM 上，避免占用宝贵的内部 RAM）
static char* response_buffer = NULL;
static int response_len = 0;
static const int RESPONSE_BUFFER_SIZE = 8192;

// GZIP 解压缓冲区（和风天气 API 默认返回 gzip 压缩数据）
static char* decompressed_buffer = NULL;
static const int DECOMPRESSED_BUFFER_SIZE = 8192;

esp_err_t WeatherManager::http_event_handler(esp_http_client_event_t *evt) {
    switch(evt->event_id) {
        case HTTP_EVENT_ON_DATA:
            if (response_buffer && response_len + evt->data_len < RESPONSE_BUFFER_SIZE - 1) {
                memcpy(response_buffer + response_len, evt->data, evt->data_len);
                response_len += evt->data_len;
            }
            break;
        default:
            break;
    }
    return ESP_OK;
}

WeatherManager::WeatherManager() {
    response_buffer = (char*)heap_caps_malloc(RESPONSE_BUFFER_SIZE, MALLOC_CAP_SPIRAM);
    decompressed_buffer = (char*)heap_caps_malloc(DECOMPRESSED_BUFFER_SIZE, MALLOC_CAP_SPIRAM);
}

WeatherManager& WeatherManager::getInstance() {
    static WeatherManager instance;
    return instance;
}

void WeatherManager::setApiConfig(const char* key, const char* host) {
    api_key_ = key;
    api_host_ = host;
}

bool WeatherManager::updateFromExternal(const std::string& city,
                                        const std::string& weather_text,
                                        const std::string& temperature,
                                        const std::string& update_time) {
    if (city.empty() || weather_text.empty() || temperature.empty()) {
        ESP_LOGW(TAG, "外部天气数据无效：city/text/temp 不能为空");
        return false;
    }

    latest_data_.city = city;
    latest_data_.text = weather_text;
    latest_data_.temp = temperature;
    latest_data_.update_time = update_time.empty() ? "mcp" : update_time;
    latest_data_.valid = true;

    ESP_LOGI(TAG, "天气已由外部写入: %s %s %s°C",
             latest_data_.city.c_str(),
             latest_data_.text.c_str(),
             latest_data_.temp.c_str());
    return true;
}

// GZIP 安全解压（和风天气 API 返回 gzip 格式）
static bool decompress_gzip_safe(const uint8_t* src, int src_len, char* dst, int dst_max_len, int* out_len) {
    if (src_len < 18 || src[0] != 0x1f || src[1] != 0x8b) return false;
    z_stream strm = {};
    strm.next_in = (Bytef*)src;
    strm.avail_in = src_len;
    strm.next_out = (Bytef*)dst;
    strm.avail_out = dst_max_len - 1;
    if (inflateInit2(&strm, 15 + 16) != Z_OK) return false;
    int ret = inflate(&strm, Z_FINISH);
    inflateEnd(&strm);
    if (ret != Z_STREAM_END && ret != Z_OK) return false;
    *out_len = dst_max_len - 1 - strm.avail_out;
    dst[*out_len] = '\0';
    return true;
}

// 判断城市名是否可用于 UI 展示（排除 "Ip" 这类占位值）
static bool is_valid_display_city(const char* city) {
    if (city == nullptr || city[0] == '\0') {
        return false;
    }
    std::string normalized(city);
    normalized.erase(std::remove_if(normalized.begin(), normalized.end(), ::isspace), normalized.end());
    std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    return normalized != "ip" && normalized != "auto_ip" && normalized != "unknown";
}

// 优先使用更像“真实地名”的字段，避免把 "Ip" 显示到页面上
static std::string pick_city_name_for_display(cJSON* first_city, const std::string& fallback_city) {
    const char* keys[] = {"adm2", "adm1", "name"};
    for (const char* key : keys) {
        cJSON* item = cJSON_GetObjectItem(first_city, key);
        if (item && cJSON_IsString(item) && is_valid_display_city(item->valuestring)) {
            return item->valuestring;
        }
    }
    return fallback_city;
}

bool WeatherManager::update() {
    if (!response_buffer || api_key_.empty() || api_host_.empty()) {
        ESP_LOGW(TAG, "天气 API 未配置或缓冲区未分配");
        return false;
    }

    // 第一步：通过和风天气 GeoAPI 进行 IP 定位
    response_len = 0;
    memset(response_buffer, 0, RESPONSE_BUFFER_SIZE);
    char geo_url[256];
    // 使用 auto_ip 让服务端按公网出口 IP 识别城市
    snprintf(geo_url, sizeof(geo_url), "https://%s/geo/v2/city/lookup?location=auto_ip&key=%s",
             api_host_.c_str(), api_key_.c_str());

    ESP_LOGI(TAG, "正在进行 IP 定位...");
    esp_http_client_config_t geo_config = {};
    geo_config.url = geo_url;
    geo_config.event_handler = http_event_handler;
    geo_config.timeout_ms = 8000;
    geo_config.crt_bundle_attach = esp_crt_bundle_attach;
    
    esp_http_client_handle_t geo_client = esp_http_client_init(&geo_config);
    esp_http_client_set_header(geo_client, "Host", api_host_.c_str());
    esp_err_t geo_err = esp_http_client_perform(geo_client);
    int geo_status = esp_http_client_get_status_code(geo_client);
    
    // 默认位置（苏州）
    double lat = 31.23, lon = 120.62; 
    std::string city_name = "苏州";

    if (geo_err == ESP_OK && geo_status == 200 && response_len > 0) {
        // geo 响应也可能是 gzip 压缩的，先尝试解压
        const char* geo_json = NULL;
        int geo_d_len = 0;
        if (decompressed_buffer &&
            decompress_gzip_safe((uint8_t*)response_buffer, response_len,
                                 decompressed_buffer, DECOMPRESSED_BUFFER_SIZE, &geo_d_len)) {
            geo_json = decompressed_buffer;
            ESP_LOGI(TAG, "IP 定位响应已 gzip 解压 (%d -> %d bytes)", response_len, geo_d_len);
        } else {
            response_buffer[response_len] = '\0';
            geo_json = response_buffer;
        }
        cJSON *root = cJSON_Parse(geo_json);
        if (root) {
            cJSON *code = cJSON_GetObjectItem(root, "code");
            if (code && cJSON_IsString(code) && strcmp(code->valuestring, "200") == 0) {
                cJSON *location_array = cJSON_GetObjectItem(root, "location");
                if (location_array && cJSON_GetArraySize(location_array) > 0) {
                    cJSON *first_city = cJSON_GetArrayItem(location_array, 0);
                    cJSON *lat_item = cJSON_GetObjectItem(first_city, "lat");
                    cJSON *lon_item = cJSON_GetObjectItem(first_city, "lon");
                    if (lat_item && lon_item &&
                        cJSON_IsString(lat_item) && cJSON_IsString(lon_item)) {
                        lat = atof(lat_item->valuestring);
                        lon = atof(lon_item->valuestring);
                        city_name = pick_city_name_for_display(first_city, city_name);
                        ESP_LOGI(TAG, "定位成功: %s (%.2f, %.2f)", city_name.c_str(), lat, lon);
                    } else {
                        ESP_LOGW(TAG, "定位响应缺少必要字段（lat/lon），使用默认城市");
                    }
                }
            } else {
                const char *api_code = (code && cJSON_IsString(code)) ? code->valuestring : "null";
                ESP_LOGW(TAG, "IP 定位接口返回 code=%s，使用默认城市", api_code);
            }
            cJSON_Delete(root);
        } else {
            // 打印响应前 80 字节帮助诊断（可能是 HTML 网关页、乱码等）
            ESP_LOGW(TAG, "IP 定位响应 JSON 解析失败 (len=%d, head=%.80s)，使用默认城市",
                     response_len, geo_json);
        }
    } else {
        // 打印失败细节，便于区分网络错误 / HTTP 错误 / 参数错误
        if (response_len > 0) {
            response_buffer[response_len] = '\0';
            ESP_LOGW(TAG, "IP 定位请求失败 (err=%d, status=%d, body=%.120s)，使用默认城市",
                     geo_err, geo_status, response_buffer);
        } else {
            ESP_LOGW(TAG, "IP 定位请求失败 (err=%d, status=%d, empty body)，使用默认城市",
                     geo_err, geo_status);
        }
    }
    esp_http_client_cleanup(geo_client);

    // 第二步：获取实时天气数据
    response_len = 0;
    memset(response_buffer, 0, RESPONSE_BUFFER_SIZE);
    char weather_url[512];
    snprintf(weather_url, sizeof(weather_url), 
             "https://%s/v7/weather/now?location=%.2f,%.2f&key=%s&lang=zh", 
             api_host_.c_str(), lon, lat, api_key_.c_str());

    ESP_LOGI(TAG, "获取天气数据...");
    esp_http_client_config_t weather_config = {};
    weather_config.url = weather_url;
    weather_config.event_handler = http_event_handler;
    weather_config.timeout_ms = 15000;
    weather_config.crt_bundle_attach = esp_crt_bundle_attach;
    esp_http_client_handle_t client = esp_http_client_init(&weather_config);
    
    esp_http_client_set_header(client, "Host", api_host_.c_str());
    esp_http_client_set_header(client, "User-Agent", "ESP32-Weather-Station");
    esp_http_client_set_header(client, "Accept-Encoding", "gzip");
    
    esp_err_t err = esp_http_client_perform(client);
    int status_code = esp_http_client_get_status_code(client);
    bool success = false;

    if (err == ESP_OK && status_code == 200 && response_len > 0) {
        int d_len = 0;
        const char* final_json = NULL;
        if (decompress_gzip_safe((uint8_t*)response_buffer, response_len, 
                                  decompressed_buffer, DECOMPRESSED_BUFFER_SIZE, &d_len)) {
            final_json = decompressed_buffer;
        } else {
            response_buffer[response_len] = '\0';
            final_json = response_buffer;
        }

        if (final_json) {
            parseWeatherJson(final_json);
            latest_data_.city = city_name;
            success = latest_data_.valid;
        }
    } else {
        ESP_LOGE(TAG, "天气请求失败 (err=%d, status=%d)", err, status_code);
    }
    esp_http_client_cleanup(client);
    return success;
}

// ==================== 天气定位（NVS 持久化，可运行时更换）====================

// 校验十进制度数字符串：只允许数字/正负号/小数点，且在合法范围内
static bool IsValidDegree(const std::string& s, double lo, double hi) {
    if (s.empty() || s.size() > 16) {
        return false;
    }
    int digits = 0;
    for (char c : s) {
        if (c == '-' || c == '+' || c == '.') {
            continue;
        }
        if (c < '0' || c > '9') {
            return false;
        }
        ++digits;
    }
    if (digits == 0) {
        return false;
    }
    double v = atof(s.c_str());
    return (v >= lo && v <= hi);
}

void WeatherManager::ensureLocationLoaded() {
    if (location_loaded_) {
        return;
    }
    Settings settings("weather", false);
    city_ = settings.GetString("city", WEATHER_CITY_NAME);
    lat_  = settings.GetString("lat", WEATHER_LAT_STR);
    lon_  = settings.GetString("lon", WEATHER_LON_STR);
    if (!IsValidDegree(lat_, -90.0, 90.0) || !IsValidDegree(lon_, -180.0, 180.0)) {
        ESP_LOGW(TAG, "NVS 里的天气坐标无效 (lat=%s, lon=%s)，回退默认城市 %s",
                 lat_.c_str(), lon_.c_str(), WEATHER_CITY_NAME);
        city_ = WEATHER_CITY_NAME;
        lat_ = WEATHER_LAT_STR;
        lon_ = WEATHER_LON_STR;
    }
    location_loaded_ = true;
    ESP_LOGI(TAG, "天气定位: %s (%s, %s)", city_.c_str(), lat_.c_str(), lon_.c_str());
}

bool WeatherManager::setLocation(const std::string& city,
                                 const std::string& latitude,
                                 const std::string& longitude) {
    if (!IsValidDegree(latitude, -90.0, 90.0) ||
        !IsValidDegree(longitude, -180.0, 180.0)) {
        ESP_LOGW(TAG, "天气坐标非法: lat=%s lon=%s", latitude.c_str(), longitude.c_str());
        return false;
    }
    ensureLocationLoaded();
    if (!city.empty()) {
        city_ = city;
    }
    lat_ = latitude;
    lon_ = longitude;

    Settings settings("weather", true);
    settings.SetString("city", city_);
    settings.SetString("lat", lat_);
    settings.SetString("lon", lon_);
    ESP_LOGI(TAG, "天气定位已更新并持久化: %s (%s, %s)",
             city_.c_str(), lat_.c_str(), lon_.c_str());
    return true;
}

void WeatherManager::getLocation(std::string& city, std::string& latitude, std::string& longitude) {
    ensureLocationLoaded();
    city = city_;
    latitude = lat_;
    longitude = lon_;
}

// ==================== Open-Meteo（免 Key 端侧天气源）====================
//
// 为什么不用仓库里已有的和风 update()：
//   1) 它先请求 /geo/v2/city/lookup?location=auto_ip 做 IP 定位，
//      而 devapi.qweather.com 的正确路径是 /geo2/v2/city/lookup，
//      且免费版对 auto_ip 有限制 —— 实测这类请求常返回 code!=200，
//      于是永远走“默认城市 苏州”的兜底，温度也可能拿不到；
//   2) 需要 API Key、需要 gzip 解压（多占 zlib 依赖）。
// Open-Meteo 单次 HTTPS GET 即可，返回**未压缩** JSON：
//   {"current_weather":{"temperature":8.3,"weathercode":0,...}, ...}
// 因此这里复用已有的 response_buffer / http_event_handler，
// 不引入 zlib、不引入新依赖，新增代码只有下面这一小段。
static const struct {
    int code;
    const char* text;
} kOpenMeteoCodes[] = {
    {0, "晴"}, {1, "晴"}, {2, "多云"}, {3, "阴"},
    {45, "雾"}, {48, "雾凇"},
    {51, "小雨"}, {53, "小雨"}, {55, "小雨"},
    {56, "冻雨"}, {57, "冻雨"},
    {61, "小雨"}, {63, "中雨"}, {65, "大雨"},
    {66, "冻雨"}, {67, "冻雨"},
    {71, "小雪"}, {73, "中雪"}, {75, "大雪"}, {77, "雪粒"},
    {80, "阵雨"}, {81, "阵雨"}, {82, "强阵雨"},
    {85, "阵雪"}, {86, "阵雪"},
    {95, "雷暴"}, {96, "雷暴"}, {99, "雷暴"},
};

static const char* openMeteoWeatherText(int code) {
    for (const auto& e : kOpenMeteoCodes) {
        if (e.code == code) {
            return e.text;
        }
    }
    return "未知";
}

// 摄氏度四舍五入成整数（含负温度），避免依赖 newlib-nano 下的 %f 格式化
static int RoundCelsius(double v) {
    return (v < 0.0) ? (int)(v - 0.5) : (int)(v + 0.5);
}

bool WeatherManager::updateOpenMeteo() {
    if (response_buffer == NULL) {
        ESP_LOGW(TAG, "Open-Meteo: 响应缓冲区未分配");
        return false;
    }
    ensureLocationLoaded();

    response_len = 0;
    memset(response_buffer, 0, RESPONSE_BUFFER_SIZE);

    // daily 用于“今日最低~最高”的预报口径（与天气 App 一致）；
    // timezone 必须带上，否则 forecast_days=1 取的是 UTC 日，会把昨天/今天混在一起。
    char url[256];
    snprintf(url, sizeof(url),
             "https://api.open-meteo.com/v1/forecast"
             "?latitude=%s&longitude=%s"
             "&current_weather=true"
             "&daily=temperature_2m_min,temperature_2m_max"
             "&forecast_days=1&timezone=Asia/Shanghai",
             lat_.c_str(), lon_.c_str());

    ESP_LOGI(TAG, "Open-Meteo 拉取天气: %s (%s, %s)...",
             city_.c_str(), lat_.c_str(), lon_.c_str());

    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.event_handler = http_event_handler;
    cfg.timeout_ms = 10000;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
        ESP_LOGE(TAG, "Open-Meteo: http client 初始化失败");
        return false;
    }

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    int body_len = response_len;
    esp_http_client_cleanup(client);

    if (err != ESP_OK || status != 200 || body_len <= 0) {
        ESP_LOGW(TAG, "Open-Meteo 请求失败 (err=%d, status=%d, len=%d)", err, status, body_len);
        return false;
    }
    response_buffer[body_len] = '\0';

    cJSON* root = cJSON_Parse(response_buffer);
    if (root == NULL) {
        ESP_LOGW(TAG, "Open-Meteo JSON 解析失败 (len=%d, head=%.60s)", body_len, response_buffer);
        return false;
    }

    bool ok = false;
    cJSON* cur = cJSON_GetObjectItemCaseSensitive(root, "current_weather");
    cJSON* temp = cur ? cJSON_GetObjectItemCaseSensitive(cur, "temperature") : NULL;
    cJSON* code = cur ? cJSON_GetObjectItemCaseSensitive(cur, "weathercode") : NULL;
    if (cJSON_IsNumber(temp)) {
        // 温度显示：优先“今日最低~最高”（天气预报口径，例如 14~19），
        // 拿不到 daily 时退回当前温度（例如 19）。全程整数，不依赖 %f。
        char temp_buf[24];
        bool have_range = false;
        cJSON* daily = cJSON_GetObjectItemCaseSensitive(root, "daily");
        cJSON* a_min = daily ? cJSON_GetObjectItemCaseSensitive(daily, "temperature_2m_min") : NULL;
        cJSON* a_max = daily ? cJSON_GetObjectItemCaseSensitive(daily, "temperature_2m_max") : NULL;
        if (cJSON_IsArray(a_min) && cJSON_GetArraySize(a_min) > 0 &&
            cJSON_IsArray(a_max) && cJSON_GetArraySize(a_max) > 0) {
            cJSON* v_min = cJSON_GetArrayItem(a_min, 0);
            cJSON* v_max = cJSON_GetArrayItem(a_max, 0);
            if (cJSON_IsNumber(v_min) && cJSON_IsNumber(v_max)) {
                int imin = RoundCelsius(v_min->valuedouble);
                int imax = RoundCelsius(v_max->valuedouble);
                if (imax >= imin) {
                    snprintf(temp_buf, sizeof(temp_buf), "%d~%d", imin, imax);
                    have_range = true;
                }
            }
        }
        if (!have_range) {
            snprintf(temp_buf, sizeof(temp_buf), "%d", RoundCelsius(temp->valuedouble));
        }

        latest_data_.temp = temp_buf;
        latest_data_.text = openMeteoWeatherText(cJSON_IsNumber(code) ? (int)code->valuedouble : -1);
        latest_data_.city = city_;
        latest_data_.update_time = "open-meteo";
        latest_data_.valid = true;
        ok = true;
        ESP_LOGI(TAG, "Open-Meteo 天气更新成功: %s %s°C (当前 %d°C, code=%d)",
                 latest_data_.text.c_str(), latest_data_.temp.c_str(),
                 RoundCelsius(temp->valuedouble),
                 cJSON_IsNumber(code) ? (int)code->valuedouble : -1);
    } else {
        ESP_LOGW(TAG, "Open-Meteo 响应缺少 current_weather.temperature");
    }
    cJSON_Delete(root);
    return ok;
}

void WeatherManager::parseWeatherJson(const char* json_data) {
    cJSON *root = cJSON_Parse(json_data);
    if (!root) return;
    cJSON *code = cJSON_GetObjectItem(root, "code");
    if (code && strcmp(code->valuestring, "200") == 0) {
        cJSON *now = cJSON_GetObjectItem(root, "now");
        if (now) {
            latest_data_.temp = cJSON_GetObjectItem(now, "temp")->valuestring;
            latest_data_.text = cJSON_GetObjectItem(now, "text")->valuestring;
            latest_data_.valid = true;
            ESP_LOGI(TAG, "天气更新成功: %s°C, %s", latest_data_.temp.c_str(), latest_data_.text.c_str());
        }
    }
    cJSON_Delete(root);
}
