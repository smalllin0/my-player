#include "audio_library_internal.h"

#include <algorithm>
#include <cstring>
#include <dirent.h>

#include "my_audio_types.h"

namespace audio_lib {

    // 扩展名表由 my-audio-player 统一维护（SupportedAudioExts / IsSupportedAudioExt），
    // 本组件不再自持一份，避免与解码能力对不齐。


    namespace {

        /// @brief 判断 pos 处是否是全角/中文标点
        /// @note 如果是则通过 len 返回其 UTF-8 字节数
        ///     避免匹配时"周杰伦·晴天"匹配不到"周杰伦 晴天"
        bool IsUtf8Punctuation(const std::string& s, size_t pos, size_t& len)
        {
            // 中文标点与常见全角符号
            static const char* kPunct[] = { "，", "。", "！", "？", "、", "；", "：",
                                            "“", "”", "‘", "’", "（", "）",
                                            "《", "》", "【", "】", "「", "」", "『", "』",
                                            "·", "—", "…", "～", "　", "・",
                                            };
            for (const char* p : kPunct) {
                const size_t n = std::strlen(p);
                if (pos + n <= s.size() && s.compare(pos, n, p) == 0) {
                    len = n;
                    return true;
                }
            }
            return false;
        }

        /// @brief 获取去重的 UTF-8 字符集合
        /// @note 用于字形重合度兜底打分
        std::vector<std::string> CodepointsUnique(const std::string& s)
        {
            std::vector<std::string> out;
            for (size_t i = 0; i < s.size();) {
                const unsigned char c = static_cast<unsigned char>(s[i]);
                size_t n = (c >= 0xF0) ? 4 : (c >= 0xE0) ? 3 : (c >= 0xC0) ? 2 : 1;
                if (i + n > s.size()) n = 1;  // 截断的 UTF-8 序列按单字节处理
                std::string cp = s.substr(i, n);
                if (std::find(out.begin(), out.end(), cp) == out.end()) {
                    out.push_back(std::move(cp));
                }
                i += n;
            }
            return out;
        }

    }  // namespace

    /// @brief 判断文件名是否包含音频文件扩展名
    bool HasAudioExt(const std::string& name)
    {
        return IsSupportedAudioExt(name.c_str());
    }

    /// @brief 获取文件名的主干部分 -> /儿歌/小星星.mp3 -> 小星星
    std::string StemOf(const std::string& path)
    {
        const size_t slash = path.find_last_of('/');
        std::string  name  = (slash == std::string::npos) ? path : path.substr(slash + 1);
        const size_t dot   = name.find_last_of('.');
        if (dot != std::string::npos && dot > 0) {
            name = name.substr(0, dot);
        }
        return name;
    }

    /// @brief 取路径最后一段作为目录展示名
    /// @note "/sdcard/儿歌" -> "儿歌"；"/" -> "全部"
    std::string DirBaseName(const std::string& path)
    {
        if (path.empty() || path == "/") return "全部";
        // 去掉末尾多余斜杠，再取最后一段
        size_t end = path.size();
        while (end > 1 && path[end - 1] == '/') --end;
        const size_t slash = path.find_last_of('/', end - 1);
        return (slash == std::string::npos) ? path.substr(0, end)
                                            : path.substr(slash + 1, end - slash - 1);
    }

    /// @brief 拼接路径 -> /儿歌 + 小星星 -> /儿歌/小星星
    std::string JoinPath(const std::string& dir, const std::string& name)
    {
        if (dir.empty()) return name;
        if (dir.back() == '/') return dir + name;
        return dir + "/" + name;
    }

    /// @brief 获取目录下文件数量
    /// @note 跳过以 . 开头的文件（隐藏文件、本目录和上级目录）
    /// @note 用这个来校验缓存（所以一增一删就能让缓存出错，此时检查到应重建）
    size_t CountDirEntries(const std::string& dir)
    {
        DIR* d = opendir(dir.c_str());
        if (d == nullptr) return 0;
        size_t n = 0;
        while (struct dirent* ent = readdir(d)) {
            if (ent->d_name[0] == '.') continue;
            ++n;
        }
        closedir(d);
        return n;
    }

    /// @brief 将字符串转为小写
    std::string ToLowerAscii(const std::string& s)
    {
        std::string out = s;
        for (char& c : out) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        return out;
    }

    /// @brief 去掉文件的扩展名
    /// @note 只去列表中的音频扩展名
    std::string StripAudioExt(const std::string& s)
    {
        const size_t dot = s.find_last_of('.');
        if (dot == std::string::npos || dot == 0) return s;
        return IsSupportedAudioExt(s.substr(dot).c_str()) ? s.substr(0, dot) : s;
    }

    /// @brief 去掉字符串中指定字符串
    std::string RemoveAll(std::string s, const char* needle)
    {
        const size_t n = std::strlen(needle);
        if (n == 0) return s;
        size_t pos = 0;
        while ((pos = s.find(needle, pos)) != std::string::npos) {
            s.erase(pos, n);
        }
        return s;
    }

    /// @brief 匹配前归一化处理
    /// @note 去除符号、全改为小写，保留中文、数字
    std::string NormalizeForMatch(const std::string& s)
    {
        std::string out;
        out.reserve(s.size());
        for (size_t i = 0; i < s.size();) {
            const unsigned char c = static_cast<unsigned char>(s[i]);
            if (c < 0x80) {
                // ASCII：仅保留小写字母与数字，其余视作分隔/标点跳过
                if (c >= 'A' && c <= 'Z') {
                    out.push_back(static_cast<char>(c - 'A' + 'a'));
                } else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
                    out.push_back(static_cast<char>(c));
                }
                ++i;
                continue;
            }
            size_t skip = 0;
            if (IsUtf8Punctuation(s, i, skip)) {
                i += skip;
                continue;
            }
            out.push_back(s[i++]);  // 中文字符逐字节保留
        }
        return out;
    }

    /// @brief 匹配前切词工具
    /// @note 将字符串切分为多个词，用于模糊匹配
    /// "Jay Chou - 菊花台" -> ["jay", "chou", "菊花台"]
    std::vector<std::string> TokenizeForMatch(const std::string& s)
    {
        std::vector<std::string> tokens;
        std::string cur;
        auto flush = [&]() {
            std::string norm = NormalizeForMatch(cur);
            if (!norm.empty()) tokens.push_back(std::move(norm));
            cur.clear();
        };
        for (size_t i = 0; i < s.size();) {
            const unsigned char c = static_cast<unsigned char>(s[i]);
            if (c < 0x80) {
                if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
                    cur.push_back(static_cast<char>(c));
                } else {
                    flush();
                }
                ++i;
                continue;
            }
            size_t skip = 0;
            if (IsUtf8Punctuation(s, i, skip)) {
                flush();
                i += skip;
            } else {
                cur.push_back(s[i++]);
            }
        }
        flush();
        return tokens;
    }

    /// @brief 剥离歌曲编号
    /// @note 歌名开头最多3位数字，如 "01. 风吹过的夏天"，则返回 "风吹过的夏天"
    std::string StripTrackNo(const std::string& name)
    {
        size_t i = 0;
        while (i < name.size() && i < 3 && name[i] >= '0' && name[i] <= '9') ++i;
        if (i == 0 || i == name.size()) return name;  // 无序号，或纯数字歌名不误伤
        const unsigned char c = static_cast<unsigned char>(name[i]);
        const bool ascii_sep = c < 0x80 
                                && !((c >= 'a' && c <= 'z') 
                                        || (c >= 'A' && c <= 'Z') 
                                        || (c >= '0' && c <= '9'));
        size_t utf8_sep = 0;
        const bool has_utf8_sep = IsUtf8Punctuation(name, i, utf8_sep);
        if (!ascii_sep && !has_utf8_sep) return name;
        i += has_utf8_sep ? utf8_sep : 1;
        while (i < name.size() && (name[i] == ' ' || name[i] == '\t')) ++i;
        const std::string rest = name.substr(i);
        return rest.empty() ? name : rest;
    }

    /// @brief 路径归一化
    /// @note /sdcard/周杰伦/01 - 晴天.mp3 -> sdcard周杰伦晴天
    /// 让 “目录名 + 歌名” 作为一个连续串参与匹配，往往一个目录是一个类别
    std::string NormalizePathOf(const std::string& path)
    {
        const size_t slash = path.find_last_of('/');
        const std::string dir = (slash == std::string::npos) ? "" : path.substr(0, slash);
        return NormalizeForMatch(dir) + NormalizeForMatch(StripTrackNo(StemOf(path)));
    }

    /// @brief 给"搜索词 q"和"文件名 stem / 文件路径 path"的匹配程度打分，分越高说明越匹配。
    /// @note 完全相同       -> 1000
    /// @note 路径完全相同    -> 950
    /// @note stem 以 q 开头 -> 850 - 
    /// @note stem 中包含 q  -> 650 -
    /// @note path 以 q 开头 -> 450 - 
    /// @note path 中包含 q  -> 350 -
    int ScoreText(const std::string& stem, const std::string& path, const std::string& q)
    {
        if (q.empty()) return 0;
        if (stem == q) return 1000;
        if (path == q) return 950;
        if (stem.rfind(q, 0) == 0) {
            return 850 - static_cast<int>(std::min<size_t>(stem.size() - q.size(), 150));
        }
        if (stem.find(q) != std::string::npos) {
            return 650 - static_cast<int>(std::min<size_t>(stem.size() - q.size(), 150));
        }
        if (path.rfind(q, 0) == 0) {
            return 450 - static_cast<int>(std::min<size_t>(path.size() - q.size(), 100));
        }
        if (path.find(q) != std::string::npos) {
            return 350 - static_cast<int>(std::min<size_t>(path.size() - q.size(), 100));
        }
        return 0;
    }

    /// @brief 字形重合度兜底打分
    /// @note 只能在精确匹配全不命中时用 (300 - 420)
    int OverlapScore(const std::string& stem, const std::string& q)
    {
        const auto a = CodepointsUnique(stem);
        const auto b = CodepointsUnique(q);
        if (a.size() < 2 || b.size() < 2) return 0;
        size_t common = 0;
        for (const auto& cp : a) {
            if (std::find(b.begin(), b.end(), cp) != b.end()) ++common;
        }
        const double ratio = static_cast<double>(common) / std::max(a.size(), b.size());
        if (common < 2 || ratio < 0.6) return 0;
        // 300~420：低于前缀命中(850)，单命中时也足够可信
        return 300 + static_cast<int>(ratio * 120);
    }

    /// @brief 获取文件的一行数据
    /// @note 最大 1024 字节
    char* LineReader::Next()
    {
        if (fp_ == nullptr) return nullptr;
        while (true) {
            if (std::fgets(buf_.data(), static_cast<int>(buf_.size()), fp_) == nullptr) {
                return nullptr;
            }
            const size_t len = std::strlen(buf_.data());
            const bool has_nl = (len > 0 && buf_[len - 1] == '\n');
            if (!has_nl) {
                // 没有换行：文件末行 or 超长行被截断
                // -> 下一个字符：若非 EOF 则是超长行，整行丢弃。
                const int c = std::fgetc(fp_);
                if (c != EOF) {
                    int ch = c;
                    while (ch != EOF && ch != '\n') ch = std::fgetc(fp_);
                    continue;
                }
            }
            size_t n = len;
            while (n > 0 && (buf_[n - 1] == '\n' || buf_[n - 1] == '\r')) buf_[--n] = '\0';
            return buf_.data();
        }
    }

    /// @brief 将缓冲区数据写入文件
    bool BufferedWriter::Flush()
    {
        if (!ok || fp == nullptr) return false;
        if (!buf.empty()) {
            if (std::fwrite(buf.data(), 1, buf.size(), fp) != buf.size()) {
                ok = false;
                return false;
            }
            buf.clear();
        }
        return true;
    }

    /// @brief 将字符串追加到缓冲区
    /// @note 缓冲区大于 512 B时，自动调用 Flush() 写入文件
    bool BufferedWriter::Append(const std::string& s)
    {
        if (!ok) return false;
        buf += s;
        if (buf.size() >= 512) return Flush();  // 攒够 512 B 再写，减少 FATFS 写调用
        return true;
    }

    /// @brief 把一行文本原地按 Tab 键（\t）切成多段
    /// @param fields 每一段的指针
    /// @param max_fields 最大段数
    size_t SplitTabs(char* line, char* fields[], size_t max_fields)
    {
        size_t count = 0;
        char*  p     = line;
        while (count < max_fields) {
            fields[count++] = p;
            char* tab = std::strchr(p, '\t');
            if (tab == nullptr) break;
            *tab = '\0';  
            p = tab + 1;
        }
        return count;
    }

}  // namespace audio_lib
