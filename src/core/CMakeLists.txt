# RecorderCore 核心引擎静态库
# 各功能模块的 .cpp 落地后由 GLOB（CONFIGURE_DEPENDS）自动汇入，新增模块目录只需登记到下表
set(WPSRECORDER_CORE_MODULES
    common      # RtlGetVersion 探测、动态 API 加载、QPC 时钟、SRWLOCK 快照、异步日志、SecureFileGuard
    source      # IVideoSource 多代视频源（DXGI / WGC / GDI-DWM / 分屏 / 空源）
    layers      # ICompositorLayer 合成图层插件
    compositor  # SceneCompositor 双轨离屏合成 + TDR 分段切分
    storage     # WatermarkHistoryManager 与安全配置持久化
    audio       # WASAPI 采集、入口重采样、双时钟 QPC 锁相环
    codec       # FFmpeg 硬编/软编自适应、TDR 分段与时长对齐 concat
    editor      # 关键帧吸附无损剪辑与 Smart Cut
    player      # FFmpegPlayerEngine 自研播放器
    ai          # whisper.cpp 受限子进程调度与 TTS 旁白
)

set(WPSRECORDER_CORE_SOURCES "")
set(WPSRECORDER_CORE_HEADERS "")
foreach(module IN LISTS WPSRECORDER_CORE_MODULES)
    file(GLOB_RECURSE _module_sources CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/${module}/*.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/${module}/*.c")
    file(GLOB_RECURSE _module_headers CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/${module}/*.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/${module}/*.hpp")
    list(APPEND WPSRECORDER_CORE_SOURCES ${_module_sources})
    list(APPEND WPSRECORDER_CORE_HEADERS ${_module_headers})
endforeach()

# 引擎门面直接位于 src/core 根目录，不在任何模块子目录内，需单独登记
list(APPEND WPSRECORDER_CORE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/RecorderEngine.cpp")
list(APPEND WPSRECORDER_CORE_HEADERS "${CMAKE_CURRENT_SOURCE_DIR}/RecorderEngine.h")

# 交叉代平台宏：静态导入表锁定 Windows 7 基线，Win8/10/11 专属 API 一律 LoadLibrary 动态绑定
set(WPSRECORDER_PLATFORM_DEFINITIONS
    _WIN32_WINNT=0x0601
    WINVER=0x0601
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)

set(WPSRECORDER_PLATFORM_LIBS
    d3d11 dxgi dwmapi
    ole32 oleaut32 uuid windowscodecs
    user32 advapi32 shell32
    psapi bcrypt winmm
)

if(WPSRECORDER_CORE_SOURCES)
    add_library(RecorderCore STATIC ${WPSRECORDER_CORE_SOURCES} ${WPSRECORDER_CORE_HEADERS})
    set(WPSRECORDER_CORE_SCOPE PUBLIC)
    list(LENGTH WPSRECORDER_CORE_SOURCES _core_source_count)
    message(STATUS "RecorderCore: 已汇集 ${_core_source_count} 个源文件")
else()
    # 骨架阶段尚无源码：以 INTERFACE 目标承载头文件路径、平台宏与依赖库，源码落地后自动切为静态库
    add_library(RecorderCore INTERFACE)
    set(WPSRECORDER_CORE_SCOPE INTERFACE)
    message(STATUS "RecorderCore: src/core 暂无源文件，按 INTERFACE 占位目标处理")
endif()

# 以 src/core 为根暴露头文件，源码内统一使用 "common/xxx.h"、"source/xxx.h" 形式引用
target_include_directories(RecorderCore ${WPSRECORDER_CORE_SCOPE} "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(RecorderCore ${WPSRECORDER_CORE_SCOPE} ${WPSRECORDER_PLATFORM_DEFINITIONS})
target_link_libraries(RecorderCore ${WPSRECORDER_CORE_SCOPE} WpsRecorderThirdParty ${WPSRECORDER_PLATFORM_LIBS})
