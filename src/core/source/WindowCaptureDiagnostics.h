#pragma once

namespace wpsrecorder::core {

// 窗口录制 WGC 通道失败原因：供 GUI 精准提示（普通权限 UIPI / 系统策略 / 接口不支持）
enum class WindowCaptureFailure {
    None = 0,
    TargetElevated = 1,  // 目标窗口进程完整性级别高于当前进程，触发 UIPI 隔离
    PolicyDenied = 2,    // 系统策略或安全软件拒绝普通权限 WGC
    Unsupported = 3,     // 系统版本或捕获授权接口不可用
};

// 最近一次窗口模式 WGC 尝试的失败原因：单值原子状态，采集启动完成后由 UI 读取
class WindowCaptureDiagnostics {
public:
    WindowCaptureDiagnostics() = delete;

    static void reset();
    static void setFailure(WindowCaptureFailure failure);
    static WindowCaptureFailure lastFailure();
    static const char* toString(WindowCaptureFailure failure);
};

}  // namespace wpsrecorder::core
