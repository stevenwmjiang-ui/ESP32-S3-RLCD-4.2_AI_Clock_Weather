#pragma once
#include <atomic>
#include <string>
#include "esp_http_client.h"

// 天气数据结构
struct WeatherData {
    std::string city;     // 城市名
    std::string temp;     // 温度（字符串）
    std::string text;     // 天气描述（如"晴"、"多云"）
    std::string update_time;
    bool valid = false;
};

// 天气管理器：通过和风天气 API 获取天气数据
// 流程：IP 定位城市 → 获取实时天气
class WeatherManager {
public:
    static WeatherManager& getInstance();
    
    // 更新天气数据（包含定位+天气请求，耗时较长，应在后台任务中调用）
    // 返回 true 表示更新成功，false 表示失败（网络错误等）
    bool update();

    // 通过 Open-Meteo 拉取实时天气：免 API Key、免 IP 定位、返回未压缩 JSON，
    // 因此不需要 zlib，单次 HTTPS GET 即可。耗时同样较长，必须在后台任务里调用。
    // 成功时同样写入 latest_data_，UI 侧无需任何改动。
    bool updateOpenMeteo();
    
    // 获取最新天气数据（线程安全，直接读取缓存）
    // 即使网络断开，也能返回上次成功获取的数据
    WeatherData getLatestData() { return latest_data_; }

    // 设置 API 密钥和主机（从配置中读取）
    void setApiConfig(const char* key, const char* host);

    // 通过外部工具（如 MCP）直接写入天气数据
    // 适用于不走板载 HTTP 天气接口，而由 AI 侧先查好天气再下发到设备
    bool updateFromExternal(const std::string& city,
                            const std::string& weather_text,
                            const std::string& temperature,
                            const std::string& update_time = "");

    // ===== 天气定位（可运行时更换，持久化在 NVS 的 "weather" 命名空间）=====
    // latitude/longitude 用十进制度数的**字符串**传入，例如 "22.5431" / "114.0579"。
    // 校验通过后写入 NVS，重启仍然生效；失败返回 false 且不改动现有配置。
    bool setLocation(const std::string& city,
                     const std::string& latitude,
                     const std::string& longitude);
    void getLocation(std::string& city, std::string& latitude, std::string& longitude);

    // 请求立刻刷新（MCP 工具里不能直接发 HTTPS，会阻塞主循环/语音链路，
    // 因此只置标志，由 DataUpdateTask 在“连续 idle”窗口里真正去拉）
    void requestRefresh() { refresh_requested_ = true; }
    bool hasRefreshRequest() const { return refresh_requested_; }
    void clearRefreshRequest() { refresh_requested_ = false; }

private:
    WeatherManager();
    WeatherData latest_data_;
    
    // API 配置
    std::string api_key_;
    std::string api_host_;

    // 天气定位（首次使用时从 NVS "weather" 载入，缺省取 config.h 的默认城市）
    void ensureLocationLoaded();
    std::string city_;
    std::string lat_;
    std::string lon_;
    bool location_loaded_ = false;
    std::atomic<bool> refresh_requested_{false};
    
    static esp_err_t http_event_handler(esp_http_client_event_t *evt);
    void parseWeatherJson(const char* json_data);
};
