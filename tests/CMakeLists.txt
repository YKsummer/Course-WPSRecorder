# WPSRecorder 统一测试套件（CTest + GoogleTest）
# 设计原则：
# 1. 解决仓库历史多子目录各自捆绑 googletest 导致的 gtest_main 目标重名冲突
# 2. 兼容 RecorderCore 在骨架阶段的 INTERFACE 占位形态与源码落地后的 STATIC 静态库形态

if(NOT WPSRECORDER_BUILD_TESTS)
    return()
endif()

# -------------------- 统一单实例 GoogleTest 探测 --------------------
set(WPSRECORDER_GTEST_TARGET "")

if(TARGET GTest::gtest_main)
    set(WPSRECORDER_GTEST_TARGET GTest::gtest_main)
elseif(TARGET gtest_main)
    set(WPSRECORDER_GTEST_TARGET gtest_main)
else()
    find_package(GTest CONFIG QUIET)
    if(TARGET GTest::gtest_main)
        set(WPSRECORDER_GTEST_TARGET GTest::gtest_main)
    elseif(EXISTS "${WPSRECORDER_THIRD_PARTY_DIR}/googletest/CMakeLists.txt")
        set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
        set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
        set(gtest_force_shared_crt OFF CACHE BOOL "" FORCE)
        add_subdirectory("${WPSRECORDER_THIRD_PARTY_DIR}/googletest"
                         "${CMAKE_CURRENT_BINARY_DIR}/googletest"
                         EXCLUDE_FROM_ALL)
        if(TARGET GTest::gtest_main)
            set(WPSRECORDER_GTEST_TARGET GTest::gtest_main)
        elseif(TARGET gtest_main)
            set(WPSRECORDER_GTEST_TARGET gtest_main)
        endif()
    endif()
endif()

if(NOT WPSRECORDER_GTEST_TARGET)
    message(STATUS "WPSRecorder Tests: 未检测到共享 GTest（可将单份 googletest 置于 src/third_party/googletest 或通过 CMAKE_PREFIX_PATH 提供），暂跳过测试可执行文件生成")
    return()
endif()

file(GLOB_RECURSE WPSRECORDER_TEST_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp"
)
# support/ 下是对抗探针的独立入口，不能并入 gtest 单测可执行文件
list(FILTER WPSRECORDER_TEST_SOURCES EXCLUDE REGEX "/support/")

if(NOT WPSRECORDER_TEST_SOURCES)
    message(STATUS "WPSRecorder Tests: tests/ 目录下暂无测试源文件")
    return()
endif()

add_executable(wpsrecorder_unit_tests
    ${WPSRECORDER_TEST_SOURCES}
    # 与产品同源 asInvoker + PerMonitorV2 清单：保证窗口/DPI 坐标与量产一致（DXGI 窗口跟随用例依赖）
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/app.manifest"
)

set_target_properties(wpsrecorder_unit_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${WPSRECORDER_BIN_DIR}/tests"
)

target_link_libraries(wpsrecorder_unit_tests PRIVATE
    RecorderCore
    ${WPSRECORDER_GTEST_TARGET}
)

# M1-S3：守护进程与 IPC 客户端实现位于 src/cli，需显式并入单测目标
target_sources(wpsrecorder_unit_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/cli/DaemonServer.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/cli/IpcClient.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/cli/WindowTargetResolver.cpp"
)
# M1-S4：GUI 纯逻辑与 Win32 热键仲裁（零 Qt）需并入无头单测目标
target_sources(wpsrecorder_unit_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/gui/HotkeyConflictArbiter.cpp"
)
target_include_directories(wpsrecorder_unit_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/cli"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/gui"
)

# 仅单元测试目标可见的编译期隔离：生产 RecorderCore / wpsrecorder_cli / wpsrecorder 严禁定义该宏
target_compile_definitions(wpsrecorder_unit_tests PRIVATE WPSRECORDER_UNIT_TEST_ONLY=1)

# MSVC 严禁链接 MinGW 版 Qt（ABI 不兼容）：仅在 Qt 与编译器匹配时挂载
if(WPSRECORDER_QT_USABLE)
    target_link_libraries(wpsrecorder_unit_tests PRIVATE ${WPSRECORDER_QT_PREFIX}::Core)
    # TCfg006 实测 QSettings INI 往返：Qt Core 运行时需与测试可执行文件同目录，
    # 否则干净的 CTest 环境下会因缺少 Qt5Core.dll 直接 0xc0000135 启动失败
    get_target_property(_wps_qt_core_dll ${WPSRECORDER_QT_PREFIX}::Core IMPORTED_LOCATION_RELEASE)
    if(NOT _wps_qt_core_dll)
        get_target_property(_wps_qt_core_dll ${WPSRECORDER_QT_PREFIX}::Core IMPORTED_LOCATION)
    endif()
    if(_wps_qt_core_dll)
        add_custom_command(TARGET wpsrecorder_unit_tests POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "${_wps_qt_core_dll}"
                    "$<TARGET_FILE_DIR:wpsrecorder_unit_tests>"
            COMMENT "Qt 运行时: 复制 Qt Core DLL 至单测产物目录"
        )
    endif()
endif()

include(GoogleTest)
gtest_discover_tests(wpsrecorder_unit_tests
    DISCOVERY_MODE PRE_TEST
)

# FFmpeg 运行时 DLL 需与测试可执行文件同目录，否则 T-DEP-001 会在进程启动阶段加载失败
if(WPSRECORDER_FFMPEG_USABLE)
    file(GLOB WPSRECORDER_TEST_FFMPEG_DLLS "${WPSRECORDER_FFMPEG_DIR}/bin/*.dll")
    if(WPSRECORDER_TEST_FFMPEG_DLLS)
        add_custom_command(TARGET wpsrecorder_unit_tests POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    ${WPSRECORDER_TEST_FFMPEG_DLLS}
                    "$<TARGET_FILE_DIR:wpsrecorder_unit_tests>"
            COMMENT "FFmpeg 运行时: 复制 DLL 至测试产物目录"
        )
    endif()
endif()

# T-SEC-015 对抗探针：独立可执行文件落在 tests/probe 子目录，
# 与单测主程序不处于同一安装目录，用于验证服务端拦截非同目录客户端
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/support/ipc_probe_main.cpp")
    add_executable(wpsrecorder_ipc_probe
        "${CMAKE_CURRENT_SOURCE_DIR}/support/ipc_probe_main.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/../src/cli/IpcClient.cpp"
    )
    target_link_libraries(wpsrecorder_ipc_probe PRIVATE RecorderCore)
    target_include_directories(wpsrecorder_ipc_probe PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src/cli")
    set_target_properties(wpsrecorder_ipc_probe PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${WPSRECORDER_BIN_DIR}/tests/probe"
    )
    if(WPSRECORDER_FFMPEG_USABLE AND WPSRECORDER_TEST_FFMPEG_DLLS)
        add_custom_command(TARGET wpsrecorder_ipc_probe POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    ${WPSRECORDER_TEST_FFMPEG_DLLS}
                    "$<TARGET_FILE_DIR:wpsrecorder_ipc_probe>"
            COMMENT "FFmpeg 运行时: 复制 DLL 至 IPC 探针目录"
        )
    endif()
    wpsrecorder_deploy_msvc_runtime(wpsrecorder_ipc_probe)
endif()
