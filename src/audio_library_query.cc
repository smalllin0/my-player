#include "my_player.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "audio_library_internal.h"
#include "esp_random.h"

namespace {

    /// @brief 路径去尾斜杠，便于前缀比较
    std::string TrimTrailingSlash(std::string p)
    {
        while (p.size() > 1 && p.back() == '/') p.pop_back();
        return p;
    }

    /// @brief 判断 path 是否位于 base 目录之下（含 base 本身）
    bool IsUnder(const std::string& path, const std::string& base)
    {
        if (path == base) return true;
        return path.size() > base.size() 
                && path.compare(0, base.size(), base) == 0 
                && path[base.size()] == '/';
    }

}  // namespace

/// @brief 获取所有分类元数据
std::vector<AudioLibrary::Category> AudioLibrary::Categories() const
{
    std::lock_guard<std::mutex> lock(mtx_);
    std::vector<Category> out;
    audio_lib::ForEachCategory(roots_, [&](const std::string& path, const std::string& name, size_t songs) 
                                            {
                                                if (out.size() < kMaxCategories) out.push_back({name, path, songs});
                                                return true;
                                            }
                            );
    return out;
}

/// @brief 随机选择一个分类元数据
bool AudioLibrary::PickRandomCategory(Category* out) const
{
    std::lock_guard<std::mutex> lock(mtx_);

    size_t seen = 0;
    Category picked;
    audio_lib::ForEachCategory(roots_, [&](const std::string& path, const std::string& name, size_t songs) {
                                            ++seen;
                                            if (static_cast<size_t>(esp_random()) % seen == 0) {
                                                picked = {name, path, songs};
                                            }
                                            return true;
                                        }
                                );
    if (seen == 0) return false;
    if (out != nullptr) *out = std::move(picked);
    return true;
}

/// @brief 根据分类标识获取分类下所有的音频文件
/// @note  匹配分类的优先级：路径全等 > 展示名全等 > 展示名包含（大小写不敏感）
/// @return 未找到时返回空列表；返回值为音频文件绝对路径
std::vector<std::string> AudioLibrary::FilesOf(const std::string& category_path, size_t limit) const
{
    std::vector<std::string> out;
    if (category_path.empty() || limit == 0) return out;

    std::lock_guard<std::mutex> lock(mtx_);
    const std::string want = audio_lib::ToLowerAscii(TrimTrailingSlash(category_path));

    // 第一遍流式读类别行，按优先级选出最佳命中分类的目录路径
    std::string base;
    int best = 0;   // 1=名称包含, 2=名称全等, 3=路径全等
    audio_lib::ForEachCategory(roots_, [&](const std::string& path, const std::string& name, size_t /*songs*/) {
                                            const std::string low_name = audio_lib::ToLowerAscii(name);
                                            const std::string low_path = audio_lib::ToLowerAscii(TrimTrailingSlash(path));
                                            if (low_path == want) {
                                                base = TrimTrailingSlash(path); best = 3; return false;   // 最高优先级，提前停
                                            }
                                            if (best < 2 && low_name == want) {
                                                base = TrimTrailingSlash(path); best = 2;
                                            } else if (best < 1 && low_name.find(want) != std::string::npos) {
                                                base = TrimTrailingSlash(path); best = 1;
                                            }
                                            return true;
                                        }
                                );
    if (best == 0) return out;      // 未找到，返回空列表

    // 第二遍流式读曲目行，收该分类目录及其子目录下的曲目（含子目录是「目录即分类」约定）
    audio_lib::ForEachSong(roots_, [&](const std::string& path) {
                                        if (IsUnder(path, base)) out.push_back(path);
                                        return out.size() < limit;   // 凑够 limit 即提前停
                                    }
                            );
    return out;
}

// 整库模糊搜索：分数降序、歌名长度升序、路径升序，只保留前 limit 个

/// @brief 整库模糊搜索
/// @note  分数降序、歌名长度升序、路径升序，只保留前 limit 个
std::vector<AudioLibrary::Match> AudioLibrary::Search(const std::string& keyword, size_t limit, size_t* total_matches) const
{
    std::vector<Match> out;
    if (total_matches != nullptr) *total_matches = 0;
    const std::string query  = audio_lib::StripAudioExt(keyword);
    // 关键字归一化
    const std::string q_norm = audio_lib::NormalizeForMatch(query);
    if (q_norm.empty() || limit == 0) return out;

    // "周杰伦的晴天" 相对 "周杰伦/晴天.mp3"：去掉"的"再试一次
    const std::string q_nodel = audio_lib::RemoveAll(q_norm, "的");
    const auto tokens = audio_lib::TokenizeForMatch(query);

    // 匹配结构
    struct Hit {
        int         score;      // 分数
        size_t      stem_len;   // 歌名长度
        std::string name;
        std::string path;

        bool operator>(const Hit& other) const {
            if (score != other.score) return score > other.score;
            if (stem_len != other.stem_len) return stem_len < other.stem_len;
            return path < other.path;
        }
        bool operator<=(const Hit& other) const { return !(*this > other); }
    };


    std::vector<Hit> top;
    top.reserve(std::min<size_t>(limit, 32));
    size_t matched = 0;

    std::lock_guard<std::mutex> lock(mtx_);
    audio_lib::ForEachSong(roots_, [&](const std::string& path) {

        // 歌名归一化
        const std::string stem_norm = audio_lib::NormalizeForMatch(audio_lib::StripTrackNo(audio_lib::StemOf(path)));
        if (stem_norm.empty()) return true;

        // 路径归一化
        const std::string path_norm = audio_lib::NormalizePathOf(path);

        // 1. 第一次匹配
        int score = audio_lib::ScoreText(stem_norm, path_norm, q_norm);

        // 2. 第二次加强匹配：去除不重要的连接词——"的"
        if (!q_nodel.empty() && q_nodel != q_norm) {
            const int alt = audio_lib::ScoreText(stem_norm, path_norm, q_nodel);
            if (alt > 0) score = std::max(score, alt - 20);
        }
        // 3. 尝试进行第三次匹配：多关键词（"周杰伦 晴天"）不连续命中时，要求所有词都出现在同一路径里
        if (score == 0 && tokens.size() >= 2) {
            bool all_stem = true;
            bool all_path = true;
            for (const auto& tok : tokens) {
                if (stem_norm.find(tok) == std::string::npos) all_stem = false;
                if (path_norm.find(tok) == std::string::npos) all_path = false;
            }
            if (all_stem)       score = 500;
            else if (all_path)  score = 320;
        }
        // 4. 第4次匹配：字形重合度（"安眠曲" vs "安眠奏"）
        if (score == 0) score = audio_lib::OverlapScore(stem_norm, q_norm);
        if (score <= 0) return true;

        ++matched;
        Hit cand{score, stem_norm.size(), audio_lib::StemOf(path), path};
        if (top.size() < limit || (cand > top.back())) {
            auto pos = top.begin();
            while (pos != top.end() && (cand <= *pos)) ++pos;
            top.insert(pos, std::move(cand));
            if (top.size() > limit) top.pop_back();
        }
        return true;
    });

    if (total_matches != nullptr) *total_matches = matched;
    out.reserve(top.size());
    for (auto& h : top) out.push_back({h.score, std::move(h.name), std::move(h.path)});
    return out;
}

/// @brief 按目录顺序返回曲目；limit=0 不限制数量，total_songs 始终统计全库真实总数
std::vector<AudioLibrary::Match> AudioLibrary::AllSongs(size_t* total_songs, size_t limit) const
{
    std::vector<Match> out;
    if (total_songs != nullptr) *total_songs = 0;
    std::lock_guard<std::mutex> lock(mtx_);
    size_t total = 0;
    audio_lib::ForEachSong(roots_, [&](const std::string& path) {
        ++total;
        if (limit == 0 || out.size() < limit) out.push_back({0, audio_lib::StemOf(path), path});
        return true;   // 需统计真实总数，不能提前停
    });
    if (total_songs != nullptr) *total_songs = total;
    return out;
}

/// @brief 流式遍历全库曲目路径；不构建列表，回调直接拿缓存行里的 char*
bool AudioLibrary::ForEachSongPath(const std::function<bool(const char* path)>& cb) const
{
    if (!cb) return false;
    std::lock_guard<std::mutex> lock(mtx_);
    return audio_lib::ForEachSong(roots_, cb);
}

/// @brief 从全库中随机获取 count 个歌曲
std::vector<std::string> AudioLibrary::RandomSongs(size_t count) const
{
    if (count == 0) count = esp_random() % (kMaxFiles - 1) + 1;
    std::vector<std::string> out;

    std::lock_guard<std::mutex> lock(mtx_);
    size_t seen = 0;
    audio_lib::ForEachSong(roots_, [&](const std::string& path) {
        ++seen;
        if (out.size() < count) {
            out.push_back(path);
        } else {
            const size_t j = static_cast<size_t>(esp_random()) % seen;
            if (j < count) out[j] = path;
        }
        return true;
    });
    return out;
}
