#include "application.h"
#include "board.h"
#include "display.h"
#include "system_info.h"
#include "audio_codec.h"
#include "mqtt_protocol.h"
#include "websocket_protocol.h"
#include "assets/lang_config.h"
#include "mcp_server.h"
#include "assets.h"
#include "settings.h"

#include <cstring>
#include <cstdio>
#include <algorithm>
#include <cctype>
#include <esp_log.h>
#include <cJSON.h>
#include <driver/gpio.h>
#include <arpa/inet.h>
#include <font_awesome.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include "esp_audio_dec_default.h"
#include "esp_audio_simple_dec.h"
#include "esp_audio_simple_dec_default.h"
#include "esp_ae_rate_cvt.h"

#define TAG "Application"

namespace {
struct MusicPlaybackTaskArgs {
    Application* app = nullptr;
    std::string url;
    std::string title;
    std::string artist;
    std::string lyric_url;
    bool live = false;
};

// ===== Internet Archive 兜底搜索用到的轻量 HTTP/字符串工具 =====

// 搜索后端可在编译期替换（响应需保持 advancedsearch.php + metadata/<id> 的格式兼容）：
//   idf.py -DSDKCONFIG_DEFAULTS=... 或在 CMake 里 add_compile_definitions(MUSIC_SEARCH_BASE_URL=\"...\")
// ⚠️ 实测（2026-12-30，国内网络）：archive.org 的 DNS 被污染、443 直接 connection refused，
//    Jamendo 的音频主机 dl/prod-*.jamendo.com 与 SomaFM 的 ice1.somafm.com 同样不可达，
//    FMA 的 files.freemusicarchive.org 返回 403。因此这条兜底路在国内需要换成
//    自建服务或国内可达的镜像，否则工具只会返回"没找到可播放的音乐"。
#ifndef MUSIC_SEARCH_BASE_URL
#define MUSIC_SEARCH_BASE_URL "https://archive.org"
#endif

// 响应体一律收进 PSRAM 缓冲区：本机空闲 SRAM 只有 60 多 KB，
// 而 archive.org 的 metadata 对大合集能有几百 KB，用 std::string 会把内部 RAM 吃穿。
struct PsramBuf {
    char* data = nullptr;
    size_t cap = 0;
    size_t len = 0;
};

esp_err_t http_collect_handler(esp_http_client_event_t* evt) {
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->user_data != nullptr) {
        auto* buf = static_cast<PsramBuf*>(evt->user_data);
        if (buf->data != nullptr && buf->len + static_cast<size_t>(evt->data_len) < buf->cap) {
            memcpy(buf->data + buf->len, evt->data, evt->data_len);
            buf->len += static_cast<size_t>(evt->data_len);
        }
    }
    return ESP_OK;
}

// GET 一个 JSON 接口，最多收 max_bytes（超出即丢弃，调用方按截断内容解析）。
// esp_http_client 默认会自动跟随 3xx（archive.org 的 download 链接会 302 到具体节点）。
bool HttpGetJson(const std::string& url, char* out, size_t cap, size_t& out_len, int timeout_ms) {
    PsramBuf holder;
    holder.data = out;
    holder.cap = cap;

    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.event_handler = http_collect_handler;
    cfg.user_data = &holder;
    cfg.timeout_ms = timeout_ms;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == nullptr) {
        return false;
    }
    std::string ua = SystemInfo::GetUserAgent();
    esp_http_client_set_header(client, "User-Agent", ua.c_str());
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    out_len = holder.len;
    if (out != nullptr && holder.len < cap) {
        out[holder.len] = '\0';   // 便于直接交给 cJSON
    }
    if (err != ESP_OK || status != 200 || holder.len == 0) {
        ESP_LOGW(TAG, "音乐搜索 HTTP 失败: status=%d err=%d url=%.120s", status, err, url.c_str());
        return false;
    }
    return true;
}

std::string UrlEncode(const std::string& in) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(in.size() * 3);
    for (unsigned char c : in) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

// 自带 memmem 的等价实现：newlib 的 memmem 需要 _GNU_SOURCE 才声明，
// 依赖它容易在别的工具链版本上变成隐式声明错误。
const char* MemFind(const char* hay, size_t hay_len, const char* needle, size_t needle_len) {
    if (hay == nullptr || needle == nullptr || needle_len == 0 || hay_len < needle_len) {
        return nullptr;
    }
    for (size_t i = 0; i + needle_len <= hay_len; i++) {
        if (hay[i] == needle[0] && memcmp(hay + i, needle, needle_len) == 0) {
            return hay + i;
        }
    }
    return nullptr;
}

// 在（可能被截断的）metadata 文本里找第一个 .mp3 文件名。
// 这里刻意不用 cJSON：合集元数据动辄几百 KB，截断后 JSON 解析必然失败，
// 而字符串扫描只要前面的文件项完整就够用。
bool FindFirstMp3Name(const char* json, size_t len, std::string& file_name) {
    static const char kKey[] = "\"name\":\"";
    const size_t kKeyLen = sizeof(kKey) - 1;
    size_t pos = 0;
    while (pos + kKeyLen < len) {
        const char* hit = MemFind(json + pos, len - pos, kKey, kKeyLen);
        if (hit == nullptr) {
            break;
        }
        const char* start = hit + kKeyLen;
        const char* end = static_cast<const char*>(memchr(start, '"', json + len - start));
        pos = static_cast<size_t>(start - json);
        if (end == nullptr) {
            break;   // 值被截断，放弃后续
        }
        size_t name_len = static_cast<size_t>(end - start);
        if (name_len > 4 && name_len < 200) {
            std::string name(start, name_len);
            std::string suffix = name.substr(name.size() - 4);
            std::transform(suffix.begin(), suffix.end(), suffix.begin(),
                           [](unsigned char ch) { return static_cast<char>(::tolower(ch)); });
            if (suffix == ".mp3" && name.find('/') == std::string::npos && name.find('"') == std::string::npos) {
                file_name = name;
                return true;
            }
        }
        pos = static_cast<size_t>(end - json) + 1;
    }
    return false;
}

// ===== LRC 歌词：读取 + 解析（在线与本地 .lrc 共用）=====

// LRC 歌词一行：(时间戳毫秒, 纯文本)
struct LyricLine {
    uint32_t time_ms;
    std::string text;
};

// 校验 UTF-8。国内下载的 .lrc 常常是 GBK 编码，直接丢给 UTF-8 字库会满屏乱码，
// 所以本地歌词先做编码校验，不合格就跳过（音频照常播放），并在日志里给出提示。
bool IsValidUtf8(const std::string& s) {
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        size_t extra;
        if (c < 0x80) {
            ++i;
            continue;
        } else if ((c & 0xE0) == 0xC0) { extra = 1; }
        else if ((c & 0xF0) == 0xE0) { extra = 2; }
        else if ((c & 0xF8) == 0xF0) { extra = 3; }
        else {
            return false;   // 0xF8+ 或 0x80/0xC0 开头的非法首字节
        }
        if (i + extra >= s.size()) {
            return false;   // 续字节缺失（字符串被截断）
        }
        for (size_t k = 1; k <= extra; ++k) {
            if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) {
                return false;
            }
        }
        i += extra + 1;
    }
    return true;
}

// 读取小文本文件（.lrc 一般 2~6KB），超过 cap 截断，防异常大文件吃内存
bool ReadTextFile(const std::string& path, std::string& out, size_t cap = 32768) {
    FILE* fp = fopen(path.c_str(), "rb");
    if (fp == nullptr) {
        return false;
    }
    out.clear();
    out.reserve(4096);
    char buf[512];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
        out.append(buf, n);
        if (out.size() >= cap) {
            break;
        }
    }
    fclose(fp);
    return !out.empty();
}

// 解析 LRC：逐行提取 [mm:ss.xx] 时间戳与纯文本，按时间排序，回填总时长
void ParseLrcText(const std::string& lyric_text, std::vector<LyricLine>& lyrics, uint32_t& total_ms) {
    size_t pos = 0;
    while (pos < lyric_text.size()) {
        size_t line_end = lyric_text.find('\n', pos);
        if (line_end == std::string::npos) {
            line_end = lyric_text.size();
        }
        std::string line = lyric_text.substr(pos, line_end - pos);
        pos = line_end + 1;

        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }

        std::string pure_text;
        std::vector<uint32_t> timestamps;
        size_t i = 0;
        while (i < line.size() && line[i] == '[') {
            size_t close = line.find(']', i);
            if (close == std::string::npos) {
                break;
            }
            std::string tag = line.substr(i + 1, close - i - 1);
            i = close + 1;

            // 解析时间 mm:ss.xx
            int mm = 0, ss = 0, ms = 0;
            if (sscanf(tag.c_str(), "%d:%d.%d", &mm, &ss, &ms) >= 2) {
                // 毫秒位数补齐：.27 → 270ms，.270 → 270ms，.5 → 500ms
                if (ms < 10 && tag.find('.') != std::string::npos) {
                    size_t dot = tag.find('.');
                    size_t ms_digits = tag.size() - dot - 1;
                    if (ms_digits == 1) ms *= 100;
                    else if (ms_digits == 2) ms *= 10;
                }
                timestamps.push_back(static_cast<uint32_t>(mm * 60000 + ss * 1000 + ms));
            }
            // 非时间标签（如 [ti:标题]）直接跳过
        }
        pure_text = line.substr(i);
        if (pure_text.empty()) {
            continue;
        }
        for (uint32_t ts : timestamps) {
            lyrics.push_back({ts, pure_text});
        }
    }

    std::sort(lyrics.begin(), lyrics.end(),
              [](const LyricLine& a, const LyricLine& b) { return a.time_ms < b.time_ms; });
    if (!lyrics.empty()) {
        total_ms = std::max<uint32_t>(lyrics.back().time_ms, 1);
    }
}

struct MusicSearchArgs {
    Application* app = nullptr;
    std::string keyword;
    int candidates = 6;
};

// 电台断线重连任务的参数（延迟期间会反复检查用户是否已停止）
struct RadioRetryArgs {
    Application* app = nullptr;
    int index = -1;
    int delay_ms = 2000;
};

// ===== 音乐取流抽象：在线 HTTP 流 / 本地 SD 卡文件 =====
//
// 解码、声道/重采样、歌词对齐、队列续播、对话页覆盖层全部共用同一套，
// 唯一区别是"字节从哪来"。这样 SD 卡曲目天然就获得 next / prev / 自动续播 /
// 状态查询，不必再维护第二套播放任务（白噪音那份独立解码循环就是重复代码的来源）。
enum class MusicOpenResult : int {
    kOk = 0,
    kConnectFailed,   // 连不上 / 文件打不开
    kBadStatus,       // HTTP 状态码非 200
};

class MusicStream {
public:
    virtual ~MusicStream() = default;
    virtual MusicOpenResult Open() = 0;
    virtual int Read(uint8_t* buf, size_t len) = 0;   // >0 字节数，0 见 ZeroMeansEof，-1 出错
    virtual bool ZeroMeansEof() const = 0;            // 本地文件读到 0 就是真读完
    virtual bool IsLive() const { return false; }     // 直播：空读不判播完，靠外层重连
    virtual const char* Kind() const = 0;
};

// 以 '/' 开头，或带 file:// 前缀，都视为本地路径
inline bool IsLocalMusicPath(const std::string& p) {
    if (p.rfind("file://", 0) == 0) {
        return true;
    }
    return !p.empty() && p[0] == '/';
}

inline std::string NormalizeMusicPath(const std::string& p) {
    if (p.rfind("file://", 0) == 0) {
        return p.substr(7);
    }
    return p;
}

class FileMusicStream : public MusicStream {
public:
    explicit FileMusicStream(std::string path) : path_(std::move(path)) {}
    ~FileMusicStream() override { Close(); }

    MusicOpenResult Open() override {
        fp_ = fopen(path_.c_str(), "rb");
        return fp_ != nullptr ? MusicOpenResult::kOk : MusicOpenResult::kConnectFailed;
    }
    int Read(uint8_t* buf, size_t len) override {
        if (fp_ == nullptr) {
            return -1;
        }
        size_t n = fread(buf, 1, len, fp_);
        if (n == 0) {
            return ferror(fp_) != 0 ? -1 : 0;
        }
        clearerr(fp_);
        return static_cast<int>(n);
    }
    bool ZeroMeansEof() const override { return true; }
    const char* Kind() const override { return "file"; }

private:
    void Close() {
        if (fp_ != nullptr) {
            fclose(fp_);
            fp_ = nullptr;
        }
    }
    FILE* fp_ = nullptr;
    std::string path_;
};

class HttpMusicStream : public MusicStream {
public:
    HttpMusicStream(NetworkInterface* network, std::string url)
        : url_(std::move(url)), http_(network->CreateHttp(3)) {}
    ~HttpMusicStream() override { Close(); }

    MusicOpenResult Open() override {
        if (!http_) {
            return MusicOpenResult::kConnectFailed;
        }
        http_->SetHeader("User-Agent", SystemInfo::GetUserAgent());
        if (!http_->Open("GET", url_)) {
            return MusicOpenResult::kConnectFailed;
        }
        return http_->GetStatusCode() == 200 ? MusicOpenResult::kOk : MusicOpenResult::kBadStatus;
    }
    int Read(uint8_t* buf, size_t len) override {
        return http_ ? http_->Read(reinterpret_cast<char*>(buf), len) : -1;
    }
    bool ZeroMeansEof() const override { return false; }   // 要容忍网络空读
    const char* Kind() const override { return "http"; }

private:
    void Close() {
        if (http_) {
            http_->Close();
        }
    }
    std::string url_;
    std::unique_ptr<Http> http_;
};

// ===== 直播流（网络电台）专用：IDF esp_http_client + 手动跟随 3xx =====
//
// 为什么不能复用上面的 HttpMusicStream：项目自带的 HttpClient 只解析状态行/头部/
// body，源码里完全没有 Location 或 3xx 处理（grep 零命中），而实测公共电台
// （如 Deutschlandfunk -> f121.rndfnk.com）普遍先 302 再给流。
// IDF 的 esp_http_client 只在 perform() 里自动跟随重定向，流式 open()+read() 不会，
// 所以这里显式调用公开的 esp_http_client_set_redirection() 手动跳，最多 4 跳。
class LiveHttpMusicStream : public MusicStream {
public:
    explicit LiveHttpMusicStream(std::string url) : url_(std::move(url)) {}
    ~LiveHttpMusicStream() override { Close(); }

    MusicOpenResult Open() override {
        for (int hop = 0; hop <= kMaxRedirect; ++hop) {
            Close();
            esp_http_client_config_t cfg = {};
            cfg.url = url_.c_str();
            cfg.timeout_ms = 15000;
            cfg.crt_bundle_attach = esp_crt_bundle_attach;
            client_ = esp_http_client_init(&cfg);
            if (client_ == nullptr) {
                return MusicOpenResult::kConnectFailed;
            }
            esp_http_client_set_method(client_, HTTP_METHOD_GET);
            // 刻意不发 Icy-MetaData:1 —— 实测服务器只有在客户端请求元数据时
            // 才往音频流里插块，不发就不插，省掉一整块 ICY 解析逻辑。
            esp_http_client_set_header(client_, "User-Agent", "Mozilla/5.0 Xiaozhi/2.2.2");
            if (esp_http_client_open(client_, 0) != ESP_OK) {
                return MusicOpenResult::kConnectFailed;
            }
            esp_http_client_fetch_headers(client_);
            const int status = esp_http_client_get_status_code(client_);
            if (status < 300 || status >= 400 || hop == kMaxRedirect) {
                return status == 200 ? MusicOpenResult::kOk : MusicOpenResult::kBadStatus;
            }
            // 3xx：把 Location 写回 url_ 后重开（相对路径由 IDF 处理）
            if (esp_http_client_set_redirection(client_) != ESP_OK) {
                return MusicOpenResult::kBadStatus;
            }
            char* loc = nullptr;
            if (esp_http_client_get_header(client_, "Location", &loc) == ESP_OK &&
                loc != nullptr && loc[0] != '\0') {
                url_ = loc;
            }
            ESP_LOGW(TAG, "电台重定向到 %s", url_.c_str());
        }
        return MusicOpenResult::kBadStatus;
    }

    int Read(uint8_t* buf, size_t len) override {
        if (client_ == nullptr) {
            return -1;
        }
        const int n = esp_http_client_read(client_, reinterpret_cast<char*>(buf),
                                           static_cast<int>(len));
        return n;   // 0 = 暂时没有数据，由 IsLive() 决定不算播完
    }

    bool ZeroMeansEof() const override { return false; }
    bool IsLive() const override { return true; }
    const char* Kind() const override { return "live"; }

private:
    void Close() {
        if (client_ != nullptr) {
            esp_http_client_close(client_);
            esp_http_client_cleanup(client_);
            client_ = nullptr;
        }
    }
    static constexpr int kMaxRedirect = 4;
    std::string url_;
    esp_http_client_handle_t client_ = nullptr;
};
}  // namespace


Application::Application() {
    event_group_ = xEventGroupCreate();

    // 音乐这一路由本类自己管理，构造时就注册停止回调，
    // 这样反向抢占（番茄钟要播白噪音）时也能把音乐停掉。
    RegisterExternalAudioStop(ExternalAudio::kMusic, [this]() { StopMusicPlayback(); });

#if CONFIG_USE_DEVICE_AEC && CONFIG_USE_SERVER_AEC
#error "CONFIG_USE_DEVICE_AEC and CONFIG_USE_SERVER_AEC cannot be enabled at the same time"
#elif CONFIG_USE_DEVICE_AEC
    aec_mode_ = kAecOnDeviceSide;
#elif CONFIG_USE_SERVER_AEC
    aec_mode_ = kAecOnServerSide;
#else
    aec_mode_ = kAecOff;
#endif

    esp_timer_create_args_t clock_timer_args = {
        .callback = [](void* arg) {
            Application* app = (Application*)arg;
            xEventGroupSetBits(app->event_group_, MAIN_EVENT_CLOCK_TICK);
        },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "clock_timer",
        .skip_unhandled_events = true
    };
    esp_timer_create(&clock_timer_args, &clock_timer_handle_);
}

Application::~Application() {
    if (clock_timer_handle_ != nullptr) {
        esp_timer_stop(clock_timer_handle_);
        esp_timer_delete(clock_timer_handle_);
    }
    vEventGroupDelete(event_group_);
}

bool Application::SetDeviceState(DeviceState state) {
    return state_machine_.TransitionTo(state);
}

void Application::Initialize() {
    auto& board = Board::GetInstance();
    SetDeviceState(kDeviceStateStarting);

    // Setup the display
    auto display = board.GetDisplay();

    // Print board name/version info
    display->SetChatMessage("system", SystemInfo::GetUserAgent().c_str());

    // Setup the audio service
    auto codec = board.GetAudioCodec();
    audio_service_.Initialize(codec);
    audio_service_.Start();

    AudioServiceCallbacks callbacks;
    callbacks.on_send_queue_available = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_SEND_AUDIO);
    };
    callbacks.on_wake_word_detected = [this](const std::string& wake_word) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_WAKE_WORD_DETECTED);
    };
    callbacks.on_vad_change = [this](bool speaking) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_VAD_CHANGE);
    };
    audio_service_.SetCallbacks(callbacks);

    // Add state change listeners
    state_machine_.AddStateChangeListener([this](DeviceState old_state, DeviceState new_state) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_STATE_CHANGED);
    });

    // Start the clock timer to update the status bar
    esp_timer_start_periodic(clock_timer_handle_, 1000000);

    // Add MCP common tools (only once during initialization)
    auto& mcp_server = McpServer::GetInstance();
    mcp_server.AddCommonTools();
    mcp_server.AddUserOnlyTools();

    // Set network event callback for UI updates and network state handling
    board.SetNetworkEventCallback([this](NetworkEvent event, const std::string& data) {
        auto display = Board::GetInstance().GetDisplay();
        
        switch (event) {
            case NetworkEvent::Scanning:
                display->ShowNotification(Lang::Strings::SCANNING_WIFI, 30000);
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::Connecting: {
                if (data.empty()) {
                    // Cellular network - registering without carrier info yet
                    display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
                } else {
                    // WiFi or cellular with carrier info
                    std::string msg = Lang::Strings::CONNECT_TO;
                    msg += data;
                    msg += "...";
                    display->ShowNotification(msg.c_str(), 30000);
                }
                break;
            }
            case NetworkEvent::Connected: {
                std::string msg = Lang::Strings::CONNECTED_TO;
                msg += data;
                display->ShowNotification(msg.c_str(), 30000);
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_CONNECTED);
                break;
            }
            case NetworkEvent::Disconnected:
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::WifiConfigModeEnter:
                // WiFi config mode enter is handled by WifiBoard internally
                break;
            case NetworkEvent::WifiConfigModeExit:
                // WiFi config mode exit is handled by WifiBoard internally
                break;
            // Cellular modem specific events
            case NetworkEvent::ModemDetecting:
                display->SetStatus(Lang::Strings::DETECTING_MODULE);
                break;
            case NetworkEvent::ModemErrorNoSim:
                Alert(Lang::Strings::ERROR, Lang::Strings::PIN_ERROR, "triangle_exclamation", Lang::Sounds::OGG_ERR_PIN);
                break;
            case NetworkEvent::ModemErrorRegDenied:
                Alert(Lang::Strings::ERROR, Lang::Strings::REG_ERROR, "triangle_exclamation", Lang::Sounds::OGG_ERR_REG);
                break;
            case NetworkEvent::ModemErrorInitFailed:
                Alert(Lang::Strings::ERROR, Lang::Strings::MODEM_INIT_ERROR, "triangle_exclamation", Lang::Sounds::OGG_EXCLAMATION);
                break;
            case NetworkEvent::ModemErrorTimeout:
                display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
                break;
        }
    });

    // Start network asynchronously
    board.StartNetwork();

    // Update the status bar immediately to show the network state
    display->UpdateStatusBar(true);
}

void Application::Run() {
    // Set the priority of the main task to 10
    vTaskPrioritySet(nullptr, 10);

    const EventBits_t ALL_EVENTS = 
        MAIN_EVENT_SCHEDULE |
        MAIN_EVENT_SEND_AUDIO |
        MAIN_EVENT_WAKE_WORD_DETECTED |
        MAIN_EVENT_VAD_CHANGE |
        MAIN_EVENT_CLOCK_TICK |
        MAIN_EVENT_ERROR |
        MAIN_EVENT_NETWORK_CONNECTED |
        MAIN_EVENT_NETWORK_DISCONNECTED |
        MAIN_EVENT_TOGGLE_CHAT |
        MAIN_EVENT_START_LISTENING |
        MAIN_EVENT_STOP_LISTENING |
        MAIN_EVENT_ACTIVATION_DONE |
        MAIN_EVENT_STATE_CHANGED;

    while (true) {
        auto bits = xEventGroupWaitBits(event_group_, ALL_EVENTS, pdTRUE, pdFALSE, portMAX_DELAY);

        if (bits & MAIN_EVENT_ERROR) {
            SetDeviceState(kDeviceStateIdle);
            Alert(Lang::Strings::ERROR, last_error_message_.c_str(), "circle_xmark", Lang::Sounds::OGG_EXCLAMATION);
        }

        if (bits & MAIN_EVENT_NETWORK_CONNECTED) {
            HandleNetworkConnectedEvent();
        }

        if (bits & MAIN_EVENT_NETWORK_DISCONNECTED) {
            HandleNetworkDisconnectedEvent();
        }

        if (bits & MAIN_EVENT_ACTIVATION_DONE) {
            HandleActivationDoneEvent();
        }

        if (bits & MAIN_EVENT_STATE_CHANGED) {
            HandleStateChangedEvent();
        }

        if (bits & MAIN_EVENT_TOGGLE_CHAT) {
            HandleToggleChatEvent();
        }

        if (bits & MAIN_EVENT_START_LISTENING) {
            HandleStartListeningEvent();
        }

        if (bits & MAIN_EVENT_STOP_LISTENING) {
            HandleStopListeningEvent();
        }

        if (bits & MAIN_EVENT_SEND_AUDIO) {
            while (auto packet = audio_service_.PopPacketFromSendQueue()) {
                if (protocol_ && !protocol_->SendAudio(std::move(packet))) {
                    break;
                }
            }
        }

        if (bits & MAIN_EVENT_WAKE_WORD_DETECTED) {
            HandleWakeWordDetectedEvent();
        }

        if (bits & MAIN_EVENT_VAD_CHANGE) {
            if (GetDeviceState() == kDeviceStateListening) {
                auto led = Board::GetInstance().GetLed();
                led->OnStateChanged();
            }
        }

        if (bits & MAIN_EVENT_SCHEDULE) {
            std::unique_lock<std::mutex> lock(mutex_);
            auto tasks = std::move(main_tasks_);
            lock.unlock();
            for (auto& task : tasks) {
                task();
            }
        }

        if (bits & MAIN_EVENT_CLOCK_TICK) {
            clock_ticks_++;
            auto display = Board::GetInstance().GetDisplay();
            display->UpdateStatusBar();
        
            // Print debug info every 10 seconds
            if (clock_ticks_ % 10 == 0) {
                SystemInfo::PrintHeapStats();
            }
        }
    }
}

void Application::HandleNetworkConnectedEvent() {
    ESP_LOGI(TAG, "Network connected");
    auto state = GetDeviceState();

    if (state == kDeviceStateStarting || state == kDeviceStateWifiConfiguring) {
        // Network is ready, start activation
        SetDeviceState(kDeviceStateActivating);
        if (activation_task_handle_ != nullptr) {
            ESP_LOGW(TAG, "Activation task already running");
            return;
        }

        xTaskCreate([](void* arg) {
            Application* app = static_cast<Application*>(arg);
            app->ActivationTask();
            app->activation_task_handle_ = nullptr;
            vTaskDelete(NULL);
        }, "activation", 4096 * 2, this, 2, &activation_task_handle_);
    }

    // Update the status bar immediately to show the network state
    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::HandleNetworkDisconnectedEvent() {
    // Close current conversation when network disconnected
    auto state = GetDeviceState();
    if (state == kDeviceStateConnecting || state == kDeviceStateListening || state == kDeviceStateSpeaking) {
        ESP_LOGI(TAG, "Closing audio channel due to network disconnection");
        protocol_->CloseAudioChannel();
    }

    // Update the status bar immediately to show the network state
    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::HandleActivationDoneEvent() {
    ESP_LOGI(TAG, "Activation done");

    SystemInfo::PrintHeapStats();
    SetDeviceState(kDeviceStateIdle);

    has_server_time_ = ota_->HasServerTime();

    auto display = Board::GetInstance().GetDisplay();
    std::string message = std::string(Lang::Strings::VERSION) + ota_->GetCurrentVersion();
    display->ShowNotification(message.c_str());
    display->SetChatMessage("system", "");

    // Play the success sound to indicate the device is ready
    audio_service_.PlaySound(Lang::Sounds::OGG_SUCCESS);

    // Release OTA object after activation is complete
    ota_.reset();
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
}

void Application::ActivationTask() {
    // Create OTA object for activation process
    ota_ = std::make_unique<Ota>();

    // Check for new assets version
    CheckAssetsVersion();

    // Check for new firmware version
    CheckNewVersion();

    // Initialize the protocol
    InitializeProtocol();

    // Signal completion to main loop
    xEventGroupSetBits(event_group_, MAIN_EVENT_ACTIVATION_DONE);
}

void Application::CheckAssetsVersion() {
    // Only allow CheckAssetsVersion to be called once
    if (assets_version_checked_) {
        return;
    }
    assets_version_checked_ = true;

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto& assets = Assets::GetInstance();

    if (!assets.partition_valid()) {
        ESP_LOGW(TAG, "Assets partition is disabled for board %s", BOARD_NAME);
        return;
    }
    
    Settings settings("assets", true);
    // Check if there is a new assets need to be downloaded
    std::string download_url = settings.GetString("download_url");

    if (!download_url.empty()) {
        settings.EraseKey("download_url");

        char message[256];
        snprintf(message, sizeof(message), Lang::Strings::FOUND_NEW_ASSETS, download_url.c_str());
        Alert(Lang::Strings::LOADING_ASSETS, message, "cloud_arrow_down", Lang::Sounds::OGG_UPGRADE);
        
        // Wait for the audio service to be idle for 3 seconds
        vTaskDelay(pdMS_TO_TICKS(3000));
        SetDeviceState(kDeviceStateUpgrading);
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        display->SetChatMessage("system", Lang::Strings::PLEASE_WAIT);

        bool success = assets.Download(download_url, [this, display](int progress, size_t speed) -> void {
            char buffer[32];
            snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
            Schedule([display, message = std::string(buffer)]() {
                display->SetChatMessage("system", message.c_str());
            });
        });

        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        vTaskDelay(pdMS_TO_TICKS(1000));

        if (!success) {
            Alert(Lang::Strings::ERROR, Lang::Strings::DOWNLOAD_ASSETS_FAILED, "circle_xmark", Lang::Sounds::OGG_EXCLAMATION);
            vTaskDelay(pdMS_TO_TICKS(2000));
            SetDeviceState(kDeviceStateActivating);
            return;
        }
    }

    // Apply assets
    assets.Apply();
    display->SetChatMessage("system", "");
    display->SetEmotion("microchip_ai");
}

void Application::CheckNewVersion() {
    const int MAX_RETRY = 10;
    int retry_count = 0;
    int retry_delay = 10; // Initial retry delay in seconds

    auto& board = Board::GetInstance();
    while (true) {
        auto display = board.GetDisplay();
        display->SetStatus(Lang::Strings::CHECKING_NEW_VERSION);

        esp_err_t err = ota_->CheckVersion();
        if (err != ESP_OK) {
            retry_count++;
            if (retry_count >= MAX_RETRY) {
                ESP_LOGE(TAG, "Too many retries, exit version check");
                return;
            }

            char error_message[128];
            snprintf(error_message, sizeof(error_message), "code=%d, url=%s", err, ota_->GetCheckVersionUrl().c_str());
            char buffer[256];
            snprintf(buffer, sizeof(buffer), Lang::Strings::CHECK_NEW_VERSION_FAILED, retry_delay, error_message);
            Alert(Lang::Strings::ERROR, buffer, "cloud_slash", Lang::Sounds::OGG_EXCLAMATION);

            ESP_LOGW(TAG, "Check new version failed, retry in %d seconds (%d/%d)", retry_delay, retry_count, MAX_RETRY);
            for (int i = 0; i < retry_delay; i++) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                if (GetDeviceState() == kDeviceStateIdle) {
                    break;
                }
            }
            retry_delay *= 2; // Double the retry delay
            continue;
        }
        retry_count = 0;
        retry_delay = 10; // Reset retry delay

        if (ota_->HasNewVersion()) {
            if (UpgradeFirmware(ota_->GetFirmwareUrl(), ota_->GetFirmwareVersion())) {
                return; // This line will never be reached after reboot
            }
            // If upgrade failed, continue to normal operation
        }

        // No new version, mark the current version as valid
        ota_->MarkCurrentVersionValid();
        if (!ota_->HasActivationCode() && !ota_->HasActivationChallenge()) {
            // Exit the loop if done checking new version
            break;
        }

        display->SetStatus(Lang::Strings::ACTIVATION);
        // Activation code is shown to the user and waiting for the user to input
        if (ota_->HasActivationCode()) {
            ShowActivationCode(ota_->GetActivationCode(), ota_->GetActivationMessage());
        }

        // This will block the loop until the activation is done or timeout
        for (int i = 0; i < 10; ++i) {
            ESP_LOGI(TAG, "Activating... %d/%d", i + 1, 10);
            esp_err_t err = ota_->Activate();
            if (err == ESP_OK) {
                break;
            } else if (err == ESP_ERR_TIMEOUT) {
                vTaskDelay(pdMS_TO_TICKS(3000));
            } else {
                vTaskDelay(pdMS_TO_TICKS(10000));
            }
            if (GetDeviceState() == kDeviceStateIdle) {
                break;
            }
        }
    }
}

void Application::InitializeProtocol() {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto codec = board.GetAudioCodec();

    display->SetStatus(Lang::Strings::LOADING_PROTOCOL);

    if (ota_->HasMqttConfig()) {
        protocol_ = std::make_unique<MqttProtocol>();
    } else if (ota_->HasWebsocketConfig()) {
        protocol_ = std::make_unique<WebsocketProtocol>();
    } else {
        ESP_LOGW(TAG, "No protocol specified in the OTA config, using MQTT");
        protocol_ = std::make_unique<MqttProtocol>();
    }

    protocol_->OnConnected([this]() {
        DismissAlert();
    });

    protocol_->OnNetworkError([this](const std::string& message) {
        last_error_message_ = message;
        xEventGroupSetBits(event_group_, MAIN_EVENT_ERROR);
    });
    
    protocol_->OnIncomingAudio([this](std::unique_ptr<AudioStreamPacket> packet) {
        if (GetDeviceState() == kDeviceStateSpeaking) {
            audio_service_.PushPacketToDecodeQueue(std::move(packet));
        }
    });
    
    protocol_->OnAudioChannelOpened([this, codec, &board]() {
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        if (protocol_->server_sample_rate() != codec->output_sample_rate()) {
            ESP_LOGW(TAG, "Server sample rate %d does not match device output sample rate %d, resampling may cause distortion",
                protocol_->server_sample_rate(), codec->output_sample_rate());
        }
    });
    
    protocol_->OnAudioChannelClosed([this, &board]() {
        // 如果正在播放音乐（HTTP 流），不要切回省电模式，
        // 否则会覆盖 PlayMusicFromUrl 里设的高性能模式导致卡顿
        if (!music_playing_.load()) {
            board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        }
        Schedule([this]() {
            auto display = Board::GetInstance().GetDisplay();
            display->SetChatMessage("system", "");
            SetDeviceState(kDeviceStateIdle);
        });
    });
    
    protocol_->OnIncomingJson([this, display](const cJSON* root) {
        // Parse JSON data
        auto type = cJSON_GetObjectItem(root, "type");
        if (strcmp(type->valuestring, "tts") == 0) {
            auto state = cJSON_GetObjectItem(root, "state");
            if (strcmp(state->valuestring, "start") == 0) {
                Schedule([this]() {
                    aborted_ = false;
                    SetDeviceState(kDeviceStateSpeaking);
                });
            } else if (strcmp(state->valuestring, "stop") == 0) {
                Schedule([this]() {
                    if (GetDeviceState() == kDeviceStateSpeaking) {
                        if (listening_mode_ == kListeningModeManualStop) {
                            SetDeviceState(kDeviceStateIdle);
                        } else {
                            SetDeviceState(kDeviceStateListening);
                        }
                    }
                });
            } else if (strcmp(state->valuestring, "sentence_start") == 0) {
                auto text = cJSON_GetObjectItem(root, "text");
                if (cJSON_IsString(text)) {
                    ESP_LOGI(TAG, "<< %s", text->valuestring);
                    Schedule([display, message = std::string(text->valuestring)]() {
                        display->SetChatMessage("assistant", message.c_str());
                    });
                }
            }
        } else if (strcmp(type->valuestring, "stt") == 0) {
            auto text = cJSON_GetObjectItem(root, "text");
            if (cJSON_IsString(text)) {
                ESP_LOGI(TAG, ">> %s", text->valuestring);
                Schedule([display, message = std::string(text->valuestring)]() {
                    display->SetChatMessage("user", message.c_str());
                });
            }
        } else if (strcmp(type->valuestring, "llm") == 0) {
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(emotion)) {
                Schedule([display, emotion_str = std::string(emotion->valuestring)]() {
                    display->SetEmotion(emotion_str.c_str());
                });
            }
        } else if (strcmp(type->valuestring, "mcp") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            if (cJSON_IsObject(payload)) {
                McpServer::GetInstance().ParseMessage(payload);
            }
        } else if (strcmp(type->valuestring, "system") == 0) {
            auto command = cJSON_GetObjectItem(root, "command");
            if (cJSON_IsString(command)) {
                ESP_LOGI(TAG, "System command: %s", command->valuestring);
                if (strcmp(command->valuestring, "reboot") == 0) {
                    // Do a reboot if user requests a OTA update
                    Schedule([this]() {
                        Reboot();
                    });
                } else {
                    ESP_LOGW(TAG, "Unknown system command: %s", command->valuestring);
                }
            }
        } else if (strcmp(type->valuestring, "alert") == 0) {
            auto status = cJSON_GetObjectItem(root, "status");
            auto message = cJSON_GetObjectItem(root, "message");
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(status) && cJSON_IsString(message) && cJSON_IsString(emotion)) {
                Alert(status->valuestring, message->valuestring, emotion->valuestring, Lang::Sounds::OGG_VIBRATION);
            } else {
                ESP_LOGW(TAG, "Alert command requires status, message and emotion");
            }
#if CONFIG_RECEIVE_CUSTOM_MESSAGE
        } else if (strcmp(type->valuestring, "custom") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            ESP_LOGI(TAG, "Received custom message: %s", cJSON_PrintUnformatted(root));
            if (cJSON_IsObject(payload)) {
                Schedule([this, display, payload_str = std::string(cJSON_PrintUnformatted(payload))]() {
                    display->SetChatMessage("system", payload_str.c_str());
                });
            } else {
                ESP_LOGW(TAG, "Invalid custom message format: missing payload");
            }
#endif
        } else {
            ESP_LOGW(TAG, "Unknown message type: %s", type->valuestring);
        }
    });
    
    protocol_->Start();
}

void Application::ShowActivationCode(const std::string& code, const std::string& message) {
    struct digit_sound {
        char digit;
        const std::string_view& sound;
    };
    static const std::array<digit_sound, 10> digit_sounds{{
        digit_sound{'0', Lang::Sounds::OGG_0},
        digit_sound{'1', Lang::Sounds::OGG_1}, 
        digit_sound{'2', Lang::Sounds::OGG_2},
        digit_sound{'3', Lang::Sounds::OGG_3},
        digit_sound{'4', Lang::Sounds::OGG_4},
        digit_sound{'5', Lang::Sounds::OGG_5},
        digit_sound{'6', Lang::Sounds::OGG_6},
        digit_sound{'7', Lang::Sounds::OGG_7},
        digit_sound{'8', Lang::Sounds::OGG_8},
        digit_sound{'9', Lang::Sounds::OGG_9}
    }};

    // This sentence uses 9KB of SRAM, so we need to wait for it to finish
    Alert(Lang::Strings::ACTIVATION, message.c_str(), "link", Lang::Sounds::OGG_ACTIVATION);

    for (const auto& digit : code) {
        auto it = std::find_if(digit_sounds.begin(), digit_sounds.end(),
            [digit](const digit_sound& ds) { return ds.digit == digit; });
        if (it != digit_sounds.end()) {
            audio_service_.PlaySound(it->sound);
        }
    }
}

void Application::Alert(const char* status, const char* message, const char* emotion, const std::string_view& sound) {
    ESP_LOGW(TAG, "Alert [%s] %s: %s", emotion, status, message);
    auto display = Board::GetInstance().GetDisplay();
    display->SetStatus(status);
    display->SetEmotion(emotion);
    display->SetChatMessage("system", message);
    if (!sound.empty()) {
        audio_service_.PlaySound(sound);
    }
}

void Application::DismissAlert() {
    if (GetDeviceState() == kDeviceStateIdle) {
        auto display = Board::GetInstance().GetDisplay();
        display->SetStatus(Lang::Strings::STANDBY);
        display->SetEmotion("neutral");
        display->SetChatMessage("system", "");
    }
}

void Application::ToggleChatState() {
    xEventGroupSetBits(event_group_, MAIN_EVENT_TOGGLE_CHAT);
}

void Application::StartListening() {
    xEventGroupSetBits(event_group_, MAIN_EVENT_START_LISTENING);
}

void Application::StopListening() {
    xEventGroupSetBits(event_group_, MAIN_EVENT_STOP_LISTENING);
}

void Application::HandleToggleChatEvent() {
    auto state = GetDeviceState();
    
    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    } else if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    }

    // 用户开始交互时优先打断本地音乐播放，确保语音链路可立即接管音频设备。
    if (IsMusicPlaying()) {
        StopMusicPlayback();
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }

    if (state == kDeviceStateIdle) {
        ListeningMode mode = aec_mode_ == kAecOff ? kListeningModeAutoStop : kListeningModeRealtime;
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this, mode]() {
                ContinueOpenAudioChannel(mode);
            });
            return;
        }
        SetListeningMode(mode);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
    } else if (state == kDeviceStateListening) {
        protocol_->CloseAudioChannel();
    }
}

void Application::ContinueOpenAudioChannel(ListeningMode mode) {
    // Check state again in case it was changed during scheduling
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }

    if (!protocol_->IsAudioChannelOpened()) {
        if (!protocol_->OpenAudioChannel()) {
            return;
        }
    }

    SetListeningMode(mode);
}

void Application::HandleStartListeningEvent() {
    auto state = GetDeviceState();
    
    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    }

    // 用户按下开始监听时，如果正在播歌，先立即停止。
    if (IsMusicPlaying()) {
        StopMusicPlayback();
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }
    
    if (state == kDeviceStateIdle) {
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this]() {
                ContinueOpenAudioChannel(kListeningModeManualStop);
            });
            return;
        }
        SetListeningMode(kListeningModeManualStop);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
        SetListeningMode(kListeningModeManualStop);
    }
}

void Application::HandleStopListeningEvent() {
    auto state = GetDeviceState();
    
    if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    } else if (state == kDeviceStateListening) {
        if (protocol_) {
            protocol_->SendStopListening();
        }
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleWakeWordDetectedEvent() {
    if (IsMusicPlaying()) {
        StopMusicPlayback();
    }

    if (!protocol_) {
        return;
    }

    auto state = GetDeviceState();
    
    if (state == kDeviceStateIdle) {
        audio_service_.EncodeWakeWord();
        auto wake_word = audio_service_.GetLastWakeWord();

        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update),
            // then continue with OpenAudioChannel which may block for ~1 second
            Schedule([this, wake_word]() {
                ContinueWakeWordInvoke(wake_word);
            });
            return;
        }
        // Channel already opened, continue directly
        ContinueWakeWordInvoke(wake_word);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonWakeWordDetected);
    } else if (state == kDeviceStateActivating) {
        // Restart the activation check if the wake word is detected during activation
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::ContinueWakeWordInvoke(const std::string& wake_word) {
    // Check state again in case it was changed during scheduling
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }

    if (!protocol_->IsAudioChannelOpened()) {
        if (!protocol_->OpenAudioChannel()) {
            audio_service_.EnableWakeWordDetection(true);
            return;
        }
    }

    ESP_LOGI(TAG, "Wake word detected: %s", wake_word.c_str());
#if CONFIG_SEND_WAKE_WORD_DATA
    // Encode and send the wake word data to the server
    while (auto packet = audio_service_.PopWakeWordPacket()) {
        protocol_->SendAudio(std::move(packet));
    }
    // Set the chat state to wake word detected
    protocol_->SendWakeWordDetected(wake_word);
    SetListeningMode(aec_mode_ == kAecOff ? kListeningModeAutoStop : kListeningModeRealtime);
#else
    // Set flag to play popup sound after state changes to listening
    // (PlaySound here would be cleared by ResetDecoder in EnableVoiceProcessing)
    play_popup_on_listening_ = true;
    SetListeningMode(aec_mode_ == kAecOff ? kListeningModeAutoStop : kListeningModeRealtime);
#endif
}

void Application::HandleStateChangedEvent() {
    DeviceState new_state = state_machine_.GetState();
    clock_ticks_ = 0;

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto led = board.GetLed();
    led->OnStateChanged();
    
    switch (new_state) {
        case kDeviceStateUnknown:
        case kDeviceStateIdle:
            // 本地音乐播放期间保持歌词/曲目信息，避免被空闲态重绘清掉。
            if (IsMusicPlaying()) {
                display->SetStatus("音乐播放");
            } else {
                display->SetStatus(Lang::Strings::STANDBY);
                display->ClearChatMessages();  // Clear messages first
                display->SetEmotion("neutral"); // Then set emotion (wechat mode checks child count)
            }
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(true);
            break;
        case kDeviceStateConnecting:
            display->SetStatus(Lang::Strings::CONNECTING);
            display->SetEmotion("neutral");
            display->SetChatMessage("system", "");
            break;
        case kDeviceStateListening:
            display->SetStatus(Lang::Strings::LISTENING);
            display->SetEmotion("neutral");

            // Make sure the audio processor is running
            if (!audio_service_.IsAudioProcessorRunning()) {
                // For auto mode, wait for playback queue to be empty before enabling voice processing
                // This prevents audio truncation when STOP arrives late due to network jitter
                if (listening_mode_ == kListeningModeAutoStop) {
                    audio_service_.WaitForPlaybackQueueEmpty();
                }
                
                // Send the start listening command
                protocol_->SendStartListening(listening_mode_);
                audio_service_.EnableVoiceProcessing(true);
                audio_service_.EnableWakeWordDetection(false);
            }

            // Play popup sound after ResetDecoder (in EnableVoiceProcessing) has been called
            if (play_popup_on_listening_) {
                play_popup_on_listening_ = false;
                audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
            }
            break;
        case kDeviceStateSpeaking:
            display->SetStatus(Lang::Strings::SPEAKING);

            if (listening_mode_ != kListeningModeRealtime) {
                audio_service_.EnableVoiceProcessing(false);
                // Only AFE wake word can be detected in speaking mode
                audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
            }
            audio_service_.ResetDecoder();
            break;
        case kDeviceStateWifiConfiguring:
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(false);
            break;
        default:
            // Do nothing
            break;
    }
}

void Application::Schedule(std::function<void()>&& callback) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        main_tasks_.push_back(std::move(callback));
    }
    xEventGroupSetBits(event_group_, MAIN_EVENT_SCHEDULE);
}

void Application::AbortSpeaking(AbortReason reason) {
    ESP_LOGI(TAG, "Abort speaking");
    aborted_ = true;
    if (protocol_) {
        protocol_->SendAbortSpeaking(reason);
    }
}

void Application::SetListeningMode(ListeningMode mode) {
    listening_mode_ = mode;
    SetDeviceState(kDeviceStateListening);
}

void Application::Reboot() {
    ESP_LOGI(TAG, "Rebooting...");
    StopMusicPlayback();

    // Disconnect the audio channel
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        protocol_->CloseAudioChannel();
    }
    protocol_.reset();
    audio_service_.Stop();

    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

bool Application::UpgradeFirmware(const std::string& url, const std::string& version) {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();

    std::string upgrade_url = url;
    std::string version_info = version.empty() ? "(Manual upgrade)" : version;

    // Close audio channel if it's open
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        ESP_LOGI(TAG, "Closing audio channel before firmware upgrade");
        protocol_->CloseAudioChannel();
    }
    ESP_LOGI(TAG, "Starting firmware upgrade from URL: %s", upgrade_url.c_str());

    Alert(Lang::Strings::OTA_UPGRADE, Lang::Strings::UPGRADING, "download", Lang::Sounds::OGG_UPGRADE);
    vTaskDelay(pdMS_TO_TICKS(3000));

    SetDeviceState(kDeviceStateUpgrading);

    std::string message = std::string(Lang::Strings::NEW_VERSION) + version_info;
    display->SetChatMessage("system", message.c_str());

    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    audio_service_.Stop();
    vTaskDelay(pdMS_TO_TICKS(1000));

    bool upgrade_success = Ota::Upgrade(upgrade_url, [this, display](int progress, size_t speed) {
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
        Schedule([display, message = std::string(buffer)]() {
            display->SetChatMessage("system", message.c_str());
        });
    });

    if (!upgrade_success) {
        // Upgrade failed, restart audio service and continue running
        ESP_LOGE(TAG, "Firmware upgrade failed, restarting audio service and continuing operation...");
        audio_service_.Start(); // Restart audio service
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER); // Restore power save level
        Alert(Lang::Strings::ERROR, Lang::Strings::UPGRADE_FAILED, "circle_xmark", Lang::Sounds::OGG_EXCLAMATION);
        vTaskDelay(pdMS_TO_TICKS(3000));
        return false;
    } else {
        // Upgrade success, reboot immediately
        ESP_LOGI(TAG, "Firmware upgrade successful, rebooting...");
        display->SetChatMessage("system", "Upgrade successful, rebooting...");
        vTaskDelay(pdMS_TO_TICKS(1000)); // Brief pause to show message
        Reboot();
        return true;
    }
}

void Application::WakeWordInvoke(const std::string& wake_word) {
    if (!protocol_) {
        return;
    }

    auto state = GetDeviceState();
    
    if (state == kDeviceStateIdle) {
        audio_service_.EncodeWakeWord();

        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this, wake_word]() {
                ContinueWakeWordInvoke(wake_word);
            });
            return;
        }
        // Channel already opened, continue directly
        ContinueWakeWordInvoke(wake_word);
    } else if (state == kDeviceStateSpeaking) {
        Schedule([this]() {
            AbortSpeaking(kAbortReasonNone);
        });
    } else if (state == kDeviceStateListening) {   
        Schedule([this]() {
            if (protocol_) {
                protocol_->CloseAudioChannel();
            }
        });
    }
}

bool Application::CanEnterSleepMode() {
    if (GetDeviceState() != kDeviceStateIdle) {
        return false;
    }

    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        return false;
    }

    if (!audio_service_.IsIdle()) {
        return false;
    }

    // Now it is safe to enter sleep mode
    return true;
}

void Application::SendMcpMessage(const std::string& payload) {
    // Always schedule to run in main task for thread safety
    Schedule([this, payload = std::move(payload)]() {
        if (protocol_) {
            protocol_->SendMcpMessage(payload);
        }
    });
}

void Application::SetAecMode(AecMode mode) {
    aec_mode_ = mode;
    Schedule([this]() {
        auto& board = Board::GetInstance();
        auto display = board.GetDisplay();
        switch (aec_mode_) {
        case kAecOff:
            audio_service_.EnableDeviceAec(false);
            display->ShowNotification(Lang::Strings::RTC_MODE_OFF);
            break;
        case kAecOnServerSide:
            audio_service_.EnableDeviceAec(false);
            display->ShowNotification(Lang::Strings::RTC_MODE_ON);
            break;
        case kAecOnDeviceSide:
            audio_service_.EnableDeviceAec(true);
            display->ShowNotification(Lang::Strings::RTC_MODE_ON);
            break;
        }

        // If the AEC mode is changed, close the audio channel
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
    });
}

void Application::PlaySound(const std::string_view& sound) {
    audio_service_.PlaySound(sound);
}

// ===== 外部音频源仲裁 =====

void Application::RegisterExternalAudioStop(ExternalAudio src, std::function<void()> stop_handler) {
    int idx = static_cast<int>(src);
    if (idx <= 0 || idx >= static_cast<int>(sizeof(external_audio_stop_) / sizeof(external_audio_stop_[0]))) {
        ESP_LOGW(TAG, "RegisterExternalAudioStop: 非法音频源 %d", idx);
        return;
    }
    external_audio_stop_[idx] = std::move(stop_handler);
}

bool Application::ClaimExternalAudio(ExternalAudio src) {
    int idx = static_cast<int>(src);
    int cur = active_external_audio_.load();
    if (cur == idx) {
        return true;   // 已经是自己
    }
    if (cur != static_cast<int>(ExternalAudio::kNone)) {
        const auto& handler = external_audio_stop_[cur];
        if (handler) {
            ESP_LOGI(TAG, "外部音频让位：源 %d -> %d", cur, idx);
            handler();
        }
        // 停止回调必须把 active 释放掉，否则拒绝新源启动，避免两路同时写 codec
        if (active_external_audio_.load() == cur) {
            ESP_LOGW(TAG, "外部音频源 %d 未能让位，拒绝启动 %d", cur, idx);
            return false;
        }
    }
    active_external_audio_.store(idx);
    return true;
}

void Application::ReleaseExternalAudio(ExternalAudio src) {
    int expect = static_cast<int>(src);
    active_external_audio_.compare_exchange_strong(expect, static_cast<int>(ExternalAudio::kNone));
}

bool Application::PlayMusicFromUrl(const std::string& url, const std::string& title, const std::string& artist,
                                   const std::string& lyric, const std::string& lyric_url) {
    // 云端直接点播单曲：等价于长度为 1 的播放队列，播完就结束（不自动续播）。
    ClearMusicPlaylist();
    return PlayMusicFromUrlInternal(url, title, artist, lyric, lyric_url, false);
}

bool Application::PlayMusicPlaylist(const std::vector<MusicTrack>& tracks, size_t start_index) {
    if (tracks.empty() || start_index >= tracks.size()) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(music_playback_mutex_);
        music_playlist_ = tracks;
        music_index_ = static_cast<int>(start_index);
    }
    const MusicTrack track = tracks[start_index];
    if (!PlayMusicFromUrlInternal(track.url, track.title, track.artist, "", track.lyric_url, true)) {
        ClearMusicPlaylist();
        return false;
    }
    return true;
}

bool Application::PlayNextTrack() {
    MusicTrack next_track;
    {
        std::lock_guard<std::mutex> lock(music_playback_mutex_);
        if (music_playlist_.empty()) {
            return false;
        }
        int idx = music_index_ + 1;
        if (idx >= static_cast<int>(music_playlist_.size())) {
            return false;   // 已经是最后一首
        }
        music_index_ = idx;
        next_track = music_playlist_[idx];
    }
    return PlayMusicFromUrlInternal(next_track.url, next_track.title, next_track.artist, "",
                                   next_track.lyric_url, true);
}

bool Application::PlayPreviousTrack() {
    MusicTrack prev_track;
    {
        std::lock_guard<std::mutex> lock(music_playback_mutex_);
        if (music_playlist_.empty()) {
            return false;
        }
        int idx = music_index_ - 1;
        if (idx < 0) {
            return false;
        }
        music_index_ = idx;
        prev_track = music_playlist_[idx];
    }
    return PlayMusicFromUrlInternal(prev_track.url, prev_track.title, prev_track.artist, "",
                                    prev_track.lyric_url, true);
}

void Application::ClearMusicPlaylist() {
    std::lock_guard<std::mutex> lock(music_playback_mutex_);
    music_playlist_.clear();
    music_index_ = -1;
}

std::string Application::GetMusicStatusText() {
    bool playing = IsMusicPlaying();
    std::string title;
    int index = -1;
    int total = 0;
    {
        std::lock_guard<std::mutex> lock(music_playback_mutex_);
        title = current_music_title_;
        index = music_index_;
        total = static_cast<int>(music_playlist_.size());
    }
    uint32_t cur_ms = GetMusicProgressMs();
    uint32_t tot_ms = GetMusicTotalMs();

    char buf[224];
    if (!playing || title.empty()) {
        if (total > 0) {
            snprintf(buf, sizeof(buf), "当前没有在播放音乐，队列里还有 %d 首", total);
        } else {
            snprintf(buf, sizeof(buf), "当前没有在播放音乐");
        }
        return std::string(buf);
    }
    if (tot_ms > 0) {
        snprintf(buf, sizeof(buf),
                 "正在播放：%s。队列第 %d/%d 首，已播放 %d:%02d，总时长 %d:%02d",
                 title.c_str(), index + 1, total,
                 static_cast<int>(cur_ms / 60000), static_cast<int>((cur_ms / 1000) % 60),
                 static_cast<int>(tot_ms / 60000), static_cast<int>((tot_ms / 1000) % 60));
    } else {
        snprintf(buf, sizeof(buf), "正在播放：%s。队列第 %d/%d 首，已播放 %d:%02d（总时长未知）",
                 title.c_str(), index + 1, total,
                 static_cast<int>(cur_ms / 60000), static_cast<int>((cur_ms / 1000) % 60));
    }
    return std::string(buf);
}

bool Application::PlayMusicFromUrlInternal(const std::string& url, const std::string& title, const std::string& artist,
                                           const std::string& lyric, const std::string& lyric_url,
                                           bool skip_repeat_guard, bool live) {
    if (url.empty()) {
        return false;
    }

    // 防重播保护：同一 URL 在播放结束后 15 秒内不允许重复启动
    // 防止大模型"播放结束 -> 回答用户 -> 又调一次 play_url"的死循环。
    // 队列切歌（next/prev/自动续播）走 skip_repeat_guard=true，不受该限制。
    if (!skip_repeat_guard) {
        std::lock_guard<std::mutex> lock(music_playback_mutex_);
        if (!last_played_url_.empty() && last_played_url_ == url && last_play_finished_ms_ > 0) {
            int64_t now_ms = esp_timer_get_time() / 1000;
            int64_t elapsed = now_ms - last_play_finished_ms_;
            if (elapsed < 15000) {
                ESP_LOGW(TAG, "防重播：同一 URL 在 %lld ms 前刚播完，跳过", elapsed);
                return false;
            }
        }
    }

    // 先停止旧播放，避免多个任务同时争用音频输出。
    StopMusicPlayback(false);

    // 抢占外部音频输出：若番茄钟白噪音正在播，会先把它停掉；
    // 对方让位失败就放弃本次播放，避免两路同时写 codec 出现爆音/断续。
    if (!ClaimExternalAudio(ExternalAudio::kMusic)) {
        ESP_LOGW(TAG, "外部音频输出被占用，音乐启动已取消");
        return false;
    }

    // 音乐播放前先退出当前语音会话，避免服务端音频与本地音乐混播。
    if (GetDeviceState() == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
    }
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        protocol_->CloseAudioChannel();
    }
    SetDeviceState(kDeviceStateIdle);
    audio_service_.ResetDecoder();
    audio_service_.SetExternalPlaybackActive(true);

    // 播放期间必须把 WiFi 拉到高性能档（PS_NONE），本地文件也一样！
    // 之前我以为"本地文件不需要网络"就跳过这一步，结果真机验证：
    // 本地播放时 WiFi 停在 MAX_MODEM 省电档，唤醒词在 56 秒内一次都没触发，
    // 完全无法语音控制；而在线音乐因为设了 PERFORMANCE 一切正常。
    // 原因是 modem 省电窗口会周期性打断 PSRAM/flash 访问，esp-sr 的唤醒推理
    // 恰好依赖这些内存，导致音频帧被丢弃。所以这里不再区分来源。
    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    {
        std::lock_guard<std::mutex> lock(music_playback_mutex_);
        stop_music_playback_.store(false);
        music_playing_.store(true);
        music_progress_ms_.store(0);
        music_total_ms_.store(0);
        current_music_title_ = title;
        current_music_url_ = url;
    }

    std::string display_title = title.empty() ? "未知歌曲" : title;
    std::string display_artist = artist.empty() ? "未知歌手" : artist;
    // 多首队列时把序号并进标题，对话页顶栏覆盖层就能直接显示 "♪ [2/3] 歌名 - 歌手"
    {
        std::lock_guard<std::mutex> lock(music_playback_mutex_);
        if (music_playlist_.size() > 1 && music_index_ >= 0) {
            char pos[24];
            snprintf(pos, sizeof(pos), "[%d/%d] ", music_index_ + 1,
                     static_cast<int>(music_playlist_.size()));
            display_title = std::string(pos) + display_title;
        }
    }
    Schedule([display_title, display_artist]() {
        auto display = Board::GetInstance().GetDisplay();
        // 触发音乐播放时，优先切到音乐页，避免歌词继续显示在首页 AI 卡片
        display->SwitchToMusicPage();
        display->SetStatus("音乐播放");
        display->SetChatMessage("system", "音乐播放中~");
        display->SetMusicInfo(display_title.c_str(), display_artist.c_str());
        display->SetMusicProgress(0, 1);
        display->SetMusicLyric("");
    });
    if (!lyric.empty()) {
        UpdateMusicLyric(lyric);
    }

    auto* args = new MusicPlaybackTaskArgs();
    args->app = this;
    args->url = url;
    args->title = display_title;
    args->artist = display_artist;
    // 优先使用直接歌词文本；如果为空则把 lyric_url 传给播放任务，让它自行拉取
    args->lyric_url = lyric.empty() ? lyric_url : "";
    args->live = live;

    BaseType_t created = xTaskCreate([](void* arg) {
        std::unique_ptr<MusicPlaybackTaskArgs> task_args(static_cast<MusicPlaybackTaskArgs*>(arg));
        task_args->app->MusicPlaybackTask(std::move(task_args->url), std::move(task_args->title),
                                          std::move(task_args->artist), std::move(task_args->lyric_url),
                                          task_args->live);
        vTaskDelete(nullptr);
    }, "music_playback", 12288, args, 3, &music_playback_task_handle_);

    if (created != pdPASS) {
        delete args;
        std::lock_guard<std::mutex> lock(music_playback_mutex_);
        music_playing_.store(false);
        music_playback_task_handle_ = nullptr;
        current_music_title_.clear();
        return false;
    }

    return true;
}

void Application::MusicPlaybackTask(std::string url, std::string title, std::string artist,
                                    std::string lyric_url, bool live) {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto codec = board.GetAudioCodec();
    auto network = board.GetNetwork();
    ESP_LOGI(TAG, "开始播放音乐: %s - %s", title.c_str(), artist.c_str());

    std::vector<LyricLine> lyrics;
    size_t current_lyric_idx = 0;
    size_t last_displayed_idx = SIZE_MAX;  // 避免重复刷新
    uint32_t lyric_total_ms = 0;

    // 歌词来源：以 '/' 开头视为本地 .lrc 文件（SD 卡），否则当远程 URL 拉取。
    // 内联 lyric 文本不经过这里（调用方已直接 UpdateMusicLyric）。
    if (!lyric_url.empty()) {
        std::string lyric_text;
        if (IsLocalMusicPath(lyric_url)) {
            if (ReadTextFile(NormalizeMusicPath(lyric_url), lyric_text)) {
                if (IsValidUtf8(lyric_text)) {
                    ESP_LOGI(TAG, "本地歌词读取成功: %s（%d bytes）",
                             lyric_url.c_str(), static_cast<int>(lyric_text.size()));
                } else {
                    // 国内下载的 .lrc 常见是 GBK，直接显示会满屏乱码，跳过不影响播放
                    lyric_text.clear();
                    ESP_LOGW(TAG, "本地歌词不是 UTF-8 编码（可能是 GBK），已跳过: %s", lyric_url.c_str());
                }
            } else {
                ESP_LOGW(TAG, "本地歌词读取失败: %s", lyric_url.c_str());
            }
        } else {
            ESP_LOGI(TAG, "正在拉取歌词: %s", lyric_url.c_str());
            auto lyric_http = network->CreateHttp(4);  // 用不同的 connect_id，避免和音乐流(3)的 TLS 连接冲突
            lyric_http->SetHeader("User-Agent", SystemInfo::GetUserAgent());
            if (lyric_http->Open("GET", lyric_url)) {
                if (lyric_http->GetStatusCode() == 200) {
                    lyric_text = lyric_http->ReadAll();
                    if (lyric_text.empty()) {
                        ESP_LOGW(TAG, "歌词内容为空");
                    }
                } else {
                    ESP_LOGW(TAG, "歌词拉取失败，HTTP 状态码: %d", lyric_http->GetStatusCode());
                }
                lyric_http->Close();
            } else {
                ESP_LOGW(TAG, "歌词拉取失败：无法连接到歌词服务");
            }
        }

        if (!lyric_text.empty()) {
            ParseLrcText(lyric_text, lyrics, lyric_total_ms);
            ESP_LOGI(TAG, "LRC 歌词解析完成，共 %d 行有效歌词", static_cast<int>(lyrics.size()));
        }
    }
    constexpr int kReadBufSize = 2048;
    int out_buf_size = 8192;
    bool decoder_registered = false;
    bool playback_finished = false;
    bool playback_failed = false;
    bool notify_failed = false;
    esp_audio_err_t ret = ESP_AUDIO_ERR_OK;
    esp_audio_simple_dec_handle_t decoder = nullptr;
    esp_ae_rate_cvt_handle_t music_resampler = nullptr;
    uint8_t* in_buf = nullptr;
    uint8_t* out_buf = nullptr;
    bool info_ready = false;
    int stream_sample_rate = codec->output_sample_rate();
    int stream_channels = codec->output_channels();
    int zero_read_count = 0;
    constexpr int kMaxZeroReads = 30;  // 约 3 秒，避免网络抖动导致误判 EOF。
    size_t total_read_bytes = 0;
    size_t total_output_samples = 0;

    const bool local_source = IsLocalMusicPath(url);
    std::unique_ptr<MusicStream> stream;
    if (live) {
        // 电台：必须能跟随 302，且空读不能当播完
        stream.reset(new LiveHttpMusicStream(url));
    } else if (local_source) {
        stream.reset(new FileMusicStream(NormalizeMusicPath(url)));
    } else {
        stream.reset(new HttpMusicStream(network, url));
    }
    do {
        const MusicOpenResult opened = stream->Open();
        if (opened != MusicOpenResult::kOk) {
            ESP_LOGE(TAG, "播放音乐失败：无法打开%s（%s）: %s",
                     local_source ? "本地文件" : "URL", stream->Kind(), url.c_str());
            playback_failed = true;
            Schedule([display, local_source, opened]() {
                // 音乐页可见时，必须把失败信息写到歌词区，避免用户看不到弹窗。
                const char* msg = "播放失败：链接无效或网络异常";
                if (local_source) {
                    msg = "播放失败：找不到该文件";
                } else if (opened == MusicOpenResult::kBadStatus) {
                    msg = "播放失败：资源不可用";
                }
                display->SetMusicLyric(msg);
                display->SetMusicProgress(0, 1);
                display->ShowNotification(msg);
            });
            notify_failed = true;
            break;
        }

        ret = esp_audio_dec_register_default();
        if (ret != ESP_AUDIO_ERR_OK) {
            ESP_LOGE(TAG, "注册默认解码器失败: %d", ret);
            playback_failed = true;
            break;
        }
        ret = esp_audio_simple_dec_register_default();
        if (ret != ESP_AUDIO_ERR_OK) {
            ESP_LOGE(TAG, "注册简单解码器失败: %d", ret);
            playback_failed = true;
            break;
        }
        decoder_registered = true;

        esp_audio_simple_dec_cfg_t dec_cfg = {
            .dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3,
            .dec_cfg = nullptr,
            .cfg_size = 0,
            .use_frame_dec = false,
        };
        ret = esp_audio_simple_dec_open(&dec_cfg, &decoder);
        if (ret != ESP_AUDIO_ERR_OK || decoder == nullptr) {
            ESP_LOGE(TAG, "打开 MP3 解码器失败: %d", ret);
            playback_failed = true;
            break;
        }

        if (!codec->output_enabled()) {
            codec->EnableOutput(true);
        }

        in_buf = static_cast<uint8_t*>(heap_caps_malloc(kReadBufSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        out_buf = static_cast<uint8_t*>(heap_caps_malloc(out_buf_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (in_buf == nullptr || out_buf == nullptr) {
            ESP_LOGE(TAG, "内存不足，无法播放音乐");
            playback_failed = true;
            break;
        }

        while (!stop_music_playback_.load()) {
            int read_bytes = stream->Read(in_buf, kReadBufSize);
            if (read_bytes < 0) {
                ESP_LOGE(TAG, "读取音乐流失败: %d", read_bytes);
                playback_failed = true;
                break;
            }
            if (read_bytes == 0) {
                // 本地文件读到 0 就是真的结束；HTTP 空读可能是网络抖动，
                // 要连续 kMaxZeroReads 次（约 3 秒）才判定播完。
                // 直播（电台）例外：空读永远不算播完，交给外层重连处理，
                // 否则一次 3 秒抖动就会被当成"这首歌放完了"去切下一首。
                if (stream->ZeroMeansEof()) {
                    ESP_LOGI(TAG, "本地文件读取完毕");
                    playback_finished = true;
                    break;
                }
                zero_read_count++;
                if (!stream->IsLive() && zero_read_count >= kMaxZeroReads) {
                    ESP_LOGI(TAG, "音乐流读取结束（连续空读 %d 次）", zero_read_count);
                    playback_finished = true;
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
            zero_read_count = 0;
            radio_retry_.store(0);   // 有数据进来就说明链路通，退避归零
            total_read_bytes += static_cast<size_t>(read_bytes);

            esp_audio_simple_dec_raw_t raw = {
                .buffer = in_buf,
                .len = static_cast<uint32_t>(read_bytes),
                .eos = read_bytes < kReadBufSize,
                .consumed = 0,
                .frame_recover = ESP_AUDIO_SIMPLE_DEC_RECOVERY_NONE,
            };

            while (raw.len > 0 && !stop_music_playback_.load()) {
                esp_audio_simple_dec_out_t out = {
                    .buffer = out_buf,
                    .len = static_cast<uint32_t>(out_buf_size),
                    .needed_size = 0,
                    .decoded_size = 0,
                };
                ret = esp_audio_simple_dec_process(decoder, &raw, &out);
                if (ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                    auto* new_buf = static_cast<uint8_t*>(heap_caps_realloc(out_buf, out.needed_size, MALLOC_CAP_8BIT));
                    if (new_buf == nullptr) {
                        ESP_LOGE(TAG, "扩容解码输出缓冲区失败");
                        playback_failed = true;
                        break;
                    }
                    out_buf = new_buf;
                    out_buf_size = static_cast<int>(out.needed_size);
                    continue;
                }
                if (ret != ESP_AUDIO_ERR_OK) {
                    ESP_LOGW(TAG, "MP3 解码失败，ret=%d", ret);
                    playback_failed = true;
                    break;
                }

                if (!info_ready && out.decoded_size > 0) {
                    esp_audio_simple_dec_info_t dec_info = {};
                    if (esp_audio_simple_dec_get_info(decoder, &dec_info) == ESP_AUDIO_ERR_OK) {
                        stream_sample_rate = static_cast<int>(dec_info.sample_rate);
                        stream_channels = std::max(1, static_cast<int>(dec_info.channel));
                        info_ready = true;
                        ESP_LOGI(TAG, "MP3 解码信息: sample_rate=%d channel=%d", stream_sample_rate, stream_channels);
                    }
                }

                if (out.decoded_size > 0) {
                    std::vector<int16_t> pcm(out.decoded_size / sizeof(int16_t));
                    memcpy(pcm.data(), out.buffer, out.decoded_size);

                    // 先做声道转换，统一到 codec 输出声道数。
                    if (stream_channels == 2 && codec->output_channels() == 1) {
                        std::vector<int16_t> mono(pcm.size() / 2);
                        for (size_t i = 0, j = 0; i < mono.size(); ++i, j += 2) {
                            mono[i] = static_cast<int16_t>((static_cast<int32_t>(pcm[j]) + static_cast<int32_t>(pcm[j + 1])) / 2);
                        }
                        pcm = std::move(mono);
                    } else if (stream_channels == 1 && codec->output_channels() == 2) {
                        std::vector<int16_t> stereo(pcm.size() * 2);
                        for (size_t i = 0; i < pcm.size(); ++i) {
                            stereo[i * 2] = pcm[i];
                            stereo[i * 2 + 1] = pcm[i];
                        }
                        pcm = std::move(stereo);
                    }

                    // 采样率不一致时重采样，避免“变速/变调”问题。
                    if (stream_sample_rate != codec->output_sample_rate()) {
                        if (music_resampler == nullptr) {
                            esp_ae_rate_cvt_cfg_t cfg = {
                                .src_rate = static_cast<uint32_t>(stream_sample_rate),
                                .dest_rate = static_cast<uint32_t>(codec->output_sample_rate()),
                                .channel = static_cast<uint8_t>(codec->output_channels()),
                                .bits_per_sample = ESP_AUDIO_BIT16,
                                .complexity = 2,
                                .perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED,
                            };
                            auto cvt_ret = esp_ae_rate_cvt_open(&cfg, &music_resampler);
                            if (music_resampler == nullptr) {
                                ESP_LOGE(TAG, "创建重采样器失败: %d", cvt_ret);
                                playback_failed = true;
                                break;
                            }
                        }
                        uint32_t in_samples = static_cast<uint32_t>(pcm.size() / codec->output_channels());
                        uint32_t out_samples = 0;
                        esp_ae_rate_cvt_get_max_out_sample_num(music_resampler, in_samples, &out_samples);
                        std::vector<int16_t> resampled(out_samples * codec->output_channels());
                        uint32_t actual_out = out_samples;
                        esp_ae_rate_cvt_process(
                            music_resampler,
                            reinterpret_cast<esp_ae_sample_t>(pcm.data()),
                            in_samples,
                            reinterpret_cast<esp_ae_sample_t>(resampled.data()),
                            &actual_out);
                        resampled.resize(actual_out * codec->output_channels());
                        pcm = std::move(resampled);
                    }

                    if (!pcm.empty()) {
                        total_output_samples += pcm.size();
                        // 音乐播放绕过了 AudioService，需要手动保持功放开启。
                        if (!codec->output_enabled()) {
                            codec->EnableOutput(true);
                        }
                        codec->OutputData(pcm);

                        // 计算当前播放位置（无论有没有歌词都需要）
                        uint32_t current_ms = static_cast<uint32_t>(
                            static_cast<uint64_t>(total_output_samples) * 1000
                            / (codec->output_sample_rate() * codec->output_channels()));

                        // 同步更新原子变量，供 MCP 工具查询当前进度
                        music_progress_ms_.store(current_ms);
                        if (lyric_total_ms > 0) {
                            music_total_ms_.store(lyric_total_ms);
                        }

                        // 更新进度条（无论有没有歌词都要更新）
                        // 没有歌词时 lyric_total_ms=0，用 0 让 SetMusicProgress 只显示播放时间
                        display->SetMusicProgress(current_ms, lyric_total_ms);

                        // 有歌词时同步歌词显示
                        if (!lyrics.empty()) {
                            // 向前搜索到当前时间对应的歌词行
                            while (current_lyric_idx + 1 < lyrics.size()
                                   && lyrics[current_lyric_idx + 1].time_ms <= current_ms) {
                                current_lyric_idx++;
                            }
                            // 歌词行变化时更新屏幕显示（传三行：上一句\n当前句\n下一句）
                            if (current_lyric_idx != last_displayed_idx) {
                                last_displayed_idx = current_lyric_idx;
                                std::string prev_line = (current_lyric_idx > 0) ? lyrics[current_lyric_idx - 1].text : "";
                                std::string curr_line = lyrics[current_lyric_idx].text;
                                std::string next_line = (current_lyric_idx + 1 < lyrics.size()) ? lyrics[current_lyric_idx + 1].text : "";
                                UpdateMusicLyric(prev_line + "\n" + curr_line + "\n" + next_line);
                            }
                        }

                    }
                }

                raw.len -= raw.consumed;
                raw.buffer += raw.consumed;
            }

            if (playback_failed) {
                break;
            }
        }
    } while (false);

    if (music_resampler != nullptr) {
        esp_ae_rate_cvt_close(music_resampler);
    }
    if (in_buf != nullptr) {
        heap_caps_free(in_buf);
    }
    if (out_buf != nullptr) {
        heap_caps_free(out_buf);
    }
    if (decoder != nullptr) {
        esp_audio_simple_dec_close(decoder);
    }
    if (decoder_registered) {
        esp_audio_simple_dec_unregister_default();
        esp_audio_dec_unregister_default();
    }
    stream.reset();
    audio_service_.SetExternalPlaybackActive(false);
    // 释放外部音频占用（音乐任务已不再写 codec）
    ReleaseExternalAudio(ExternalAudio::kMusic);

    bool stopped_by_user = stop_music_playback_.load();
    {
        std::lock_guard<std::mutex> lock(music_playback_mutex_);
        music_playing_.store(false);
        stop_music_playback_.store(false);
        music_playback_task_handle_ = nullptr;
        // 记录刚播完的 URL 和时间戳，用于防重播保护
        last_played_url_ = url;
        last_play_finished_ms_ = esp_timer_get_time() / 1000;

        current_music_title_.clear();
    }

    // 播放结束，恢复 WiFi 省电模式
    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);

    if (stopped_by_user) {
        ESP_LOGI(TAG, "音乐播放已被用户中断，累计读取=%u bytes, 输出=%u samples",
                 static_cast<unsigned>(total_read_bytes),
                 static_cast<unsigned>(total_output_samples));
        return;
    }
    // 电台直播：不是用户主动停的，就自动重连（指数退避），
    // 不进入"下一首"逻辑 —— 电台没有队列续播的概念
    if (live && radio_active_.load() && !radio_stop_requested_.load()) {
        ScheduleRadioReconnect();
        return;
    }
    if (playback_failed) {
        ESP_LOGW(TAG, "音乐播放失败，累计读取=%u bytes, 输出=%u samples",
                 static_cast<unsigned>(total_read_bytes),
                 static_cast<unsigned>(total_output_samples));
        // 队列模式下这一首坏了就自动跳下一首，不让整条列表断在这里
        bool has_next = false;
        {
            std::lock_guard<std::mutex> lock(music_playback_mutex_);
            has_next = (music_index_ + 1) < static_cast<int>(music_playlist_.size());
        }
        if (has_next) {
            ESP_LOGW(TAG, "该曲目不可用，跳到队列下一首");
            Schedule([this]() { PlayNextTrack(); });
            return;
        }
        if (!notify_failed) {
            Schedule([display]() {
                display->SetMusicLyric("播放失败：请稍后重试");
                display->SetMusicProgress(0, 1);
                display->ShowNotification("音乐播放失败");
                if (Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
                    display->SetStatus(Lang::Strings::STANDBY);
                }
            });
        }
        return;
    }
    if (playback_finished) {
        ESP_LOGI(TAG, "音乐播放结束，累计读取=%u bytes, 输出=%u samples",
                 static_cast<unsigned>(total_read_bytes),
                 static_cast<unsigned>(total_output_samples));
        // 队列里还有下一首 -> 自动续播，不走"回到待机"的收尾流程
        bool has_next = false;
        {
            std::lock_guard<std::mutex> lock(music_playback_mutex_);
            has_next = (music_index_ + 1) < static_cast<int>(music_playlist_.size());
        }
        if (has_next) {
            Schedule([this]() { PlayNextTrack(); });
            return;
        }
        ClearMusicPlaylist();
        Schedule([display]() {
            // 清除歌词/聊天消息区域，恢复待命状态
            display->SetMusicLyric("");
            display->SetMusicProgress(0, 1);
            // 播放结束后主动重置 AI 文案，避免停留在上一条工具/提示文本
            display->SetChatMessage("system", "AI 待命");
            display->ShowNotification("音乐播放结束");
            // 自动返回天气首页，避免停留在空白音乐页
            display->SwitchToWeatherPage();
            if (Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
                display->SetStatus(Lang::Strings::STANDBY);
            }
        });
    }
}

void Application::StopMusicPlayback(bool clear_lyric) {
    // 电台也走这条停止路径：先置停止标志，让可能正在等待的重连任务自行退出
    radio_stop_requested_.store(true);
    radio_active_.store(false);
    TaskHandle_t handle = nullptr;
    {
        std::lock_guard<std::mutex> lock(music_playback_mutex_);
        handle = music_playback_task_handle_;
        if (handle == nullptr) {
            music_playing_.store(false);
            current_music_title_.clear();
        } else {
            stop_music_playback_.store(true);
        }
    }

    // 等待播放任务主动退出，避免直接删任务导致解码器/HTTP 资源泄漏。
    while (handle != nullptr) {
        vTaskDelay(pdMS_TO_TICKS(20));
        std::lock_guard<std::mutex> lock(music_playback_mutex_);
        handle = music_playback_task_handle_;
    }

    // 任务已退出，确保外部音频占用被释放（正常路径由 MusicPlaybackTask 自己释放，
    // 这里是防任务创建失败/异常提前返回时把仲裁状态卡死）
    ReleaseExternalAudio(ExternalAudio::kMusic);

    if (clear_lyric) {
        Schedule([this]() {
            auto display = Board::GetInstance().GetDisplay();
            display->SetMusicLyric("");
            display->SetMusicProgress(0, 1);
            if (GetDeviceState() == kDeviceStateIdle) {
                display->SetStatus(Lang::Strings::STANDBY);
            }
        });
    }
}

// ===== P2：Internet Archive 兜底搜索 =====
//
// 场景：云端音乐技能经常搜不到结果（真机验证时就是"搜索不到 -> 随便推荐一首"）。
// Internet Archive 的公共域/CC 音乐合集满足三个条件：免 API Key、返回未压缩 JSON、
// download 直链可被 esp_http_client 跟随 302 后直接当 MP3 流播放。
//
// 注意 MCP 工具处理线程跑在协议接收任务上，绝不能在这里同步发 HTTP，
// 因此本函数只起任务，几秒后通过播放队列开始播放。
bool Application::SearchAndPlayFromArchive(const std::string& keyword, int candidates) {
    if (keyword.empty()) {
        return false;
    }
    if (candidates < 1) {
        candidates = 1;
    } else if (candidates > 8) {
        candidates = 8;
    }

    bool expected = false;
    if (!music_search_running_.compare_exchange_strong(expected, true)) {
        ESP_LOGW(TAG, "已有一个音乐搜索在进行，忽略本次请求");
        return false;
    }

    auto* args = new MusicSearchArgs{this, keyword, candidates};
    BaseType_t created = xTaskCreate([](void* arg) {
        std::unique_ptr<MusicSearchArgs> holder(static_cast<MusicSearchArgs*>(arg));
        holder->app->RunArchiveSearch(holder->keyword, holder->candidates);
        vTaskDelete(nullptr);
    }, "music_search", 8192, args, 2, &music_search_task_handle_);

    if (created != pdPASS) {
        delete args;
        music_search_task_handle_ = nullptr;
        music_search_running_.store(false);
        ESP_LOGE(TAG, "音乐搜索任务创建失败");
        return false;
    }
    ESP_LOGI(TAG, "启动 Internet Archive 音乐搜索: %s", keyword.c_str());
    return true;
}

void Application::RunArchiveSearch(std::string keyword, int candidates) {
    // 关键词按 UTF-8 边界截到 24 个字符，避免长句把 URL 撑爆
    std::string kw;
    size_t i = 0, chars = 0;
    while (i < keyword.size() && chars < 24) {
        unsigned char c = static_cast<unsigned char>(keyword[i]);
        size_t step = 1;
        if      ((c & 0xE0) == 0xC0) step = 2;
        else if ((c & 0xF0) == 0xE0) step = 3;
        else if ((c & 0xF8) == 0xF0) step = 4;
        if (i + step > keyword.size()) break;
        kw.append(keyword, i, step);
        i += step;
        ++chars;
    }

    char* search_buf = static_cast<char*>(heap_caps_malloc(16384, MALLOC_CAP_SPIRAM));
    char* meta_buf = static_cast<char*>(heap_caps_malloc(65536, MALLOC_CAP_SPIRAM));
    std::vector<MusicTrack> tracks;

    if (search_buf == nullptr || meta_buf == nullptr) {
        ESP_LOGE(TAG, "音乐搜索缓冲区分配失败");
    } else {
        char search_url[420];
        snprintf(search_url, sizeof(search_url),
                 "%s/advancedsearch.php"
                 "?q=%s+AND+mediatype:audio+AND+format:MP3"
                 "&fl[]=identifier&fl[]=title"
                 "&sort[]=downloads+desc&rows=%d&page=1&output=json",
                 MUSIC_SEARCH_BASE_URL, UrlEncode(kw).c_str(), candidates);

        size_t search_len = 0;
        if (HttpGetJson(search_url, search_buf, 16384, search_len, 12000)) {
            cJSON* root = cJSON_Parse(search_buf);
            cJSON* resp = root ? cJSON_GetObjectItemCaseSensitive(root, "response") : nullptr;
            cJSON* docs = resp ? cJSON_GetObjectItemCaseSensitive(resp, "docs") : nullptr;
            int n = cJSON_IsArray(docs) ? cJSON_GetArraySize(docs) : 0;
            ESP_LOGI(TAG, "Internet Archive 命中候选 %d 条", n);

            for (int k = 0; k < n && static_cast<int>(tracks.size()) < 3; k++) {
                cJSON* doc = cJSON_GetArrayItem(docs, k);
                cJSON* id_item = doc ? cJSON_GetObjectItemCaseSensitive(doc, "identifier") : nullptr;
                cJSON* title_item = doc ? cJSON_GetObjectItemCaseSensitive(doc, "title") : nullptr;
                if (!cJSON_IsString(id_item) || id_item->valuestring[0] == '\0') {
                    continue;
                }
                std::string identifier = id_item->valuestring;
                std::string album_title = cJSON_IsString(title_item) && title_item->valuestring[0] != '\0'
                                              ? title_item->valuestring : identifier;

                char meta_url[192];
                snprintf(meta_url, sizeof(meta_url), "%s/metadata/%s",
                         MUSIC_SEARCH_BASE_URL, identifier.c_str());
                size_t meta_len = 0;
                if (!HttpGetJson(meta_url, meta_buf, 65536, meta_len, 12000)) {
                    continue;
                }
                std::string file_name;
                if (!FindFirstMp3Name(meta_buf, meta_len, file_name)) {
                    ESP_LOGD(TAG, "合集 %s 前 %d 字节里没有 mp3", identifier.c_str(), static_cast<int>(meta_len));
                    continue;
                }

                MusicTrack track;
                track.url = std::string(MUSIC_SEARCH_BASE_URL) + "/download/" + identifier + "/" + UrlEncode(file_name);
                track.title = album_title;
                track.artist = "Internet Archive";
                ESP_LOGI(TAG, "候选 %d: %s -> %.90s", static_cast<int>(tracks.size()) + 1,
                         track.title.c_str(), track.url.c_str());
                tracks.push_back(std::move(track));
            }
            if (root != nullptr) {
                cJSON_Delete(root);
            }
        }
    }

    if (search_buf != nullptr) {
        heap_caps_free(search_buf);
    }
    if (meta_buf != nullptr) {
        heap_caps_free(meta_buf);
    }
    music_search_running_.store(false);

    if (tracks.empty()) {
        ESP_LOGW(TAG, "Internet Archive 没有找到可播放的曲目");
        Schedule([this]() {
            auto display = Board::GetInstance().GetDisplay();
            display->SetChatMessage("system", "没找到可播放的音乐，换个关键词试试");
        });
        return;
    }

    auto picked = std::move(tracks);
    Schedule([this, picked]() {
        if (!PlayMusicPlaylist(picked, 0)) {
            auto display = Board::GetInstance().GetDisplay();
            display->SetChatMessage("system", "音乐开始播放失败，请稍后重试");
        }
    });
}

// ===== 网络电台（R0）=====
//
// 台单来自 2026-12-30 从本设备所在局域网的实测结果（30 个候选里 18 个可用）。
// 挑选原则：优先国内可达 CDN、内容多样、https、无 302（有 302 的靠
// LiveHttpMusicStream 手动跟随）、码率不高（64~128k 省带宽）。
// 已知不可用：stream.zeno.fm 直连全部超时（只能走 breezeradio.com.cn 国内代理）、
// 央视/江苏/清晨等若干 qtfm 频道号已 404 或连接失败。
const Application::RadioStation* Application::RadioStations(int& count) {
    static const RadioStation kList[] = {
        {"央广 CRI 国际新闻",   "https://lhttp.qtfm.cn/live/20500172/64k.mp3",                        "新闻"},
        {"央广 50首经典古典",   "https://lhttp-hw.qtfm.cn/live/5022308/64k.mp3",                       "古典"},
        {"安徽小说评书",        "https://lhttp.qtfm.cn/live/1951/64k.mp3",                             "评书"},
        {"德云社相声",          "https://proxy.breezeradio.com.cn/proxy/audio?url=https%3A%2F%2Fstream.zeno.fm%2Fyqawwmweq8mtv", "相声"},
        {"Big B 亚洲音乐",      "https://antares.dribbcast.com/proxy/apop?mp=/s",                      "流行"},
        {"REPLAY NEWS 中文",    "https://replaynewszh.ice.infomaniak.ch/replaynewszh-128.mp3",         "资讯"},
        {"Heart 80s",           "https://media-ssl.musicradio.com/Heart80sMP3",                        "欧美老歌"},
        {"Europe 1",            "https://europe1.lmn.fm/europe1.mp3",                                  "法语新闻"},
        {"BBC 世界服务",        "https://stream.live.vc.bbcmedia.co.uk/bbc_world_service",             "英语新闻"},
    };
    count = static_cast<int>(sizeof(kList) / sizeof(kList[0]));
    return kList;
}

void Application::ScheduleRadioReconnect() {
    const int attempt = radio_retry_.fetch_add(1) + 1;
    const int shift = attempt > 4 ? 4 : attempt;
    int delay_ms = (1 << shift) * 1000;   // 2s,4s,8s,16s,16s...
    if (delay_ms > 20000) {
        delay_ms = 20000;
    }
    ESP_LOGW(TAG, "电台断线，%d 秒后重连（第 %d 次）", delay_ms / 1000, attempt);

    auto* args = new RadioRetryArgs{this, radio_index_, delay_ms};
    if (xTaskCreate([](void* p) {
            std::unique_ptr<RadioRetryArgs> a(static_cast<RadioRetryArgs*>(p));
            int waited = 0;
            while (waited < a->delay_ms) {
                vTaskDelay(pdMS_TO_TICKS(500));
                waited += 500;
                // 等待期间用户可能已经停止或开始对讲
                if (!a->app->radio_active_.load() || a->app->radio_stop_requested_.load()) {
                    vTaskDelete(nullptr);
                    return;
                }
            }
            if (!a->app->radio_active_.load() || a->app->radio_stop_requested_.load()) {
                vTaskDelete(nullptr);
                return;
            }
            std::string err;
            a->app->RadioPlay(a->index, err);
            vTaskDelete(nullptr);
        }, "radio_rc", 4096, args, 2, nullptr) != pdPASS) {
        delete args;
        ESP_LOGE(TAG, "电台重连任务创建失败");
    }
}

bool Application::RadioPlay(int index, std::string& err) {
    int n = 0;
    const RadioStation* st = RadioStations(n);
    if (n <= 0) {
        err = "没有内置电台频道";
        return false;
    }
    if (index < 0) {
        index = (radio_index_ < 0) ? 0 : radio_index_;
    }
    if (index >= n) {
        err = "频道序号超出范围，共 " + std::to_string(n) + " 个台";
        return false;
    }

    // 先停掉当前播放（含可能正在等待的重连任务），再置电台状态
    StopMusicPlayback(false);
    radio_retry_.store(0);
    radio_stop_requested_.store(false);
    radio_active_.store(true);
    radio_index_ = index;
    radio_started_epoch_ = time(nullptr);

    if (!PlayMusicFromUrlInternal(st[index].url, st[index].name, st[index].genre,
                                  "", "", true, /*live=*/true)) {
        radio_active_.store(false);
        radio_index_ = -1;
        err = "电台启动失败：音频输出可能被占用";
        return false;
    }
    ESP_LOGI(TAG, "📻 电台播放: %s (%s)", st[index].name, st[index].genre);
    return true;
}

bool Application::RadioNext(std::string& err) {
    int n = 0;
    RadioStations(n);
    if (n <= 0) {
        err = "没有内置电台频道";
        return false;
    }
    const int cur = (radio_index_ < 0) ? -1 : radio_index_;
    return RadioPlay((cur + 1 + n) % n, err);
}

bool Application::RadioPrev(std::string& err) {
    int n = 0;
    RadioStations(n);
    if (n <= 0) {
        err = "没有内置电台频道";
        return false;
    }
    const int cur = (radio_index_ < 0) ? 0 : radio_index_;
    return RadioPlay((cur - 1 + n) % n, err);
}

void Application::RadioStop() {
    radio_stop_requested_.store(true);
    radio_active_.store(false);
    radio_index_ = -1;
    radio_started_epoch_ = 0;
    StopMusicPlayback();
}

std::string Application::RadioStatusText() const {
    int n = 0;
    const RadioStation* st = RadioStations(n);
    if (!radio_active_.load() || radio_index_ < 0 || radio_index_ >= n) {
        return std::string("电台未播放，共 ") + std::to_string(n) + " 个内置频道";
    }
    const long long elapsed = static_cast<long long>(time(nullptr)) -
                              static_cast<long long>(radio_started_epoch_);
    const long long secs = elapsed < 0 ? 0 : elapsed;
    char buf[160];
    snprintf(buf, sizeof(buf), "正在收听：%s（%s），已播放 %02d:%02d:%02d，直播中",
             st[radio_index_].name, st[radio_index_].genre,
             static_cast<int>(secs / 3600), static_cast<int>((secs / 60) % 60),
             static_cast<int>(secs % 60));
    return std::string(buf);
}

std::string Application::RadioElapsedText() const {
    if (!radio_active_.load() || radio_started_epoch_ == 0) {
        return std::string("00:00:00");
    }
    long long secs = static_cast<long long>(time(nullptr)) -
                     static_cast<long long>(radio_started_epoch_);
    if (secs < 0) {
        secs = 0;
    }
    char buf[16];
    snprintf(buf, sizeof(buf), "%02d:%02d:%02d",
             static_cast<int>(secs / 3600), static_cast<int>((secs / 60) % 60),
             static_cast<int>(secs % 60));
    return std::string(buf);
}

std::string Application::RadioListText() const {
    int n = 0;
    const RadioStation* st = RadioStations(n);
    std::string out = "内置电台共 " + std::to_string(n) + " 个：";
    for (int i = 0; i < n; ++i) {
        out += "；";
        out += std::to_string(i + 1) + ". " + st[i].name + "（" + st[i].genre + "）";
    }
    return out;
}

void Application::UpdateMusicLyric(const std::string& lyric) {
    if (!IsMusicPlaying()) {
        return;
    }
    Schedule([lyric]() {
        auto display = Board::GetInstance().GetDisplay();
        // 歌词刷新时确保音乐页可见，避免内容落在首页 AI 区域
        display->SwitchToMusicPage();
        display->SetMusicLyric(lyric.c_str());
    });
}

void Application::ResetProtocol() {
    StopMusicPlayback();

    Schedule([this]() {
        // Close audio channel if opened
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
        // Reset protocol
        protocol_.reset();
    });
}

