#ifndef AUDIO_LIBRARY_INTERNAL_H
#define AUDIO_LIBRARY_INTERNAL_H


#include <cstddef>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

/// @brief 播放组件共享工具函数
namespace audio_lib {

    std::string CachePath(const std::string& root);
    bool OpenCacheForRead(const std::string& root, FILE** out_fp);
    bool ValidateCache(const std::vector<std::string>& roots);
    bool ForEachCategory(const std::vector<std::string>& roots,
                         const std::function<bool(const std::string& path,
                                                  const std::string& name, size_t songs)>& cb);
    bool ForEachSong(const std::vector<std::string>& roots, const std::function<bool(const std::string& path)>& cb);

    bool HasAudioExt(const std::string& name);
    std::string StemOf(const std::string& path);
    std::string DirBaseName(const std::string& path);
    std::string JoinPath(const std::string& dir, const std::string& name);
    size_t CountDirEntries(const std::string& dir);
    std::string ToLowerAscii(const std::string& s);
    std::string StripAudioExt(const std::string& s);
    std::string RemoveAll(std::string s, const char* needle);
    std::string NormalizeForMatch(const std::string& s);
    std::vector<std::string> TokenizeForMatch(const std::string& s);
    std::string StripTrackNo(const std::string& name);
    std::string NormalizePathOf(const std::string& path);
    int ScoreText(const std::string& stem_norm, const std::string& path_norm, const std::string& q_norm);
    int OverlapScore(const std::string& stem_norm, const std::string& q_norm);


    constexpr size_t kLineBufSize = 1024;

    /// @brief 按行读取文本文件
    /// @note 自动去 \r\n，超长行整行丢弃
    class LineReader {
    public:
        explicit LineReader(FILE* fp) : fp_(fp), buf_(kLineBufSize) {}

        /// @brief 取下一行；到文件末尾或出错返回 nullptr
        char* Next();

    private:
        FILE*             fp_;
        std::vector<char> buf_;
    };

    /// @brief 小缓冲写入器
    /// @note 多行合并到 512 B 再写入
    struct BufferedWriter {
        FILE*       fp{nullptr};
        std::string buf;
        bool        ok{true};

        bool Flush();
        bool Append(const std::string& s);
    };

    size_t SplitTabs(char* line, char* fields[], size_t max_fields);

    /// @brief 逐行流式 TSV 缓存写入
    class CacheWriter {
    public:
        CacheWriter(const std::string& root, const std::string& path);
        ~CacheWriter();
        CacheWriter(const CacheWriter&)            = delete;
        CacheWriter& operator=(const CacheWriter&) = delete;

        bool ok() const { return fp_ != nullptr && ok_; }
        bool WriteCategory(int local_idx, const std::string& name, const std::string& path, size_t songs);
        bool WriteSong(int cat_local, const std::string& path);
        /// @brief 回填头行计数、刷盘并关闭；返回是否全部成功
        bool Finish();

    private:
        std::string    root_;           // 根目录
        size_t         stamp_{0};       // 目录下的项数
        FILE*          fp_{nullptr};    // 缓存文件句柄
        BufferedWriter writer_{};       // 写入优化器实例
        size_t         n_cats_{0};      // C 类别行数
        size_t         n_songs_{0};     // F 曲目行数
        bool           ok_{false};      // 缓存健康标志
    };

}  // namespace audio_lib

#endif  // AUDIO_LIBRARY_INTERNAL_H
