# my-player

**对外唯一头文件 `include/my_player.h`**，包含三个类：

| 类 | 职责 |
|---|---|
| `MyPlayer` | 单曲流引擎：`my-audio-player` 的带驱动封装，读数据源、喂解码器、推进输出、暂停/恢复/停止、音量同步 |
| `AudioLibrary` | 本地文件曲库（组件必需部分）：多根目录递归扫描、目录即分类、缓存、检索与随机挑曲 |
| `AudioPlaylist` | 播放队列与策略（组件必需部分）：队列、循环、随机洗牌、指定路径播放，组合 `MyPlayer` |

`MyPlayer` 层：调用方只需要给一个「数据源」（本地文件、自定义网络流），
剩下的读数据、喂解码器、推进输出、暂停/恢复/停止、音量同步由组件内部的驱动完成。

默认使用**独立任务驱动**（组件自建一个 FreeRTOS 播放任务）；也可以可选地切到
**my-background 后台驱动**（不建任务，把「每次推进一小步」投递到 my-background 的共享后台线程，
由 esp_timer 提供周期节拍）。

```text
数据源（FilePlayerSource / 你的 HttpSource / 内存……）
        │  PlayerSource::Read()
        ▼
驱动线程（默认：独立播放任务；可选：my-background 后台线程 + 周期节拍）
        │  Feed() → Pump()，暂停时停 Pump，EOS 时 Finish + 排空
        ▼
  my-audio-player（解码 + 重采样 + 固定输出格式，不建任务）
        │  AudioSink::Write()（非阻塞，写满则下一轮/下一节拍继续）
        ▼
  AudioSink（I2sSink / 板级 codec 适配层）
```

## 定位与边界

| 做 | 不做 |
|---|---|
| 默认管理一个独立播放任务（栈 / 优先级 / 核可配）；可选交给 my-background 后台驱动 | 不建网络/TLS 连接：**不依赖任何 HTTP 组件** |
| 从 `PlayerSource` 拉数据、`Feed`/`Pump` 循环、背压、预缓冲 | 不含混音（双流同时出声，交 `my-audio-mixer`） |
| `Play/PlayFile/Pause/Resume/Stop/SetVolume` + 状态/错误回调 | `MyPlayer` 不管队列/让路策略（由 `AudioPlaylist` 用 `Pause/Resume/SetVolume` 驱动） |
| 提供 `FilePlayerSource`（POSIX `fopen/fread`，走 VFS） | 不认识 `AudioCodec`/`AudioService`/`AudioOutput` |
| 非单例：每个实例独立驱动 + 独立 `StreamPlayer` | 暂不含混音（双流同时出声） |

与 `my-audio-player` 的关系：后者明确「不建任务、要求 `Feed`/`Pump` 同线程」，本组件把
「驱动 + 数据源 + 状态机」补上，所有 `StreamPlayer` 调用都发生在同一个驱动线程里。

## 驱动方式

驱动方式由 Kconfig **编译期二选一**（`menuconfig → MyPlayer 组件配置 → 播放驱动方式`），
`PlayerConfig::driver` 的默认值随之变化，且必须与编译期选中的一致，否则 `Init()` 返回
`ESP_ERR_NOT_SUPPORTED`：

| 方式 | Kconfig 符号 | 说明 | 适用 |
|---|---|---|---|
| `Driver::kTask`（默认） | `CONFIG_MY_PLAYER_DRIVER_TASK` | 组件首次 `Play` 时创建持久播放任务（栈/优先级/核来自 `task_*` 配置），播放期间独占该任务 | 需要稳定播放节拍、不希望播放受其他后台任务影响 |
| `Driver::kBackground` | `CONFIG_MY_PLAYER_DRIVER_BG` | 不建任务。每次只推进「一小步」，由 esp_timer 周期（`bg_tick_ms`）把步进投递到 `my-background` 的共享后台线程；暂停/空闲时自动停表，不产生周期唤醒。省下一份任务栈（默认 8 KB） | 资源紧张、已接入 `my-background`、且能接受播放与其他后台任务共享同一条线程 |

**未选中的驱动完全不进编译**：选 `kTask` 时，后台驱动的实现、实例成员以及 `esp_timer` /
`my-background` 依赖全部编掉；选 `kBackground` 时，独立播放任务的实现（`TaskEntry` /
`TaskLoop` / `xTaskCreatePinnedToCore` / `task_` / `task_exited_` 等）也全部编掉，只保留
`freertos` 基础依赖（`WaitForState` 用）。两种配置各自省下对应的代码体积与实例内存。

`Driver::kBackground` 的约束（因为 `my-background` 是单线程、串行消费、要求 `Run()` 不阻塞）：

- `PlayerSource::Read` 必须尽快返回（建议 ≤ 100 ms 或非阻塞）；`Open()` 也不应长时间阻塞，
  否则会卡住 `my-background` 上排队的其它任务（HTTP 回调等）。
- 状态/错误/格式回调在**后台线程**里执行，同样不要阻塞、不要调用控制接口
  （`Play/Pause/Resume/Stop` 会返回 `ESP_ERR_INVALID_STATE`）；在其它 `my-background`
  任务里也不要直接调用这四个控制接口（同样返回 `ESP_ERR_INVALID_STATE`，否则等待自身会死锁）。
- 播放步进本身不会 `vTaskDelay` 死等：无进展的一步立即返回，等下一个 `bg_tick_ms` 节拍。
- `task_stack` / `task_priority` / `task_core` 在 bg 模式下被忽略。
- 若宿主工程本身没有定义 `BgLock::mux`（my-background 头只声明未定义），my-player 提供了一个
  弱定义兜底；宿主已有强定义（如 xiaozhi 的 `application.cc`）时链接器会优先采用强定义。

```cpp
MyPlayer::PlayerConfig cfg;
cfg.sink = &s_sink;
cfg.driver = MyPlayer::Driver::kBackground;   // 需先在 Kconfig 选 CONFIG_MY_PLAYER_DRIVER_BG
cfg.bg_tick_ms = 5;                           // 可选：节拍周期（默认 CONFIG_MY_PLAYER_BG_TICK_MS）
s_player.Init(cfg);
```

## 快速上手：播放本地文件

```cpp
#include "my_player.h"
#include "my_audio.h"

static I2sSink  s_sink({.pin_bclk = 4, .pin_ws = 5, .pin_dout = 6});
static MyPlayer s_player;

void player_init()
{
    s_player.OnState([](MyPlayer::State st) { /* kPlaying / kEos / kError ... */ });
    s_player.OnError([](esp_err_t err, const char* msg) {
        ESP_LOGE("app", "play error: %s (%s)", esp_err_to_name(err), msg);
    });
    s_player.Init({.sink = &s_sink});   // 默认 Driver::kTask
}

void play_music()
{
    s_player.PlayFile("/sdcard/music/song.mp3");      // 异步受理；失败走 OnError
}

void pause_resume()
{
    s_player.Pause();
    s_player.Resume();
}

void stop()
{
    s_player.Stop();                                  // 同步：关闭输出设备后返回
}
```

连续播放多首：上一首自然结束进入 `kEos`（输出设备保持打开），直接再 `PlayFile()` 下一首即可
衔接；真正不再播放时调用 `Stop()` 关闭设备（避免 I2S 一直输出静音、功放常开）。

## 自定义数据源（例如 HTTP 流）

`PlayerSource` 只有三个方法，`Open/Read/Close` 都在驱动线程里调用：

```cpp
class HttpSource : public PlayerSource {
public:
    esp_err_t Open() override;                          // 建连（或留到首次 Read 懒建）
    PlayerSourceStatus Read(uint8_t* buf, size_t cap, size_t& out) override;
    void Close() override;
private:
    // esp_http_client_handle_t / aw::AsyncHttpClient* ...
};
```

`Read` 的约定（**最关键**）：

- 有数据 → 写进 `buf`，`out = 字节数`，返回 `kData`；
- 暂时没数据（例如读超时）→ 返回 `kNoData`，驱动稍后重试（kTask：等 `idle_delay_ms`；
  kBackground：等下一个 `bg_tick_ms` 节拍），**不算结束**；
- 读超时建议 ≤ 100 ms（或直接用非阻塞客户端），这样 `Stop()`/`Pause()` 才能及时响应；
- 流结束 → 返回 `kEof`；出错 → `kError`（会触发 `OnError` 并进入 `kError`）。

网络流建议在 `PlayerConfig` 里打开预缓冲，避免连上后立刻欠载断续：

```cpp
MyPlayer::PlayerConfig cfg;
cfg.sink            = &s_sink;
cfg.prebuffer_bytes = 4096;          // 先在 ring 里攒够 4 KB 再开始 Pump
cfg.read_chunk_bytes = 2048;
s_player.Init(cfg);
s_player.Play(std::make_unique<HttpSource>("http://example.com/stream.mp3"));
```

## 状态机

```text
            Play()               源打开 + Start 成功
  kIdle ───────────▶ kStarting ──────────────────────▶ kPlaying
   ▲  ▲                  │ 打开/启动失败                    │   ▲
   │  │                  ▼                                Pause()/Resume()
   │  │               kError ◀──── 读/解码出错            ▼   │
   │  │                  │                              kPaused
   │  └──── Stop() ──────┤ (Stop 关闭设备、清源)
   │                     │
   │   Stop()            │ 源 EOF + 解码排空
   └────────────────── kEos（设备保持打开，可直接再 Play）
```

- `Play()` 是**异步**的：返回 `ESP_OK` 仅表示已受理；数据源打不开、格式不支持等通过
  `OnError` + `kError` 通知。若当前正在播放/暂停，会先同步 `Stop` 上一段再开始。
- `Stop()` 是**同步**的：等驱动线程关闭设备、释放数据源、状态回到 `kIdle` 后返回
  （超时 2 s 返回 `ESP_ERR_TIMEOUT`，常见原因是 `PlayerSource::Read` 阻塞太久）。
- `Pause()` / `Resume()` 同步等到 `kPaused` / `kPlaying` 才返回。
- **回调在驱动线程里执行**（kTask 模式为播放任务，kBackground 模式为 my-background 线程），
  不要在回调中调用 `Play/Stop/Pause/Resume`（会返回 `ESP_ERR_INVALID_STATE`）；
  回调里也不要阻塞（例如长时间等待、写 Flash），否则会影响播放节拍；bg 模式下还会卡住其它后台任务。

## 曲库与播放列表

`AudioLibrary` 与 `AudioPlaylist` 是组件**必需部分**（无编译开关），和 `MyPlayer` 一并从
`my_player.h` 暴露。两者只依赖 POSIX VFS（`opendir`/`fopen`），不认识 SdCard/文件系统类型：
任何挂载到 VFS 的存储（SD 卡 / SPIFFS / U 盘）只要给绝对路径即可加入曲库，天然支持多个库。

### AudioLibrary：多目录递归扫描 + 目录即分类

```cpp
AudioLibrary lib;
lib.AddRoot("/sdcard/music");          // 可多次调用，支持多个根目录
lib.AddRoot("/sdcard/儿歌");
lib.StartScan();                       // 后台异步扫描（独立任务），或 lib.Ensure() 同步确保就绪

for (auto& c : lib.Categories()) { /* c.name / c.path / c.songs */ }
auto hits = lib.Search("晴天", 20);    // 歌名/路径模糊搜索，按匹配度降序
auto files = lib.FilesOf("/sdcard/music/周杰伦", 100);  // 分类下曲目的绝对路径列表
size_t total = 0;
auto all = lib.AllSongs(&total);       // limit=0 不限制数量，total 为全库真实总数
```

- **分类约定**：一个「含音频文件的目录」即一个分类（目录基名作展示名，重名带 `(2)` 后缀），
  不做 tag 数据库、零元数据成本。`Category::songs` 是该目录直属音频文件数。
- **`AllSongs(&total, limit)`**：`limit=0` 表示不限制返回数量，`total_songs` 始终返回全库真实总数。
- **缓存**：每个根目录扫完写一份隐藏 TSV 缓存（文件名固定为 `AudioLibrary::kCacheName`，
  即 `.my_player.idx`），开机先加载、失效再重扫。文件头记录「根目录直接子项数」作为失效校验
  （换卡/增删后自动重扫）；纯文本不依赖 cJSON。
- 递归深度 / 根目录 / 曲目 / 分类上限见下方 Kconfig。

### AudioPlaylist：队列、随机、指定路径播放

组合一个已 `Init()` 的 `MyPlayer`，所有曲目最终都交给 `MyPlayer::Play` 播放，
单曲驱动/解码/DMA 输出不重复实现：

```cpp
AudioPlaylist pl(player);

// 指定单个文件路径播放（需求 4）
pl.PlayPath("/sdcard/music/晴天.mp3");
// 播放某分类 / 整库 / 随机
pl.PlayCategory(lib, "/sdcard/music/周杰伦", AudioPlaylist::Mode::kLoop);
pl.PlayLibrary(lib, AudioPlaylist::Mode::kSequential);
pl.PlayRandom(lib, 10);                 // 随机挑 10 首；count=0 表示整库随机

pl.SetMode(AudioPlaylist::Mode::kShuffle);  // 每轮循环重新洗牌，避免第二遍顺序相同
pl.Pause(); pl.Resume(); pl.SetVolume(80); pl.Stop();
```

- **回放模式**：`kSequential` / `kLoop` / `kShuffle`（每轮重新洗牌）/ `kRepeatOne`。
- **让路策略留给宿主**：通过三个回调注入，本组件不出现 `DeviceState`/`AudioMixerBus`/`Application`：
  - `SetPlaybackGate([]{ return /* 允许出声 */ true; })`：播放闸门（策略谓词），每 50ms 轮询，返回 false 时暂停让路；
  - `SetOutputKeepAlive([]{ /* 续期功耗定时器 */ })`：输出保活通知，出声期间周期回调；
  - `SetOnPlaybackStart([]{ /* 主动退出聆听 */ })`：开播前一次性事件，供宿主接管会话。

### 源码结构（按功能拆分）

`src/` 下不把实现堆进一个文件，按职责拆分；内部共享工具放 `audio_library_internal.h`
（仅本组件 `.cc` 包含，不对外暴露）：

| 文件 | 职责 |
|---|---|
| `my_player.cc` / `my_player_source.cc` | `MyPlayer` 驱动状态机 / `FilePlayerSource` |
| `audio_library_util.cc` | 路径、归一化、打分、TSV 行读写等纯工具（扩展名判定复用 `my-audio-player` 的 `SupportedAudioExts`） |
| `audio_library_cache.cc` | TSV 缓存加载/保存（含失效校验） |
| `audio_library_scan.cc` | 根管理、POSIX 递归扫描、后台扫描任务 |
| `audio_library_query.cc` | 分类/检索/随机查询 |
| `audio_playlist.cc` | 队列与播放策略任务 |

## 配置项（Kconfig，`MyPlayer 组件配置`）

| 项 | 默认 | 说明 |
|---|---|---|
| `CONFIG_MY_PLAYER_DRIVER` | `TASK` | 驱动方式编译期二选一：`MY_PLAYER_DRIVER_TASK`（默认）或 `MY_PLAYER_DRIVER_BG`；未选中的驱动不进编译 |
| `CONFIG_MY_PLAYER_TASK_STACK` | 8192 | `kTask` 播放任务栈（字节）。解码在任务栈上做，MP3 建议 ≥ 6144，FLAC/HTTPS 更大 |
| `CONFIG_MY_PLAYER_TASK_PRIORITY` | 4 | `kTask` 播放任务优先级，别高于录音/识别等实时任务 |
| `CONFIG_MY_PLAYER_TASK_CORE` | -1 | `kTask` 绑核（-1 不绑）；双核芯片可指定 |
| `CONFIG_MY_PLAYER_PUMP_SLICE_MS` | 20 | 单次 `Pump` 最多输出时长，不能大于 DMA 缓冲时长（约 32 ms） |
| `CONFIG_MY_PLAYER_READ_CHUNK_BYTES` | 2048 | 每次向源读取的最大字节数，也是读暂存区大小 |
| `CONFIG_MY_PLAYER_IDLE_DELAY_MS` | 5 | 源返回 `kNoData` 时的重试间隔 |
| `CONFIG_MY_PLAYER_BG_TICK_MS` | 5 | `kBackground` 的周期节拍（毫秒），需明显小于 DMA 缓冲时长（约 32 ms） |
| `CONFIG_MY_PLAYER_LIBRARY_SCAN_DEPTH` | 4 | 曲库递归扫描最大深度（1 表示只扫根目录本身） |
| `CONFIG_MY_PLAYER_LIBRARY_MAX_ROOTS` | 8 | 曲库根目录数量上限（`AddRoot` 次数） |
| `CONFIG_MY_PLAYER_LIBRARY_MAX_FILES` | 4096 | 所有根目录合计收录的音频文件上限 |
| `CONFIG_MY_PLAYER_LIBRARY_MAX_CATEGORIES` | 128 | 分类数量上限（有音频文件的目录） |
| `CONFIG_MY_PLAYER_LIBRARY_SCAN_STACK` / `_PRIORITY` | 4096 / 2 | 后台扫描任务的栈与优先级（低于播放任务） |

`MyPlayer::PlayerConfig` 里这些项都能逐实例覆盖；`input_ring_kb` / `pcm_buf_kb` / `output_format`
透传给 `my-audio-player`（填 0 用 `my-audio-player` 的 Kconfig 默认）。

## 内存

每个实例：一个 `my-audio-player` 的 ring / PCM 缓冲 / 解码器（MP3 约 40 KB）+ 读暂存区（默认 2 KB）。
另外：

- `kTask`：一个任务栈（默认 8 KB，堆上）+ TCB；
- `kBackground`：无任务栈；一个 esp_timer（很小）+ `my-background` 节点槽位复用；
  播放步进与其它后台任务共享 `my-background` 的后台线程。

多实例（后续双流）时按实例叠加。

### 内存布局

`MyPlayer` 的成员按对齐分组排布：4 字节对齐成员在前，1 字节标量（`bool` / 枚举 / `std::atomic<bool>` 等）集中在后，
消除原先标量交错导致的 6 处 3 字节对齐空洞。以 32 位 RISC-V（C3）为例：

| 配置 | `sizeof(MyPlayer)` |
|---|---|
| `CONFIG_MY_PLAYER_DRIVER_TASK`（原版 268 B） | 228 B |
| `CONFIG_MY_PLAYER_DRIVER_BG`（原版 268 B） | 244 B |

## 依赖

```yaml
dependencies:
  idf: ">=5.4"
  smallin/my-audio-player: ">=0.6.0"
  smallin/my-background: ">=2.1.2"   # 仅 CONFIG_MY_PLAYER_DRIVER_BG 时需要
```

曲库/播放列表只用 POSIX VFS + 标准库，不引入 cJSON 等额外外部依赖；`AudioLibrary` 与
`AudioPlaylist` 为必需部分，随组件无条件编译。

1. FilessOf优化：RAM减少
