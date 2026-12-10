cmake_minimum_required(VERSION 3.16)

# WPSRecorder 桌面屏幕录制与后期处理系统（设计文档 v11）
# 生产基线：Qt 5.15 LTS + C++17 + Win7 SP1 ABI（_WIN32_WINNT=0x0601，高版本 API 一律动态加载）
project(WPSRecorder VERSION 11.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 编译产物统一落 src/bin（exe、Qt 运行时、定制 FFmpeg DLL 与模型）
set(WPSRECORDER_BIN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/bin")

option(WPSRECORDER_BUILD_GUI "构建 GUI 端 wpsrecorder.exe" ON)
option(WPSRECORDER_BUILD_CLI "构建 CLI 端 wpsrecorder_cli.exe" ON)

# -------------------- 第三方依赖（src/third_party） --------------------
# Win7 ABI 定制编译的 FFmpeg 6.x（include/lib/bin）与多指令集 whisper.cpp
set(WPSRECORDER_THIRD_PARTY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/third_party")
add_library(WpsRecorderThirdParty INTERFACE)
if(EXISTS "${WPSRECORDER_THIRD_PARTY_DIR}/include")
    target_include_directories(WpsRecorderThirdParty INTERFACE "${WPSRECORDER_THIRD_PARTY_DIR}/include")
endif()
if(EXISTS "${WPSRECORDER_THIRD_PARTY_DIR}/lib")
    target_link_directories(WpsRecorderThirdParty INTERFACE "${WPSRECORDER_THIRD_PARTY_DIR}/lib")
endif()

# FFmpeg 6.x Win7 ABI 共享库探测（x64；_WIN32_WINNT=0x0601、--disable-mediafoundation 定制构建）
set(WPSRECORDER_FFMPEG_DIR "${WPSRECORDER_THIRD_PARTY_DIR}/ffmpeg")
set(WPSRECORDER_FFMPEG_USABLE OFF)
if(EXISTS "${WPSRECORDER_FFMPEG_DIR}/include/libavcodec/avcodec.h"
   AND EXISTS "${WPSRECORDER_FFMPEG_DIR}/lib/avcodec.lib"
   AND EXISTS "${WPSRECORDER_FFMPEG_DIR}/lib/avformat.lib")
    set(WPSRECORDER_FFMPEG_USABLE ON)
    target_include_directories(WpsRecorderThirdParty INTERFACE "${WPSRECORDER_FFMPEG_DIR}/include")
    target_link_directories(WpsRecorderThirdParty INTERFACE "${WPSRECORDER_FFMPEG_DIR}/lib")
    target_link_libraries(WpsRecorderThirdParty INTERFACE
        avformat avcodec avfilter avutil swscale swresample)
    target_compile_definitions(WpsRecorderThirdParty INTERFACE WPSRECORDER_FFMPEG_USABLE=1)
    # 运行时 DLL 与 ffprobe 随配置阶段落到 src/bin，供程序运行与 verify_media_output.py 调用
    file(GLOB WPSRECORDER_FFMPEG_RUNTIME_DLLS "${WPSRECORDER_FFMPEG_DIR}/bin/*.dll")
    if(WPSRECORDER_FFMPEG_RUNTIME_DLLS)
        file(COPY ${WPSRECORDER_FFMPEG_RUNTIME_DLLS} DESTINATION "${WPSRECORDER_BIN_DIR}")
    endif()
    if(EXISTS "${WPSRECORDER_FFMPEG_DIR}/bin/ffprobe.exe")
        file(COPY "${WPSRECORDER_FFMPEG_DIR}/bin/ffprobe.exe" DESTINATION "${WPSRECORDER_BIN_DIR}")
    endif()
    message(STATUS "WPSRecorder: WPSRECORDER_FFMPEG_USABLE=ON（${WPSRECORDER_FFMPEG_DIR}）")
else()
    message(WARNING "WPSRecorder: src/third_party/ffmpeg 未就位（需 include/lib/bin），"
                    "WPSRECORDER_FFMPEG_USABLE=OFF，FFmpeg 链接与冒烟用例将跳过")
endif()

# -------------------- Qt（生产基线锁定 Qt 5.15 LTS） --------------------
# Qt 6 仅用于高版本开发机的源码级条件编译兼容（#if QT_VERSION >= QT_VERSION_CHECK(6,0,0)）
set(WPSRECORDER_QT_PREFIX "")
find_package(Qt5 5.15 QUIET COMPONENTS Core Gui Widgets Svg)
if(Qt5_FOUND)
    set(WPSRECORDER_QT_PREFIX Qt5)
else()
    find_package(Qt6 QUIET COMPONENTS Core Gui Widgets Svg)
    if(Qt6_FOUND)
        set(WPSRECORDER_QT_PREFIX Qt6)
    endif()
endif()
if(WPSRECORDER_QT_PREFIX)
    if(WPSRECORDER_QT_PREFIX STREQUAL "Qt5")
        set(WPSRECORDER_QT_VERSION_STRING "${Qt5Core_VERSION_STRING}")
    else()
        set(WPSRECORDER_QT_VERSION_STRING "${Qt6Core_VERSION}")
    endif()
    message(STATUS "WPSRecorder: Qt 基线 = ${WPSRECORDER_QT_PREFIX} ${WPSRECORDER_QT_VERSION_STRING}")
else()
    message(STATUS "WPSRecorder: 未找到 Qt5 5.15 / Qt6，GUI 与 CLI 目标暂不生成")
endif()

# Qt 与编译器 ABI 匹配校验：MSVC 严禁链接 MinGW 版 Qt（ABI 不兼容，链接必然失败）
set(WPSRECORDER_QT_USABLE OFF)
if(WPSRECORDER_QT_PREFIX)
    set(WPSRECORDER_QT_USABLE ON)
    if(MSVC)
        get_target_property(_wps_qt_core_implib ${WPSRECORDER_QT_PREFIX}::Core IMPORTED_IMPLIB_RELEASE)
        if(NOT _wps_qt_core_implib)
            get_target_property(_wps_qt_core_implib ${WPSRECORDER_QT_PREFIX}::Core IMPORTED_LOCATION_RELEASE)
        endif()
        if(_wps_qt_core_implib MATCHES "[Mm]ingw")
            set(WPSRECORDER_QT_USABLE OFF)
            message(STATUS "WPSRecorder: 命中 MinGW 版 ${WPSRECORDER_QT_PREFIX}，MSVC 构建禁用 Qt 目标（ABI 隔离铁律）")
        endif()
    endif()
endif()

if(MSVC)
    add_compile_options(/utf-8 /permissive- /Zc:__cplusplus /EHsc /W4)
    # 终期体积与死代码消除优化：仅在 Release 启用安全 /OPT:REF /OPT:ICF（完全兼容 /DELAYLOAD 与 Win7 SP1 ABI）
    add_link_options("$<$<CONFIG:Release>:/OPT:REF>" "$<$<CONFIG:Release>:/OPT:ICF>")
endif()

if(WPSRECORDER_QT_USABLE)
    message(STATUS "WPSRecorder: WPSRECORDER_QT_USABLE=ON（${WPSRECORDER_QT_PREFIX} "
                   "${WPSRECORDER_QT_VERSION_STRING}，MSVC x64 生产基线）")
else()
    message(STATUS "WPSRecorder: WPSRECORDER_QT_USABLE=OFF（GUI/CLI 目标不生成）")
endif()

# Qt 运行时部署：产物旁自动复制 Qt DLL、平台插件与 MSVC 运行库（GATE-04/05 前置）
function(wpsrecorder_deploy_qt_runtime target)
    if(NOT WPSRECORDER_QT_USABLE)
        return()
    endif()
    get_target_property(_wps_qt_core_location ${WPSRECORDER_QT_PREFIX}::Core IMPORTED_LOCATION_RELEASE)
    if(NOT _wps_qt_core_location)
        get_target_property(_wps_qt_core_location ${WPSRECORDER_QT_PREFIX}::Core IMPORTED_LOCATION)
    endif()
    get_filename_component(_wps_qt_bin_dir "${_wps_qt_core_location}" DIRECTORY)
    find_program(WPSRECORDER_WINDEPLOYQT_EXECUTABLE windeployqt HINTS "${_wps_qt_bin_dir}")
    if(NOT WPSRECORDER_WINDEPLOYQT_EXECUTABLE)
        message(WARNING "WPSRecorder: 未找到 windeployqt，${target} 的 Qt 运行时需手工部署")
        return()
    endif()
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E env "PATH=${_wps_qt_bin_dir};$ENV{PATH}"
                "${WPSRECORDER_WINDEPLOYQT_EXECUTABLE}"
                --no-translations --no-opengl-sw --no-system-d3d-compiler --no-compiler-runtime
                --plugindir "$<TARGET_FILE_DIR:${target}>/plugins"
                "$<TARGET_FILE:${target}>"
        # 平台插件双份部署：启动期（setLibraryPaths 之前）由默认应用目录加载 platforms/qwindows.dll，
        # 之后插件搜索路径被死锁至安装目录 plugins/（T-SEC-002）
        COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:${target}>/platforms"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "$<TARGET_FILE_DIR:${target}>/plugins/platforms/qwindows.dll"
                "$<TARGET_FILE_DIR:${target}>/platforms/qwindows.dll"
        COMMENT "windeployqt: 部署 ${target} 的 Qt 运行时（插件锁定至安装目录 plugins/）"
    )
endfunction()

# MSVC 运行库部署：产物旁复制 vcruntime140 / vcruntime140_1 / msvcp140（GATE-04 前置，Win7 免安装 CRT）
function(wpsrecorder_deploy_msvc_runtime target)
    if(NOT MSVC)
        return()
    endif()
    get_filename_component(_wps_msvc_bin_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
    get_filename_component(_wps_msvc_tools_dir "${_wps_msvc_bin_dir}/../../.." ABSOLUTE)
    get_filename_component(_wps_vc_root "${_wps_msvc_tools_dir}/../../.." ABSOLUTE)
    # 取最新版 VC 运行库：14.29(VC142) 的 msvcp140 在 Win7 + 新版 UCRT 下会让 std::mutex 进入非法状态，
    # 14.44(VC143) 经 Win7 SP1 实机 16/16 验证，且与 14.29 编译产物二进制兼容
    file(GLOB _wps_crt_candidates "${_wps_vc_root}/Redist/MSVC/*/x64/Microsoft.VC*.CRT")
    list(SORT _wps_crt_candidates ORDER DESCENDING)
    set(_wps_crt_dir "")
    foreach(_wps_candidate IN LISTS _wps_crt_candidates)
        if(EXISTS "${_wps_candidate}/vcruntime140.dll"
           AND EXISTS "${_wps_candidate}/vcruntime140_1.dll"
           AND EXISTS "${_wps_candidate}/msvcp140.dll")
            set(_wps_crt_dir "${_wps_candidate}")
            break()
        endif()
    endforeach()
    if(NOT _wps_crt_dir)
        message(WARNING "WPSRecorder: 未找到 MSVC x64 运行库目录，${target} 需手工部署 CRT")
        return()
    endif()
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${_wps_crt_dir}/vcruntime140.dll"
                "${_wps_crt_dir}/vcruntime140_1.dll"
                "${_wps_crt_dir}/msvcp140.dll"
                "$<TARGET_FILE_DIR:${target}>"
        COMMENT "MSVC 运行库: 部署 ${target} 所需的 vcruntime140 / msvcp140"
    )
endfunction()

add_subdirectory(src/core)
if(WPSRECORDER_BUILD_GUI)
    add_subdirectory(src/gui)
endif()
if(WPSRECORDER_BUILD_CLI)
    add_subdirectory(src/cli)
endif()

# -------------------- 单元测试与质量门禁（CTest + GoogleTest） --------------------
option(WPSRECORDER_BUILD_TESTS "构建 WPSRecorder 单元测试与门禁套件" ON)
if(WPSRECORDER_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
