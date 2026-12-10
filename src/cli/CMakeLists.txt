# wpsrecorder_cli.exe —— 纯 C++17 + Win32 + RecorderCore，彻底零 Qt 依赖
file(GLOB CLI_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp")

if(NOT CLI_SOURCES)
    message(STATUS "wpsrecorder(CLI): 尚无 main.cpp，跳过目标")
    return()
endif()

add_executable(wpsrecorder_cli
    ${CLI_SOURCES}
    # 与 GUI 共用同一 asInvoker + PerMonitorV2 清单，保证非管理员 CLI 脚本零 740 失败
    "${CMAKE_CURRENT_SOURCE_DIR}/../app.manifest"
)

set_target_properties(wpsrecorder_cli PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${WPSRECORDER_BIN_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${WPSRECORDER_BIN_DIR}"
)

target_link_libraries(wpsrecorder_cli PRIVATE RecorderCore)

# 仅部署 MSVC 运行库；CLI 不链接任何 Qt 模块（GATE-05 启动环境变量锁定由 main 首行保证）
wpsrecorder_deploy_msvc_runtime(wpsrecorder_cli)
