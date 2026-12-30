#include "sd_music_library.h"
#include "sdcard_manager.h"

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sys/stat.h>
#include <cctype>
#include <cstring>

static const char* TAG = "SdMusicLib";

SdMusicLibrary& SdMusicLibrary::getInstance() {
    static SdMusicLibrary instance;
    return instance;
}

namespace {

// 只对 ASCII 做小写化：UTF-8 的多字节序列全部 >=0x80，直接 tolower 会破坏中文
std::string AsciiLower(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (uc < 0x80) {
            c = static_cast<char>(::tolower(uc));
        }
    }
    return out;
}

std::string Trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t");
    if (a == std::string::npos) {
        return std::string();
    }
    size_t b = s.find_last_not_of(" \t");
    return s.substr(a, b - a + 1);
}

std::string BasenameNoExt(const std::string& path) {
    size_t slash = path.find_last_of('/');
    std::string name = (slash == std::string::npos) ? path : path.substr(slash + 1);
    size_t dot = name.find_last_of('.');
    if (dot != std::string::npos && dot > 0) {
        name = name.substr(0, dot);
    }
    return name;
}

bool IsTrackNumber(const std::string& seg) {
    if (seg.empty() || seg.size() > 3) {
        return false;
    }
    for (char c : seg) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    return true;
}

// '歌手 - 歌名' / '01 - 歌手 - 歌名' / '歌名' → artist / title
// 注意：'-'(0x2D) 不会出现在 UTF-8 多字节序列的后续字节里（那些都 >=0x80），
// 所以按字节查找分隔符对中文文件名是安全的。
void SplitArtistTitle(const std::string& stem, std::string& artist, std::string& title) {
    std::string work = stem;
    for (char& c : work) {
        if (c == '_') {
            c = ' ';   // 很多下载源用下划线代替空格
        }
    }

    size_t pos = work.find(" - ");
    size_t sep_len = 3;
    if (pos == std::string::npos) {
        pos = work.find('-');
        sep_len = 1;
    }
    if (pos == std::string::npos) {
        artist.clear();
        title = Trim(work);
        return;
    }

    std::string left = Trim(work.substr(0, pos));
    std::string right = Trim(work.substr(pos + sep_len));

    // 开头是轨号（"01"）就丢掉它，把剩下的当成 '歌手 - 歌名'
    if (IsTrackNumber(left)) {
        size_t p2 = right.find(" - ");
        if (p2 == std::string::npos) {
            artist.clear();
            title = right;
            return;
        }
        left = Trim(right.substr(0, p2));
        right = Trim(right.substr(p2 + 3));
    }

    if (right.empty()) {
        artist.clear();
        title = left;
    } else {
        artist = left;
        title = right;
    }
}

}  // namespace

std::string SdMusicLibrary::LrcPathFor(const std::string& mp3_path) {
    if (mp3_path.size() < 5) {
        return std::string();
    }
    std::string lrc = mp3_path.substr(0, mp3_path.size() - 4) + ".lrc";
    struct stat st = {};
    return (stat(lrc.c_str(), &st) == 0) ? lrc : std::string();
}

bool SdMusicLibrary::rescan(std::string& err) {
    auto& sd = SdcardManager::getInstance();
    if (!sd.ensureMounted()) {
        tracks_.clear();
        scanned_dir_.clear();
        err = "没有检测到 TF 卡（请确认已插好，并格式化为 FAT32）";
        return false;
    }

    const std::string base = sd.getMountPoint();
    // 依次尝试常见目录，先命中先用；都没有再扫根目录兜底
    const std::string dirs[] = {base + "/music", base + "/Music", base + "/MUSIC", base};

    std::vector<std::string> files;
    std::string hit_dir;
    for (const auto& dir : dirs) {
        files = sd.listFiles(dir.c_str(), ".mp3");
        if (!files.empty()) {
            hit_dir = dir;
            break;
        }
    }

    tracks_.clear();
    if (files.empty()) {
        scanned_dir_.clear();
        err = "TF 卡里没有找到 .mp3 文件（建议放到 " + base + "/music/ 下）";
        return false;
    }

    scanned_dir_ = hit_dir;
    for (const auto& path : files) {
        if (static_cast<int>(tracks_.size()) >= kMaxTracks) {
            ESP_LOGW(TAG, "曲目超过 %d 首，后续忽略（已按文件名截断）", kMaxTracks);
            break;
        }
        SdTrack track;
        track.path = path;
        std::string stem = BasenameNoExt(path);
        SplitArtistTitle(stem, track.artist, track.title);
        if (track.title.empty()) {
            track.title = stem;
        }
        tracks_.push_back(std::move(track));
    }

    scan_tick_ms_ = xTaskGetTickCount() * portTICK_PERIOD_MS;
    err.clear();
    ESP_LOGI(TAG, "曲库扫描完成：%d 首，目录 %s", count(), scanned_dir_.c_str());
    return true;
}

std::vector<SdTrack> SdMusicLibrary::search(const std::string& keyword, int limit) const {
    std::vector<SdTrack> out;
    const std::string kw = AsciiLower(Trim(keyword));

    for (const auto& track : tracks_) {
        if (!kw.empty()) {
            std::string hay = AsciiLower(track.artist) + " " +
                              AsciiLower(track.title) + " " +
                              AsciiLower(BasenameNoExt(track.path));
            if (hay.find(kw) == std::string::npos) {
                continue;
            }
        }
        out.push_back(track);
        if (limit > 0 && static_cast<int>(out.size()) >= limit) {
            break;
        }
    }
    return out;
}

std::string SdMusicLibrary::statusText() {
    // 曲库为空（开机时没插卡、或换过卡）就现扫一次
    if (tracks_.empty()) {
        std::string err;
        if (!rescan(err)) {
            return err;
        }
    }
    char buf[128];
    snprintf(buf, sizeof(buf), "TF 卡已索引 %d 首，目录 %s",
             count(), scanned_dir_.c_str());
    return std::string(buf);
}
