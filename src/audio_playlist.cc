#include "my_player.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#if CONFIG_MY_PLAYER_DRIVER_BG
#include "esp_timer.h"
#include "my_background.h"
#include "my_task.h"
#endif

static const char* TAG = "AudioPlaylist";

namespace {

    constexpr int kPolicyTickMs = 50;   // 策略轮询周期（ms），与 gate 的静默计数假设一致
#if !CONFIG_MY_PLAYER_DRIVER_BG
    constexpr int         kPolicyStack = 4096;             // 策略任务栈（仅轮询，不跑解码）
    constexpr UBaseType_t kPriority    = 4;                // 与播放任务同优先级即可
    constexpr TickType_t  kPolicyTick  = pdMS_TO_TICKS(kPolicyTickMs); // 策略轮询周期（HZ=100 下至少 1 tick）
    static_assert(kPolicyTick >= 1, "configTICK_RATE_HZ too low for AudioPlaylist policy loop");
#else
    const char* const kPolicyTaskName = "AudioPlaylist";   // my-background 任务名（仅调试/统计用）
#endif
    constexpr int kWaitExitMs = 3000;   // 等策略收尾的上限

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
#if CONFIG_MY_PLAYER_DRIVER_BG
    {
        std::lock_guard<std::mutex> lock(bg_mutex_);
        bg_stopping_ = true;
    }
    if (policy_timer_ != nullptr) {
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
        esp_timer_stop_blocking(policy_timer_, portMAX_DELAY);
#else
        esp_timer_stop(policy_timer_);
        vTaskDelay(pdMS_TO_TICKS(2));
#endif
        esp_timer_delete(policy_timer_);
        policy_timer_ = nullptr;
    }
#endif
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
// 播放入口：全部汇流到 PlayFiles 设置队列并（按需）启动策略执行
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

    size_t added = 0;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (!playing_.load()) ClearQueueLocked();
        for (const auto& f : files) {
            if (AppendPathLocked(f.c_str())) ++added;
        }
        ModeFlags(mode, loop_, shuffle_);
        mode_.store(static_cast<uint8_t>(mode));
    }

    if (playing_.load()) {
        ESP_LOGI(TAG, "已追加 %u 首到播放队列", static_cast<unsigned>(added));
        return true;  
    }
    if (added == 0) return false;
    return StartRun(added);
}

/// @brief 队列已填好、会话已重置后启动策略执行
/// @note 失败时清空队列并保持 playing=false
bool AudioPlaylist::StartRun(size_t count)
{
    stop_req_.store(false);
    paused_.store(false);
    user_pause_.store(false);

#if CONFIG_MY_PLAYER_DRIVER_BG
    // 策略步此刻不可能在跑：ResetSession 已停表并等 inflight 归零
    stage_           = Stage::kNext;
    session_started_ = false;
    path_.clear();
    if (policy_timer_ != nullptr || CreatePolicyTimer()) {
        playing_.store(true);
        StartPolicyTick();
        SchedulePolicyStep();   // 立刻跑首拍（不必等 50ms）
        ESP_LOGI(TAG, "开始播放，队列共 %u 首", static_cast<unsigned>(count));
        return true;
    }
    ESP_LOGE(TAG, "创建策略节拍定时器失败");
    playing_.store(false);
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        ClearQueueLocked();
        current_.clear();
    }
    return false;
#else
    playing_.store(true);

    TaskHandle_t h = nullptr;
    if (xTaskCreate(PolicyTaskEntry, "audio_plist", kPolicyStack, this, kPriority, &h) != pdPASS) {
        ESP_LOGE(TAG, "创建策略任务失败");
        playing_.store(false);
        std::lock_guard<std::mutex> lock(queue_mutex_);
        ClearQueueLocked();
        current_.clear();
        return false;
    }
    task_.store(h);
    ESP_LOGI(TAG, "开始播放，队列共 %u 首", static_cast<unsigned>(count));
    return true;
#endif
}

/// @brief 播放一个分类
bool AudioPlaylist::PlayCategory(const AudioLibrary& lib, const std::string& category_path, Mode mode)
{
    return PlayFiles(lib.FilesOf(category_path, AudioLibrary::kMaxFiles), mode, false);
}

/// @brief 播放整个曲库
/// @note 流式读索引直接写紧凑队列：一次单块 blob + 两张 4B 索引表，
///       不再生成 AllSongs/paths 等 4 份 std::string 小对象（每首 4 个 → 0 个）
bool AudioPlaylist::PlayLibrary(const AudioLibrary& lib, Mode mode)
{
    std::string           blob;
    std::vector<uint32_t> offsets;
    std::vector<uint32_t> order;
    lib.ForEachSongPath([&](const char* path) {
        if (path == nullptr || path[0] == '\0') return true;
        const size_t offset = blob.size();
        if (offset > 0xFFFFFFFFu) return false;
        blob.append(path, std::strlen(path) + 1);
        offsets.push_back(static_cast<uint32_t>(offset));
        order.push_back(static_cast<uint32_t>(offsets.size() - 1));
        return true;
    });
    if (order.empty()) return false;

    std::lock_guard<std::mutex> session_lock(session_mutex_);
    ResetSession();
    const size_t count = order.size();
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        queue_blob_    = std::move(blob);
        queue_offsets_ = std::move(offsets);
        queue_order_   = std::move(order);
        queue_cursor_  = 0;
        ModeFlags(mode, loop_, shuffle_);
        mode_.store(static_cast<uint8_t>(mode));
    }
    return StartRun(count);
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
/// @note 只让 MyPlayer 进入 kIdle，策略步看到 kIdle 会结束当前曲目、
///       TakeNext 自动取队列下一首；stop_req_ / 队列 / 策略执行都不动。
bool AudioPlaylist::Next()
{
    if (!playing_.load()) return false;

    // 若在暂停（用户暂停或 gate 让路）中被切歌，先清掉暂停态：
    // 否则策略步会停在暂停分支等不到状态变化。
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
#if CONFIG_MY_PLAYER_DRIVER_BG
    StopPolicyTick();   // 不再产生新节拍
    const bool on_bg = MyBackground::GetInstance().OnBackgroundThread();
    if (!on_bg) {
        // 等已入队/在跑的策略步退出：步内全是非阻塞操作，正常一拍内结束
        for (int i = 0; i < kWaitExitMs / 10 && bg_inflight_.load() > 0; ++i) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        if (bg_inflight_.load() > 0) {
            ESP_LOGW(TAG, "策略步未在 %d ms 内退出（inflight=%d），继续收尾",
                     kWaitExitMs, bg_inflight_.load());
        }
        player_.Stop();   // 关输出设备（kEos 后 sink 仍保持打开，在此统一关闭）
    } else {
        // 在 bg 线程（策略回调里）自调 Stop：不能等自己，也不能同步等状态
        player_.RequestStop();
    }
    const bool drained = (bg_inflight_.load() == 0);
#else
    for (int i = 0; i < 300 && task_.load() != nullptr; ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    TaskHandle_t h = task_.load();
    if (h != nullptr) {
        ESP_LOGW(TAG, "策略任务未在 %d ms 内退出，强制删除", kWaitExitMs);
        vTaskDelete(h);
    }
    player_.Stop();  // 关闭输出设备（kEos 后 sink 仍保持打开，在此统一关闭）
#endif
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        ClearQueueLocked();
        current_.clear();
        loop_    = false;
        shuffle_ = false;
    }
#if CONFIG_MY_PLAYER_DRIVER_BG
    if (drained) {
        // 没有策略步在跑，可安全复位它私有的阶段状态
        stage_           = Stage::kNext;
        session_started_ = false;
        path_.clear();
    }
#else
    task_.store(nullptr);
#endif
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
    return queue_order_.size() > queue_cursor_ ? queue_order_.size() - queue_cursor_ : 0;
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

// ------------------------------------------------------------
// 紧凑队列操作（调用方必须持有 queue_mutex_）
// ------------------------------------------------------------

/// @brief 追加一条路径到紧凑队列尾部；入参为 C 字符串，避免临时 std::string
bool AudioPlaylist::AppendPathLocked(const char* path)
{
    if (path == nullptr || path[0] == '\0') return false;
    const size_t offset = queue_blob_.size();
    if (offset > 0xFFFFFFFFu || queue_offsets_.size() >= 0xFFFFFFFFu) return false;
    queue_blob_.append(path, std::strlen(path) + 1);   // 每条带 '\0' 结尾，取用直接 c_str()+offset
    queue_offsets_.push_back(static_cast<uint32_t>(offset));
    queue_order_.push_back(static_cast<uint32_t>(queue_offsets_.size() - 1));
    return true;
}

/// @brief 清空队列（保留容量，避免反复分配）
void AudioPlaylist::ClearQueueLocked()
{
    queue_blob_.clear();
    queue_offsets_.clear();
    queue_order_.clear();
    queue_cursor_ = 0;
}

/// @brief 按槽位取路径指针（生命周期随 queue_blob_，持锁期间有效）
const char* AudioPlaylist::PathBySlotLocked(uint32_t slot) const
{
    if (slot >= queue_offsets_.size() || queue_offsets_[slot] >= queue_blob_.size()) return nullptr;
    return queue_blob_.c_str() + queue_offsets_[slot];
}

/// @brief 洗牌播放顺序（只交换 4B 顺序号）
void AudioPlaylist::ShuffleOrderLocked()
{
    for (size_t i = queue_order_.size(); i > 1; --i) {
        const size_t j = static_cast<size_t>(esp_random()) % i;
        std::swap(queue_order_[i - 1], queue_order_[j]);
    }
}

bool AudioPlaylist::TakeNext(std::string& out)
{
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (queue_order_.empty()) return false;

    const Mode mode = static_cast<Mode>(mode_.load());
    if (mode == Mode::kRepeatOne) {
        const size_t idx = std::min(queue_cursor_, queue_order_.size() - 1);
        const char* p = PathBySlotLocked(queue_order_[idx]);
        if (p == nullptr) return false;
        out = p;
        current_ = out;
        return true;  
    }
    if (queue_cursor_ >= queue_order_.size()) {
        if (!loop_) return false;
        queue_cursor_ = 0;
        // 循环时重新洗牌
        if (shuffle_ && queue_order_.size() > 1) ShuffleOrderLocked();
    }
    const char* p = PathBySlotLocked(queue_order_[queue_cursor_++]);
    if (p == nullptr) return false;
    out      = p;
    current_ = out;
    return true;
}


// ------------------------------------------------------------
// 策略执行（CONFIG_MY_PLAYER_DRIVER_BG）：不建任务
//   esp_timer 50ms 节拍 → 往 my-background 共享线程投一个「策略步」，
//   步内只用非阻塞请求驱动 MyPlayer（RequestPlay/RequestPause/RequestStop），
//   状态推进由驱动线程完成，下一拍从 state() 观察结果
// ------------------------------------------------------------

#if CONFIG_MY_PLAYER_DRIVER_BG

struct AudioPlaylist::PolicyStepTask : BgTask {
    struct Data {
        AudioPlaylist* self;
        uint32_t       gen;
    };

    PolicyStepTask(AudioPlaylist* self, uint32_t gen)
    {
        emplace<Data>(self, gen);
    }

    ~PolicyStepTask() override
    {
        auto* d = get<Data>();
        if (d != nullptr && d->self != nullptr) {
            d->self->OnPolicyStepGone(d->gen);
        }
    }

protected:
    bool Run() override
    {
        auto* d = get<Data>();
        if (d != nullptr && d->self != nullptr) {
            d->self->OnPolicyStepRun(d->gen);
        }
        return false;   // 一拍一步，跑完即析构
    }
};

/// @brief 创建策略节拍定时器（首次开播时懒创建，之后复用）
bool AudioPlaylist::CreatePolicyTimer()
{
    esp_timer_create_args_t args = {};
    args.callback        = &AudioPlaylist::PolicyTimerCb;
    args.arg             = this;
    args.dispatch_method = ESP_TIMER_TASK;
    args.name            = "audio_plist";
    const esp_err_t err = esp_timer_create(&args, &policy_timer_);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_timer_create failed: %s", esp_err_to_name(err));
        policy_timer_ = nullptr;
        return false;
    }
    return true;
}

void AudioPlaylist::PolicyTimerCb(void* arg)
{
    static_cast<AudioPlaylist*>(arg)->SchedulePolicyStep();
}

/// @brief 把一拍策略步投递到 my-background（上一拍还没开跑则合并）
void AudioPlaylist::SchedulePolicyStep()
{
    std::lock_guard<std::mutex> lock(bg_mutex_);
    if (bg_stopping_.load() || !playing_.load()) return;
    if (bg_queued_gen_.load() != 0) return;   // 已有 step 未开跑，节拍合并
    if (++bg_gen_ == 0) bg_gen_ = 1;
    const uint32_t gen = bg_gen_;
    bg_queued_gen_.store(gen);
    bg_inflight_.fetch_add(1);
    if (!MyBackground::GetInstance().Schedule<PolicyStepTask>(kPolicyTaskName, this, gen)) {
        bg_inflight_.fetch_sub(1);
        bg_queued_gen_.store(0);
        ESP_LOGW(TAG, "调度策略步失败（后台队列满？）");
    }
}

void AudioPlaylist::OnPolicyStepRun(uint32_t gen)
{
    uint32_t expected = gen;
    bg_queued_gen_.compare_exchange_strong(expected, 0);
    PolicyStep();
}

void AudioPlaylist::OnPolicyStepGone(uint32_t gen)
{
    uint32_t expected = gen;
    bg_queued_gen_.compare_exchange_strong(expected, 0);
    bg_inflight_.fetch_sub(1);
}

/// @brief 启动策略节拍（会话期间运行）
void AudioPlaylist::StartPolicyTick()
{
    if (bg_stopping_.load() || policy_timer_ == nullptr || policy_tick_running_.load()) return;
    const esp_err_t err = esp_timer_start_periodic(policy_timer_,
                                                   static_cast<uint64_t>(kPolicyTickMs) * 1000);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "策略节拍启动失败：%s", esp_err_to_name(err));
        return;
    }
    policy_tick_running_.store(true);
}

/// @brief 停止策略节拍（不再产生新 step）
void AudioPlaylist::StopPolicyTick()
{
    if (!policy_tick_running_.load() || policy_timer_ == nullptr) return;
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
    esp_timer_stop_blocking(policy_timer_, portMAX_DELAY);
#else
    esp_timer_stop(policy_timer_);
#endif
    policy_tick_running_.store(false);
}

/// @brief 一拍策略步（在 my-background 线程执行，必须非阻塞）
void AudioPlaylist::PolicyStep()
{
    if (stop_req_.load() || !playing_.load()) return;   // 会话已停 / 正在收尾

    if (!session_started_) {
        session_started_ = true;
        if (on_playback_start_) on_playback_start_();
        if (stop_req_.load() || !playing_.load()) return;
    }

    // 单拍内最多连续跳几次（EOS 续播、错误切换），避免异常情况下原地打转
    for (int hop = 0; hop < 8; ++hop) {
        switch (stage_) {
        case Stage::kNext: {
            std::string path;
            if (!TakeNext(path)) {
                FinishSession();
                return;
            }
            auto source = std::make_unique<FilePlayerSource>(path);
            const esp_err_t err = player_.RequestPlay(std::move(source), StreamType::kAuto);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "启动播放失败(%s)：%s", esp_err_to_name(err), path.c_str());
                // 驱动还没回到可起播状态：先请求停止，回 kIdle 后再试下一首
                stage_ = Stage::kStopping;
                return;
            }
            path_  = path;
            stage_ = Stage::kPlaying;
            ESP_LOGI(TAG, "开始播放：%s", path.c_str());
            return;
        }
        case Stage::kPlaying: {
            // 暂停/恢复只发异步请求，真实状态下一拍从 state() 观察
            PollPause(user_pause_.load() || !GateOpen());
            if (stop_req_.load() || !playing_.load()) return;
            if (paused_.load()) return;   // 暂停中：只轮询闸门，不推曲目状态

            if (output_keep_alive_) output_keep_alive_();   // 输出保活

            const MyPlayer::State st = player_.state();
            if (st == MyPlayer::State::kEos) {
                // 正常播完：kEos 保持 sink 打开，直接取下一首无缝衔接
                paused_.store(false);
                stage_ = Stage::kNext;
                continue;
            }
            if (st == MyPlayer::State::kError || st == MyPlayer::State::kIdle) {
                ESP_LOGW(TAG, "播放中断(state=%d)：%s", static_cast<int>(st), path_.c_str());
                paused_.store(false);
                stage_ = (st == MyPlayer::State::kError) ? Stage::kStopping : Stage::kNext;
                continue;
            }
            return;   // kStarting / kPlaying / kPaused：等下一拍
        }
        case Stage::kStopping: {
            const MyPlayer::State st = player_.state();
            if (st == MyPlayer::State::kIdle) {
                paused_.store(false);
                stage_ = Stage::kNext;
                continue;
            }
            player_.RequestStop();   // 关闭输出设备，下一拍看是否回到 kIdle
            return;
        }
        }
    }
}

/// @brief 按暂停诉求异步下发给 MyPlayer
/// @note 以 player_ 的实时状态为准推进，paused_ 只是镜像（供上层查询/跳过推曲）。
///       不能写成「want == paused_ 就直接返回」：请求是异步的，若暂停请求刚发出、
///       状态还没到 kPaused 时闸门又放行，paused_ 仍为 false，会误判成「无需恢复」，
///       导致 MyPlayer 永远停在 kPaused。
void AudioPlaylist::PollPause(bool want)
{
    const MyPlayer::State st = player_.state();
    if (want) {
        if (st == MyPlayer::State::kPlaying) {
            paused_.store(true);
            player_.RequestPause(true);
        } else if (st == MyPlayer::State::kPaused) {
            paused_.store(true);            // 上一拍请求已生效
        }
    } else {
        if (st == MyPlayer::State::kPaused) {
            player_.RequestPause(false);    // 同一状态每拍重发，请求幂等
        } else if (st == MyPlayer::State::kPlaying) {
            if (paused_.load()) {
                // 暂停请求可能还在路上（异步），撤销它，避免这一拍之后又切到 kPaused
                player_.RequestPause(false);
            }
            paused_.store(false);           // 恢复已生效
        }
    }
}

/// @brief 队列放完 / 会话结束：停表、关输出设备、复位会话状态
void AudioPlaylist::FinishSession()
{
    StopPolicyTick();
    player_.RequestStop();   // 队列结束统一关闭 sink（异步，驱动线程下一拍执行）
    paused_.store(false);
    playing_.store(false);
    stage_           = Stage::kNext;
    session_started_ = false;
    path_.clear();
    ESP_LOGI(TAG, "播放队列结束");
}

#else  // CONFIG_MY_PLAYER_DRIVER_BG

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

#endif  // CONFIG_MY_PLAYER_DRIVER_BG
