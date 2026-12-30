#ifndef __SD_MUSIC_LIBRARY_H__
#define __SD_MUSIC_LIBRARY_H__

#include <stdint.h>
#include <string>
#include <vector>

// SD 卡本地曲库（单例）
//
// 目录约定（按顺序尝试，先有 mp3 的目录生效，**不递归子目录**）：
//   /sdcard/music  →  /sdcard/Music  →  /sdcard/MUSIC  →  /sdcard
//
// 文件名约定（只用于解析歌手/歌名，解析不出来就整个当歌名）：
//   歌手 - 歌名.mp3
//   01 - 歌手 - 歌名.mp3      开头纯数字轨号会被丢掉
//   歌名.mp3
//
// ── 为什么用定长字符数组而不是 std::string ──
// CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=2048 会把小于 2KB 的分配优先落到内部 RAM，
// 而 std::string 的每个缓冲都只有几十字节 → 整张曲库会吃光了本就只有 60KB 上下的
// 空闲 SRAM（播放音乐时曾掉到 22KB）。改成定长结构后整张表是**一次大分配**
// （>2KB 会走 PSRAM），8MB PSRAM 里占几百 KB 毫无压力，
// 索引上限因此从 100 首提到 1000 首。
//
// 相应地，search() 返回**下标**而不是拷贝 SdTrack（320B × N 的拷贝不可接受）。
struct SdTrack {
    char path[192];      // /sdcard/music/歌手 - 歌名.mp3（含目录前缀，UTF-8）
    char title[64];      // 歌名
    char artist[64];     // 歌手（解析不出则为空串）
};

class SdMusicLibrary {
public:
    static SdMusicLibrary& getInstance();

    ~SdMusicLibrary();

    // 重新扫描。返回 false 表示卡没插/挂载失败/没有 mp3，err 里给出人可读原因。
    bool rescan(std::string& err);

    int count() const { return count_; }
    // index 必须来自 search() 或 [0, count())
    const SdTrack& at(int index) const { return tracks_[index]; }
    const std::string& scannedDir() const { return scanned_dir_; }

    // 关键词匹配（大小写不敏感，歌手/歌名/文件名任一子串命中即可）。
    // keyword 为空表示全部；limit<=0 表示不限制。结果按下标写入 out。
    void search(const std::string& keyword, int limit, std::vector<uint16_t>& out) const;

    // 给 MCP 工具用的一行状态描述（曲库为空时会自动尝试扫描一次）
    std::string statusText();

    // 由 mp3 路径推同名 .lrc 路径（文件存在才返回非空）
    static std::string LrcPathFor(const std::string& mp3_path);

    static constexpr int kMaxTracks = 1000;

private:
    SdMusicLibrary() = default;
    SdMusicLibrary(const SdMusicLibrary&) = delete;
    SdMusicLibrary& operator=(const SdMusicLibrary&) = delete;

    // 惰性分配的一整块 PSRAM 池（首次 rescan 时才申请，没插卡不占内存）
    bool ensurePool();

    SdTrack* tracks_ = nullptr;
    int count_ = 0;
    std::string scanned_dir_;
};

#endif
