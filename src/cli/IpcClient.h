#pragma once

#include <windows.h>

#include <string>

#include "common/CoreJson.h"
#include "common/IpcSecurity.h"

namespace wpsrecorder::cli {

// CLI/GUI 通用 IPC 客户端：读取会话元数据 → 四重核验服务端 → 发送鉴权帧
class IpcClient {
public:
    IpcClient();
    ~IpcClient();

    IpcClient(const IpcClient&) = delete;
    IpcClient& operator=(const IpcClient&) = delete;

    // timeoutMs <= 0 时仅尝试一次
    bool connect(int timeoutMs);
    void close();
    bool request(const core::CoreJson& command, core::CoreJson& response);

    // 无活跃守护进程时以 DETACHED_PROCESS 拉起自身 --daemon，并轮询等待可连接
    bool ensureDaemon(int timeoutMs, std::wstring& error);

    bool isConnected() const { return m_pipe != INVALID_HANDLE_VALUE; }
    std::string lastError() const { return m_lastError; }
    std::string authToken() const { return m_session.authToken; }
    common::IpcSessionInfo session() const { return m_session; }

    static bool readActiveSession(common::IpcSessionInfo& outInfo);

private:
    bool connectOnce(const common::IpcSessionInfo& session);
    bool spawnDaemon(std::wstring& error);

    HANDLE m_pipe = INVALID_HANDLE_VALUE;
    common::IpcSessionInfo m_session;
    std::string m_lastError;
};

}  // namespace wpsrecorder::cli
