#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

#include "RecorderEngine.h"
#include "common/CoreJson.h"
#include "common/IpcSecurity.h"

namespace wpsrecorder::cli {

struct DaemonOptions {
    // 受限测试环境（沙箱子进程会被降到 Low 完整性）允许以 Low 启动；生产 CLI 恒为 false
    bool allowLowIntegrity = false;
    bool exitOnStop = false;
};

// 后台守护进程：单实例命名管道 + 会话元数据 + 四重双向核验 + RecorderEngine 绑定
class DaemonServer {
public:
    DaemonServer();
    ~DaemonServer();

    DaemonServer(const DaemonServer&) = delete;
    DaemonServer& operator=(const DaemonServer&) = delete;

    bool start(const DaemonOptions& options);
    void stop();

    bool isRunning() const { return m_running.load(std::memory_order_acquire); }
    std::wstring pipeName() const;
    std::string lastError() const;
    std::string lastRejectionReason() const;

    // 单测旁路：直接驱动命令处理器（不经过真实管道与鉴权）
    core::CoreJson handleRequestForTesting(const core::CoreJson& request);

private:
    void acceptLoop();
    bool processRequest(const core::CoreJson& request, core::CoreJson& response);
    bool handleStart(const core::CoreJson& request, core::CoreJson& response);
    void fillStatus(core::CoreJson& response);
    void fillResourceUsage(core::CoreJson& response);
    void setRejection(const char* reason);

    HANDLE m_pipe = INVALID_HANDLE_VALUE;
    std::thread m_thread;
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_stopRequested{false};
    mutable std::mutex m_stateMutex;
    mutable std::mutex m_engineMutex;
    std::wstring m_pipeName;
    common::IpcSessionInfo m_session;
    common::IntegrityTier m_tier = common::IntegrityTier::Unknown;
    core::RecorderEngine m_engine;
    std::string m_lastError;
    std::string m_lastRejection;
    DaemonOptions m_options;
    bool m_exitRequested = false;
    std::uint64_t m_lastCpuTicks = 0;
    std::uint64_t m_lastCpuWallMs = 0;
    bool m_cpuSampleValid = false;
};

}  // namespace wpsrecorder::cli
