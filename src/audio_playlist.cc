#include "my_player.h"

#include <algorithm>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char* TAG = "AudioPlaylist";

namespace {

    constexpr int         kPolicyStack = 4096;             // 策略任务栈（仅轮询，不跑解码）
    constexpr UBaseType_t kPriority    = 4;                // 与播放任务同优先级即可
    constexpr int         kWaitExitMs  = 3000;             // 等策略任务退出的上限
    constexpr TickType_t  kPolicyTick  = pdMS_TO_TICKS(50); // 策略轮询周期（HZ=100 下至少 1 tick）
    static_assert(kPolicyTick >= 1, "configTICK_RATE_HZ too low for AudioPlaylist policy loop");

    /// @brief 由 Mode 推导「是否循环 / 是否洗牌」
    void ModeFlags(AudioPlaylist::Mode mode, bool& loop, bool& shuffle)
    {
        loop    = (mode == AudioPlaylist::Mode::kLoop 
                    || mode == AudioPlaylist::Mode::kShuffle 
                    || mode == AudioPlaylist::Mode::kRepeatOne);
                    
        shuffle = (mode == AudioPlaylist::Mode::kShuffle);
    }

}  // namespace

AudioPlaylist::AudioPlaylist(MyPlayer& player) 
    : player_(player) 
{}

AudioPlaylist::~AudioPlaylist()
{
    Stop();
}

/// @brief 设置播放控制回调
/// @note fn 返回 true 时可出声音，false 让路
/// 默认放行
void AudioPlaylist::SetPlaybackGate(std::function<bool()> gate)
{
    std::lock_guard<std::mutex> lock(queue_mutex_);
    playback_gate_ = std::move(gate);
}

/// @brief 保持输出活跃回调
/// @param 防止进入底功耗关闭
void AudioPlaylist::SetOutputKeepAlive(std::function<void()> fn)
{
    std::lock_guard<std::mutex> lock(queue_mutex_);
    output_keep_alive_ = std::move(fn);
}

/// @brief 设置开播前回调
void AudioPlaylist::SetOnPlaybackStart(std::function<void()> fn)
{
    std::lock_guard<std::mutex> lock(queue_mutex_);
    on_playback_start_ = std::move(fn);
}

// ------------------------------------------------------------
// 播放入口：全部汇流到 PlayFiles 设置队列并（按需）启动策略任务
// ------------------------------------------------------------

/// @brief 播放指定文件
/// @note 替换当前播放队列，只放一首
bool AudioPlaylist::PlayPath(const std::string& path)
{
    return PlayFiles({path}, Mode::kSequential, false);
}

/// @brief 播放一组队列
/// @note append 为 true 时追加，否则替换当前队列 
bool AudioPlaylist::PlayFiles(std::vector<std::string> files, Mode mode, bool append)
{
    if (files.empty()) return false;
    // session_mutex_ 串行化整个「重置/追加/启任务」过程
    std::lock_guard<std::mutex> session_lock(session_mutex_);

    if (!append) ResetSession();  // 替换队列 -> 停旧会话

    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (!playing_.load()) {
            queue_.clear();
            queue_index_ = 0;
        }
        queue_.insert(queue_.end(), files.begin(), files.end());
        ModeFlags(mode, loop_, shuffle_);
        mode_.store(static_cast<uint8_t>(mode));
    }

    if (playing_.load()) {
        ESP_LOGI(TAG, "已追加 %u 首到播放队列", static_cast<unsigned>(files.size()));
        return true;  
    }

    stop_req_.store(false);
    paused_.store(false);
    user_pause_.store(false);
    playing_.store(true);

    TaskHandle_t h = nullptr;
    if (xTaskCreate(PolicyTaskEntry, "audio_plist", kPolicyStack, this, kPriority, &h) != pdPASS) {
        ESP_LOGE(TAG, "创建策略任务失败");
        playing_.store(false);
        std::lock_guard<std::mutex> lock(queue_mutex_);
        queue_.clear();
        queue_index_ = 0;
        current_.clear();
        return false;
    }
    task_.store(h);
    ESP_LOGI(TAG, "开始播放，队列共 %u 首", static_cast<unsigned>(files.size()));
    return true;
}

/// @brief 播放一个分类
bool AudioPlaylist::PlayCategory(const AudioLibrary& lib, const std::string& category_path, Mode mode)
{
    return PlayFiles(lib.FilesOf(category_path, AudioLibrary::kMaxFiles), mode, false);
}

/// @brief 播放整个曲库
bool AudioPlaylist::PlayLibrary(const AudioLibrary& lib, Mode mode)
{
    // limit=0 不限制数量，直接取整库
    const auto songs = lib.AllSongs();
    std::vector<std::string> paths;
    paths.reserve(songs.size());
    for (const auto& m : songs) paths.push_back(m.path);
    return PlayFiles(std::move(paths), mode, false);
}

/// @brief 随机播放指定数量的歌曲
/// @note 0 表示整库随机；循环时每轮重新洗牌
bool AudioPlaylist::PlayRandom(const AudioLibrary& lib, size_t count)
{
    // count=0 表示整库随机；洗牌交给 kShuffle，循环时每轮重新洗牌
    if (count == 0) return PlayLibrary(lib, Mode::kShuffle);
    return PlayFiles(lib.RandomSongs(count), Mode::kShuffle, false);
}

/// @brief 切到下一首
/// @note 只让 MyPlayer 进入 kIdle，PolicyLoop 的内层循环看到 kIdle 会结束当前曲目、
///       外层 TakeNext 自动取队列下一首；stop_req_ / 队列 / 策略任务都不动。
bool AudioPlaylist::Next()
{
    if (!playing_.load()) return false;

    // 若在暂停（用户暂停或 gate 让路）中被切歌，先清掉暂停态：
    // 否则策略任务会停在 ApplyPause 分支等不到状态变化。
    user_pause_.store(false);
    paused_.store(false);
    return player_.Stop() == ESP_OK;
}

/// @brief 停止播放
void AudioPlaylist::Stop()
{
    std::lock_guard<std::mutex> lock(session_mutex_);
    ResetSession();
}

/// @brief 重置整个播放会话
void AudioPlaylist::ResetSession()
{
    // 不在此处加 session_mutex_：调用方已持有，避免自锁
    stop_req_.store(true);
    for (int i = 0; i < 300 && task_.load() != nullptr; ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    TaskHandle_t h = task_.load();
    if (h != nullptr) {
        ESP_LOGW(TAG, "策略任务未在 %d ms 内退出，强制删除", kWaitExitMs);
        vTaskDelete(h);
    }
    player_.Stop();  // 关闭输出设备（kEos 后 sink 仍保持打开，在此统一关闭）
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        queue_.clear();
        queue_index_ = 0;
        current_.clear();
        loop_    = false;
        shuffle_ = false;
    }
    task_.store(nullptr);
    stop_req_.store(false);
    playing_.store(false);
    paused_.store(false);
    user_pause_.store(false);
}

/// @brief 暂停播放
void AudioPlaylist::Pause()
{
    user_pause_.store(true);
    ApplyPause(true);  // 立即生效，不必等下一轮 50ms 轮询
}

/// @brief 恢复播放
void AudioPlaylist::Resume()
{
    user_pause_.store(false);
    if (GateOpen()) ApplyPause(false);
}

/// @brief 设置音量
/// @note 音量范围 0~100
void AudioPlaylist::SetVolume(uint8_t percent)
{
    const uint8_t value = std::min<uint8_t>(percent, 100);
    volume_.store(value);
    player_.SetVolume(value);
}

/// @brief 设置播放模式
void AudioPlaylist::SetMode(Mode mode)
{
    std::lock_guard<std::mutex> lock(queue_mutex_);
    mode_.store(static_cast<uint8_t>(mode));
    ModeFlags(mode, loop_, shuffle_);
}

/// @brief 当前播放文件
std::string AudioPlaylist::CurrentFile() const
{
    std::lock_guard<std::mutex> lock(queue_mutex_);
    return current_;
}

/// @brief 当前播放队列长度
size_t AudioPlaylist::QueueSize() const
{
    std::lock_guard<std::mutex> lock(queue_mutex_);
    return queue_.size() > queue_index_ ? queue_.size() - queue_index_ : 0;
}

/// @brief 应用暂停状态
void AudioPlaylist::ApplyPause(bool want)
{
    if (want == paused_.load()) return;
    if (want) {
        if (player_.Pause() == ESP_OK) paused_.store(true);
    } else {
        if (player_.Resume() == ESP_OK) paused_.store(false);
    }
}

// ------------------------------------------------------------
// 队列推进
// ------------------------------------------------------------

/// @brief 获取一下首
bool AudioPlaylist::TakeNext(std::string& out)
{
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (queue_.empty()) return false;

    const Mode mode = static_cast<Mode>(mode_.load());
    if (mode == Mode::kRepeatOne) {
        out = queue_[std::min(queue_index_, queue_.size() - 1)];
        current_ = out;
        return true;  
    }
    if (queue_index_ >= queue_.size()) {
        if (!loop_) return false;
        queue_index_ = 0;
        // 循环时重新洗牌
        if (shuffle_ && queue_.size() > 1) {
            for (size_t i = queue_.size(); i > 1; --i) {
                const size_t j = static_cast<size_t>(esp_random()) % i;
                std::swap(queue_[i - 1], queue_[j]);
            }
        }
    }
    out      = queue_[queue_index_++];
    current_ = out;
    return true;
}


void AudioPlaylist::PolicyTaskEntry(void* arg)
{
    static_cast<AudioPlaylist*>(arg)->PolicyLoop();
    vTaskDelete(nullptr);
}

void AudioPlaylist::PolicyLoop()
{
    // 开播回调
    if (!stop_req_.load() && on_playback_start_) on_playback_start_();

    std::string path;
    while (!stop_req_.load() && TakeNext(path)) {
        // 单曲播放：文件数据源交给 MyPlayer，读 + Feed/Pump + EOS 收尾都在其驱动线程完成
        auto source = std::make_unique<FilePlayerSource>(path);
        if (player_.Play(std::move(source), StreamType::kAuto) != ESP_OK) {
            ESP_LOGE(TAG, "启动播放失败：%s", path.c_str());
            continue;
        }
        ESP_LOGI(TAG, "开始播放：%s", path.c_str());

        while (!stop_req_.load()) {
            ApplyPause(user_pause_.load() || !GateOpen());

            if (paused_.load()) {
                vTaskDelay(kPolicyTick);
                continue;
            }
            if (output_keep_alive_) output_keep_alive_();  // 输出保活

            const MyPlayer::State st = player_.state();
            if (st == MyPlayer::State::kEos) {
                break;  // 正常播完：kEos 保持 sink 打开，下一首可直接 Play 无缝衔接
            }
            if (st == MyPlayer::State::kError || st == MyPlayer::State::kIdle) {
                ESP_LOGW(TAG, "播放中断(state=%d)：%s", static_cast<int>(st), path.c_str());
                break;
            }
            vTaskDelay(kPolicyTick);
        }

        // 仅非正常结束才关闭输出设备；kEos 时保留 sink 供下一首复用
        if (stop_req_.load() || player_.state() == MyPlayer::State::kError ||
            player_.state() == MyPlayer::State::kIdle) {
            player_.Stop();
        }
        paused_.store(false);
    }

    player_.Stop();         // 队列结束，统一关闭 sink
    paused_.store(false);
    playing_.store(false);
    task_.store(nullptr);   // ResetSession / PlayFiles 轮询此句柄
    ESP_LOGI(TAG, "播放队列结束");
}
