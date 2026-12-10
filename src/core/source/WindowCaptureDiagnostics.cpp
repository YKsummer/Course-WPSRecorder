#include "source/WindowCaptureDiagnostics.h"

#include <atomic>

namespace wpsrecorder::core {
namespace {

std::atomic<int> g_lastFailure{static_cast<int>(WindowCaptureFailure::None)};

}  // namespace

void WindowCaptureDiagnostics::reset() {
    g_lastFailure.store(static_cast<int>(WindowCaptureFailure::None), std::memory_order_release);
}

void WindowCaptureDiagnostics::setFailure(WindowCaptureFailure failure) {
    g_lastFailure.store(static_cast<int>(failure), std::memory_order_release);
}

WindowCaptureFailure WindowCaptureDiagnostics::lastFailure() {
    return static_cast<WindowCaptureFailure>(g_lastFailure.load(std::memory_order_acquire));
}

const char* WindowCaptureDiagnostics::toString(WindowCaptureFailure failure) {
    switch (failure) {
        case WindowCaptureFailure::TargetElevated:
            return "target_elevated";
        case WindowCaptureFailure::PolicyDenied:
            return "policy_denied";
        case WindowCaptureFailure::Unsupported:
            return "unsupported";
        case WindowCaptureFailure::None:
            return "none";
    }
    return "none";
}

}  // namespace wpsrecorder::core
