#include "my_player.h"
#include <algorithm>
#include <cstring>
#include <dirent.h>
#include <functional>
#include <string>
#include <sys/stat.h>
#include <vector>
#include "audio_library_internal.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char* TAG = "AudioLibrary";

namespace {

    /// @brief 是否为需要跳过的隐藏项
    /// @note 缓存文件等
    bool IsHidden(const char* name)
    {
        return name[0] == '.';
    }

    /// @brief 是否为目录：优先用 d_type，DT_UNKNOWN 时用 stat 兜底（部分 FATFS 不填 d_type）
    bool IsDir(const std::string& path, const struct dirent* ent)
    {
        if (ent->d_type == DT_DIR) return true;
        if (ent->d_type == DT_REG) return false;
        if (ent->d_type == DT_UNKNOWN) {
            struct stat st{};
            return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
        }
        return false;
    }

    /// @brief 给重名分类生成消歧展示名："儿歌" 已存在 -> "儿歌(2)"
    std::string Disambiguate(const std::string& name, const std::vector<std::string>& used)
    {
        if (std::find(used.begin(), used.end(), name) == used.end()) return name;
        for (size_t k = 2; k < 100; ++k) {
            const std::string cand = name + "(" + std::to_string(k) + ")";
            if (std::find(used.begin(), used.end(), cand) == used.end()) return cand;
        }
        return name;
    }

}  // namespace



AudioLibrary::~AudioLibrary()
{
    for (int i = 0; i < 300 && scanning_.load(); ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}


/// @brief 添加一个目录进曲库
/// @note 不在此处扫描，需随后调用 StartScan() / Ensure()；重复路径返回 ESP_ERR_INVALID_ARG
esp_err_t AudioLibrary::AddRoot(const std::string& path)
{
    if (path.empty())   return ESP_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lock(mtx_);
    if (roots_.size() >= kMaxRoots) return ESP_ERR_NO_MEM;
    
    if (std::find(roots_.begin(), roots_.end(), path) != roots_.end()) {
        return ESP_ERR_INVALID_ARG;
    }
    roots_.push_back(path);
    ready_ = false;  // 索引已过期，需重新 Ensure/StartScan
    return ESP_OK;
}

/// @brief 移除根目录及其索引条目
bool AudioLibrary::RemoveRoot(const std::string& path)
{
    std::lock_guard<std::mutex> lock(mtx_);
    const auto it = std::find(roots_.begin(), roots_.end(), path);
    if (it == roots_.end()) return false;
    roots_.erase(it);
    ready_ = false;
    return true;
}

/// @brief 获取曲库中的所有目录
std::vector<std::string> AudioLibrary::Roots() const
{
    std::lock_guard<std::mutex> lock(mtx_);
    return roots_;
}

/// @brief 判断文件是否为音频文件
/// @note 仅支持的音频格式 
bool AudioLibrary::IsAudioFile(const std::string& path)
{
    return audio_lib::HasAudioExt(path);
}

/// @brief 获取支持的音频文件的扩展名
/// @note 全小写，以 nullptr 结尾；表由 my-audio-player 提供
const char* const* AudioLibrary::AudioExtensions()
{
    return SupportedAudioExts();
}

/// @brief 后台异步扫描所有根目录（独立任务，不阻塞调用线程）
/// @note 扫描期间 Ready() 为 false；完成后自动置位
esp_err_t AudioLibrary::StartScan()
{
    if (scanning_.exchange(true)) return ESP_OK;  // 已在扫描，去重
    TaskHandle_t h = nullptr;
    if (pdPASS != xTaskCreate(ScanTaskEntry, 
                                "audio_lib_scan",
                                CONFIG_MY_PLAYER_LIBRARY_SCAN_STACK, 
                                this,
                                CONFIG_MY_PLAYER_LIBRARY_SCAN_PRIORITY, 
                                &h)) 
    {
        scanning_ = false;
        ESP_LOGE(TAG, "创建扫描任务失败");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void AudioLibrary::ScanTaskEntry(void* arg)
{
    auto* self = static_cast<AudioLibrary*>(arg);
    {
        std::lock_guard<std::mutex> lock(self->mtx_);
        self->ScanWithUnlock();
    }
    self->scanning_.store(false);  // 析构据此判断任务已收尾
    vTaskDelete(nullptr);
}

/// @brief 同步确保索引可用：有有效缓存则加载，否则同步扫描
/// @return true 表示索引就绪
bool AudioLibrary::Ensure()
{
    if (ready_.load()) return true;
    std::lock_guard<std::mutex> lock(mtx_);
    if (ready_.load()) return true;
    ScanWithUnlock();
    return ready_.load();
}

/// @brief 递归扫描 + 流式写缓存
void AudioLibrary::ScanWithUnlock()
{
    ready_ = false;
    // 缓存头（magic/root/stamp/上限）全部有效即可，无需读正文加载进内存
    if (audio_lib::ValidateCache(roots_)) {
        ready_ = true;
        return;
    }

    std::vector<std::string> used_names;   // 跨全部根，保证分类展示名唯一
    size_t total_cats = 0, total_songs = 0;  // 跨全部根的全局上限计数

    for (const auto& root : roots_) {
        const std::string cache_path =
            (AudioLibrary::kCacheName != nullptr && AudioLibrary::kCacheName[0] != '\0')
                ? audio_lib::CachePath(root) : std::string();
        audio_lib::CacheWriter writer(root, cache_path);
        int next_local_cat = 0;   // 本根内局部类别下标（从 0 开始）

        // 递归扫描函数：depth 从 0 起，超过 kMaxDepth 不再深入；
        // 先处理当前目录的直接文件，再递归子目录（广度优先收集子目录以控制栈深）。
        std::function<void(const std::string&, size_t)> scan_dir =
            [&](const std::string& dir, size_t depth) {
                if (depth > kMaxDepth) return;
                if (total_cats >= kMaxCategories || total_songs >= kMaxFiles) return;

                DIR* dp = opendir(dir.c_str());
                if (dp == nullptr) {
                    ESP_LOGW(TAG, "无法打开目录：%s", dir.c_str());
                    return;
                }
                std::vector<std::string> subdirs;
                int  cat_idx = -1;   // 本目录对应的局部类别下标，首次遇到音频文件时分配
                size_t count = 0;    // 本目录直属的音频文件数
                std::string disp;    // 本目录的消歧展示名

                while (struct dirent* ent = readdir(dp)) {
                    // 跳过缓存与隐藏目录
                    if (IsHidden(ent->d_name)) continue;

                    const std::string full = audio_lib::JoinPath(dir, ent->d_name);

                    // 保存子目录
                    if (IsDir(full, ent)) {
                        subdirs.push_back(full);
                        continue;
                    }
                    // 路过非音频文件
                    if (!audio_lib::HasAudioExt(ent->d_name)) continue;
                    if (total_songs >= kMaxFiles) break;
                    if (cat_idx < 0) {
                        if (total_cats >= kMaxCategories) break;
                        cat_idx = next_local_cat++;
                        disp = Disambiguate(audio_lib::DirBaseName(dir), used_names);
                        used_names.push_back(disp);
                        ++total_cats;
                    }
                    writer.WriteSong(cat_idx, full);
                    ++total_songs;
                    ++count;
                }
                closedir(dp);

                // 类别行在目录扫完后写，此时直属曲目数 count 已知
                if (cat_idx >= 0) {
                    writer.WriteCategory(cat_idx, disp, dir, count);
                }
                // 子目录处理
                for (const auto& sub : subdirs) {
                    if (total_songs >= kMaxFiles || total_cats >= kMaxCategories) break;
                    scan_dir(sub, depth + 1);
                }
            };

        scan_dir(root, 0);
        // 缓存写失败不影响本次结果，仅下次开机重扫
        if (!writer.Finish()) {
            ESP_LOGW(TAG, "缓存写失败：%s", cache_path.c_str());
        }
    }

    ready_ = true;
    ESP_LOGI(TAG, "扫描完成：%u 个分类，%u 首曲目（流式写缓存）",
             static_cast<unsigned>(total_cats),
             static_cast<unsigned>(total_songs));
}
