#include "my_player.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include "esp_idf_version.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#if CONFIG_MY_PLAYER_DRIVER_BG
#include "my_background.h"
#include "my_task.h"
#endif

static const char* TAG = "MyPlayer";

#if CONFIG_MY_PLAYER_DRIVER_BG
__attribute__((weak)) portMUX_TYPE BgLock::mux = portMUX_INITIALIZER_UNLOCKED;
#endif

namespace {
    constexpr uint32_t kStartStopTimeoutMs   = 2000;        // 启动和停止播放的超时
    constexpr uint32_t kPauseResumeTimeoutMs = 1000;        //
    constexpr uint32_t kPausedPollMs         = 20;          //
#if CONFIG_MY_PLAYER_DRIVER_BG
    const char* const  kBgTaskName           = "MyPlayer";  //
#endif
}  // namespace

// ------------ bg 方式驱动任务 ------------

#if CONFIG_MY_PLAYER_DRIVER_BG
struct MyPlayer::BgStepTask : BgTask {
    struct Data {
        MyPlayer* player;
        uint32_t  gen;
    };

    BgStepTask(MyPlayer* player, uint32_t gen)
    {
        emplace<Data>(player, gen);
    }

    ~BgStepTask() override
    {
        auto* d = get<Data>();
        if (d != nullptr && d->player != nullptr) {
            d->player->OnBgStepGone(d->gen);
        }
    }

protected:
    bool Run() override
    {
        auto* d = get<Data>();
        if (d != nullptr && d->player != nullptr) {
            d->player->OnBgStepRun(d->gen);
        }
        return false;
    }
};
#endif  // CONFIG_MY_PLAYER_DRIVER_BG


MyPlayer::~MyPlayer()
{
    if (!initialized_) {
        return;
    }
    std::lock_guard<std::mutex> lock(api_mutex_);
    exit_req_.store(true);
    stop_req_.store(true);

#if CONFIG_MY_PLAYER_DRIVER_TASK
    if (task_ != nullptr) {
        // 请求任务退出；会话循环里的 exit_req_ 检查与暂停/空闲等待都会被任务通知唤醒
        WakeDriver();
        // 要求 PlayerSource::Read 短时间返回，正常这里一两轮循环内就会退出
        while (!task_exited_.load()) {
            vTaskDelay(1);
        }
        task_ = nullptr;
    }
#else  // CONFIG_MY_PLAYER_DRIVER_BG
    // 1) 禁止再投递新 step；已在路上的定时器回调会看到 bg_stopping_ 后直接返回
    {
        std::lock_guard<std::mutex> bg_lock(bg_mutex_);
        bg_stopping_.store(true);
    }
    // 2) 等已入队/正在执行的 step 全部走完（节点析构时递减 bg_inflight_）
    while (bg_inflight_.load() > 0) {
        vTaskDelay(1);
    }
    // 3) 定时器停稳后再删除，保证回调不会再碰 this
    if (bg_timer_ != nullptr) {
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
        esp_timer_stop_blocking(bg_timer_, portMAX_DELAY);
#else
        esp_timer_stop(bg_timer_);
        vTaskDelay(pdMS_TO_TICKS(2));
#endif
        esp_timer_delete(bg_timer_);
        bg_timer_ = nullptr;
    }
#endif

    player_.Stop();
    CloseSessionSource();
    if (source_ != nullptr) {
        source_->Close();
        source_.reset();
    }
    // 未及被驱动线程接手的 RequestPlay 源（已停投递，不会再有 step 取走）
    if (PlayerSource* raw = req_source_.exchange(nullptr, std::memory_order_acquire)) {
        delete raw;
    }
    // player_ 的析构会再 Stop() 一次（幂等）并释放缓冲
}

/// @brief 初始化
/// @note 绑定 sink、分配缓冲【创建节拍定时器】
esp_err_t MyPlayer::Init(const PlayerConfig& cfg)
{
    std::lock_guard<std::mutex> lock(api_mutex_);
    if (initialized_)           return ESP_ERR_INVALID_STATE;
    if (cfg.sink == nullptr)    return ESP_ERR_INVALID_ARG;
    if (cfg.read_chunk_bytes == 0 || cfg.pump_slice_ms == 0) return ESP_ERR_INVALID_ARG;

#if CONFIG_MY_PLAYER_DRIVER_TASK
    if (cfg.driver != Driver::kTask) {
        ESP_LOGE(TAG, "kBackground driver is not compiled in (select CONFIG_MY_PLAYER_DRIVER_BG)");
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (cfg.task_stack == 0)    return ESP_ERR_INVALID_ARG;
#else  // CONFIG_MY_PLAYER_DRIVER_BG
    if (cfg.driver != Driver::kBackground) {
        ESP_LOGE(TAG, "kTask driver is not compiled in (select CONFIG_MY_PLAYER_DRIVER_TASK)");
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (cfg.bg_tick_ms == 0)    return ESP_ERR_INVALID_ARG;
#endif
    cfg_ = cfg;

#if CONFIG_MY_PLAYER_DRIVER_BG
    // bg 方式驱动：先建好周期节拍定时器（开播后按需启停）
    esp_timer_create_args_t args = {};
    args.callback        = &MyPlayer::BgTimerCb;
    args.arg             = this;
    args.dispatch_method = ESP_TIMER_TASK;
    args.name            = "my_player";
    const esp_err_t terr = esp_timer_create(&args, &bg_timer_);
    if (terr != ESP_OK) {
        ESP_LOGE(TAG, "esp_timer_create failed: %s", esp_err_to_name(terr));
        bg_timer_ = nullptr;
        return terr;
    }
#endif

    StreamPlayer::Config pc;
    pc.sink           = cfg.sink;
    pc.input_ring_kb  = cfg.input_ring_kb;
    pc.pcm_buf_kb     = cfg.pcm_buf_kb;
    pc.pump_slice_ms  = cfg.pump_slice_ms;
    pc.output_format  = cfg.output_format;

    const esp_err_t err = player_.Init(pc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "StreamPlayer Init failed: %s", esp_err_to_name(err));
#if CONFIG_MY_PLAYER_DRIVER_BG
        if (bg_timer_ != nullptr) {
            esp_timer_delete(bg_timer_);
            bg_timer_ = nullptr;
        }
#endif
        return err;
    }

    // 预缓冲不能超过输入 ring 容量
    if (cfg_.prebuffer_bytes > 0) {
        const uint32_t ring_kb = cfg_.input_ring_kb != 0 ? cfg_.input_ring_kb
                                                         : static_cast<uint32_t>(CONFIG_MY_AUDIO_INPUT_RING_KB);
        const uint32_t max_prebuffer = ring_kb * 1024 / 2;
        if (cfg_.prebuffer_bytes > max_prebuffer) {
            ESP_LOGW(TAG, "prebuffer_bytes %u clamped to %u (half of input ring)",
                     static_cast<unsigned>(cfg_.prebuffer_bytes), static_cast<unsigned>(max_prebuffer));
            cfg_.prebuffer_bytes = max_prebuffer;
        }
    }

    rx_buf_.assign(cfg_.read_chunk_bytes, 0);

    // 解码出错时由 my-audio-player 的 OnError 给出原因，先记下来，等 Pump 返回后在会话里统一上报
    player_.OnError([this](esp_err_t code, const char* msg) {
        stream_err_ = code;
        if (msg != nullptr) {
            std::strncpy(stream_err_msg_, msg, sizeof(stream_err_msg_) - 1);
            stream_err_msg_[sizeof(stream_err_msg_) - 1] = '\0';
        } else {
            stream_err_msg_[0] = '\0';
        }
    });
    player_.OnFormat([this](const PcmFormat& fmt, StreamType type) {
        std::function<void(const PcmFormat&, StreamType)> cb;
        {
            std::lock_guard<std::mutex> lk(cb_mutex_);
            cb = format_cb_;
        }
        if (cb) cb(fmt, type);
    });

    initialized_ = true;
    return ESP_OK;
}

/// @brief 播放指定数据源（所有权转移给播放器）
/// @note 异步接口：返回 ESP_OK 只表示已受理，真正打开数据源/启动解码在驱动线程里做；
///       失败会通过 OnError 回调并进入 kError 状态。
///       若当前正在播放/暂停，会先同步停止上一段再开始新会话。
esp_err_t MyPlayer::Play(std::unique_ptr<PlayerSource> source, StreamType type)
{
    if (source == nullptr)  return ESP_ERR_INVALID_ARG;
    if (OnDriverThread())   return ESP_ERR_INVALID_STATE;

    std::lock_guard<std::mutex> lock(api_mutex_);
    if (!initialized_)      return ESP_ERR_INVALID_STATE;

    // 已有会话：先停掉（从 kEos / kError 起播则无需停，直接开始新一段）
    const State cur = state_.load();
    if (cur == State::kStarting || cur == State::kPlaying || cur == State::kPaused) {
        stop_req_.store(true);
        WakeDriver();
        if (!WaitForState(State::kIdle, kStartStopTimeoutMs)) {
            ESP_LOGW(TAG, "上一播放任务未能及时停止。");
            return ESP_ERR_TIMEOUT;
        }
    }

#if CONFIG_MY_PLAYER_DRIVER_TASK
    // 独立任务模式：首次 Play 时创建持久播放任务
    if (task_ == nullptr) {
        task_exited_.store(false);
        const BaseType_t core = cfg_.task_core < 0 ? static_cast<BaseType_t>(tskNO_AFFINITY)
                                                   : static_cast<BaseType_t>(cfg_.task_core);
        if (pdPASS != xTaskCreatePinnedToCore(TaskEntry, 
                                                "my_player", 
                                                cfg_.task_stack, 
                                                this, 
                                                cfg_.task_priority,
                                                &task_, 
                                                core)) 
        {
            task_ = nullptr;
            ESP_LOGE(TAG, "failed to create player task (stack=%u)", static_cast<unsigned>(cfg_.task_stack));
            return ESP_ERR_NO_MEM;
        }
    }
#endif

    source_ = std::move(source);
    start_type_.store(type);
    stop_req_.store(false);
    pause_req_.store(false);
    state_.store(State::kStarting);
    pending_play_.store(true);
    WakeDriver();
    return ESP_OK;
}

/// @brief 播放本地文件
esp_err_t MyPlayer::PlayFile(const std::string& path, StreamType type)
{
    return Play(std::make_unique<FilePlayerSource>(path), type);
}

/// @brief 暂停播放
/// @note 仅 kPlaying 有效，同步等待进入 kPaused
esp_err_t MyPlayer::Pause()
{
    if (OnDriverThread())   return ESP_ERR_INVALID_STATE;

    std::lock_guard<std::mutex> lock(api_mutex_);
    if (!initialized_)                      return ESP_ERR_INVALID_STATE;
    if (state_.load() == State::kPaused)    return ESP_OK;  
    if (state_.load() != State::kPlaying)   return ESP_ERR_INVALID_STATE;
    
    pause_req_.store(true);
    WakeDriver();

    return WaitForState(State::kPaused, kPauseResumeTimeoutMs) ? ESP_OK : ESP_ERR_TIMEOUT;
}

/// @brief 恢复播放
/// @note仅 kPaused 有效；同步等待进入 kPlaying
esp_err_t MyPlayer::Resume()
{
    if (OnDriverThread())   return ESP_ERR_INVALID_STATE;

    std::lock_guard<std::mutex> lock(api_mutex_);
    if (!initialized_)                      return ESP_ERR_INVALID_STATE;
    if (state_.load() == State::kPlaying)   return ESP_OK;  // 幂等
    if (state_.load() != State::kPaused)    return ESP_ERR_INVALID_STATE;
    

    pause_req_.store(false);
    WakeDriver();
    return WaitForState(State::kPlaying, kPauseResumeTimeoutMs) ? ESP_OK : ESP_ERR_TIMEOUT;
}

/// @brief 停止播放并关闭输出设备
/// @note 同步等待进入 kIdle
esp_err_t MyPlayer::Stop()
{
    if (OnDriverThread())   return ESP_ERR_INVALID_STATE;

    std::lock_guard<std::mutex> lock(api_mutex_);
    if (!initialized_)                  return ESP_ERR_INVALID_STATE;
    if (state_.load() == State::kIdle)  return ESP_OK;

    stop_req_.store(true);
    WakeDriver();
    return WaitForState(State::kIdle, kStartStopTimeoutMs) ? ESP_OK : ESP_ERR_TIMEOUT;
}

// ------------------------------------------------------------
// 非阻塞请求接口：只置请求 + 唤醒驱动线程，不等状态到位
// 供驱动线程自身（bg 回调 / 策略步）调用：不能用 api_mutex_，否则会和外部
// 同步接口在 WaitForState 里持锁等待互相卡死
// ------------------------------------------------------------

/// @brief 非阻塞提交播放请求
/// @note 仅上一段已结束（kIdle / kEos / kError）时受理；忙时返回 ESP_ERR_INVALID_STATE，调用方按节拍重试
esp_err_t MyPlayer::RequestPlay(std::unique_ptr<PlayerSource> source, StreamType type)
{
    if (source == nullptr)        return ESP_ERR_INVALID_ARG;
    if (!initialized_.load())     return ESP_ERR_INVALID_STATE;

    const State cur = state_.load();
    if (cur == State::kStarting || cur == State::kPlaying || cur == State::kPaused) {
        return ESP_ERR_INVALID_STATE;
    }
    if (req_source_.load() != nullptr) {
        return ESP_ERR_INVALID_STATE;   // 上一份请求还没被驱动线程接手
    }
    start_type_.store(type);
    req_source_.store(source.release(), std::memory_order_release);
    stop_req_.store(false);
    pause_req_.store(false);
    state_.store(State::kStarting);
    pending_play_.store(true);
    WakeDriver();
    return ESP_OK;
}

/// @brief 非阻塞请求停止：驱动线程异步关输出设备并回到 kIdle
esp_err_t MyPlayer::RequestStop()
{
    if (!initialized_.load())   return ESP_ERR_INVALID_STATE;
    stop_req_.store(true);
    WakeDriver();
    return ESP_OK;
}

/// @brief 非阻塞请求暂停 / 恢复：驱动线程异步在 kPlaying / kPaused 之间切换
esp_err_t MyPlayer::RequestPause(bool pause)
{
    if (!initialized_.load())   return ESP_ERR_INVALID_STATE;
    pause_req_.store(pause);
    WakeDriver();
    return ESP_OK;
}

/// @brief 设置软件音量
/// @param percent [0, 100]
void MyPlayer::SetVolume(uint8_t percent)
{
    if (percent > 100) percent = 100;
    volume_.store(percent);
    const State s = state_.load();
    if (s == State::kStarting || s == State::kPlaying || s == State::kPaused) {
        WakeDriver();  // 让驱动线程尽快把音量同步给解码器
    }
}

/// @brief 获取当前软件音量
uint8_t MyPlayer::Volume() const
{
    return volume_.load();
}

/// @brief 设置播放状态变化回调
/// @note 在驱动线程中执行
void MyPlayer::OnState(std::function<void(State)> cb)
{
    std::lock_guard<std::mutex> lock(cb_mutex_);
    state_cb_ = std::move(cb);
}

/// @brief 设置错误回调
/// @note 在驱动线程中执行
void MyPlayer::OnError(std::function<void(esp_err_t, const char*)> cb)
{
    std::lock_guard<std::mutex> lock(cb_mutex_);
    error_cb_ = std::move(cb);
}

/// @brief 设置首帧/源格式变化回调
/// @note 在驱动线程中执行
void MyPlayer::OnFormat(std::function<void(const PcmFormat&, StreamType)> cb)
{
    std::lock_guard<std::mutex> lock(cb_mutex_);
    format_cb_ = std::move(cb);
}

// ============================================================
// 驱动：独立任务 / 后台线程
// ============================================================

#if CONFIG_MY_PLAYER_DRIVER_TASK
void MyPlayer::TaskEntry(void* arg)
{
    auto* self = static_cast<MyPlayer*>(arg);
    self->TaskLoop();
    self->task_exited_.store(true);
    vTaskDelete(nullptr);
}

void MyPlayer::TaskLoop()
{
    for (;;) {
        if (exit_req_.load()) {
            break;
        }
        const StepResult r = StepOnce();
        if (r == StepResult::kBusy) {
            continue;
        }
        if (r == StepResult::kIdle) {
            // 暂停时细粒度轮询（及时 Resume/Stop），数据暂缺时按 idle_delay_ms 轮询
            const uint32_t wait_ms = (paused_ || pause_req_.load()) ? kPausedPollMs : cfg_.idle_delay_ms;
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));
        } else {
            // 无会话：睡到下次 Play / 从 kEos,kError 触发的 Stop / 析构退出
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        }
    }

    // 退出前收尾
    player_.Stop();
    CloseSessionSource();
    if (source_ != nullptr) {
        source_->Close();
        source_.reset();
    }
}

/// @brief 唤醒驱动器
void MyPlayer::WakeDriver()
{
    if (task_ != nullptr) {
        xTaskNotifyGive(task_);
    }
}
#else  // CONFIG_MY_PLAYER_DRIVER_BG
/// @brief 启动后台任务
void MyPlayer::BackgroundStep()
{
    if (bg_stopping_.load()) {
        return;
    }
    const StepResult r = StepOnce();
    if (bg_stopping_.load()) {
        return;  // 析构已开始：不要再启动定时器
    }
    if (r == StepResult::kEnded) {
        StopBgTick();
        return;
    }
    if (paused_ || pause_req_.load()) {
        StopBgTick();   // 暂停期间不需要周期节拍；Resume / Stop / Play 会立即投递一次 step
    } else {
        StartBgTick();
    }
}

/// @brief 唤醒驱动器
void MyPlayer::WakeDriver()
{
    ScheduleBgStep();
}
/// @brief bg step 的调度器
void MyPlayer::ScheduleBgStep()
{
    std::lock_guard<std::mutex> lock(bg_mutex_);
    if (bg_stopping_.load()) {
        return;
    }
    if (bg_queued_gen_.load() != 0) {
        return;  // 已有 step 尚未开跑，唤醒会看到
    }
    if (++ bg_gen_ == 0) {
        bg_gen_ = 1;
    }
    const uint32_t gen = bg_gen_;
    bg_queued_gen_.store(gen);
    bg_inflight_.fetch_add(1);
    if (!MyBackground::GetInstance().Schedule<BgStepTask>(kBgTaskName, this, gen)) {
        bg_inflight_.fetch_sub(1);
        bg_queued_gen_.store(0);
        ESP_LOGE(TAG, "Failed to schedule background step (queue full?)");
    }
}

void MyPlayer::OnBgStepRun(uint32_t gen)
{
    uint32_t expected = gen;
    bg_queued_gen_.compare_exchange_strong(expected, 0);
    BackgroundStep();
}

void MyPlayer::OnBgStepGone(uint32_t gen)
{
    uint32_t expected = gen;
    bg_queued_gen_.compare_exchange_strong(expected, 0);
    bg_inflight_.fetch_sub(1);
}

void MyPlayer::BgTimerCb(void* arg)
{
    auto* self = static_cast<MyPlayer*>(arg);
    if (!self->bg_stopping_.load()) {
        self->ScheduleBgStep();
    }
}

/// @brief 启动后台定时器
void MyPlayer::StartBgTick()
{
    if (bg_stopping_.load() || bg_tick_running_ || bg_timer_ == nullptr) return;

    const auto err = esp_timer_start_periodic(bg_timer_, static_cast<uint64_t>(cfg_.bg_tick_ms) * 1000);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_timer_start_periodic failed: %s", esp_err_to_name(err));
        return;
    }
    bg_tick_running_ = true;
}

/// @brief 停止后台定时器
void MyPlayer::StopBgTick()
{
    if (!bg_tick_running_ || bg_timer_ == nullptr) return;

    esp_timer_stop(bg_timer_);
    bg_tick_running_ = false;
}
#endif  // CONFIG_MY_PLAYER_DRIVER_TASK / CONFIG_MY_PLAYER_DRIVER_BG

// ============================================================
// 单步状态机（独立任务与后台线程共用，均在驱动线程上执行）
// ============================================================

/// @brief 推进一步
MyPlayer::StepResult MyPlayer::StepOnce()
{
    // 1. 新播放请求处理
    if (pending_play_.exchange(false)) {
        if (stop_req_.load()) {
            // 请求已被停止取消（还没真正开播）：丢弃源，直接回空闲，不再 BeginSession 白开一次源
            stop_req_.store(false);
            source_.reset();
            if (PlayerSource* raw = req_source_.exchange(nullptr, std::memory_order_acquire)) {
                delete raw;
            }
            SetState(State::kIdle);
            return StepResult::kEnded;
        }
        if (BeginSession()) return SessionStep();
        // 打开/启动失败已进入 kError；若期间还有 Stop 请求，继续走下面的空闲 stop 分支
    }

    // 2. 播放会话处理
    if (session_active_) return SessionStep();

    // 3. 停止请求处理
    if (stop_req_.exchange(false)) {
        // 从 kEos / kError 停止：关闭遗留的输出设备、清掉数据源
        player_.Stop();
        CloseSessionSource();
        if (source_ != nullptr) {
            source_->Close();
            source_.reset();
        }
        SetState(State::kIdle);
    }
    return StepResult::kEnded;
}

/// @brief 开始一次播放会话
bool MyPlayer::BeginSession()
{
    EmitStateCallback(State::kStarting);

    // 播放源两个入口：同步 Play() 放 source_（api_mutex_ 保护）；非阻塞 RequestPlay() 放无锁槽
    if (source_ != nullptr) {
        session_source_ = std::move(source_);
        if (PlayerSource* stale = req_source_.exchange(nullptr, std::memory_order_acquire)) {
            ESP_LOGW(TAG, "丢弃被同步 Play 覆盖的 RequestPlay 源");
            delete stale;
        }
    } else if (PlayerSource* raw = req_source_.exchange(nullptr, std::memory_order_acquire)) {
        session_source_.reset(raw);
    } else {
        session_source_.reset();
    }
    rx_off_         = 0;
    rx_len_         = 0;
    eof_            = false;
    finish_sent_    = false;
    paused_         = false;
    prebuffer_done_ = (cfg_.prebuffer_bytes == 0);
    stream_err_     = ESP_OK;
    stream_err_msg_[0] = '\0';

    applied_volume_ = volume_.load();
    player_.SetVolume(applied_volume_);

    if (session_source_ == nullptr) {
        SetState(State::kError);
        NotifyError(ESP_ERR_INVALID_ARG, "player source is null");
        return false;
    }

    esp_err_t err = session_source_->Open();
    if (err != ESP_OK) {
        // Open 失败交给 source 析构清理，不再重复 Close
        session_source_.reset();
        SetState(State::kError);
        NotifyError(err, "source open failed");
        return false;
    }

    err = player_.Start(start_type_.load());
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "StreamPlayer Start failed: %s", esp_err_to_name(err));
        AbortSession(err, "player start failed");
        return false;
    }
    session_active_ = true;
    SetState(State::kPlaying);
    return true;
}

/// @brief 推进一步播放会话
MyPlayer::StepResult MyPlayer::SessionStep()
{
    // 退出、停止处理
    if (exit_req_.load() || stop_req_.exchange(false)) {
        session_active_ = false;
        paused_         = false;
        player_.Stop();
        CloseSessionSource();
        SetState(State::kIdle);
        return StepResult::kEnded;
    }

    // 音量变化：驱动线程里同步给 StreamPlayer
    const uint8_t vol = volume_.load();
    if (vol != applied_volume_) {
        applied_volume_ = vol;
        player_.SetVolume(vol);
    }

    // 暂停：停住后本 step 直接返回，不读源、不 Pump；Resume/Stop 的唤醒会再进 step
    if (pause_req_.load()) {
        if (!paused_) {
            player_.Pause();
            paused_ = true;
            SetState(State::kPaused);
        }
        return StepResult::kIdle;
    }

    if (paused_) {
        player_.Resume();
        paused_ = false;
        SetState(State::kPlaying);
    }

    // 本轮是否有推进（送入 ring 或写出 sink 的字节）。sink/ring 满属正常背压，
    // 本轮什么都不动时返回 kIdle，让驱动器按节拍/空闲间隔再来，避免忙等空转。
    bool progressed = false;

    // 1. 将上次 ring 的喂完
    if (rx_off_ < rx_len_) {
        const size_t written = player_.Feed(rx_buf_.data() + rx_off_, rx_len_ - rx_off_);
        if (written > 0) progressed = true;
        rx_off_ += written;
        if (rx_off_ >= rx_len_) {
            rx_off_ = 0;
            rx_len_ = 0;
        }
    }

    // 2. 缓冲有空位、源未结束：从源读一块并喂进去
    if (rx_off_ == rx_len_ && !eof_) {
        const size_t room = player_.Writable();
        if (room > 0) {
            const size_t cap = std::min(room, rx_buf_.size());
            size_t got = 0;
            const PlayerSourceStatus st = session_source_->Read(rx_buf_.data(), cap, got);
            if (st == PlayerSourceStatus::kData && got > 0) {
                got = std::min(got, cap);
                const size_t written = player_.Feed(rx_buf_.data(), got);
                if (written > 0) progressed = true;
                if (written < got) {
                    rx_off_ = written;
                    rx_len_ = got;
                }
            } else if (st == PlayerSourceStatus::kEof) {
                eof_ = true;
            } else if (st == PlayerSourceStatus::kError) {
                AbortSession(ESP_FAIL, "source read failed");
                return StepResult::kEnded;
            }
            // kNoData：本轮不喂，交给驱动按空闲节奏稍后再试
        }
    }

    // 3. 源已经读完、缓冲区中数据已喂完：发送 EOF
    if (eof_ && rx_off_ == rx_len_ && !finish_sent_) {
        player_.Finish();
        finish_sent_ = true;
    }

    // 4. 预缓冲处理
    if (!prebuffer_done_) {
        // 填够 prebuffer_bytes（或源已结束）才真正开始 Pump
        if (eof_ || player_.Buffered() >= cfg_.prebuffer_bytes) {
            prebuffer_done_ = true;
        }
    }

    // 5. 解码泵推（sink 非阻塞写入，写不进的部分由解码器保留、下一拍按背压续写）
    size_t pumped = 0;
    if (prebuffer_done_) {
        pumped = player_.Pump();
        if (pumped > 0) progressed = true;
        const StreamPlayer::State ps = player_.state();
        if (ps == StreamPlayer::State::kEos) {
            // 自然播完：不关输出设备（保持 kEos），下一段 Play 可直接衔接
            session_active_ = false;
            paused_         = false;
            CloseSessionSource();
            SetState(State::kEos);
            return StepResult::kEnded;
        }
        if (ps == StreamPlayer::State::kError) {
            const esp_err_t code = stream_err_ != ESP_OK ? stream_err_ : ESP_FAIL;
            const char* msg = stream_err_msg_[0] != '\0' ? stream_err_msg_ : "decode error";
            AbortSession(code, msg);
            return StepResult::kEnded;
        }
    }

    // 6. 本轮没有任何推进（sink/ring 满形成背压，或源暂无数据）：返回空闲等下一拍
    return progressed ? StepResult::kBusy : StepResult::kIdle;
}

/// @brief 取消播放会话
void MyPlayer::AbortSession(esp_err_t code, const char* msg)
{
    session_active_ = false;
    paused_         = false;
    player_.Stop();
    CloseSessionSource();
    SetState(State::kError);
    NotifyError(code, msg);
}

/// @brief 关闭播放会话的输入源
void MyPlayer::CloseSessionSource()
{
    if (session_source_ != nullptr) {
        session_source_->Close();
        session_source_.reset();
    }
}

/// @brief 设置播放状态，触发状态变化回调（如有）
void MyPlayer::SetState(State next)
{
    const State prev = state_.exchange(next);
    if (prev == next) {
        return;
    }
    EmitStateCallback(next);
}

/// @brief 触发状态变化回调（如有）
void MyPlayer::EmitStateCallback(State state)
{
    std::function<void(State)> cb;
    {
        std::lock_guard<std::mutex> lock(cb_mutex_);
        cb = state_cb_;
    }
    if (cb) cb(state);
}

/// @brief 统一错误处理，触发错误回调（如有）
void MyPlayer::NotifyError(esp_err_t code, const char* msg)
{
    ESP_LOGE(TAG, "playback error: %s (%s)", esp_err_to_name(code), msg != nullptr ? msg : "");
    std::function<void(esp_err_t, const char*)> cb;
    {
        std::lock_guard<std::mutex> lock(cb_mutex_);
        cb = error_cb_;
    }
    if (cb) {
        cb(code, msg != nullptr ? msg : "");
    }
}

/// @brief 等待播放器状态变为目标状态
/// @note 这是一个阻塞函数
bool MyPlayer::WaitForState(State target, uint32_t timeout_ms) const
{
    const TickType_t start = xTaskGetTickCount();
    const TickType_t limit = pdMS_TO_TICKS(timeout_ms);
    while (state_.load() != target) {
        if ((xTaskGetTickCount() - start) >= limit) {
            return false;
        }
        vTaskDelay(1);
    }
    return true;
}

/// @brief 判断当前任务是否为播放器任务
bool MyPlayer::OnDriverThread() const
{
#if CONFIG_MY_PLAYER_DRIVER_TASK
    return task_ != nullptr && xTaskGetCurrentTaskHandle() == task_;
#else
    return MyBackground::GetInstance().OnBackgroundThread();
#endif
}
