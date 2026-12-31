#ifndef __ALARM_MANAGER_H__
#define __ALARM_MANAGER_H__

#include <stdint.h>
#include <time.h>
#include <string>

// 闹钟 + 倒计时管理器（单例），取代原番茄钟。
//
// 设计约束（都是这个项目真机踩过的坑）：
//  - 全部定长数组、零动态容器：空闲内部 RAM 只剩 40 多 KB，曲库刚因为
//    std::string 小对象落进 SRAM 而被迫改成 PSRAM 池。
//  - 不自己起线程轮询：时间判定借用 DataUpdateTask 的"每分钟"节拍，
//    响铃重播借用它的"每秒"节拍。
//  - 倒计时存"结束 epoch"而不是剩余秒数：断电重启后还能继续正确倒数。
//  - 触发判定必须在 NTP 已同步后才生效，否则开机初期拿 RTC 旧时间会误响。
class AlarmManager {
public:
    enum Repeat : uint8_t { kOnce = 0, kDaily = 1, kWeekly = 2 };

    struct Entry {
        char time[6];       // "HH:MM"
        char label[24];     // UTF-8，约 7 个汉字
        uint8_t repeat;     // Repeat
        uint8_t weekdays;   // bit0=周一 .. bit6=周日（仅 kWeekly）
        uint8_t enabled;    // 1=启用
    };

    static constexpr int kMaxAlarms = 8;
    static constexpr int kRingSeconds = 60;       // 闹钟最长响铃
    static constexpr int kRingIntervalMs = 3000;  // 闹钟提示音间隔
    static constexpr int kCountdownRingMs = 5000; // 倒计时结束响铃 5 秒
    static constexpr int kCountdownBeepMs = 800;  // 倒计时响铃间隔

    enum RingKind : uint8_t { kRingAlarm = 1, kRingCountdown = 2 };

    static AlarmManager& getInstance();

    // 从 NVS 载入（板级初始化时调用一次）
    void load();
    bool save() const;

    int count() const { return count_; }
    const Entry& at(int i) const { return items_[i]; }
    void clearAll();

    // repeat 取 "once"/"daily"/"weekly"；weekdays 取 "1,3,5"（1=周一）
    bool add(const std::string& hhmm, const std::string& label,
             const std::string& repeat, const std::string& weekdays, std::string& err);
    bool removeAt(int index, std::string& err);
    bool setEnabled(int index, bool on, std::string& err);

    // 多行摘要，供界面与 MCP 复用
    std::string listText() const;
    // 下一个要响的闹钟下标（-1 = 没有启用中的闹钟）
    int nextIndex(const struct tm& now) const;
    // 距离下一个闹钟还有多少分钟（-1 = 无）
    int minutesToNext(const struct tm& now) const;
    // 形如 "07:00 每天 · 起床"
    std::string describe(int index) const;
    std::string repeatText(int index) const;

    // ── 每分钟调用：返回本分钟被触发的闹钟下标，-1 表示无 ──
    // 一次性闹钟触发后自动删除；循环闹钟保留（下次时间即时推算，不存字段）
    int tickMinute(const struct tm& now);

    // ── 响铃状态 ──
    bool isRinging() const { return ringing_; }
    int ringingIndex() const { return ringing_idx_; }
    int ringKind() const { return ring_kind_; }
    // total_ms：本次响铃总时长；interval_ms：两声之间的间隔；kind：闹钟 / 倒计时
    void startRinging(int idx, int total_ms, int interval_ms, int kind);
    void dismiss();
    // 每秒调用：到点重播提示音、超时自动停。返回 true 表示这一拍需要播一声。
    bool ringTick(uint32_t now_ms);
    // 剩余响铃秒数
    int ringSecondsLeft(uint32_t now_ms) const;
    // 形如 "07:00 · 起床"（用快照，一次性闹钟被移除后仍然有效）
    std::string ringingText() const;

    // ── 倒计时 ──
    bool startCountdown(int minutes, const std::string& label, std::string& err);
    void stopCountdown();
    bool countdownActive() const { return countdown_end_ > 0; }
    int countdownRemainingSec(time_t now_epoch) const;
    int countdownTotalSec() const { return countdown_total_; }
    const char* countdownLabel() const { return countdown_label_; }
    // 到点返回 true（只返回一次，并自动清理倒计时状态）
    bool countdownDue(time_t now_epoch);

private:
    AlarmManager() = default;
    AlarmManager(const AlarmManager&) = delete;
    AlarmManager& operator=(const AlarmManager&) = delete;

    bool parseHm(const std::string& s, int& hh, int& mm) const;
    int nextDelayMinutes(const Entry& e, const struct tm& now) const;
    void reloadFromNvs();
    void saveImpl();

    Entry items_[kMaxAlarms];
    int count_ = 0;

    // 响铃快照：一次性闹钟触发后会从列表移除，界面需要靠它继续显示内容
    Entry ringing_copy_;

    bool ringing_ = false;
    int ringing_idx_ = -1;
    uint32_t ring_start_ms_ = 0;
    uint32_t ring_last_beep_ms_ = 0;
    int ring_total_ms_ = 60000;
    int ring_interval_ms_ = 3000;
    uint8_t ring_kind_ = kRingAlarm;

    time_t countdown_end_ = 0;
    int countdown_total_ = 0;
    char countdown_label_[24] = {0};
};

#endif
