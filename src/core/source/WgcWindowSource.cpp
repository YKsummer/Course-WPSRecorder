#include "source/WgcWindowSource.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <thread>

#include <dxgi.h>
#include <winstring.h>

#include "common/DiagnosticLogger.h"
#include "common/DynamicApiLoader.h"
#include "common/IpcSecurity.h"
#include "common/SystemProbe.h"
#include "source/WindowCaptureDiagnostics.h"

namespace wpsrecorder::core {
namespace {

constexpr int kAlignBytes = 32;
// DirectXPixelFormat::B8G8R8A8UIntNormalized，与编码链路 BGRA32 对齐
constexpr INT32 kDirectXPixelFormatBgra8 = 87;
// 已处于其它套间时 RoInitialize 返回该错误码，可继续使用激活工厂
constexpr HRESULT kRpcChangedMode = static_cast<HRESULT>(0x80010106L);
constexpr int kRoInitSingleThreaded = 0;
constexpr wchar_t kCaptureItemClass[] = L"Windows.Graphics.Capture.GraphicsCaptureItem";
constexpr wchar_t kFramePoolClass[] = L"Windows.Graphics.Capture.Direct3D11CaptureFramePool";
// Win11 起普通权限非打包应用需显式授权程序化捕获，否则 CreateForWindow 可能直接返回 E_ACCESSDENIED
constexpr wchar_t kCaptureAccessClass[] = L"Windows.Graphics.Capture.GraphicsCaptureAccess";
constexpr INT32 kCaptureAccessProgrammatic = 1;  // GraphicsCaptureAccessKind_Programmatic
constexpr ULONGLONG kCaptureAccessTimeoutMs = 300;
constexpr INT32 kAsyncStatusStarted = 0;
constexpr INT32 kAsyncStatusCompleted = 1;
constexpr DWORD kFramePollIntervalMs = 2;

using RoInitializeFn = HRESULT(WINAPI*)(int initType);
using RoUninitializeFn = void(WINAPI*)();
using RoGetActivationFactoryFn = HRESULT(WINAPI*)(HSTRING activatableClassId, REFIID iid, void** factory);
using WindowsCreateStringReferenceFn = HRESULT(WINAPI*)(PCWSTR sourceString, UINT32 length,
                                                        HSTRING_HEADER* hstringHeader, HSTRING* string);
using D3D11CreateDeviceFn = HRESULT(WINAPI*)(IDXGIAdapter* adapter, D3D_DRIVER_TYPE driverType, HMODULE software,
                                             UINT flags, const D3D_FEATURE_LEVEL* featureLevels,
                                             UINT featureLevelCount, UINT sdkVersion, ID3D11Device** device,
                                             D3D_FEATURE_LEVEL* featureLevel, ID3D11DeviceContext** immediateContext);
using CreateDirect3D11DeviceFromDXGIDeviceFn = HRESULT(WINAPI*)(IDXGIDevice* dxgiDevice, IUnknown** graphicsDevice);

int alignUp(int value, int alignment) {
    if (value <= 0) {
        return 0;
    }
    return (value + alignment - 1) / alignment * alignment;
}

// 最小 COM 智能指针：项目未引入 WRL，覆盖 WGC 初始化与轮询路径的异常安全释放
template <typename T>
class ComPtrLite {
public:
    ComPtrLite() = default;
    ~ComPtrLite() { reset(); }
    ComPtrLite(const ComPtrLite&) = delete;
    ComPtrLite& operator=(const ComPtrLite&) = delete;
    ComPtrLite(ComPtrLite&& other) noexcept : m_ptr(other.m_ptr) { other.m_ptr = nullptr; }
    ComPtrLite& operator=(ComPtrLite&& other) noexcept {
        if (this != &other) {
            reset();
            m_ptr = other.m_ptr;
            other.m_ptr = nullptr;
        }
        return *this;
    }

    T** put() {
        reset();
        return &m_ptr;
    }
    T* get() const { return m_ptr; }
    T* operator->() const { return m_ptr; }
    explicit operator bool() const { return m_ptr != nullptr; }
    T* detach() {
        T* value = m_ptr;
        m_ptr = nullptr;
        return value;
    }
    void reset() {
        if (m_ptr != nullptr) {
            m_ptr->Release();
            m_ptr = nullptr;
        }
    }

private:
    T* m_ptr = nullptr;
};

// ---- Windows.Graphics.Capture 最小 ABI 定义（Win10 1903+，全部运行时动态创建）----
// 说明：SDK 的 um\Windows.Graphics.Capture.Interop.h 依赖仅 cppwinrt 提供投影头的
// <windows.graphics.capture.h>，直接包含会带来 C++/WinRT 静态导入 combase 符号的风险；
// 因此手写与 MIDL 生成 ABI 完全一致的 vtable 布局与 IID，保持零 Win8+ 静态导入。

struct WgcSizeInt32 {
    INT32 width;
    INT32 height;
};

struct WgcInspectable : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetIids(ULONG* iidCount, IID** iids) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING* className) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetTrustLevel(INT32* trustLevel) = 0;
};

// IClosable：WinRT 资源关闭接口（槽位 6 = Close），用于帧、会话与帧池的确定性释放
struct __declspec(uuid("30d5a829-7fa4-4026-83bb-d75bae4ea99e")) WgcClosable : WgcInspectable {
    virtual HRESULT STDMETHODCALLTYPE Close() = 0;
};

struct WgcCaptureItem;
struct WgcCaptureSession;
struct WgcCaptureFrame;
struct WgcCaptureFramePool;

struct __declspec(uuid("79c3f95b-31f7-4ec2-a464-632ef5d30760")) WgcCaptureItem : WgcInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_DisplayName(HSTRING* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Size(WgcSizeInt32* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_Closed(IUnknown* handler, INT64* token) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_Closed(INT64 token) = 0;
};

struct __declspec(uuid("3628E81B-3CAC-4C60-B7F4-23CE0E0C3356")) WgcCaptureItemInterop : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE CreateForWindow(HWND window, REFIID riid, void** result) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateForMonitor(HMONITOR monitor, REFIID riid, void** result) = 0;
};

struct __declspec(uuid("fa50c623-38da-4b32-acf3-fa9734ad800e")) WgcCaptureFrame : WgcInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Surface(IUnknown** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_SystemRelativeTime(INT64* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ContentSize(WgcSizeInt32* value) = 0;
};

struct __declspec(uuid("814e42a9-f70f-4ad7-939b-fddcc6eb880d")) WgcCaptureSession : WgcInspectable {
    virtual HRESULT STDMETHODCALLTYPE StartCapture() = 0;
};

// 注意：ABI 中 IGraphicsCaptureSession3 直接继承 IInspectable（槽位 6/7 为 IsBorderRequired），
// 严禁继承 WgcCaptureSession，否则 put_IsBorderRequired 会落到不存在的槽位并跳入野指针。
struct __declspec(uuid("f2cdd966-22ae-5ea1-9596-3a289344c3be")) WgcCaptureSession3 : WgcInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_IsBorderRequired(unsigned char* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsBorderRequired(unsigned char value) = 0;
};

struct __declspec(uuid("24eb6d22-1975-422e-82e7-780dbd8ddf24")) WgcCaptureFramePool : WgcInspectable {
    virtual HRESULT STDMETHODCALLTYPE Recreate(IUnknown* device, INT32 pixelFormat, INT32 numberOfBuffers,
                                               WgcSizeInt32 size) = 0;
    virtual HRESULT STDMETHODCALLTYPE TryGetNextFrame(WgcCaptureFrame** result) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_FrameArrived(IUnknown* handler, INT64* token) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_FrameArrived(INT64 token) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateCaptureSession(WgcCaptureItem* item, WgcCaptureSession** result) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_DispatcherQueue(IUnknown** value) = 0;
};

struct __declspec(uuid("589b103f-6bbc-5df5-a991-02e28b3b66d5")) WgcCaptureFramePoolStatics2 : WgcInspectable {
    virtual HRESULT STDMETHODCALLTYPE CreateFreeThreaded(IUnknown* device, INT32 pixelFormat, INT32 numberOfBuffers,
                                                         WgcSizeInt32 size, WgcCaptureFramePool** result) = 0;
};

struct __declspec(uuid("A9B3D012-3DF2-4EE3-B8D1-8695F457D3C1")) WgcDxgiInterfaceAccess : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetInterface(REFIID iid, void** object) = 0;
};

// IAsyncInfo（IID 为 WinRT 标准 00000036-…）：用于短超时轮询 RequestAccessAsync 完成状态
struct __declspec(uuid("00000036-0000-0000-C000-000000000046")) WgcAsyncInfo : WgcInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Id(UINT32* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Status(INT32* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ErrorCode(HRESULT* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE Cancel() = 0;
    virtual HRESULT STDMETHODCALLTYPE Close() = 0;
};

// IGraphicsCaptureAccessStatics（SDK 743ed370-06ec-5040-a58a-901f0f757095），
// RequestAccessAsync 的 ABI 返回 IAsyncOperation<AppCapabilityAccessStatus>
struct __declspec(uuid("743ed370-06ec-5040-a58a-901f0f757095")) WgcCaptureAccessStatics : WgcInspectable {
    virtual HRESULT STDMETHODCALLTYPE RequestAccessAsync(INT32 request, IUnknown** operation) = 0;
};

// 对实现 IClosable 的 WinRT 对象先 Close 再交给调用方 Release，防止残留捕获会话/句柄
void closeClosable(IUnknown* object) {
    if (object == nullptr) {
        return;
    }
    WgcClosable* closable = nullptr;
    if (SUCCEEDED(object->QueryInterface(__uuidof(WgcClosable), reinterpret_cast<void**>(&closable))) &&
        closable != nullptr) {
        closable->Close();
        closable->Release();
    }
}

// WGC 装配产物：捕获项 / 自由线程帧池 / 已启动的捕获会话（均为 AddRef 后的裸指针）
struct WgcCreationOutcome {
    HRESULT hr = S_OK;
    HRESULT accessHr = S_OK;  // RequestAccessAsync 结果：仅作诊断，不阻断 CreateForWindow
    const char* stage = "";
    WgcCaptureItem* item = nullptr;
    WgcCaptureFramePool* pool = nullptr;
    WgcCaptureSession* session = nullptr;
    WgcSizeInt32 size = {};
};

// 请求程序化捕获授权（GraphicsCaptureAccessKind_Programmatic），短超时等待：
// Win11 部分版本（含 24H2）对非打包 Win32 应用强制要求显式授权，否则 CreateForWindow 直接
// E_ACCESSDENIED；Win10 1903/2004 无该静态类时返回 REGDB_E_CLASSNOTREG，一律静默跳过。
HRESULT requestProgrammaticCaptureAccess(const RoGetActivationFactoryFn& getActivationFactory,
                                         const WindowsCreateStringReferenceFn& createStringReference) {
    HSTRING_HEADER header = {};
    HSTRING className = nullptr;
    HRESULT hr = createStringReference(kCaptureAccessClass,
                                       static_cast<UINT32>(std::wcslen(kCaptureAccessClass)), &header,
                                       &className);
    if (FAILED(hr)) {
        return hr;
    }
    ComPtrLite<WgcCaptureAccessStatics> statics;
    hr = getActivationFactory(className, __uuidof(WgcCaptureAccessStatics),
                              reinterpret_cast<void**>(statics.put()));
    if (FAILED(hr) || !statics) {
        return FAILED(hr) ? hr : E_POINTER;
    }
    ComPtrLite<IUnknown> operationUnknown;
    hr = statics->RequestAccessAsync(kCaptureAccessProgrammatic, operationUnknown.put());
    if (FAILED(hr) || !operationUnknown) {
        return FAILED(hr) ? hr : E_POINTER;
    }
    ComPtrLite<WgcAsyncInfo> operation;
    if (FAILED(operationUnknown->QueryInterface(__uuidof(WgcAsyncInfo),
                                                reinterpret_cast<void**>(operation.put()))) ||
        !operation) {
        return E_NOINTERFACE;
    }
    const ULONGLONG deadline = GetTickCount64() + kCaptureAccessTimeoutMs;
    INT32 status = kAsyncStatusStarted;
    for (;;) {
        if (FAILED(operation->get_Status(&status))) {
            return E_FAIL;
        }
        if (status != kAsyncStatusStarted) {
            break;
        }
        if (GetTickCount64() >= deadline) {
            operation->Cancel();
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        }
        Sleep(kFramePollIntervalMs);
    }
    return status == kAsyncStatusCompleted ? S_OK : E_ACCESSDENIED;
}

const char* processIntegrityLabel(DWORD processId, bool& accessDenied, common::IntegrityTier& outTier) {
    accessDenied = false;
    outTier = common::IntegrityTier::Unknown;
    if (processId == 0) {
        return "unknown";
    }
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (process == nullptr) {
        accessDenied = GetLastError() == ERROR_ACCESS_DENIED;
        return "unknown";
    }
    outTier = common::IpcSecurity::queryProcessIntegrity(process);
    CloseHandle(process);
    return common::IpcSecurity::integrityLabel(outTier);
}

// 失败诊断：记录 HRESULT、失败阶段、捕获授权结果、当前进程与目标窗口完整性级别，
// 并把失败原因归类为 TargetElevated / PolicyDenied / Unsupported 供 GUI 精准提示
void logWgcCreationFailure(HWND hwnd, const WgcCreationOutcome& outcome) {
    DWORD targetPid = 0;
    GetWindowThreadProcessId(hwnd, &targetPid);
    bool accessDenied = false;
    common::IntegrityTier targetTier = common::IntegrityTier::Unknown;
    const char* targetLabel = processIntegrityLabel(targetPid, accessDenied, targetTier);
    const common::IntegrityTier selfTier = common::IpcSecurity::currentProcessIntegrity();
    const char* selfLabel = common::IpcSecurity::integrityLabel(selfTier);

    const bool targetElevated =
        accessDenied || static_cast<int>(targetTier) > static_cast<int>(selfTier);
    const bool accessUnsupported = outcome.accessHr == REGDB_E_CLASSNOTREG ||
                                   outcome.accessHr == HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
    WindowCaptureFailure failure = WindowCaptureFailure::PolicyDenied;
    if (targetElevated) {
        failure = WindowCaptureFailure::TargetElevated;
    } else if (accessUnsupported) {
        failure = WindowCaptureFailure::Unsupported;
    }
    WindowCaptureDiagnostics::setFailure(failure);

    auto& logger = common::DiagnosticLogger::instance();
    if (accessDenied) {
        logger.logf(common::DiagnosticLogger::Level::Warning,
                    "WGC 失败 stage=%s hr=0x%08X access=0x%08X 当前IL=%s 目标IL=unknown"
                    "（目标窗口权限更高，OpenProcess 被拒绝），原因=%s",
                    outcome.stage, static_cast<unsigned int>(outcome.hr),
                    static_cast<unsigned int>(outcome.accessHr), selfLabel,
                    WindowCaptureDiagnostics::toString(failure));
        return;
    }
    logger.logf(common::DiagnosticLogger::Level::Warning,
                "WGC 失败 stage=%s hr=0x%08X access=0x%08X 当前IL=%s 目标IL=%s，原因=%s", outcome.stage,
                static_cast<unsigned int>(outcome.hr), static_cast<unsigned int>(outcome.accessHr), selfLabel,
                targetLabel, WindowCaptureDiagnostics::toString(failure));
}

// 在局部 STA 线程内完成 CreateForWindow → CreateFreeThreaded → StartCapture 全链路装配：
// 部分 Win11 版本对纯 MTA 且无消息泵的线程调用 CreateForWindow 会直接返回 0x80070005，
// 而 WinRT 捕获对象均为敏捷对象，STA 线程内创建完成后可跨线程继续在采集线程轮询帧池。
WgcCreationOutcome createCaptureOnStaThread(HWND hwnd, IDXGIDevice* dxgiDevice,
                                            const RoInitializeFn& roInitialize,
                                            const RoUninitializeFn& roUninitialize,
                                            const RoGetActivationFactoryFn& getActivationFactory,
                                            const WindowsCreateStringReferenceFn& createStringReference,
                                            const CreateDirect3D11DeviceFromDXGIDeviceFn& createWinrtDevice) {
    WgcCreationOutcome outcome;
    std::thread staThread([&]() {
        const HRESULT initResult = roInitialize(kRoInitSingleThreaded);
        if (FAILED(initResult) && initResult != kRpcChangedMode) {
            outcome.hr = initResult;
            outcome.stage = "RoInitialize(STA)";
            return;
        }
        const auto assemble = [&]() {
            HRESULT hr = S_OK;
            ComPtrLite<IUnknown> winrtDevice;
            outcome.stage = "CreateDirect3D11DeviceFromDXGIDevice";
            hr = createWinrtDevice(dxgiDevice, winrtDevice.put());
            if (FAILED(hr) || !winrtDevice) {
                outcome.hr = FAILED(hr) ? hr : E_POINTER;
                return;
            }

            HSTRING_HEADER itemHeader = {};
            HSTRING itemClass = nullptr;
            outcome.stage = "WindowsCreateStringReference(GraphicsCaptureItem)";
            hr = createStringReference(kCaptureItemClass, static_cast<UINT32>(std::wcslen(kCaptureItemClass)),
                                       &itemHeader, &itemClass);
            if (FAILED(hr)) {
                outcome.hr = hr;
                return;
            }
            ComPtrLite<WgcCaptureItemInterop> interop;
            outcome.stage = "RoGetActivationFactory(GraphicsCaptureItem)";
            hr = getActivationFactory(itemClass, __uuidof(WgcCaptureItemInterop),
                                      reinterpret_cast<void**>(interop.put()));
            if (FAILED(hr) || !interop) {
                outcome.hr = FAILED(hr) ? hr : E_POINTER;
                return;
            }

            // 先请求程序化捕获授权：不支持该接口的旧系统静默跳过，不阻断后续 CreateForWindow
            outcome.accessHr = requestProgrammaticCaptureAccess(getActivationFactory, createStringReference);

            ComPtrLite<WgcCaptureItem> item;
            outcome.stage = "CreateForWindow";
            hr = interop->CreateForWindow(hwnd, __uuidof(WgcCaptureItem), reinterpret_cast<void**>(item.put()));
            if (FAILED(hr) || !item) {
                outcome.hr = FAILED(hr) ? hr : E_POINTER;
                return;
            }
            WgcSizeInt32 itemSize = {};
            outcome.stage = "IGraphicsCaptureItem::get_Size";
            hr = item->get_Size(&itemSize);
            if (FAILED(hr) || itemSize.width <= 0 || itemSize.height <= 0) {
                outcome.hr = FAILED(hr) ? hr : E_INVALIDARG;
                return;
            }

            HSTRING_HEADER poolHeader = {};
            HSTRING poolClass = nullptr;
            outcome.stage = "WindowsCreateStringReference(Direct3D11CaptureFramePool)";
            hr = createStringReference(kFramePoolClass, static_cast<UINT32>(std::wcslen(kFramePoolClass)),
                                       &poolHeader, &poolClass);
            if (FAILED(hr)) {
                outcome.hr = hr;
                return;
            }
            ComPtrLite<WgcCaptureFramePoolStatics2> poolStatics;
            outcome.stage = "RoGetActivationFactory(Direct3D11CaptureFramePool)";
            hr = getActivationFactory(poolClass, __uuidof(WgcCaptureFramePoolStatics2),
                                      reinterpret_cast<void**>(poolStatics.put()));
            if (FAILED(hr) || !poolStatics) {
                outcome.hr = FAILED(hr) ? hr : E_POINTER;
                return;
            }

            // CreateFreeThreaded：帧池不绑定 UI 消息循环，StartCapture 后由采集线程轮询拉取；
            // 不注册任何 FrameArrived 委托回调，彻底规避 IMarshal 等未知 IID 查询的虚表越界
            ComPtrLite<WgcCaptureFramePool> pool;
            outcome.stage = "CreateFreeThreaded";
            hr = poolStatics->CreateFreeThreaded(winrtDevice.get(), kDirectXPixelFormatBgra8, 2, itemSize,
                                                 pool.put());
            if (FAILED(hr) || !pool) {
                outcome.hr = FAILED(hr) ? hr : E_POINTER;
                return;
            }

            ComPtrLite<WgcCaptureSession> session;
            outcome.stage = "CreateCaptureSession";
            hr = pool->CreateCaptureSession(item.get(), session.put());
            if (FAILED(hr) || !session) {
                outcome.hr = FAILED(hr) ? hr : E_POINTER;
                return;
            }
            // Win11 默认绘制黄色捕获边框：经 IGraphicsCaptureSession3 关闭（旧系统 QI 失败则保持默认）
            ComPtrLite<WgcCaptureSession3> session3;
            if (SUCCEEDED(session->QueryInterface(__uuidof(WgcCaptureSession3),
                                                  reinterpret_cast<void**>(session3.put()))) &&
                session3) {
                session3->put_IsBorderRequired(0);
            }
            outcome.stage = "StartCapture";
            hr = session->StartCapture();
            if (FAILED(hr)) {
                outcome.hr = hr;
                return;
            }

            outcome.hr = S_OK;
            outcome.stage = "";
            outcome.size = itemSize;
            outcome.item = item.detach();
            outcome.pool = pool.detach();
            outcome.session = session.detach();
        };
        assemble();
        roUninitialize();
    });
    staThread.join();
    return outcome;
}

}  // namespace

WgcWindowSource::WgcWindowSource() = default;

WgcWindowSource::~WgcWindowSource() {
    releaseAll();
}

bool WgcWindowSource::initialize(const SourceConfig& config) {
    releaseAll();
    m_size = Size2i{};
    m_luid = AdapterLuid{};

    // 运行时门控：仅 Win10 1903+ / Win11 且目标窗口有效时尝试 WGC
    const common::OsVersionInfo osVersion = common::SystemProbe::detectOsVersion();
    if (!osVersion.isWin10_1903OrGreater) {
        WindowCaptureDiagnostics::setFailure(WindowCaptureFailure::Unsupported);
        return false;
    }
    HWND hwnd = static_cast<HWND>(config.targetWindow);
    if (hwnd == nullptr || IsWindow(hwnd) == FALSE) {
        return false;
    }

    // 红线：所有 WinRT / Win8+ API 一律动态解析，零静态导入
    const auto roInitialize = common::DynamicApiLoader::resolve<RoInitializeFn>(L"combase.dll", "RoInitialize");
    const auto roUninitialize =
        common::DynamicApiLoader::resolve<RoUninitializeFn>(L"combase.dll", "RoUninitialize");
    const auto getActivationFactory =
        common::DynamicApiLoader::resolve<RoGetActivationFactoryFn>(L"combase.dll", "RoGetActivationFactory");
    const auto createStringReference =
        common::DynamicApiLoader::resolve<WindowsCreateStringReferenceFn>(L"combase.dll",
                                                                          "WindowsCreateStringReference");
    const auto createDevice =
        common::DynamicApiLoader::resolve<D3D11CreateDeviceFn>(L"d3d11.dll", "D3D11CreateDevice");
    const auto createWinrtDevice = common::DynamicApiLoader::resolve<CreateDirect3D11DeviceFromDXGIDeviceFn>(
        L"d3d11.dll", "CreateDirect3D11DeviceFromDXGIDevice");
    if (roInitialize == nullptr || roUninitialize == nullptr || getActivationFactory == nullptr ||
        createStringReference == nullptr || createDevice == nullptr || createWinrtDevice == nullptr) {
        WindowCaptureDiagnostics::setFailure(WindowCaptureFailure::Unsupported);
        return false;
    }

    ComPtrLite<ID3D11Device> device;
    ID3D11DeviceContext* context = nullptr;
    HRESULT hr = createDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr,
                              0, D3D11_SDK_VERSION, device.put(), nullptr, &context);
    if (FAILED(hr) || !device || context == nullptr) {
        if (context != nullptr) {
            context->Release();
        }
        return false;
    }

    ComPtrLite<ID3D10Multithread> multithread;
    if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D10Multithread),
                                         reinterpret_cast<void**>(multithread.put()))) &&
        multithread) {
        multithread->SetMultithreadProtected(TRUE);
    }

    ComPtrLite<IDXGIDevice> dxgiDevice;
    hr = device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(dxgiDevice.put()));
    if (FAILED(hr) || !dxgiDevice) {
        context->Release();
        return false;
    }

    // 捕获链装配全部隔离在局部 STA 线程：规避部分 Win11 版本 MTA 线程 CreateForWindow 返回 0x80070005
    WgcCreationOutcome outcome =
        createCaptureOnStaThread(hwnd, dxgiDevice.get(), roInitialize, roUninitialize, getActivationFactory,
                                 createStringReference, createWinrtDevice);
    if (outcome.item == nullptr || outcome.pool == nullptr || outcome.session == nullptr) {
        logWgcCreationFailure(hwnd, outcome);
        context->Release();
        return false;
    }

    ComPtrLite<IDXGIAdapter> adapter;
    if (SUCCEEDED(dxgiDevice->GetAdapter(adapter.put())) && adapter) {
        DXGI_ADAPTER_DESC adapterDesc = {};
        if (SUCCEEDED(adapter->GetDesc(&adapterDesc))) {
            m_luid.lowPart = adapterDesc.AdapterLuid.LowPart;
            m_luid.highPart = adapterDesc.AdapterLuid.HighPart;
        }
    }

    m_device = device.detach();
    m_context = context;
    m_item = static_cast<IUnknown*>(outcome.item);
    m_framePool = static_cast<IUnknown*>(outcome.pool);
    m_session = static_cast<IUnknown*>(outcome.session);
    m_targetWindow = hwnd;

    m_size.width = outcome.size.width;
    m_size.height = outcome.size.height;
    m_cacheStride = alignUp(m_size.width * 4, kAlignBytes);
    m_cacheBytes = static_cast<std::size_t>(m_cacheStride) * static_cast<std::size_t>(m_size.height);
    m_cache = static_cast<std::uint8_t*>(_aligned_malloc(m_cacheBytes, kAlignBytes));
    if (m_cache == nullptr) {
        releaseAll();
        return false;
    }
    std::memset(m_cache, 0, m_cacheBytes);
    return true;
}

bool WgcWindowSource::start() {
    m_running = m_device != nullptr && m_context != nullptr && m_framePool != nullptr && m_cache != nullptr;
    return m_running;
}

void WgcWindowSource::stop() {
    m_running = false;
    releaseAll();
}

bool WgcWindowSource::acquireFrame(VideoFrame& outFrame, int timeoutMs) {
    if (!m_running || m_framePool == nullptr) {
        return false;
    }
    if (m_targetWindow != nullptr && IsWindow(m_targetWindow) == FALSE) {
        // 目标窗口已关闭：保持末帧直至用户停止
        return m_hasCachedFrame && fillOutput(outFrame);
    }

    auto* pool = static_cast<WgcCaptureFramePool*>(m_framePool);
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(std::max(0, timeoutMs));

    // 拉取式轮询：循环排空积压旧帧，仅保留最新一帧，避免编码端消费过期画面
    ComPtrLite<WgcCaptureFrame> frame;
    for (;;) {
        ComPtrLite<WgcCaptureFrame> latest;
        for (;;) {
            ComPtrLite<WgcCaptureFrame> candidate;
            const HRESULT pollResult = pool->TryGetNextFrame(candidate.put());
            if (FAILED(pollResult) || !candidate) {
                break;
            }
            latest = std::move(candidate);
        }
        if (latest) {
            frame = std::move(latest);
            break;
        }
        if (GetTickCount64() >= deadline) {
            // 窗口最小化或画面未更新：保持上一帧，不黑屏不报错
            return m_hasCachedFrame && fillOutput(outFrame);
        }
        Sleep(kFramePollIntervalMs);
    }

    ComPtrLite<IUnknown> surface;
    if (FAILED(frame->get_Surface(surface.put())) || !surface) {
        closeClosable(frame.get());
        return m_hasCachedFrame && fillOutput(outFrame);
    }
    ComPtrLite<WgcDxgiInterfaceAccess> access;
    if (FAILED(surface->QueryInterface(__uuidof(WgcDxgiInterfaceAccess),
                                       reinterpret_cast<void**>(access.put()))) ||
        !access) {
        closeClosable(frame.get());
        return m_hasCachedFrame && fillOutput(outFrame);
    }
    ComPtrLite<ID3D11Texture2D> texture;
    if (FAILED(access->GetInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(texture.put()))) ||
        !texture) {
        closeClosable(frame.get());
        return m_hasCachedFrame && fillOutput(outFrame);
    }

    D3D11_TEXTURE2D_DESC desc = {};
    texture->GetDesc(&desc);
    if (desc.Width == 0 || desc.Height == 0 ||
        !ensureStagingTexture(static_cast<int>(desc.Width), static_cast<int>(desc.Height))) {
        closeClosable(frame.get());
        return m_hasCachedFrame && fillOutput(outFrame);
    }
    const int contentWidth = static_cast<int>(desc.Width);
    const int contentHeight = static_cast<int>(desc.Height);
    // 帧资源必须在 Map 完成后再 Close/Release，避免帧池复用尚未完成的拷贝源
    m_context->CopyResource(m_stagingTexture, texture.get());
    texture.reset();
    access.reset();
    surface.reset();

    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (FAILED(m_context->Map(m_stagingTexture, 0, D3D11_MAP_READ, 0, &mapped))) {
        closeClosable(frame.get());
        return m_hasCachedFrame && fillOutput(outFrame);
    }

    // 输出分辨率锁定为初始化时的 m_size：窗口缩放时按中心等比裁剪/黑边，不破坏编码器参数
    const int copyWidth = std::min(contentWidth, m_size.width);
    const int copyHeight = std::min(contentHeight, m_size.height);
    const int sourceX = (contentWidth - copyWidth) / 2;
    const int sourceY = (contentHeight - copyHeight) / 2;
    const int targetX = (m_size.width - copyWidth) / 2;
    const int targetY = (m_size.height - copyHeight) / 2;
    const auto* sourceBase = static_cast<const std::uint8_t*>(mapped.pData);
    const int sourceStride = static_cast<int>(mapped.RowPitch);
    if (copyWidth != m_size.width || copyHeight != m_size.height) {
        std::memset(m_cache, 0, m_cacheBytes);
    }
    for (int row = 0; row < copyHeight; ++row) {
        std::memcpy(m_cache + static_cast<std::size_t>(targetY + row) * static_cast<std::size_t>(m_cacheStride) +
                        static_cast<std::size_t>(targetX) * 4u,
                    sourceBase + static_cast<std::size_t>(sourceY + row) * static_cast<std::size_t>(sourceStride) +
                        static_cast<std::size_t>(sourceX) * 4u,
                    static_cast<std::size_t>(copyWidth) * 4u);
    }
    m_context->Unmap(m_stagingTexture, 0);

    // 每帧用完先 Close 再 Release，确保捕获帧引用与 GPU 资源及时归还帧池
    closeClosable(frame.get());
    m_hasCachedFrame = true;
    return fillOutput(outFrame);
}

bool WgcWindowSource::ensureStagingTexture(int width, int height) {
    if (m_stagingTexture != nullptr && m_stagingWidth == width && m_stagingHeight == height) {
        return true;
    }
    releaseStaging();
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    if (FAILED(m_device->CreateTexture2D(&desc, nullptr, &m_stagingTexture)) || m_stagingTexture == nullptr) {
        return false;
    }
    m_stagingWidth = width;
    m_stagingHeight = height;
    return true;
}

bool WgcWindowSource::fillOutput(VideoFrame& outFrame) {
    if (m_cache == nullptr) {
        return false;
    }
    const int sourceStride = m_size.width * 4;
    const bool useCallerBuffer = outFrame.data[0] != nullptr && outFrame.linesize[0] >= sourceStride &&
                                 outFrame.width == m_size.width && outFrame.height == m_size.height;
    outFrame.width = m_size.width;
    outFrame.height = m_size.height;
    outFrame.format = PixelFormat::Bgra32;
    outFrame.gpuTexture = m_stagingTexture;
    if (useCallerBuffer) {
        for (int row = 0; row < m_size.height; ++row) {
            std::memcpy(outFrame.data[0] + static_cast<std::size_t>(row) * static_cast<std::size_t>(outFrame.linesize[0]),
                        m_cache + static_cast<std::size_t>(row) * static_cast<std::size_t>(m_cacheStride),
                        static_cast<std::size_t>(sourceStride));
        }
    } else {
        outFrame.data[0] = m_cache;
        outFrame.linesize[0] = m_cacheStride;
    }
    return true;
}

void WgcWindowSource::releaseStaging() {
    if (m_stagingTexture != nullptr) {
        m_stagingTexture->Release();
        m_stagingTexture = nullptr;
    }
    m_stagingWidth = 0;
    m_stagingHeight = 0;
}

void WgcWindowSource::releaseAll() {
    m_running = false;
    m_hasCachedFrame = false;

    releaseStaging();
    if (m_cache != nullptr) {
        _aligned_free(m_cache);
        m_cache = nullptr;
    }
    m_cacheBytes = 0;
    m_cacheStride = 0;
    // 先经 IClosable::Close 停止捕获会话，再释放帧池与捕获项
    if (m_session != nullptr) {
        closeClosable(m_session);
        m_session->Release();
        m_session = nullptr;
    }
    if (m_framePool != nullptr) {
        closeClosable(m_framePool);
        m_framePool->Release();
        m_framePool = nullptr;
    }
    if (m_item != nullptr) {
        m_item->Release();
        m_item = nullptr;
    }
    if (m_context != nullptr) {
        m_context->Release();
        m_context = nullptr;
    }
    if (m_device != nullptr) {
        m_device->Release();
        m_device = nullptr;
    }
    m_targetWindow = nullptr;
    m_size = Size2i{};
    m_luid = AdapterLuid{};
}

}  // namespace wpsrecorder::core
