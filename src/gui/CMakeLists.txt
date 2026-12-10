# wpsrecorder.exe —— 不透明三段式主控台 + 纯 D3D11 管线内矢量预览画布
# 铁律 A：仅允许 Core / Gui / Widgets / Svg，严禁 OpenGL / Multimedia（待机内存 < 45 MB）
if(NOT WPSRECORDER_QT_USABLE)
    message(STATUS "wpsrecorder(GUI): 无可用 Qt（未安装或与编译器 ABI 不匹配），跳过目标")
    return()
endif()

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)

file(GLOB GUI_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp")
file(GLOB GUI_HEADERS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*.h")
file(GLOB GUI_UI_FILES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*.ui")
file(GLOB GUI_QRC_FILES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*.qrc")

if(NOT GUI_SOURCES)
    message(STATUS "wpsrecorder(GUI): 尚无 main.cpp，跳过目标")
    return()
endif()

add_executable(wpsrecorder WIN32
    ${GUI_SOURCES}
    ${GUI_HEADERS}
    ${GUI_UI_FILES}
    ${GUI_QRC_FILES}
    # asInvoker + PerMonitorV2 清单：由 MSBuild 经 mt.exe 合并嵌入（严禁 requireAdministrator）
    "${CMAKE_CURRENT_SOURCE_DIR}/../app.manifest"
)

set_target_properties(wpsrecorder PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${WPSRECORDER_BIN_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${WPSRECORDER_BIN_DIR}"
)

target_link_libraries(wpsrecorder PRIVATE
    RecorderCore
    shell32
    d3d11
    dxgi
    ${WPSRECORDER_QT_PREFIX}::Widgets
    ${WPSRECORDER_QT_PREFIX}::Gui
    ${WPSRECORDER_QT_PREFIX}::Svg
    ${WPSRECORDER_QT_PREFIX}::Core
)

# M2-S2 待机内存瘦身：FFmpeg 延迟加载，主控台待机期不映射 FFmpeg 物理页；
# 仅在首次开始录制（后台线程调用编码器）时由 delay-load 助手加载对应 DLL。
if(MSVC)
    target_link_libraries(wpsrecorder PRIVATE delayimp)
    target_link_options(wpsrecorder PRIVATE
        "/DELAYLOAD:avcodec-60.dll"
        "/DELAYLOAD:avfilter-9.dll"
        "/DELAYLOAD:avformat-60.dll"
        "/DELAYLOAD:avutil-58.dll"
        "/DELAYLOAD:swresample-4.dll"
        "/DELAYLOAD:swscale-7.dll"
    )
endif()

wpsrecorder_deploy_qt_runtime(wpsrecorder)
wpsrecorder_deploy_msvc_runtime(wpsrecorder)
