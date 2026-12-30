#include "sd_music_library.h"
#include "sdcard_manager.h"

#include <esp_log.h>
#include <esp_heap_caps.h>
#include <dirent.h>
#include <sys/stat.h>
#include <algorithm>
#include <cctype>
#include <cstring>

static const char* TAG = "SdMusicLib";

SdMusicLibrary& SdMusicLibrary::getInstance() {
    static SdMusicLibrary instance;
    return instance;
}

SdMusicLibrary::~SdMusicLibrary() {
    if (tracks_ != nullptr) {
        heap_caps_free(tracks_);
        tracks_ = nullptr;
    }
}

bool SdMusicLibrary::ensurePool() {
    if (tracks_ != nullptr) {
        return true;
    }
    // 一次性大块分配：>2KB 会被分配器放到 PSRAM，不占宝贵的内部 RAM
    tracks_ = static_cast<SdTrack*>(
        heap_caps_malloc(sizeof(SdTrack) * kMaxTracks, MALLOC_CAP_SPIRAM));
    if (tracks_ == nullptr) {
        ESP_LOGE(TAG, "曲库内存池分配失败（需要 %d KB PSRAM）",
                 static_cast<int>(sizeof(SdTrack) * kMaxTracks / 1024));
        return false;
    }
    return true;
}

namespace {

// 只对 ASCII 做小写化：UTF-8 多字节序列全部 >=0x80，直接 tolower 会破坏中文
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

bool EndsWithMp3(const std::string& name) {
    if (name.size() < 5) {
        return false;
    }
    std::string ext = name.substr(name.size() - 4);
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char ch) { return static_cast<char>(::tolower(ch)); });
    return ext == ".mp3";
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
// '-'(0x2D) 不会出现在 UTF-8 多字节序列的后续字节里（那些都 >=0x80），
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

// 按 UTF-8 字符边界安全复制到定长缓冲，始终 '\0' 结尾。
// 返回 false 表示发生了截断。
bool CopyUtf8Bounded(char* dst, size_t cap, const std::string& src) {
    if (dst == nullptr || cap == 0) {
        return false;
    }
    const size_t limit = cap - 1;
    size_t n = src.size();
    if (n > limit) {
        size_t cut = limit;
        // 回退到 UTF-8 首字节，避免切出半个汉字
        while (cut > 0 && (static_cast<unsigned char>(src[cut]) & 0xC0) == 0x80) {
            --cut;
        }
        n = cut;
    }
    memcpy(dst, src.data(), n);
    dst[n] = '\0';
    return src.size() <= limit;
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
        count_ = 0;
        scanned_dir_.clear();
        err = "没有检测到 TF 卡（请确认已插好，并格式化为 FAT32）";
        return false;
    }
    if (!ensurePool()) {
        err = "曲库内存分配失败";
        return false;
    }

    const std::string base = sd.getMountPoint();
    // 依次尝试常见目录，先命中先用；都没有再扫根目录兜底
    const std::string dirs[] = {base + "/music", base + "/Music", base + "/MUSIC", base};

    count_ = 0;
    std::string hit_dir;
    int overflowed = 0;
    int too_long = 0;

    for (const auto& dir : dirs) {
        DIR* dp = opendir(dir.c_str());
        if (dp == nullptr) {
            continue;
        }

        int before = count_;
        struct dirent* entry = nullptr;
        // 边读边直接写进 PSRAM 池：不经过 vector<string> 中转，
        // 否则上千个条目会在内部 RAM 造成约百 KB 的瞬时峰值。
        while ((entry = readdir(dp)) != nullptr) {
            if (entry->d_type == DT_DIR) {
                continue;
            }
            if (entry->d_name[0] == '.') {
                continue;   // 隐藏文件与 "." / ".."
            }
            std::string name(entry->d_name);
            if (!EndsWithMp3(name)) {
                continue;
            }
            if (count_ >= kMaxTracks) {
                ++overflowed;
                continue;
            }

            std::string full = dir + "/" + name;
            SdTrack& slot = tracks_[count_];
            // 路径被截断会导致后面 fopen 失败，宁可丢弃这条并告警，也不发坏路径
            if (!CopyUtf8Bounded(slot.path, sizeof(slot.path), full)) {
                ++too_long;
                continue;
            }

            std::string stem = BasenameNoExt(name);
            std::string artist;
            std::string title;
            SplitArtistTitle(stem, artist, title);
            if (title.empty()) {
                title = stem;
            }
            CopyUtf8Bounded(slot.title, sizeof(slot.title), title);
            CopyUtf8Bounded(slot.artist, sizeof(slot.artist), artist);
            ++count_;
        }
        closedir(dp);

        if (count_ > before) {
            hit_dir = dir;
            break;   // 只认第一个有 mp3 的目录（不递归子目录）
        }
    }

    if (count_ == 0) {
        scanned_dir_.clear();
        err = "TF 卡里没有找到 .mp3 文件（建议放到 " + base + "/music/ 下）";
        return false;
    }

    scanned_dir_ = hit_dir;
    err.clear();
    if (overflowed > 0) {
        ESP_LOGW(TAG, "曲目超过 %d 首上限，丢弃 %d 首", kMaxTracks, overflowed);
    }
    if (too_long > 0) {
        ESP_LOGW(TAG, "%d 个文件路径超过 %d 字节被跳过（请缩短文件名）",
                 too_long, static_cast<int>(sizeof(SdTrack::path)));
    }
    ESP_LOGI(TAG, "曲库扫描完成：%d 首，目录 %s，曲库池 %d KB(PSRAM)",
             count_, scanned_dir_.c_str(),
             static_cast<int>(sizeof(SdTrack) * kMaxTracks / 1024));
    return true;
}

void SdMusicLibrary::search(const std::string& keyword, int limit, std::vector<uint16_t>& out) const {
    out.clear();
    if (tracks_ == nullptr) {
        return;
    }
    const std::string kw = AsciiLower(Trim(keyword));

    for (int i = 0; i < count_; ++i) {
        const SdTrack& t = tracks_[i];
        if (!kw.empty()) {
            std::string hay = AsciiLower(t.artist) + " " +
                              AsciiLower(t.title) + " " +
                              AsciiLower(BasenameNoExt(t.path));
            if (hay.find(kw) == std::string::npos) {
                continue;
            }
        }
        out.push_back(static_cast<uint16_t>(i));
        if (limit > 0 && static_cast<int>(out.size()) >= limit) {
            break;
        }
    }
}

std::string SdMusicLibrary::statusText() {
    // 曲库为空（开机时没插卡、或换过卡）就现扫一次
    if (count_ == 0) {
        std::string err;
        if (!rescan(err)) {
            return err;
        }
    }
    char buf[128];
    snprintf(buf, sizeof(buf), "TF 卡已索引 %d 首，目录 %s", count(), scanned_dir_.c_str());
    return std::string(buf);
}


