#ifndef _APPLICATION_H_
#define _APPLICATION_H_

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <esp_timer.h>

#include <string>
#include <mutex>
#include <deque>
#include <map>
#include <memory>
#include <atomic>
#include <vector>
#include <functional>

#include "protocol.h"
#include "ota.h"
#include "audio_service.h"
#include "device_state.h"
#include "device_state_machine.h"

// Main event bits
#define MAIN_EVENT_SCHEDULE             (1 << 0)
#define MAIN_EVENT_SEND_AUDIO           (1 << 1)
#define MAIN_EVENT_WAKE_WORD_DETECTED   (1 << 2)
#define MAIN_EVENT_VAD_CHANGE           (1 << 3)
#define MAIN_EVENT_ERROR                (1 << 4)
#define MAIN_EVENT_ACTIVATION_DONE      (1 << 5)
#define MAIN_EVENT_CLOCK_TICK           (1 << 6)
#define MAIN_EVENT_NETWORK_CONNECTED    (1 << 7)
#define MAIN_EVENT_NETWORK_DISCONNECTED (1 << 8)
#define MAIN_EVENT_TOGGLE_CHAT          (1 << 9)
#define MAIN_EVENT_START_LISTENING      (1 << 10)
#define MAIN_EVENT_STOP_LISTENING       (1 << 11)
#define MAIN_EVENT_STATE_CHANGED        (1 << 12)


enum AecMode {
    kAecOff,
    kAecOnDeviceSide,
    kAecOnServerSide,
};

class Application {
public:
    static Application& GetInstance() {
        static Application instance;
        return instance;
    }
    // Delete copy constructor and assignment operator
    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    /**
     * Initialize the application
     * This sets up display, audio, network callbacks, etc.
     * Network connection starts asynchronously.
     */
    void Initialize();

    /**
     * Run the main event loop
     * This function runs in the main task and never returns.
     * It handles all events including network, state changes, and user interactions.
     */
    void Run();

    DeviceState GetDeviceState() const { return state_machine_.GetState(); }
    bool IsVoiceDetected() const { return audio_service_.IsVoiceDetected(); }
    
    /**
     * Request state transition
     * Returns true if transition was successful
     */
    bool SetDeviceState(DeviceState state);

    /**
     * Schedule a callback to be executed in the main task
     */
    void Schedule(std::function<void()>&& callback);

    /**
     * Alert with status, message, emotion and optional sound
     */
    void Alert(const char* status, const char* message, const char* emotion = "", const std::string_view& sound = "");
    void DismissAlert();

    void AbortSpeaking(AbortReason reason);

    /**
     * Toggle chat state (event-based, thread-safe)
     * Sends MAIN_EVENT_TOGGLE_CHAT to be handled in Run()
     */
    void ToggleChatState();

    /**
     * Start listening (event-based, thread-safe)
     * Sends MAIN_EVENT_START_LISTENING to be handled in Run()
     */
    void StartListening();

    /**
     * Stop listening (event-based, thread-safe)
     * Sends MAIN_EVENT_STOP_LISTENING to be handled in Run()
     */
    void StopListening();

    void Reboot();
    void WakeWordInvoke(const std::string& wake_word);
    bool UpgradeFirmware(const std::string& url, const std::string& version = "");
    bool CanEnterSleepMode();
    void SendMcpMessage(const std::string& payload);
    void SetAecMode(AecMode mode);
    AecMode GetAecMode() const { return aec_mode_; }
    void PlaySound(const std::string_view& sound);
    bool PlayMusicFromUrl(const std::string& url, const std::string& title, const std::string& artist,
                          const std::string& lyric, const std::string& lyric_url = "");
    void StopMusicPlayback(bool clear_lyric = true);
    bool IsMusicPlaying() const { return music_playing_.load(); }
    uint32_t GetMusicProgressMs() const { return music_progress_ms_.load(); }
    uint32_t GetMusicTotalMs() const { return music_total_ms_.load(); }
    std::string GetCurrentMusicTitle() const { std::lock_guard<std::mutex> lock(const_cast<std::mutex&>(music_playback_mutex_)); return current_music_title_; }
    std::string GetCurrentMusicUrl() const { std::lock_guard<std::mutex> lock(const_cast<std::mutex&>(music_playback_mutex_)); return current_music_url_; }
    void UpdateMusicLyric(const std::string& lyric);
    AudioService& GetAudioService() { return audio_service_; }

    /**
     * ===== P2：播放队列 / 切歌 / 状态 / Internet Archive 兜底搜索 =====
     *
     * 云端搜索到多首候选时可用 PlayMusicPlaylist 一次性建队列；self.music.play_url
     * 仍表示"单曲播放"（等价于长度为 1 的队列）。队列由本类持有：一首播完自动续播，
     * 全部播完或用户主动停止时清空。
     */
    struct MusicTrack {
        std::string url;
        std::string title;
        std::string artist;
        // 可选歌词来源：http(s) 远程 LRC，或以 '/' 开头的本地 .lrc 路径
        // （SD 卡本地播放时由 SdMusicLibrary::LrcPathFor 自动配对同名文件）
        std::string lyric_url;
        // true = 直播流（网络电台）：不按"连续空读"判定播完，断线自动重连
        bool live = false;
    };

    /**
     * ===== 网络电台（R0）=====
     *
     * 电台本质是"永不结束的 MP3 直播流"，因此复用 MusicPlaybackTask 的
     * 解码/重采样/输出/界面覆盖层，只有两点不同：
     *   1. 取流改用 IDF esp_http_client —— 项目自带的 HttpClient 完全不处理
     *      3xx，而实测公共电台（如 Deutschlandfunk）普遍 302；
     *   2. 直播不能用"连续 30 次空读（约 3 秒）= 播完"来判断，改为断线重连。
     *
     * 内置台单来自 2026-12-30 实测：30 个候选只有 18 个可用，
     * stream.zeno.fm 系在本网络整体不可达，只能走国内代理。
     */
    struct RadioStation {
        const char* name;
        const char* url;
        const char* genre;
    };
    static const RadioStation* RadioStations(int& count);
    bool RadioPlay(int index, std::string& err);   // index<0 = 重播当前台
    bool RadioNext(std::string& err);
    bool RadioPrev(std::string& err);
    void RadioStop();
    bool IsRadioPlaying() const { return radio_active_.load(); }
    int RadioIndex() const { return radio_index_; }
    std::string RadioStatusText() const;
    std::string RadioListText() const;
    std::string RadioElapsedText() const;   // 已听时长 HH:MM:SS
    bool PlayMusicPlaylist(const std::vector<MusicTrack>& tracks, size_t start_index = 0);
    bool PlayNextTrack();
    bool PlayPreviousTrack();
    void ClearMusicPlaylist();
    std::string GetMusicStatusText();

    /**
     * 后台搜索 Internet Archive（免 API Key、公共域/CC 授权音乐合集）并播放。
     * 返回 true 仅表示"搜索任务已启动"，实际播放在几秒后经播放队列开始 ——
     * MCP 工具处理线程跑在协议接收任务上，不能阻塞发 HTTP，否则会卡住音频链路。
     */
    bool SearchAndPlayFromArchive(const std::string& keyword, int candidates = 6);

    /**
     * ===== 外部音频源仲裁 =====
     *
     * 在线音乐（MusicPlaybackTask）与番茄钟白噪音（WhiteNoiseTask）都绕过
     * AudioService，直接 codec->OutputData() 写 I2S。两路同时跑会互相抢输出，
     * 表现为声音断续/一路被静默吞掉（历史上出现过 "fix: 播放音频冲突"）。
     *
     * 这里保证「同一时刻只有一路外部音频」：
     *   1. 板级在构造时为自己的源注册停止回调 RegisterExternalAudioStop()；
     *   2. 源启动前 ClaimExternalAudio()，内部先调用其它源的停止回调；
     *      若对方没能及时让位则返回 false，调用方应放弃启动这一路；
     *   3. 源结束时 ReleaseExternalAudio()。
     *
     * 注意：Claim 内部会同步等待对方任务退出（百毫秒级），
     * 因此不要在持有 DisplayLock 或音频回调上下文里调用。
     */
    enum class ExternalAudio : uint8_t {
        kNone = 0,
        kMusic,        // 在线音乐（本类内部使用）
        kWhiteNoise,   // 番茄钟白噪音（板级使用）
    };
    void RegisterExternalAudioStop(ExternalAudio src, std::function<void()> stop_handler);
    bool ClaimExternalAudio(ExternalAudio src);
    void ReleaseExternalAudio(ExternalAudio src);
    bool IsExternalAudioActive(ExternalAudio src) const {
        return active_external_audio_.load() == static_cast<int>(src);
    }
    
    /**
     * Reset protocol resources (thread-safe)
     * Can be called from any task to release resources allocated after network connected
     * This includes closing audio channel, resetting protocol and ota objects
     */
    void ResetProtocol();

private:
    Application();
    ~Application();

    std::mutex mutex_;
    std::deque<std::function<void()>> main_tasks_;
    std::unique_ptr<Protocol> protocol_;
    EventGroupHandle_t event_group_ = nullptr;
    esp_timer_handle_t clock_timer_handle_ = nullptr;
    DeviceStateMachine state_machine_;
    ListeningMode listening_mode_ = kListeningModeAutoStop;
    AecMode aec_mode_ = kAecOff;
    std::string last_error_message_;
    AudioService audio_service_;
    std::unique_ptr<Ota> ota_;

    bool has_server_time_ = false;
    bool aborted_ = false;
    bool assets_version_checked_ = false;
    bool play_popup_on_listening_ = false;  // Flag to play popup sound after state changes to listening
    std::atomic<bool> music_playing_{false};
    std::atomic<bool> stop_music_playback_{false};
    std::atomic<uint32_t> music_progress_ms_{0};  // 当前播放位置（毫秒），供 MCP 查询
    std::atomic<uint32_t> music_total_ms_{0};     // 歌曲总时长（毫秒，来自歌词末尾时间戳）
    TaskHandle_t music_playback_task_handle_ = nullptr;
    std::string current_music_title_;
    std::string current_music_url_;             // 当前播放的 URL（供 MCP 查询）
    std::string last_played_url_;               // 上一次播放的 URL（防重播用）
    int64_t last_play_finished_ms_ = 0;         // 上一次播放结束的时间戳（毫秒）
    std::mutex music_playback_mutex_;

    // 外部音频仲裁：下标 = (int)ExternalAudio，0（kNone）不使用
    std::function<void()> external_audio_stop_[3];
    std::atomic<int> active_external_audio_{0};

    // 播放队列（music_playback_mutex_ 保护）
    std::vector<MusicTrack> music_playlist_;
    int music_index_ = -1;

    // 网络电台状态
    std::atomic<bool> radio_active_{false};
    std::atomic<bool> radio_stop_requested_{false};
    std::atomic<int> radio_retry_{0};
    int radio_index_ = -1;
    bool radio_switching_ = false;   // 切台过程中，不要让重连逻辑插手
    time_t radio_started_epoch_ = 0; // 用于"已听 HH:MM:SS"
    void ScheduleRadioReconnect();
    // Internet Archive 搜索任务
    std::atomic<bool> music_search_running_{false};
    TaskHandle_t music_search_task_handle_ = nullptr;

    bool PlayMusicFromUrlInternal(const std::string& url, const std::string& title, const std::string& artist,
                                  const std::string& lyric, const std::string& lyric_url, bool skip_repeat_guard,
                                  bool live = false);
    void RunArchiveSearch(std::string keyword, int candidates);

    int clock_ticks_ = 0;
    TaskHandle_t activation_task_handle_ = nullptr;


    // Event handlers
    void HandleStateChangedEvent();
    void HandleToggleChatEvent();
    void HandleStartListeningEvent();
    void HandleStopListeningEvent();
    void HandleNetworkConnectedEvent();
    void HandleNetworkDisconnectedEvent();
    void HandleActivationDoneEvent();
    void HandleWakeWordDetectedEvent();
    void ContinueOpenAudioChannel(ListeningMode mode);
    void ContinueWakeWordInvoke(const std::string& wake_word);

    // Activation task (runs in background)
    void ActivationTask();

    // Helper methods
    void CheckAssetsVersion();
    void CheckNewVersion();
    void InitializeProtocol();
    void ShowActivationCode(const std::string& code, const std::string& message);
    void SetListeningMode(ListeningMode mode);
    void MusicPlaybackTask(std::string url, std::string title, std::string artist,
                           std::string lyric_url = "", bool live = false);
    
    // State change handler called by state machine
    void OnStateChanged(DeviceState old_state, DeviceState new_state);
};


class TaskPriorityReset {
public:
    TaskPriorityReset(BaseType_t priority) {
        original_priority_ = uxTaskPriorityGet(NULL);
        vTaskPrioritySet(NULL, priority);
    }
    ~TaskPriorityReset() {
        vTaskPrioritySet(NULL, original_priority_);
    }

private:
    BaseType_t original_priority_;
};

#endif // _APPLICATION_H_
