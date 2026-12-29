# 显式列 SRCS，不用 file(GLOB)：IDF 预扫描阶段对带 CONFIGURE_DEPENDS 的 GLOB 会报
# "invalid for script and find package modes"；不带的则新增 .cc 不进构建。
set(REQUIRES
    "my-audio-player"   # StreamPlayer / AudioSink / PcmFormat
    "freertos"
)
set(PRIV_REQUIRES "")

# 两种驱动编译期二选一，未选中的驱动及其依赖完全不进构建：
# - kTask 只需要 freertos（WaitForState 的 vTaskDelay / xTaskGetTickCount）
# - kBackground 需要 esp_timer + my-background
if(CONFIG_MY_PLAYER_DRIVER_BG)
    list(APPEND REQUIRES "esp_timer")            # 后台驱动的周期节拍
    list(APPEND PRIV_REQUIRES "my-background")   # Driver::kBackground 的共享后台线程
endif()

# AudioLibrary / AudioPlaylist 为组件必需部分，无条件列入 SRCS；
# 实现按功能拆分在 src/ 下，内部共享工具（audio_library_internal.h）不对外暴露。
idf_component_register(
    SRCS
        "src/my_player.cc"
        "src/my_player_source.cc"
        "src/audio_library_util.cc"     # 路径/扩展名/归一化/打分/TSV 读写工具
        "src/audio_library_cache.cc"    # TSV 缓存加载与保存
        "src/audio_library_scan.cc"     # 根管理 + POSIX 递归扫描 + 后台任务
        "src/audio_library_query.cc"    # 分类/检索/随机查询
        "src/audio_playlist.cc"         # 队列与播放策略
    INCLUDE_DIRS
        "include"
    REQUIRES
        ${REQUIRES}
    PRIV_REQUIRES           #[[ 只在.cc 中用到的组件 ]]
        ${PRIV_REQUIRES}
)
