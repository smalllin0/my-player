#include "my_player.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "audio_library_internal.h"
#include "esp_log.h"

static const char* TAG = "AudioLibrary";

namespace {

    
    constexpr const char* kMagic = "MLIB1"; // 缓存文件头：magic(含版本) + 根路径 + 根目录子项数(stamp) + 类别数 + 曲目数 = 5 字段
    constexpr size_t kMaxFields = 6;        // 单行字段数上限：头行 5 字段，类别行 5 字段，曲目行 3 字段

    /// @brief 校验头行字段：magic / root / stamp / 上限；成功返回 true
    bool ValidHeader(char* head, const std::string& root)
    {
        if (head == nullptr) return false;

        char* fields[kMaxFields] = {};
        if (audio_lib::SplitTabs(head, fields, kMaxFields) < 5 
            || std::strcmp(fields[0], kMagic) != 0 
            || fields[1] != root 
            || static_cast<size_t>(std::strtoul(fields[2], nullptr, 10)) != audio_lib::CountDirEntries(root)) 
        {
            return false;
        }
        const size_t n_cats  = static_cast<size_t>(std::strtoul(fields[3], nullptr, 10));
        const size_t n_songs = static_cast<size_t>(std::strtoul(fields[4], nullptr, 10));
        return n_cats <= AudioLibrary::kMaxCategories &&
               n_songs <= AudioLibrary::kMaxFiles;
    }

}  // namespace

namespace audio_lib {

    /// @brief 生成指定根目录下的缓存文件路径（去掉根末尾的 '/'）
    std::string CachePath(const std::string& root)
    {
        std::string r = root;
        while (r.size() > 1 && r.back() == '/') r.pop_back();
        return audio_lib::JoinPath(r, AudioLibrary::kCacheName);
    }

    ///  会校验缓存文件头，使用时fp指向类别行开始
    /// @brief 打开某根缓存并校验头行（magic/root/stamp/上限）；
    /// @note  成功返回 true 且 *out_fp 指向已读过头行的文件，失败关闭并返回 false
    bool OpenCacheForRead(const std::string& root, FILE** out_fp)
    {
        *out_fp = nullptr;
        if (AudioLibrary::kCacheName == nullptr || AudioLibrary::kCacheName[0] == '\0') {
            return false;
        }
        FILE* fp = std::fopen(CachePath(root).c_str(), "rb");
        if (fp == nullptr) return false;

        LineReader reader(fp);
        if (!ValidHeader(reader.Next(), root)) {
            std::fclose(fp);
            return false;
        }
        *out_fp = fp;   
        return true;
    }

    /// @brief 校验所有根缓存头是否有效（不读正文）；供 Ensure/StartScan 判定是否重扫
    bool ValidateCache(const std::vector<std::string>& roots)
    {
        if (AudioLibrary::kCacheName == nullptr || AudioLibrary::kCacheName[0] == '\0' || roots.empty()) {
            return false;
        }
        for (const auto& root : roots) {
            FILE* fp = nullptr;
            if (!OpenCacheForRead(root, &fp)) return false;
            std::fclose(fp);
        }
        return true;
    }

    /// @brief 流式遍历所有根缓存的类别行；回调 (path->路径, name->展示名, songs)，返回 false 提前结束
    /// @return 所有根缓存均有效返回 true；任一根失效返回 false
    bool ForEachCategory(const std::vector<std::string>& roots,
                         const std::function<bool(const std::string& path, const std::string& name, size_t songs)>& cb)
    {
        if (AudioLibrary::kCacheName == nullptr 
            || AudioLibrary::kCacheName[0] == '\0' 
            || roots.empty()) 
        {
            return false;
        }

        for (const auto& root : roots) {
            FILE* fp = nullptr;
            if (!OpenCacheForRead(root, &fp)) return false;
            LineReader reader(fp);
            char* fields[kMaxFields] = {};
            bool stop = false;
            while (char* line = reader.Next()) {
                if (audio_lib::SplitTabs(line, fields, kMaxFields) < 5 ||
                    std::strcmp(fields[0], "C") != 0) {
                    continue;
                }
                const size_t songs = static_cast<size_t>(std::strtoul(fields[4], nullptr, 10));

                // 返回false时停止遍历
                if (!cb(fields[3], fields[2], songs)) { stop = true; break; }
            }
            std::fclose(fp);
            if (stop) return true;
        }
        return true;
    }

    /// @brief 流式遍历所有根缓存的曲目行；回调 (path：音频文件绝对路径)，返回 false 提前结束
    /// @return 所有根缓存均有效返回 true；任一根失效返回 false
    bool ForEachSong(const std::vector<std::string>& roots, const std::function<bool(const std::string& path)>& cb)
    {
        if (AudioLibrary::kCacheName == nullptr || AudioLibrary::kCacheName[0] == '\0' || roots.empty()) {
            return false;
        }

        for (const auto& root : roots) {
            FILE* fp = nullptr;
            if (!OpenCacheForRead(root, &fp)) return false;
            LineReader reader(fp);
            char* fields[kMaxFields] = {};
            bool stop = false;
            while (char* line = reader.Next()) {
                if (audio_lib::SplitTabs(line, fields, kMaxFields) < 3 ||
                    std::strcmp(fields[0], "F") != 0) {
                    continue;
                }
                if (fields[2][0] == '\0') continue;
                if (!cb(fields[2])) { stop = true; break; }
            }
            std::fclose(fp);
            if (stop) return true;
        }
        return true;
    }

    /// @brief 构造函数
    /// @note 先写一部分头 
    CacheWriter::CacheWriter(const std::string& root, const std::string& path)
        : root_(root)
    {
        if (path.empty()) return;                 // 缓存关闭

        fp_ = std::fopen(path.c_str(), "wb");
        if (fp_ == nullptr) {
            ESP_LOGW(TAG, "无法写缓存文件：%s", path.c_str());
            return;
        }
        stamp_ = audio_lib::CountDirEntries(root);
        writer_.fp = fp_;
        // 定宽 10 位占位，保证回填头行时长度不变、不覆盖后续行
        if (std::fprintf(fp_, "%s\t%s\t%zu\t%010zu\t%010zu\n",
                                kMagic, root_.c_str(), stamp_, 0u, 0u) < 0) 
        {
            ok_ = false;
            std::fclose(fp_);
            fp_ = nullptr;
            return;
        }
        ok_ = true;
    }

    CacheWriter::~CacheWriter()
    {
        if (fp_ != nullptr) std::fclose(fp_);
    }

    /// @brief 写 C 类别缓存行
    bool CacheWriter::WriteCategory(int local_idx, const std::string& name, const std::string& path, size_t songs)
    {
        if (!ok()) return false;
        const bool good = writer_.Append("C\t" + std::to_string(local_idx) + "\t" + name +
                                         "\t" + path + "\t" + std::to_string(songs) + "\n");
        if (good) ++n_cats_;
        else ok_ = false;
        return good;
    }

    /// @brief 写 F 歌曲元信息缓存行
    bool CacheWriter::WriteSong(int cat_local, const std::string& path)
    {
        if (!ok()) return false;
        const bool good = writer_.Append("F\t" + std::to_string(cat_local) + "\t" + path + "\n");
        if (good) ++n_songs_;
        else ok_ = false;
        return good;
    }

    /// @brief 完成写入
    bool CacheWriter::Finish()
    {
        if (fp_ == nullptr) return false;
        if (!writer_.Flush()) ok_ = false;
        if (ok_) {
            // 覆写定宽头行：长度与占位头一致，不会破坏后面的 C/F 行
            if (std::fseek(fp_, 0, SEEK_SET) != 0 ||
                std::fprintf(fp_, "%s\t%s\t%zu\t%010zu\t%010zu\n",
                                    kMagic, root_.c_str(), stamp_, n_cats_, n_songs_) < 0) {
                ok_ = false;
            }
        }
        if (std::fclose(fp_) != 0) ok_ = false;
        fp_ = nullptr;
        return ok_;
    }

}  // namespace audio_lib
