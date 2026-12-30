/*
 * MCP Server Implementation
 * Reference: https://modelcontextprotocol.io/specification/2024-11-05
 */

#include "mcp_server.h"
#include <esp_log.h>
#include <esp_app_desc.h>
#include <algorithm>
#include <cstring>
#include <esp_pthread.h>
#include <cJSON.h>

#include "application.h"
#include "display.h"
#include "oled_display.h"
#include "board.h"
#include "settings.h"
#include "lvgl_theme.h"
#include "lvgl_display.h"

#define TAG "MCP"

McpServer::McpServer() {
}

McpServer::~McpServer() {
    for (auto tool : tools_) {
        delete tool;
    }
    tools_.clear();
}

void McpServer::AddCommonTools() {
    // *Important* To speed up the response time, we add the common tools to the beginning of
    // the tools list to utilize the prompt cache.
    // **重要** 为了提升响应速度，我们把常用的工具放在前面，利用 prompt cache 的特性。

    // Backup the original tools list and restore it after adding the common tools.
    auto original_tools = std::move(tools_);
    auto& board = Board::GetInstance();

    // Do not add custom tools here.
    // Custom tools must be added in the board's InitializeTools function.

    AddTool("self.get_device_status",
        "Provides the real-time information of the device, including the current status of the audio speaker, screen, battery, network, etc.\n"
        "Use this tool for: \n"
        "1. Answering questions about current condition (e.g. what is the current volume of the audio speaker?)\n"
        "2. As the first step to control the device (e.g. turn up / down the volume of the audio speaker, etc.)",
        PropertyList(),
        [&board](const PropertyList& properties) -> ReturnValue {
            return board.GetDeviceStatusJson();
        });

    AddTool("self.audio_speaker.set_volume", 
        "Set the volume of the audio speaker. If the current volume is unknown, you must call `self.get_device_status` tool first and then call this tool.",
        PropertyList({
            Property("volume", kPropertyTypeInteger, 0, 100)
        }), 
        [&board](const PropertyList& properties) -> ReturnValue {
            auto codec = board.GetAudioCodec();
            codec->SetOutputVolume(properties["volume"].value<int>());
            return true;
        });

    AddTool("self.music.play_url",
        "Play ONE track on the device from a direct MP3 URL that YOU provide. "
        "IMPORTANT: the device has NO music search of its own — you must find a reachable direct URL "
        "(https, no login, no Referer/anti-leech check, MP3 format) yourself first. "
        "Prefer self.music.playlist when you have more than one candidate, so the user can skip tracks. "
        "Can be interrupted by self.music.stop; if Pomodoro white noise is playing it is stopped automatically "
        "because only one external audio source can own the speaker. "
        "Pass lyric_url so the device can fetch lyrics automatically; fallback to lyric text if provided.",
        PropertyList({
            Property("url", kPropertyTypeString),
            Property("title", kPropertyTypeString, std::string("未知歌曲")),
            Property("artist", kPropertyTypeString, std::string("未知歌手")),
            Property("lyric", kPropertyTypeString, std::string("")),
            Property("lyric_url", kPropertyTypeString, std::string(""))
        }),
        [](const PropertyList& properties) -> ReturnValue {
            auto& app = Application::GetInstance();
            std::string url = properties["url"].value<std::string>();
            if (url.empty()) {
                return std::string("url 为空，无法播放");
            }
            // 同一首正在播时不要重开：重开会中断音频，模型也常因此误判成"播放失败"
            if (app.IsMusicPlaying() && app.GetCurrentMusicUrl() == url) {
                return std::string("这首歌已经在播放中了，不需要重复调用");
            }
            bool ok = app.PlayMusicFromUrl(
                url,
                properties["title"].value<std::string>(),
                properties["artist"].value<std::string>(),
                properties["lyric"].value<std::string>(),
                properties["lyric_url"].value<std::string>());
            if (!ok) {
                throw std::runtime_error("无法开始播放：可能是同一首 15 秒内刚播过、URL 不可访问，"
                                         "或音频输出被占用。请换一个直链或换一首，"
                                         "实在没有可用直链就直接告诉用户，不要反复重试");
            }
            return std::string("已开始播放音乐");
        });

    AddTool("self.music.stop",
        "Stop the music currently playing on the device and release the audio output. "
        "Use when the user says '停止播放', '别放了', '关掉音乐', 'stop the music'. "
        "This does not affect the Pomodoro white noise.",
        PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            auto& app = Application::GetInstance();
            if (!app.IsMusicPlaying()) {
                return std::string("当前没有在播放音乐");
            }
            app.StopMusicPlayback();
            app.ClearMusicPlaylist();   // 用户主动停止 = 整个队列结束，不再自动续播
            return std::string("已停止音乐播放");
        });

    // ===== 设备端自带搜索：默认不注册 =====
    //
    // P2 里我加的 self.music.search 走 Internet Archive，但实测（2026-12-30，本机所在国内网络）：
    //   archive.org DNS 被污染（解析到 31.13.87.34 / 162.125.80.3）、443 connection refused，
    //   Jamendo 音频主机与 SomaFM 流媒体主机同样不可达，FMA 的 API 已下线。
    // 也就是说这个工具永远返回"没找到可播放的音乐"。
    //
    // 更糟的是它的描述里写着"你自己搜不到时用这个 / 用户说'播放点音乐、随便来一首'时用这个"，
    // 于是模型一遇到点播类请求就优先调它，把本来可用的
    // self.music.playlist / self.music.play_url 这条路绕开了 ——
    // 这正是真机上"说张学友、说随便来点音乐都搜不到，而轻音乐能播"的原因。
    //
    // 方案 A 定的是"云端负责搜索、设备负责播放"，所以这里默认不注册；
    // 等 B1/B2 选定国内可达的后端后，用 -DMUSIC_ENABLE_DEVICE_SEARCH 打开即可。
#ifdef MUSIC_ENABLE_DEVICE_SEARCH
    AddTool("self.music.search",
        "Search free / Creative-Commons licensed music on the configured backend and start playing it. "
        "Non-blocking: returns immediately, playback begins a few seconds later. "
        "Args: keyword (artist/genre/mood), candidates 1-8.",
        PropertyList({
            Property("keyword", kPropertyTypeString),
            Property("candidates", kPropertyTypeInteger, 6, 1, 8)
        }),
        [](const PropertyList& properties) -> ReturnValue {
            auto& app = Application::GetInstance();
            std::string keyword = properties["keyword"].value<std::string>();
            int candidates = properties["candidates"].value<int>();
            if (!app.SearchAndPlayFromArchive(keyword, candidates)) {
                return std::string("搜索未能启动：关键词为空，或已有一次搜索正在进行");
            }
            return std::string("已开始搜索，找到后会立刻播放；播完会自动接下一首，"
                               "可用 self.music.next 切歌、self.music.stop 停止");
        });
#endif

    AddTool("self.music.next",
        "Skip to the next track in the current playback queue. "
        "Use when the user says '下一首', '切歌', '换一首', 'next song'. "
        "Returns false when there is no queue or the queue is exhausted.",
        PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            auto& app = Application::GetInstance();
            if (!app.PlayNextTrack()) {
                return std::string("没有下一首了（当前队列只有一首或已播完）");
            }
            return std::string("已切到下一首");
        });

    AddTool("self.music.prev",
        "Go back to the previous track in the current playback queue. "
        "Use when the user says '上一首', '退回上一首', 'previous song'.",
        PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            auto& app = Application::GetInstance();
            if (!app.PlayPreviousTrack()) {
                return std::string("已经是第一首，没有上一首");
            }
            return std::string("已切到上一首");
        });

    AddTool("self.music.playlist",
        "THE MAIN WAY TO PLAY MUSIC ON THIS DEVICE: you search, then hand the device a list of direct MP3 URLs. "
        "The device cannot search music by itself, so use this tool as soon as you have 2 or more candidates — "
        "the device plays them in order and self.music.next / self.music.prev work on this queue.\n"
        "Args:\n"
        "  `tracks`: a JSON array string with up to 8 items, e.g. "
        "[{\"url\":\"https://host/a.mp3\",\"title\":\"晴天\",\"artist\":\"周杰伦\"},"
        "{\"url\":\"https://host/b.mp3\",\"title\":\"稻香\",\"artist\":\"周杰伦\"}]\n"
        "  `start_index`: which item to play first (0-based, default 0).\n"
        "Every url must be a reachable https direct link (MP3, no login, no Referer check). "
        "If you have no playable url, say so to the user instead of inventing one.",
        PropertyList({
            Property("tracks", kPropertyTypeString),
            Property("start_index", kPropertyTypeInteger, 0, 0, 7)
        }),
        [](const PropertyList& properties) -> ReturnValue {
            std::string json = properties["tracks"].value<std::string>();
            int start = properties["start_index"].value<int>();

            cJSON* root = cJSON_Parse(json.c_str());
            if (root == nullptr) {
                return std::string("tracks 不是合法 JSON：请传 [{\"url\":\"...\",\"title\":\"...\",\"artist\":\"...\"}]");
            }
            std::vector<Application::MusicTrack> tracks;
            if (cJSON_IsArray(root)) {
                int n = cJSON_GetArraySize(root);
                for (int i = 0; i < n && static_cast<int>(tracks.size()) < 8; i++) {
                    cJSON* item = cJSON_GetArrayItem(root, i);
                    cJSON* u = item ? cJSON_GetObjectItemCaseSensitive(item, "url") : nullptr;
                    if (!cJSON_IsString(u) || u->valuestring[0] == '\0') {
                        continue;
                    }
                    Application::MusicTrack t;
                    t.url = u->valuestring;
                    cJSON* ti = item ? cJSON_GetObjectItemCaseSensitive(item, "title") : nullptr;
                    cJSON* ar = item ? cJSON_GetObjectItemCaseSensitive(item, "artist") : nullptr;
                    t.title = cJSON_IsString(ti) ? ti->valuestring : "";
                    t.artist = cJSON_IsString(ar) ? ar->valuestring : "";
                    tracks.push_back(std::move(t));
                }
            }
            cJSON_Delete(root);

            if (tracks.empty()) {
                return std::string("tracks 里没有可用的 url 字段");
            }
            if (start < 0 || start >= static_cast<int>(tracks.size())) {
                start = 0;
            }
            auto& app = Application::GetInstance();
            if (!app.PlayMusicPlaylist(tracks, static_cast<size_t>(start))) {
                return std::string("队列启动失败：请检查网络，或音频输出正被占用");
            }
            char msg[64];
            snprintf(msg, sizeof(msg), "已加入 %d 首，开始播放第 %d 首",
                     static_cast<int>(tracks.size()), start + 1);
            return std::string(msg);
        });

    AddTool("self.music.status",
        "Query what music is playing right now: title, position in the queue, elapsed and total time. "
        "Use when the user asks '这是什么歌', '播放到哪了', '还剩多久', '现在放的是哪首'.",
        PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            return Application::GetInstance().GetMusicStatusText();
        });

    auto backlight = board.GetBacklight();
    if (backlight) {
        AddTool("self.screen.set_brightness",
            "Set the brightness of the screen.",
            PropertyList({
                Property("brightness", kPropertyTypeInteger, 0, 100)
            }),
            [backlight](const PropertyList& properties) -> ReturnValue {
                uint8_t brightness = static_cast<uint8_t>(properties["brightness"].value<int>());
                backlight->SetBrightness(brightness, true);
                return true;
            });
    }

#ifdef HAVE_LVGL
    auto display = board.GetDisplay();
    if (display && display->GetTheme() != nullptr) {
        AddTool("self.screen.set_theme",
            "Set the theme of the screen. The theme can be `light` or `dark`.",
            PropertyList({
                Property("theme", kPropertyTypeString)
            }),
            [display](const PropertyList& properties) -> ReturnValue {
                auto theme_name = properties["theme"].value<std::string>();
                auto& theme_manager = LvglThemeManager::GetInstance();
                auto theme = theme_manager.GetTheme(theme_name);
                if (theme != nullptr) {
                    display->SetTheme(theme);
                    return true;
                }
                return false;
            });
    }

    auto camera = board.GetCamera();
    if (camera) {
        AddTool("self.camera.take_photo",
            "Always remember you have a camera. If the user asks you to see something, use this tool to take a photo and then explain it.\n"
            "Args:\n"
            "  `question`: The question that you want to ask about the photo.\n"
            "Return:\n"
            "  A JSON object that provides the photo information.",
            PropertyList({
                Property("question", kPropertyTypeString)
            }),
            [camera](const PropertyList& properties) -> ReturnValue {
                // Lower the priority to do the camera capture
                TaskPriorityReset priority_reset(1);

                if (!camera->Capture()) {
                    throw std::runtime_error("Failed to capture photo");
                }
                auto question = properties["question"].value<std::string>();
                return camera->Explain(question);
            });
    }
#endif

    // Restore the original tools list to the end of the tools list
    tools_.insert(tools_.end(), original_tools.begin(), original_tools.end());
}

void McpServer::AddUserOnlyTools() {
    // System tools
    AddUserOnlyTool("self.get_system_info",
        "Get the system information",
        PropertyList(),
        [this](const PropertyList& properties) -> ReturnValue {
            auto& board = Board::GetInstance();
            return board.GetSystemInfoJson();
        });

    AddUserOnlyTool("self.reboot", "Reboot the system",
        PropertyList(),
        [this](const PropertyList& properties) -> ReturnValue {
            auto& app = Application::GetInstance();
            app.Schedule([&app]() {
                ESP_LOGW(TAG, "User requested reboot");
                vTaskDelay(pdMS_TO_TICKS(1000));

                app.Reboot();
            });
            return true;
        });

    // Firmware upgrade
    AddUserOnlyTool("self.upgrade_firmware", "Upgrade firmware from a specific URL. This will download and install the firmware, then reboot the device.",
        PropertyList({
            Property("url", kPropertyTypeString, "The URL of the firmware binary file to download and install")
        }),
        [this](const PropertyList& properties) -> ReturnValue {
            auto url = properties["url"].value<std::string>();
            ESP_LOGI(TAG, "User requested firmware upgrade from URL: %s", url.c_str());
            
            auto& app = Application::GetInstance();
            app.Schedule([url, &app]() {
                bool success = app.UpgradeFirmware(url);
                if (!success) {
                    ESP_LOGE(TAG, "Firmware upgrade failed");
                }
            });
            
            return true;
        });

    // Display control
#ifdef HAVE_LVGL
    auto display = dynamic_cast<LvglDisplay*>(Board::GetInstance().GetDisplay());
    if (display) {
        AddUserOnlyTool("self.screen.get_info", "Information about the screen, including width, height, etc.",
            PropertyList(),
            [display](const PropertyList& properties) -> ReturnValue {
                cJSON *json = cJSON_CreateObject();
                cJSON_AddNumberToObject(json, "width", display->width());
                cJSON_AddNumberToObject(json, "height", display->height());
                if (dynamic_cast<OledDisplay*>(display)) {
                    cJSON_AddBoolToObject(json, "monochrome", true);
                } else {
                    cJSON_AddBoolToObject(json, "monochrome", false);
                }
                return json;
            });

#if CONFIG_LV_USE_SNAPSHOT
        AddUserOnlyTool("self.screen.snapshot", "Snapshot the screen and upload it to a specific URL",
            PropertyList({
                Property("url", kPropertyTypeString),
                Property("quality", kPropertyTypeInteger, 80, 1, 100)
            }),
            [display](const PropertyList& properties) -> ReturnValue {
                auto url = properties["url"].value<std::string>();
                auto quality = properties["quality"].value<int>();

                std::string jpeg_data;
                if (!display->SnapshotToJpeg(jpeg_data, quality)) {
                    throw std::runtime_error("Failed to snapshot screen");
                }

                ESP_LOGI(TAG, "Upload snapshot %u bytes to %s", jpeg_data.size(), url.c_str());
                
                // 构造multipart/form-data请求体
                std::string boundary = "----ESP32_SCREEN_SNAPSHOT_BOUNDARY";
                
                auto http = Board::GetInstance().GetNetwork()->CreateHttp(3);
                http->SetHeader("Content-Type", "multipart/form-data; boundary=" + boundary);
                if (!http->Open("POST", url)) {
                    throw std::runtime_error("Failed to open URL: " + url);
                }
                {
                    // 文件字段头部
                    std::string file_header;
                    file_header += "--" + boundary + "\r\n";
                    file_header += "Content-Disposition: form-data; name=\"file\"; filename=\"screenshot.jpg\"\r\n";
                    file_header += "Content-Type: image/jpeg\r\n";
                    file_header += "\r\n";
                    http->Write(file_header.c_str(), file_header.size());
                }

                // JPEG数据
                http->Write((const char*)jpeg_data.data(), jpeg_data.size());

                {
                    // multipart尾部
                    std::string multipart_footer;
                    multipart_footer += "\r\n--" + boundary + "--\r\n";
                    http->Write(multipart_footer.c_str(), multipart_footer.size());
                }
                http->Write("", 0);

                if (http->GetStatusCode() != 200) {
                    throw std::runtime_error("Unexpected status code: " + std::to_string(http->GetStatusCode()));
                }
                std::string result = http->ReadAll();
                http->Close();
                ESP_LOGI(TAG, "Snapshot screen result: %s", result.c_str());
                return true;
            });
        
        AddUserOnlyTool("self.screen.preview_image", "Preview an image on the screen",
            PropertyList({
                Property("url", kPropertyTypeString)
            }),
            [display](const PropertyList& properties) -> ReturnValue {
                auto url = properties["url"].value<std::string>();
                auto http = Board::GetInstance().GetNetwork()->CreateHttp(3);

                if (!http->Open("GET", url)) {
                    throw std::runtime_error("Failed to open URL: " + url);
                }
                int status_code = http->GetStatusCode();
                if (status_code != 200) {
                    throw std::runtime_error("Unexpected status code: " + std::to_string(status_code));
                }

                size_t content_length = http->GetBodyLength();
                char* data = (char*)heap_caps_malloc(content_length, MALLOC_CAP_8BIT);
                if (data == nullptr) {
                    throw std::runtime_error("Failed to allocate memory for image: " + url);
                }
                size_t total_read = 0;
                while (total_read < content_length) {
                    int ret = http->Read(data + total_read, content_length - total_read);
                    if (ret < 0) {
                        heap_caps_free(data);
                        throw std::runtime_error("Failed to download image: " + url);
                    }
                    if (ret == 0) {
                        break;
                    }
                    total_read += ret;
                }
                http->Close();

                auto image = std::make_unique<LvglAllocatedImage>(data, content_length);
                display->SetPreviewImage(std::move(image));
                return true;
            });
#endif // CONFIG_LV_USE_SNAPSHOT
    }
#endif // HAVE_LVGL

    // Assets download url
    auto& assets = Assets::GetInstance();
    if (assets.partition_valid()) {
        AddUserOnlyTool("self.assets.set_download_url", "Set the download url for the assets",
            PropertyList({
                Property("url", kPropertyTypeString)
            }),
            [](const PropertyList& properties) -> ReturnValue {
                auto url = properties["url"].value<std::string>();
                Settings settings("assets", true);
                settings.SetString("download_url", url);
                return true;
            });
    }
}

void McpServer::AddTool(McpTool* tool) {
    // Prevent adding duplicate tools
    if (std::find_if(tools_.begin(), tools_.end(), [tool](const McpTool* t) { return t->name() == tool->name(); }) != tools_.end()) {
        ESP_LOGW(TAG, "Tool %s already added", tool->name().c_str());
        return;
    }

    ESP_LOGI(TAG, "Add tool: %s%s", tool->name().c_str(), tool->user_only() ? " [user]" : "");
    tools_.push_back(tool);
}

void McpServer::AddTool(const std::string& name, const std::string& description, const PropertyList& properties, std::function<ReturnValue(const PropertyList&)> callback) {
    AddTool(new McpTool(name, description, properties, callback));
}

void McpServer::AddUserOnlyTool(const std::string& name, const std::string& description, const PropertyList& properties, std::function<ReturnValue(const PropertyList&)> callback) {
    auto tool = new McpTool(name, description, properties, callback);
    tool->set_user_only(true);
    AddTool(tool);
}

void McpServer::ParseMessage(const std::string& message) {
    cJSON* json = cJSON_Parse(message.c_str());
    if (json == nullptr) {
        ESP_LOGE(TAG, "Failed to parse MCP message: %s", message.c_str());
        return;
    }
    ParseMessage(json);
    cJSON_Delete(json);
}

void McpServer::ParseCapabilities(const cJSON* capabilities) {
    auto vision = cJSON_GetObjectItem(capabilities, "vision");
    if (cJSON_IsObject(vision)) {
        auto url = cJSON_GetObjectItem(vision, "url");
        auto token = cJSON_GetObjectItem(vision, "token");
        if (cJSON_IsString(url)) {
            auto camera = Board::GetInstance().GetCamera();
            if (camera) {
                std::string url_str = std::string(url->valuestring);
                std::string token_str;
                if (cJSON_IsString(token)) {
                    token_str = std::string(token->valuestring);
                }
                camera->SetExplainUrl(url_str, token_str);
            }
        }
    }
}

void McpServer::ParseMessage(const cJSON* json) {
    // Check JSONRPC version
    auto version = cJSON_GetObjectItem(json, "jsonrpc");
    if (version == nullptr || !cJSON_IsString(version) || strcmp(version->valuestring, "2.0") != 0) {
        ESP_LOGE(TAG, "Invalid JSONRPC version: %s", version ? version->valuestring : "null");
        return;
    }
    
    // Check method
    auto method = cJSON_GetObjectItem(json, "method");
    if (method == nullptr || !cJSON_IsString(method)) {
        ESP_LOGE(TAG, "Missing method");
        return;
    }
    
    auto method_str = std::string(method->valuestring);
    if (method_str.find("notifications") == 0) {
        return;
    }
    
    // Check params
    auto params = cJSON_GetObjectItem(json, "params");
    if (params != nullptr && !cJSON_IsObject(params)) {
        ESP_LOGE(TAG, "Invalid params for method: %s", method_str.c_str());
        return;
    }

    auto id = cJSON_GetObjectItem(json, "id");
    if (id == nullptr || !cJSON_IsNumber(id)) {
        ESP_LOGE(TAG, "Invalid id for method: %s", method_str.c_str());
        return;
    }
    auto id_int = id->valueint;
    
    if (method_str == "initialize") {
        if (cJSON_IsObject(params)) {
            auto capabilities = cJSON_GetObjectItem(params, "capabilities");
            if (cJSON_IsObject(capabilities)) {
                ParseCapabilities(capabilities);
            }
        }
        auto app_desc = esp_app_get_description();
        std::string message = "{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{\"tools\":{}},\"serverInfo\":{\"name\":\"" BOARD_NAME "\",\"version\":\"";
        message += app_desc->version;
        message += "\"}}";
        ReplyResult(id_int, message);
    } else if (method_str == "tools/list") {
        std::string cursor_str = "";
        bool list_user_only_tools = false;
        if (params != nullptr) {
            auto cursor = cJSON_GetObjectItem(params, "cursor");
            if (cJSON_IsString(cursor)) {
                cursor_str = std::string(cursor->valuestring);
            }
            auto with_user_tools = cJSON_GetObjectItem(params, "withUserTools");
            if (cJSON_IsBool(with_user_tools)) {
                list_user_only_tools = with_user_tools->valueint == 1;
            }
        }
        GetToolsList(id_int, cursor_str, list_user_only_tools);
    } else if (method_str == "tools/call") {
        if (!cJSON_IsObject(params)) {
            ESP_LOGE(TAG, "tools/call: Missing params");
            ReplyError(id_int, "Missing params");
            return;
        }
        auto tool_name = cJSON_GetObjectItem(params, "name");
        if (!cJSON_IsString(tool_name)) {
            ESP_LOGE(TAG, "tools/call: Missing name");
            ReplyError(id_int, "Missing name");
            return;
        }
        auto tool_arguments = cJSON_GetObjectItem(params, "arguments");
        if (tool_arguments != nullptr && !cJSON_IsObject(tool_arguments)) {
            ESP_LOGE(TAG, "tools/call: Invalid arguments");
            ReplyError(id_int, "Invalid arguments");
            return;
        }
        DoToolCall(id_int, std::string(tool_name->valuestring), tool_arguments);
    } else {
        ESP_LOGE(TAG, "Method not implemented: %s", method_str.c_str());
        ReplyError(id_int, "Method not implemented: " + method_str);
    }
}

void McpServer::ReplyResult(int id, const std::string& result) {
    std::string payload = "{\"jsonrpc\":\"2.0\",\"id\":";
    payload += std::to_string(id) + ",\"result\":";
    payload += result;
    payload += "}";
    Application::GetInstance().SendMcpMessage(payload);
}

void McpServer::ReplyError(int id, const std::string& message) {
    std::string payload = "{\"jsonrpc\":\"2.0\",\"id\":";
    payload += std::to_string(id);
    payload += ",\"error\":{\"message\":\"";
    payload += message;
    payload += "\"}}";
    Application::GetInstance().SendMcpMessage(payload);
}

void McpServer::GetToolsList(int id, const std::string& cursor, bool list_user_only_tools) {
    const int max_payload_size = 8000;
    std::string json = "{\"tools\":[";
    
    bool found_cursor = cursor.empty();
    auto it = tools_.begin();
    std::string next_cursor = "";
    
    while (it != tools_.end()) {
        // 如果我们还没有找到起始位置，继续搜索
        if (!found_cursor) {
            if ((*it)->name() == cursor) {
                found_cursor = true;
            } else {
                ++it;
                continue;
            }
        }

        if (!list_user_only_tools && (*it)->user_only()) {
            ++it;
            continue;
        }
        
        // 添加tool前检查大小
        std::string tool_json = (*it)->to_json() + ",";
        if (json.length() + tool_json.length() + 30 > max_payload_size) {
            // 如果添加这个tool会超出大小限制，设置next_cursor并退出循环
            next_cursor = (*it)->name();
            break;
        }
        
        json += tool_json;
        ++it;
    }
    
    if (json.back() == ',') {
        json.pop_back();
    }
    
    if (json.back() == '[' && !tools_.empty()) {
        // 如果没有添加任何tool，返回错误
        ESP_LOGE(TAG, "tools/list: Failed to add tool %s because of payload size limit", next_cursor.c_str());
        ReplyError(id, "Failed to add tool " + next_cursor + " because of payload size limit");
        return;
    }

    if (next_cursor.empty()) {
        json += "]}";
    } else {
        json += "],\"nextCursor\":\"" + next_cursor + "\"}";
    }
    
    ReplyResult(id, json);
}

void McpServer::DoToolCall(int id, const std::string& tool_name, const cJSON* tool_arguments) {
    auto tool_iter = std::find_if(tools_.begin(), tools_.end(), 
                                 [&tool_name](const McpTool* tool) { 
                                     return tool->name() == tool_name; 
                                 });
    
    // 打印云端实际调用了哪个工具：排查"模型选错工具"这类问题的关键线索
    // （以前点播被引到设备端搜索时，日志里只会看到"没找到可播放的音乐"，看不出是谁发起的）
    ESP_LOGI(TAG, "tools/call: %s", tool_name.c_str());

    if (tool_iter == tools_.end()) {
        ESP_LOGE(TAG, "tools/call: Unknown tool: %s", tool_name.c_str());
        ReplyError(id, "Unknown tool: " + tool_name);
        return;
    }

    PropertyList arguments = (*tool_iter)->properties();
    try {
        for (auto& argument : arguments) {
            bool found = false;
            if (cJSON_IsObject(tool_arguments)) {
                auto value = cJSON_GetObjectItem(tool_arguments, argument.name().c_str());
                if (argument.type() == kPropertyTypeBoolean && cJSON_IsBool(value)) {
                    argument.set_value<bool>(value->valueint == 1);
                    found = true;
                } else if (argument.type() == kPropertyTypeInteger && cJSON_IsNumber(value)) {
                    argument.set_value<int>(value->valueint);
                    found = true;
                } else if (argument.type() == kPropertyTypeString && cJSON_IsString(value)) {
                    argument.set_value<std::string>(value->valuestring);
                    found = true;
                }
            }

            if (!argument.has_default_value() && !found) {
                ESP_LOGE(TAG, "tools/call: Missing valid argument: %s", argument.name().c_str());
                ReplyError(id, "Missing valid argument: " + argument.name());
                return;
            }
        }
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "tools/call: %s", e.what());
        ReplyError(id, e.what());
        return;
    }

    // Use main thread to call the tool
    auto& app = Application::GetInstance();
    app.Schedule([this, id, tool_iter, arguments = std::move(arguments)]() {
        try {
            ReplyResult(id, (*tool_iter)->Call(arguments));
        } catch (const std::exception& e) {
            ESP_LOGE(TAG, "tools/call: %s", e.what());
            ReplyError(id, e.what());
        }
    });
}
