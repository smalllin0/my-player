#ifndef MY_PLAYER_H
#define MY_PLAYER_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "my_audio.h"
#include "sdkconfig.h"
#if CONFIG_MY_PLAYER_DRIVER_BG
#include "esp_timer.h"
#endif

/// 本组件对外唯一头文件，包含三个类：
///   - MyPlayer      ：单曲驱动 + 数据源 + 状态机
///   - AudioLibrary  ：多目录递归扫描曲库、目录即分类、检索（必需部分）
///   - AudioPlaylist ：队列、随机、指定路径播放策略（必需部分）
///
/// 本组件在 my-audio-player 上补一层「驱动 + 数据源 + 状态机」：
///
///     数据源（文件 / HTTP 流 / 内存…）
///            │  Read()
///            ▼
///     驱动线程：Feed() → Pump() → 节拍由 sink 背压 + 驱动等待决定
///            │
///            ▼
///     my-audio-player（解码 + 重采样 + 固定输出格式）
///            │
///            ▼
///     AudioSink（I2S / 板级 codec 适配）
///
/// 两种驱动方式（Kconfig 编译期二选一，未选中的驱动不进编译）：
///   - Driver::kTask（CONFIG_MY_PLAYER_DRIVER_TASK，默认）：组件自建一个 FreeRTOS
///     播放任务（栈/优先级/核可配），播放期间独占该任务，不与其他组件争执行线程。
///   - Driver::kBackground（CONFIG_MY_PLAYER_DRIVER_BG）：不建任务，把「每次推进一小步」
///     调度到 my-background 的共享后台线程上执行，周期节拍由 esp_timer 提供。省下一份
///     任务栈（默认 8 KB），代价是播放步进与其它后台任务（HTTP 回调等）共享同一条线程。
///   PlayerConfig::driver 必须与实际编译的驱动一致，否则 Init() 返回 ESP_ERR_NOT_SUPPORTED。
///
/// 设计边界：
///   - 不内置任何网络/TLS 依赖；网络流由调用方实现 PlayerSource 注入。
///   - 非单例，可同时创建多个实例（后续做双流/混音时由上层组合）。

/// @brief 数据源读取结果
enum class PlayerSourceStatus : uint8_t {
    kData,      // 读到数据（out_read > 0）
    kNoData,    // 暂无数据（如网络读超时），稍后重试；不算流结束
    kEof,       // 流结束
    kError,     // 出错，中断本次播放并回调 OnError
};

/// @brief 数据源接口（文件 / HTTP 流 / 内存等）
/// @note Open / Read / Close 都在驱动线程里调用，实现无需加锁。
///       Read 必须尽快返回（建议内部读超时 ≤ 100 ms，或直接非阻塞），
///       否则 Stop()/Pause()/Play() 无法及时响应；
///       在 Driver::kBackground 下还会阻塞共享的后台线程。
///       Close 可能在 Open 未调用/已失败时被调用，需保证幂等。
class PlayerSource {
public:
    virtual ~PlayerSource() = default;

    /// @brief 打开数据源（例如 fopen / 建立 HTTP 连接）
    virtual esp_err_t Open() = 0;

    /// @brief 读取最多 capacity 字节
    /// @param out_read 实际读到的字节数
    /// @return kData 有数据；kNoData 暂无数据；kEof 流结束；kError 出错
    virtual PlayerSourceStatus Read(uint8_t* buf, size_t capacity, size_t& out_read) = 0;

    /// @brief 关闭数据源并释放相关资源
    virtual void Close() = 0;
};


/// @brief 本地文件数据源
/// @note VFS，无需关注文件系统
class FilePlayerSource : public PlayerSource {
public:
    explicit FilePlayerSource(std::string path);
    ~FilePlayerSource() override;

    esp_err_t           Open() override;
    PlayerSourceStatus  Read(uint8_t* buf, size_t capacity, size_t& out_read) override;
    void                Close() override;

private:
    std::string path_;
    FILE*       file_ = nullptr;
};

/// @brief 流式音频播放器
/// @note 回调（OnState / OnError / OnFormat）在驱动线程中执行
///          （kTask 模式为播放任务；kBackground 模式为 my-background 后台线程），
///          不要在回调里调用 Play()/Stop()/Pause()/Resume()（会返回 ESP_ERR_INVALID_STATE），
///          也不要长时间阻塞（会卡住播放节拍，bg 模式下还会卡住其它后台任务）。
class MyPlayer {
public:
    /// @brief 播放状态
    enum class State : uint8_t {
        kIdle,          // 空闲（未播放 / 已 Stop）
        kStarting,      // Play 已受理，驱动线程正在打开数据源、启动解码
        kPlaying,       // 正在播放
        kPaused,        // 已暂停（输出时钟已停，不消耗数据）
        kEos,           // 本段流自然播完；输出设备保持打开，可直接 Play 下一段实现近似无缝
        kError,         // 打开数据源或解码出错；可再次 Play 或 Stop
    };

    /// @brief 驱动方式
    enum class Driver : uint8_t {
        kTask,        // 独立播放任务（CONFIG_MY_PLAYER_DRIVER_TASK）
        kBackground,  // bg方式，省内存（可能需要调整一些参数以适应后台队列出现长耗时任务的不可控影响）
    };

    /// @brief 初始化配置
    struct PlayerConfig {
        AudioSink*  sink{nullptr};                                  // 音频输出接口（必填）
        PcmFormat   output_format{};                                // 固定输出格式；全 0 表示首段锁定
        uint32_t    input_ring_kb{0};                               // 输入 ring（KB）；0 -> 默认
        uint32_t    pcm_buf_kb{0};                                  // PCM 缓冲（KB）；0 -> 默认
        uint32_t    pump_slice_ms{CONFIG_MY_PLAYER_PUMP_SLICE_MS};
        uint32_t    read_chunk_bytes{CONFIG_MY_PLAYER_READ_CHUNK_BYTES};  // 每次向源读取的最大字节数
        uint32_t    prebuffer_bytes{0};                             // 预缓冲字节数（开播前至少预缓冲的字节数（0 = 不预缓冲），避免网络流延迟中断）

        uint32_t    task_stack{CONFIG_MY_PLAYER_TASK_STACK};
        UBaseType_t task_priority  = static_cast<UBaseType_t>(CONFIG_MY_PLAYER_TASK_PRIORITY);
        int8_t      task_core{CONFIG_MY_PLAYER_TASK_CORE};          // -1 = 不绑核
#if CONFIG_MY_PLAYER_DRIVER_BG
        Driver      driver{Driver::kBackground};                    // 与编译期驱动一致
#else
        Driver      driver{Driver::kTask};                          // 与编译期驱动一致
#endif
        uint32_t    bg_tick_ms{CONFIG_MY_PLAYER_BG_TICK_MS};
        uint32_t    idle_delay_ms{CONFIG_MY_PLAYER_IDLE_DELAY_MS};  // 源暂无数据时的重试间隔
    };

    MyPlayer() = default;
    ~MyPlayer();

    MyPlayer(const MyPlayer&)            = delete;
    MyPlayer& operator=(const MyPlayer&) = delete;


    esp_err_t Init(const PlayerConfig& cfg);
    esp_err_t Play(std::unique_ptr<PlayerSource> source, StreamType type = StreamType::kAuto);
    esp_err_t PlayFile(const std::string& path, StreamType type = StreamType::kAuto);
    esp_err_t Pause();
    esp_err_t Resume();
    esp_err_t Stop();
    void    SetVolume(uint8_t percent);
    uint8_t Volume() const;
    State state() const { return state_.load(); }
    void OnState(std::function<void(State)> cb);
    void OnError(std::function<void(esp_err_t, const char*)> cb);
    void OnFormat(std::function<void(const PcmFormat&, StreamType)> cb);

private:
    /// @brief 单步推进结果
    enum class StepResult : uint8_t {
        kBusy,   // 会话进行中，本轮有进展（kTask 模式立刻进入下一轮）
        kIdle,   // 会话进行中，本轮无可做（暂停 / 数据暂缺 / DMA 满），等唤醒或下一个节拍
        kEnded,  // 会话已结束（kIdle / kEos / kError），驱动可停下
    };

#if CONFIG_MY_PLAYER_DRIVER_TASK
    static void TaskEntry(void* arg);
    void TaskLoop();
#endif
#if CONFIG_MY_PLAYER_DRIVER_BG
    struct BgStepTask;  // my-background 任务节点（定义在 .cc）
    static void BgTimerCb(void* arg);
    void BackgroundStep();
    void ScheduleBgStep();
    void StartBgTick();
    void StopBgTick();
    void OnBgStepRun(uint32_t gen);
    void OnBgStepGone(uint32_t gen);
#endif

    StepResult StepOnce();
    bool       BeginSession();
    StepResult SessionStep();
    void       AbortSession(esp_err_t code, const char* msg);
    void       CloseSessionSource();

    void SetState(State next);
    void EmitStateCallback(State state);
    void NotifyError(esp_err_t code, const char* msg);
    void WakeDriver();
    bool WaitForState(State target, uint32_t timeout_ms) const;
    bool OnDriverThread() const;

    PlayerConfig cfg_{};                                // 播放配置
    StreamPlayer player_;                               // 底层使用的播放器
    char stream_err_msg_[64] = {};                      // 底层流错误详细信息
    std::vector<uint8_t> rx_buf_;                       // 读取暂存区
    std::function<void(State)>                          state_cb_;
    std::function<void(esp_err_t, const char*)>         error_cb_;
    std::function<void(const PcmFormat&, StreamType)>   format_cb_;
    mutable std::mutex api_mutex_;                      // 序列化 Init/Play/Stop/Pause/Resume/析构
    mutable std::mutex cb_mutex_;                       // 回调保护
    std::unique_ptr<PlayerSource> session_source_;      // 当前正在播放的数据源
    std::unique_ptr<PlayerSource> source_;              // 播放源，Play() 设置、驱动线程接管
    size_t       rx_off_            = 0;                // 读取偏移
    size_t       rx_len_            = 0;                // 缓冲区大小
    esp_err_t    stream_err_        = ESP_OK;           // 底层流错误代码
#if CONFIG_MY_PLAYER_DRIVER_TASK
    TaskHandle_t task_ = nullptr;                       // 独立任务模式句柄
#endif
#if CONFIG_MY_PLAYER_DRIVER_BG
    // ---- Driver::kBackground 专用成员 ----
    mutable std::mutex    bg_mutex_;                      // 投递保护 bg_stopping_/bg_gen_
    std::atomic<uint32_t> bg_queued_gen_{0};              // 已投递，未运行的 step
    std::atomic<int>      bg_inflight_{0};                // 已投递的节点数
    uint32_t              bg_gen_ = 0;                    // step 编号
    esp_timer_handle_t    bg_timer_ = nullptr;            // 时钟句柄
#endif

    bool                    initialized_ = false;         // 初始化标志
    bool                    session_active_ = false;      // 会话是否在进行中
    bool                    eof_               = false;   // 是否到达流末尾（Read 返回 kEof）
    bool                    finish_sent_       = false;   // 流是否发送完毕
    bool                    paused_            = false;   // 驱动线程是否已暂停
    bool                    prebuffer_done_    = true;    // 预缓存是否完成
    uint8_t                 applied_volume_    = 0;       // 当前音频音量
    std::atomic<StreamType> start_type_{StreamType::kAuto}; // 流类型
    std::atomic<uint8_t>    volume_{80};                  // 软件音量
    std::atomic<State>      state_{State::kIdle};         // 播放状态
    std::atomic<bool>       pending_play_{false};         // 是否有新的播放请求
    std::atomic<bool>       stop_req_{false};             // 停止请求
    std::atomic<bool>       pause_req_{false};            // 暂停请求
    std::atomic<bool>       exit_req_{false};             // 退出请求（两种驱动共用于中止会话）
#if CONFIG_MY_PLAYER_DRIVER_TASK
    std::atomic<bool>       task_exited_{false};          // 任务退出
#endif
#if CONFIG_MY_PLAYER_DRIVER_BG
    std::atomic<bool>       bg_stopping_{false};          // 是否结束（禁投 step）
    bool                    bg_tick_running_ = false;     // 时钟启动标志
#endif
};



/// @brief 本地曲库（多根目录 + 递归扫描 + 目录即分类）
/// @note 曲目与分类的索引/检索
class AudioLibrary {
public:
    static constexpr size_t kMaxDepth{CONFIG_MY_PLAYER_LIBRARY_SCAN_DEPTH};             // 最大扫描深度
    static constexpr size_t kMaxRoots{CONFIG_MY_PLAYER_LIBRARY_MAX_ROOTS};              // 最大曲库目录数
    static constexpr size_t kMaxFiles{CONFIG_MY_PLAYER_LIBRARY_MAX_FILES};              // 最大曲目数
    static constexpr size_t kMaxCategories{CONFIG_MY_PLAYER_LIBRARY_MAX_CATEGORIES};    // 最大分类数
    static constexpr const char* kCacheName{".my_player.idx"};                          // 每根目录的 TSV 缓存文件名

    /// @brief 分类摘要（轻量，用于列表/随机挑类别）
    struct Category {
        std::string name;   // 展示名，重名时带 (2) 后缀
        std::string path;   // 绝对路径，如 "/sdcard/儿歌"
        size_t      songs;  // 该分类直属的音频文件数
    };

    /// @brief 搜索结果
    /// @note 按匹配度降序排列
    struct Match {
        int         score;  // 相关度，越高越可信；按目录顺序列出时为 0
        std::string name;   // 文件名（不含目录、不含扩展名）
        std::string path;   // 绝对路径，可直接交给 AudioPlaylist::PlayPath
    };

    AudioLibrary() = default;
    ~AudioLibrary();
    AudioLibrary(const AudioLibrary&)            = delete;
    AudioLibrary& operator=(const AudioLibrary&) = delete;

    esp_err_t AddRoot(const std::string& path);
    bool RemoveRoot(const std::string& path);
    std::vector<std::string> Roots() const;
    esp_err_t StartScan();
    bool Ensure();
    bool Ready() const { return ready_.load(); }
    bool Scanning() const { return scanning_.load(); }

    std::vector<Category> Categories() const;
    bool PickRandomCategory(Category* out) const;
    /// @brief 取某分类内的曲目（含其子目录），最多 limit 首（绝对路径）
    std::vector<std::string> FilesOf(const std::string& category_path, size_t limit) const;
    std::vector<Match> Search(const std::string& keyword, size_t limit,
                              size_t* total_matches = nullptr) const;
    std::vector<Match> AllSongs(size_t* total_songs = nullptr, size_t limit = 0) const;
    std::vector<std::string> RandomSongs(size_t count) const;
    static bool IsAudioFile(const std::string& path);
    static const char* const* AudioExtensions();

private:
    static void ScanTaskEntry(void* arg);
    void ScanWithUnlock();   

    mutable std::mutex       mtx_;
    std::vector<std::string> roots_;             // 曲库根目录表
    std::atomic<bool>        ready_{false};      // 缓存头是否已校验有效
    std::atomic<bool>        scanning_{false};   // 后台扫描任务是否在跑
};


/// @brief 播放队列 + 策略
class AudioPlaylist {
public:
    /// @brief 队列回放模式
    enum class Mode : uint8_t {
        kSequential,  // 顺序播放，放完停止
        kLoop,        // 整队循环
        kShuffle,     // 随机洗牌（每轮循环重新洗牌，避免第二遍顺序相同）
        kRepeatOne,   // 单曲循环
    };

    explicit AudioPlaylist(MyPlayer& player);
    ~AudioPlaylist();
    AudioPlaylist(const AudioPlaylist&)            = delete;
    AudioPlaylist& operator=(const AudioPlaylist&) = delete;

    void SetPlaybackGate(std::function<bool()> gate);
    void SetOutputKeepAlive(std::function<void()> fn);
    void SetOnPlaybackStart(std::function<void()> fn);

    bool PlayPath(const std::string& path);
    bool PlayFiles(std::vector<std::string> files, Mode mode = Mode::kSequential, bool append = false);
    bool PlayCategory(const AudioLibrary& lib, const std::string& category_path, Mode mode = Mode::kSequential);
    bool PlayLibrary(const AudioLibrary& lib, Mode mode = Mode::kSequential);
    bool PlayRandom(const AudioLibrary& lib, size_t count = 0);

    void Stop();
    void Pause();
    void Resume();
    void SetVolume(uint8_t percent);
    uint8_t Volume() const { return volume_.load(); }
    void SetMode(Mode mode);
    Mode mode() const { return static_cast<Mode>(mode_.load()); }

    bool IsPlaying() const { return playing_.load(); }
    bool IsPaused() const { return paused_.load(); }
    std::string CurrentFile() const;
    size_t QueueSize() const;

private:
    static void PolicyTaskEntry(void* arg);
    void PolicyLoop();
    bool TakeNext(std::string& out);
    void ResetSession();
    void ApplyPause(bool want);
    bool GateOpen() const { return playback_gate_ ? playback_gate_() : true; }

    MyPlayer&                   player_;
    std::function<bool()>       playback_gate_;
    std::function<void()>       output_keep_alive_;
    std::function<void()>       on_playback_start_;
    mutable std::mutex          queue_mutex_;
    std::mutex                  session_mutex_;
    std::vector<std::string>    queue_;                 // 播放队列
    std::string                 current_;               // 当前播放文件
    size_t                      queue_index_{0};        // 当前播放文件在队列中的位置
    std::atomic<TaskHandle_t>   task_{nullptr};

    std::atomic<uint8_t>    mode_{static_cast<uint8_t>(Mode::kSequential)};
    std::atomic<uint8_t>    volume_{80};
    std::atomic<bool>       playing_{false};
    std::atomic<bool>       paused_{false};
    std::atomic<bool>       stop_req_{false};
    std::atomic<bool>       user_pause_{false};
    bool                    loop_{false};
    bool                    shuffle_{false};
};

#endif  // MY_PLAYER_H
