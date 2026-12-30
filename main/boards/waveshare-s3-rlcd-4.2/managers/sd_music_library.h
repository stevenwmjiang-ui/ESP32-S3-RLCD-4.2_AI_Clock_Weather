#ifndef __SD_MUSIC_LIBRARY_H__
#define __SD_MUSIC_LIBRARY_H__

#include <stdint.h>
#include <string>
#include <vector>

// SD 卡本地曲库（单例）
//
// 目录约定（按顺序尝试，先有 mp3 的目录生效）：
//   /sdcard/music      推荐
//   /sdcard            兜底（直接把 mp3 丢在根目录也能用）
//
// 文件名约定（只用于解析歌手/歌名，解析不出来就整个当歌名）：
//   歌手 - 歌名.mp3
//   01 - 歌手 - 歌名.mp3      开头纯数字轨号会被丢掉
//   歌名.mp3
//
// 同名 .lrc 不在这里存字段，需要时由路径替换扩展名现算，省内存。
//
// 内存注意：空闲 SRAM 只有 60 多 KB，std::string 走内部 RAM，
// 所以曲目数上限压到 100，且不保存冗余字段。
struct SdTrack {
    std::string path;     // /sdcard/music/周杰伦 - 晴天.mp3
    std::string title;    // 晴天
    std::string artist;   // 周杰伦
};

class SdMusicLibrary {
public:
    static SdMusicLibrary& getInstance();

    // 重新扫描。返回 false 表示卡没插/挂载失败，err 里给出人可读原因。
    bool rescan(std::string& err);

    const std::vector<SdTrack>& tracks() const { return tracks_; }
    int count() const { return static_cast<int>(tracks_.size()); }
    const std::string& scannedDir() const { return scanned_dir_; }

    // 关键词匹配（大小写不敏感，歌手/歌名/文件名任一子串命中即可）。
    // keyword 为空返回全部；limit<=0 表示不限制。
    std::vector<SdTrack> search(const std::string& keyword, int limit = 8) const;

    // 给 MCP 工具用的一行状态描述
    std::string statusText();

    // 由 mp3 路径推同名 .lrc 路径（文件存在才返回非空）
    static std::string LrcPathFor(const std::string& mp3_path);

    static constexpr int kMaxTracks = 100;

private:
    SdMusicLibrary() = default;
    std::vector<SdTrack> tracks_;
    std::string scanned_dir_;
    uint32_t scan_tick_ms_ = 0;
};

#endif
