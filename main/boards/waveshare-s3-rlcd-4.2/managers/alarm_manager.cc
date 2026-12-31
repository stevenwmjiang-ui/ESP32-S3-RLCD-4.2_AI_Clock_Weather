#include "alarm_manager.h"
#include "settings.h"

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <cJSON.h>
#include <cstdio>
#include <cstring>

static const char* TAG = "AlarmManager";
static const char* NVS_NS = "alarm";

namespace {

// UTF-8 边界安全复制到定长缓冲（同曲库的做法，避免切出半个汉字）
void CopyBounded(char* dst, size_t cap, const std::string& src) {
    if (dst == nullptr || cap == 0) {
        return;
    }
    const size_t limit = cap - 1;
    size_t n = src.size();
    if (n > limit) {
        size_t cut = limit;
        while (cut > 0 && (static_cast<unsigned char>(src[cut]) & 0xC0) == 0x80) {
            --cut;
        }
        n = cut;
    }
    memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

uint32_t NowMs() {
    return static_cast<uint32_t>(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

}  // namespace

AlarmManager& AlarmManager::getInstance() {
    static AlarmManager instance;
    return instance;
}

bool AlarmManager::parseHm(const std::string& s, int& hh, int& mm) const {
    if (s.size() != 5 || s[2] != ':') {
        return false;
    }
    const int idx[4] = {0, 1, 3, 4};
    for (int i : idx) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
    }
    hh = (s[0] - '0') * 10 + (s[1] - '0');
    mm = (s[3] - '0') * 10 + (s[4] - '0');
    return hh <= 23 && mm <= 59;
}

void AlarmManager::clearAll() {
    count_ = 0;
    memset(items_, 0, sizeof(items_));
    save();
}

bool AlarmManager::add(const std::string& hhmm, const std::string& label,
                       const std::string& repeat, const std::string& weekdays,
                       std::string& err) {
    int hh = 0, mm = 0;
    if (!parseHm(hhmm, hh, mm)) {
        err = "时间格式无效：请使用 HH:MM（24 小时制），例如 07:30";
        return false;
    }

    uint8_t rp = kOnce;
    if (repeat.empty() || repeat == "once") {
        rp = kOnce;
    } else if (repeat == "daily") {
        rp = kDaily;
    } else if (repeat == "weekly") {
        rp = kWeekly;
    } else {
        err = "repeat 只能是 once / daily / weekly";
        return false;
    }

    uint8_t mask = 0;
    if (rp == kWeekly) {
        if (weekdays.empty()) {
            err = "weekly 闹钟必须提供 weekdays，例如 1,3,5（1=周一，7=周日）";
            return false;
        }
        size_t pos = 0;
        while (pos < weekdays.size()) {
            size_t comma = weekdays.find(',', pos);
            std::string tok = weekdays.substr(
                pos, comma == std::string::npos ? std::string::npos : comma - pos);
            int d = atoi(tok.c_str());
            if (d < 1 || d > 7) {
                err = "weekdays 的数字必须在 1-7（1=周一，7=周日）";
                return false;
            }
            mask |= static_cast<uint8_t>(1u << (d - 1));
            if (comma == std::string::npos) {
                break;
            }
            pos = comma + 1;
        }
    }

    char norm[6];
    snprintf(norm, sizeof(norm), "%02d:%02d", hh, mm);
    for (int i = 0; i < count_; ++i) {
        if (items_[i].repeat == rp && items_[i].weekdays == mask &&
            strcmp(items_[i].time, norm) == 0) {
            err = std::string(norm) + " 这个闹钟已经存在";
            return false;
        }
    }
    if (count_ >= kMaxAlarms) {
        err = "闹钟已满（最多 8 个），请先删除一些";
        return false;
    }

    Entry& e = items_[count_];
    memset(&e, 0, sizeof(e));
    CopyBounded(e.time, sizeof(e.time), norm);
    CopyBounded(e.label, sizeof(e.label), label);
    e.repeat = rp;
    e.weekdays = mask;
    e.enabled = 1;
    ++count_;
    save();
    ESP_LOGI(TAG, "新增闹钟: %s %s (%s)", e.time, e.label,
             rp == kOnce ? "once" : (rp == kDaily ? "daily" : "weekly"));
    return true;
}

bool AlarmManager::removeAt(int index, std::string& err) {
    if (index < 0 || index >= count_) {
        err = "序号无效，当前共 " + std::to_string(count_) + " 个闹钟";
        return false;
    }
    for (int i = index; i + 1 < count_; ++i) {
        items_[i] = items_[i + 1];
    }
    --count_;
    memset(&items_[count_], 0, sizeof(Entry));
    save();
    return true;
}

bool AlarmManager::setEnabled(int index, bool on, std::string& err) {
    if (index < 0 || index >= count_) {
        err = "序号无效，当前共 " + std::to_string(count_) + " 个闹钟";
        return false;
    }
    items_[index].enabled = on ? 1 : 0;
    save();
    return true;
}

std::string AlarmManager::repeatText(int index) const {
    if (index < 0 || index >= count_) {
        return std::string();
    }
    const Entry& e = items_[index];
    if (e.repeat == kDaily) {
        return "每天";
    }
    if (e.repeat == kWeekly) {
        static const char* kNames[7] = {"一", "二", "三", "四", "五", "六", "日"};
        std::string s = "周";
        for (int d = 0; d < 7; ++d) {
            if (e.weekdays & (1u << d)) {
                s += kNames[d];
            }
        }
        return s;
    }
    return "一次性";
}

std::string AlarmManager::describe(int index) const {
    if (index < 0 || index >= count_) {
        return std::string();
    }
    const Entry& e = items_[index];
    std::string s = e.time;
    s += " ";
    s += repeatText(index);
    if (e.label[0] != '\0') {
        s += " · ";
        s += e.label;
    }
    if (!e.enabled) {
        s += "（已关闭）";
    }
    return s;
}

std::string AlarmManager::listText() const {
    if (count_ == 0) {
        return std::string("当前没有闹钟");
    }
    std::string out = "共 " + std::to_string(count_) + " 个闹钟：";
    for (int i = 0; i < count_; ++i) {
        out += "；";
        out += std::to_string(i + 1) + ". " + describe(i);
    }
    return out;
}

int AlarmManager::nextDelayMinutes(const Entry& e, const struct tm& now) const {
    int hh = 0, mm = 0;
    if (!parseHm(e.time, hh, mm)) {
        return -1;
    }
    const int now_min = now.tm_hour * 60 + now.tm_min;
    const int target = hh * 60 + mm;
    const int today = (now.tm_wday + 6) % 7;   // 0=周一 .. 6=周日

    if (e.repeat == kWeekly) {
        for (int d = 0; d < 7; ++d) {
            const int wd = (today + d) % 7;
            if (!(e.weekdays & (1u << wd))) {
                continue;
            }
            const int delta = d * 1440 + (target - now_min);
            if (delta >= 0) {
                return delta;
            }
        }
        return -1;
    }

    const int delta = target - now_min;
    if (delta >= 0) {
        return delta;
    }
    // 今天这个点已过：daily / once 都顺延到明天同一时刻
    return delta + 1440;
}

int AlarmManager::nextIndex(const struct tm& now) const {
    int best = -1;
    int best_delta = 0x7fffffff;
    for (int i = 0; i < count_; ++i) {
        if (!items_[i].enabled) {
            continue;
        }
        const int d = nextDelayMinutes(items_[i], now);
        if (d >= 0 && d < best_delta) {
            best_delta = d;
            best = i;
        }
    }
    return best;
}

int AlarmManager::minutesToNext(const struct tm& now) const {
    const int idx = nextIndex(now);
    return idx < 0 ? -1 : nextDelayMinutes(items_[idx], now);
}

int AlarmManager::tickMinute(const struct tm& now) {
    char cur[6];
    snprintf(cur, sizeof(cur), "%02d:%02d", now.tm_hour, now.tm_min);

    for (int i = 0; i < count_; ++i) {
        if (!items_[i].enabled) {
            continue;
        }
        if (strcmp(items_[i].time, cur) != 0) {
            continue;
        }
        if (items_[i].repeat == kWeekly) {
            const int wd = (now.tm_wday + 6) % 7;
            if (!(items_[i].weekdays & (1u << wd))) {
                continue;
            }
        }

        // 先快照再决定是否删除，避免索引位移后界面拿不到数据
        ringing_copy_ = items_[i];
        const int fired = i;
        if (items_[i].repeat == kOnce) {
            std::string dummy;
            removeAt(i, dummy);   // 一次性：触发即从列表移除
        } else {
            save();
        }
        ESP_LOGI(TAG, "⏰ 闹钟触发: %s %s", ringing_copy_.time, ringing_copy_.label);
        return fired;
    }
    return -1;
}

void AlarmManager::startRinging(int idx, int total_ms, int interval_ms, int kind) {
    if (idx >= 0 && idx < count_) {
        ringing_copy_ = items_[idx];
    }
    ringing_ = true;
    ringing_idx_ = idx;
    ring_kind_ = static_cast<uint8_t>(kind);
    ring_total_ms_ = total_ms > 0 ? total_ms : kRingSeconds * 1000;
    ring_interval_ms_ = interval_ms > 0 ? interval_ms : kRingIntervalMs;
    ring_start_ms_ = NowMs();
    // 把上次响铃时间设成已过期，ringTick 第一拍就会响
    ring_last_beep_ms_ = ring_start_ms_ - static_cast<uint32_t>(ring_interval_ms_);
}

void AlarmManager::dismiss() {
    if (!ringing_) {
        return;
    }
    ringing_ = false;
    ringing_idx_ = -1;
    ring_kind_ = kRingAlarm;
    memset(&ringing_copy_, 0, sizeof(ringing_copy_));
    ESP_LOGI(TAG, "响铃已被用户关闭");
}

bool AlarmManager::ringTick(uint32_t now_ms) {
    if (!ringing_) {
        return false;
    }
    if (now_ms - ring_start_ms_ >= static_cast<uint32_t>(ring_total_ms_)) {
        ESP_LOGW(TAG, "响铃 %d 秒无人处理，自动停止", ring_total_ms_ / 1000);
        ringing_ = false;
        ringing_idx_ = -1;
        ring_kind_ = kRingAlarm;
        return false;
    }
    if (now_ms - ring_last_beep_ms_ >= static_cast<uint32_t>(ring_interval_ms_)) {
        ring_last_beep_ms_ = now_ms;
        return true;
    }
    return false;
}

int AlarmManager::ringSecondsLeft(uint32_t now_ms) const {
    if (!ringing_) {
        return 0;
    }
    const uint32_t used = now_ms - ring_start_ms_;
    const uint32_t total = static_cast<uint32_t>(kRingSeconds) * 1000u;
    if (used >= total) {
        return 0;
    }
    return static_cast<int>((total - used + 999) / 1000);
}

std::string AlarmManager::ringingText() const {
    std::string s = ringing_copy_.time;
    if (ringing_copy_.label[0] != '\0') {
        s += " · ";
        s += ringing_copy_.label;
    }
    return s;
}

// ── 倒计时 ──

bool AlarmManager::startCountdown(int minutes, const std::string& label, std::string& err) {
    if (minutes <= 0 || minutes > 24 * 60) {
        err = "倒计时分钟数需要在 1~1440 之间";
        return false;
    }
    const time_t now = time(nullptr);
    if (now < 1700000000) {
        err = "系统时间还没同步，暂时无法设定倒计时";
        return false;
    }
    countdown_total_ = minutes * 60;
    countdown_end_ = now + countdown_total_;
    CopyBounded(countdown_label_, sizeof(countdown_label_), label);
    save();
    ESP_LOGI(TAG, "倒计时开始: %d 分钟 (%s)", minutes, countdown_label_);
    return true;
}

void AlarmManager::stopCountdown() {
    if (countdown_end_ == 0) {
        return;
    }
    countdown_end_ = 0;
    countdown_total_ = 0;
    countdown_label_[0] = '\0';
    save();
    ESP_LOGI(TAG, "倒计时已取消");
}

int AlarmManager::countdownRemainingSec(time_t now_epoch) const {
    if (countdown_end_ <= 0) {
        return 0;
    }
    const long left = static_cast<long>(countdown_end_ - now_epoch);
    return left > 0 ? static_cast<int>(left) : 0;
}

bool AlarmManager::countdownDue(time_t now_epoch) {
    if (countdown_end_ <= 0 || now_epoch < countdown_end_) {
        return false;
    }
    ESP_LOGI(TAG, "✅ 倒计时结束（原设 %d 秒，%s）", countdown_total_, countdown_label_);
    countdown_end_ = 0;
    countdown_total_ = 0;
    countdown_label_[0] = '\0';
    save();
    return true;
}

// ── NVS 持久化 ──

void AlarmManager::saveImpl() {
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_AddArrayToObject(root, "a");
    for (int i = 0; i < count_; ++i) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "t", items_[i].time);
        cJSON_AddStringToObject(o, "l", items_[i].label);
        cJSON_AddNumberToObject(o, "r", items_[i].repeat);
        cJSON_AddNumberToObject(o, "w", items_[i].weekdays);
        cJSON_AddNumberToObject(o, "e", items_[i].enabled);
        cJSON_AddItemToArray(arr, o);
    }
    if (countdown_end_ > 0) {
        cJSON_AddNumberToObject(root, "cend", static_cast<double>(countdown_end_));
        cJSON_AddNumberToObject(root, "ctot", countdown_total_);
        cJSON_AddStringToObject(root, "clabel", countdown_label_);
    }
    char* json = cJSON_PrintUnformatted(root);
    if (json != nullptr) {
        Settings st(NVS_NS, true);
        st.SetString("items", json);
        cJSON_free(json);
    }
    cJSON_Delete(root);
}

void AlarmManager::reloadFromNvs() {
    Settings st(NVS_NS, false);
    const std::string json = st.GetString("items", "");
    count_ = 0;
    memset(items_, 0, sizeof(items_));
    countdown_end_ = 0;
    countdown_total_ = 0;
    countdown_label_[0] = '\0';
    if (json.empty()) {
        return;
    }
    cJSON* root = cJSON_Parse(json.c_str());
    if (root == nullptr) {
        ESP_LOGW(TAG, "闹钟 NVS 数据解析失败，已按空处理");
        return;
    }
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(root, "a");
    if (cJSON_IsArray(arr)) {
        const int n = cJSON_GetArraySize(arr);
        for (int i = 0; i < n && count_ < kMaxAlarms; ++i) {
            cJSON* o = cJSON_GetArrayItem(arr, i);
            cJSON* t = o ? cJSON_GetObjectItemCaseSensitive(o, "t") : nullptr;
            if (!cJSON_IsString(t)) {
                continue;
            }
            Entry& e = items_[count_];
            memset(&e, 0, sizeof(e));
            CopyBounded(e.time, sizeof(e.time), t->valuestring);
            cJSON* l = cJSON_GetObjectItemCaseSensitive(o, "l");
            if (cJSON_IsString(l)) {
                CopyBounded(e.label, sizeof(e.label), l->valuestring);
            }
            cJSON* r = cJSON_GetObjectItemCaseSensitive(o, "r");
            cJSON* w = cJSON_GetObjectItemCaseSensitive(o, "w");
            cJSON* en = cJSON_GetObjectItemCaseSensitive(o, "e");
            e.repeat = static_cast<uint8_t>(
                cJSON_IsNumber(r) ? r->valueint : static_cast<int>(kOnce));
            e.weekdays = cJSON_IsNumber(w) ? static_cast<uint8_t>(w->valueint) : 0;
            e.enabled = cJSON_IsNumber(en) ? static_cast<uint8_t>(en->valueint) : 1;
            ++count_;
        }
    }
    cJSON* cend = cJSON_GetObjectItemCaseSensitive(root, "cend");
    if (cJSON_IsNumber(cend)) {
        const time_t end = static_cast<time_t>(cend->valuedouble);
        // 已过期的倒计时不恢复，避免开机就误报结束
        if (end > time(nullptr)) {
            countdown_end_ = end;
            cJSON* ctot = cJSON_GetObjectItemCaseSensitive(root, "ctot");
            cJSON* clab = cJSON_GetObjectItemCaseSensitive(root, "clabel");
            countdown_total_ = cJSON_IsNumber(ctot) ? ctot->valueint : 0;
            if (cJSON_IsString(clab)) {
                CopyBounded(countdown_label_, sizeof(countdown_label_), clab->valuestring);
            }
        }
    }
    cJSON_Delete(root);
}

void AlarmManager::load() {
    reloadFromNvs();
    ESP_LOGI(TAG, "闹钟载入完成：%d 个，倒计时%s", count_,
             countdown_end_ > 0 ? "进行中" : "无");
}

bool AlarmManager::save() const {
    const_cast<AlarmManager*>(this)->saveImpl();
    return true;
}



