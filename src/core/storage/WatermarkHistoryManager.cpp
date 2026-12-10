#include "storage/WatermarkHistoryManager.h"

#include <windows.h>

#include <objbase.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cwctype>
#include <iterator>

#include "common/CoreJson.h"
#include "common/DiagnosticLogger.h"
#include "common/SecureFileGuard.h"

namespace wpsrecorder::core {
namespace {

constexpr const wchar_t* kHistoryFileName = L"watermark_history.json";
constexpr int kMaxPresets = 200;  // 防御无界增长：超出后丢弃最旧记录

std::string utf8FromWide(const std::wstring& text) {
    if (text.empty()) {
        return std::string();
    }
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0,
                                          nullptr, nullptr);
    if (bytes <= 0) {
        return std::string();
    }
    std::string result(static_cast<std::size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), result.data(), bytes, nullptr,
                        nullptr);
    return result;
}

std::wstring wideFromUtf8(const std::string& text) {
    if (text.empty()) {
        return std::wstring();
    }
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) {
        return std::wstring();
    }
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), result.data(), length);
    return result;
}

std::int64_t currentUnixMillis() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::wstring joinPath(const std::wstring& directory, const wchar_t* name) {
    std::wstring result = directory;
    if (!result.empty() && result.back() != L'\\' && result.back() != L'/') {
        result.push_back(L'\\');
    }
    result.append(name);
    return result;
}

// 逐级递归创建目录：全新机器首次保存时 %LOCALAPPDATA%\WPSRecorder（或自定义嵌套目录）可能整体不存在，
// 单级 CreateDirectoryW 只建最后一级会因父目录缺失而失败
bool ensureDirectoryRecursive(const std::wstring& directory) {
    if (directory.empty()) {
        return false;
    }
    std::wstring current;
    current.reserve(directory.size());
    std::size_t index = 0;
    if (directory.size() >= 2 && directory[1] == L':') {
        current = directory.substr(0, 2);  // 保留盘符（C:），避免把相对路径建到当前工作目录
        index = 2;
    }
    while (index < directory.size()) {
        if (directory[index] == L'\\' || directory[index] == L'/') {
            ++index;
            continue;
        }
        std::size_t next = index;
        while (next < directory.size() && directory[next] != L'\\' && directory[next] != L'/') {
            ++next;
        }
        if (!current.empty() && current.back() != L'\\') {
            current.push_back(L'\\');
        }
        current.append(directory, index, next - index);
        if (!CreateDirectoryW(current.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
            return false;  // GetLastError 原样保留给调用方记录
        }
        index = next;
    }
    return !current.empty();
}

// UUID v4 形态 ID：CoCreateGuid 不要求 CoInitialize，进程内可直接调用
std::string generateUuid() {
    GUID guid{};
    if (FAILED(CoCreateGuid(&guid))) {
        return std::string();
    }
    wchar_t buffer[64] = {};
    if (StringFromGUID2(guid, buffer, static_cast<int>(std::size(buffer))) <= 0) {
        return std::string();
    }
    std::wstring text(buffer);
    if (text.size() >= 2 && text.front() == L'{' && text.back() == L'}') {
        text = text.substr(1, text.size() - 2);
    }
    std::string result;
    result.reserve(text.size());
    for (wchar_t ch : text) {
        result.push_back(static_cast<char>(std::towlower(ch)));
    }
    return result;
}

RectF clampBounds(RectF bounds) {
    bounds.x = std::clamp(bounds.x, 0.0f, 1.0f);
    bounds.y = std::clamp(bounds.y, 0.0f, 1.0f);
    bounds.width = std::clamp(bounds.width, 0.001f, 1.0f - bounds.x);
    bounds.height = std::clamp(bounds.height, 0.001f, 1.0f - bounds.y);
    return bounds;
}

CoreJson colorToJson(const ColorRgba& color) {
    CoreJson object = CoreJson::makeObject();
    object.set("r", CoreJson(static_cast<std::int64_t>(color.r)));
    object.set("g", CoreJson(static_cast<std::int64_t>(color.g)));
    object.set("b", CoreJson(static_cast<std::int64_t>(color.b)));
    object.set("a", CoreJson(static_cast<std::int64_t>(color.a)));
    return object;
}

CoreJson boundsToJson(const RectF& bounds) {
    CoreJson object = CoreJson::makeObject();
    object.set("x", CoreJson(static_cast<double>(bounds.x)));
    object.set("y", CoreJson(static_cast<double>(bounds.y)));
    object.set("width", CoreJson(static_cast<double>(bounds.width)));
    object.set("height", CoreJson(static_cast<double>(bounds.height)));
    return object;
}

std::uint8_t readChannel(const CoreJson& object, const char* key, std::uint8_t fallback) {
    const CoreJson* channel = object.find(key);
    if (channel == nullptr || !channel->isNumber()) {
        return fallback;
    }
    return static_cast<std::uint8_t>(std::clamp<std::int64_t>(channel->asInt64(), 0, 255));
}

ColorRgba readColor(const CoreJson& parent, const char* key, const ColorRgba& fallback) {
    const CoreJson* object = parent.find(key);
    if (object == nullptr || !object->isObject()) {
        return fallback;
    }
    ColorRgba color = fallback;
    color.r = readChannel(*object, "r", fallback.r);
    color.g = readChannel(*object, "g", fallback.g);
    color.b = readChannel(*object, "b", fallback.b);
    color.a = readChannel(*object, "a", fallback.a);
    return color;
}

float readFloat(const CoreJson& object, const char* key, float fallback) {
    const CoreJson* value = object.find(key);
    if (value == nullptr || !value->isNumber()) {
        return fallback;
    }
    const double number = value->asDouble();
    return std::isfinite(number) ? static_cast<float>(number) : fallback;
}

RectF readBounds(const CoreJson& parent, const RectF& fallback) {
    const CoreJson* object = parent.find("bounds");
    if (object == nullptr || !object->isObject()) {
        return fallback;
    }
    RectF bounds = fallback;
    bounds.x = readFloat(*object, "x", fallback.x);
    bounds.y = readFloat(*object, "y", fallback.y);
    bounds.width = readFloat(*object, "width", fallback.width);
    bounds.height = readFloat(*object, "height", fallback.height);
    return clampBounds(bounds);
}

std::string readString(const CoreJson& object, const char* key, const std::string& fallback) {
    const CoreJson* value = object.find(key);
    return (value != nullptr && value->isString()) ? value->asString() : fallback;
}

std::int64_t readCreatedAt(const CoreJson& object) {
    const CoreJson* value = object.find("createdAt");
    return (value != nullptr && value->isNumber()) ? value->asInt64() : 0;
}

bool writeAll(HANDLE handle, const std::string& payload) {
    std::size_t offset = 0;
    while (offset < payload.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(payload.size() - offset, 1u << 20));
        DWORD written = 0;
        if (!WriteFile(handle, payload.data() + offset, chunk, &written, nullptr) || written == 0) {
            return false;
        }
        offset += written;
    }
    return true;
}

}  // namespace

WatermarkHistoryManager::WatermarkHistoryManager() {
    // 便携数据目录/自动化验收可通过 WPSRECORDER_DATA_DIR 或 WPSRECORDER_USER_DATA_DIR 覆盖
    wchar_t overrideDir[MAX_PATH * 2] = {};
    auto readOverride = [&overrideDir](const wchar_t* name) -> DWORD {
        return GetEnvironmentVariableW(name, overrideDir, static_cast<DWORD>(std::size(overrideDir)));
    };
    DWORD overrideLength = readOverride(L"WPSRECORDER_DATA_DIR");
    if (overrideLength == 0 || overrideLength >= static_cast<DWORD>(std::size(overrideDir))) {
        overrideLength = readOverride(L"WPSRECORDER_USER_DATA_DIR");
    }
    if (overrideLength > 0 && overrideLength < static_cast<DWORD>(std::size(overrideDir))) {
        m_storageDir.assign(overrideDir, overrideLength);
        m_storageFilePath = joinPath(m_storageDir, kHistoryFileName);
        return;
    }
    wchar_t localAppData[MAX_PATH * 2] = {};
    const DWORD length =
        GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, static_cast<DWORD>(std::size(localAppData)));
    if (length > 0 && length < static_cast<DWORD>(std::size(localAppData))) {
        m_storageDir = joinPath(std::wstring(localAppData, length), L"WPSRecorder");
        m_storageFilePath = joinPath(m_storageDir, kHistoryFileName);
    }
}

WatermarkHistoryManager::WatermarkHistoryManager(std::wstring storageDir) : m_storageDir(std::move(storageDir)) {
    if (!m_storageDir.empty()) {
        m_storageFilePath = joinPath(m_storageDir, kHistoryFileName);
    }
}

bool WatermarkHistoryManager::load() {
    m_lastError.clear();
    m_lastCorruptBackupPath.clear();
    m_textPresets.clear();
    m_imagePresets.clear();

    if (m_storageFilePath.empty()) {
        m_lastError = "水印历史存储路径未初始化（LOCALAPPDATA 不可用）";
        return false;
    }

    const DWORD attributes = GetFileAttributesW(m_storageFilePath.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) {
            return true;  // 首次使用：空历史
        }
        m_lastError = "水印历史文件属性读取失败";
        return false;
    }

    common::UniqueHandle file =
        common::SecureFileGuard::openValidatedLocalFile(m_storageFilePath, kMaxHistoryFileBytes);
    if (!file.isValid()) {
        // 存在但无法通过句柄安全校验（多硬链接/重解析点/超大）：保留原文件，绝不覆盖
        m_lastError = "水印历史文件未通过安全校验";
        return false;
    }

    std::string payload;
    char chunk[4096] = {};
    DWORD bytesRead = 0;
    while (ReadFile(file.get(), chunk, static_cast<DWORD>(sizeof(chunk)), &bytesRead, nullptr) && bytesRead > 0) {
        payload.append(chunk, bytesRead);
        if (payload.size() > kMaxHistoryFileBytes) {
            break;
        }
    }
    file.reset();

    if (payload.size() > kMaxHistoryFileBytes) {
        backupCorruptFile();
        m_lastError = "水印历史文件超过大小上限，已备份并回退为空历史";
        common::DiagnosticLogger::instance().log(common::DiagnosticLogger::Level::Warning, m_lastError.c_str());
        return false;
    }

    if (payload.empty()) {
        return true;
    }

    if (!parseDocument(payload)) {
        backupCorruptFile();
        common::DiagnosticLogger::instance().log(common::DiagnosticLogger::Level::Warning, m_lastError.c_str());
        return false;
    }

    sortByCreatedAtDescending();
    return true;
}

bool WatermarkHistoryManager::parseDocument(const std::string& payload) {
    CoreJson root;
    std::string parseError;
    if (!CoreJson::parse(payload, root, &parseError) || !root.isObject()) {
        m_lastError = "水印历史 JSON 解析失败：" + parseError;
        return false;
    }

    const CoreJson* textArray = root.find("textWatermarks");
    if (textArray != nullptr && textArray->isArray()) {
        for (const CoreJson& item : textArray->asArray()) {
            if (!item.isObject()) {
                continue;
            }
            TextWatermarkPreset preset;
            preset.id = readString(item, "id", std::string());
            preset.text = readString(item, "text", std::string());
            if (preset.id.empty() || preset.text.empty()) {
                continue;  // 结构不完整记录直接丢弃，不影响其余条目
            }
            preset.fontFamily = readString(item, "fontFamily", preset.fontFamily);
            const CoreJson* fontSize = item.find("fontSize");
            if (fontSize != nullptr && fontSize->isNumber()) {
                preset.fontSize = static_cast<int>(std::clamp<std::int64_t>(fontSize->asInt64(), 6, 400));
            }
            preset.textColor = readColor(item, "textColor", preset.textColor);
            preset.bgColor = readColor(item, "bgColor", preset.bgColor);
            preset.normalizedBounds = readBounds(item, preset.normalizedBounds);
            preset.createdAt = readCreatedAt(item);
            m_textPresets.push_back(std::move(preset));
        }
    }

    const CoreJson* imageArray = root.find("imageWatermarks");
    if (imageArray != nullptr && imageArray->isArray()) {
        for (const CoreJson& item : imageArray->asArray()) {
            if (!item.isObject()) {
                continue;
            }
            ImageWatermarkPreset preset;
            preset.id = readString(item, "id", std::string());
            const std::string pathUtf8 = readString(item, "imagePath", std::string());
            if (preset.id.empty() || pathUtf8.empty()) {
                continue;
            }
            preset.imagePath = wideFromUtf8(pathUtf8);
            if (preset.imagePath.empty()) {
                continue;
            }
            const CoreJson* opacity = item.find("opacity");
            if (opacity != nullptr && opacity->isNumber()) {
                const double value = opacity->asDouble();
                if (std::isfinite(value)) {
                    preset.opacity = std::clamp(value, 0.0, 1.0);  // 允许 100% 全透明持久化往返
                }
            }
            preset.normalizedBounds = readBounds(item, preset.normalizedBounds);
            preset.createdAt = readCreatedAt(item);
            probeImageAsset(preset);
            m_imagePresets.push_back(std::move(preset));
        }
    }
    return true;
}

bool WatermarkHistoryManager::backupCorruptFile() {
    m_lastCorruptBackupPath.clear();
    if (m_storageDir.empty() || m_storageFilePath.empty()) {
        return false;
    }
    const std::wstring backupName =
        L"watermark_history.corrupt." + std::to_wstring(currentUnixMillis()) + L".json";
    m_lastCorruptBackupPath = joinPath(m_storageDir, backupName.c_str());
    if (!MoveFileExW(m_storageFilePath.c_str(), m_lastCorruptBackupPath.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        m_lastCorruptBackupPath.clear();
        return false;
    }
    return true;
}

void WatermarkHistoryManager::sortByCreatedAtDescending() {
    const auto newerFirst = [](const auto& left, const auto& right) { return left.createdAt > right.createdAt; };
    std::stable_sort(m_textPresets.begin(), m_textPresets.end(), newerFirst);
    std::stable_sort(m_imagePresets.begin(), m_imagePresets.end(), newerFirst);
}

void WatermarkHistoryManager::probeImageAsset(ImageWatermarkPreset& preset) const {
    preset.isAssetMissing = false;
    preset.isSecurityBlocked = false;

    // 危险路径（UNC / 设备命名空间 / 保留设备名 / 备用数据流）绝不触发任何文件系统或 SMB 访问
    if (common::SecureFileGuard::isUnsafeOrDevicePath(preset.imagePath)) {
        preset.isSecurityBlocked = true;
        preset.isAssetMissing = true;
        return;
    }
    common::UniqueHandle handle =
        common::SecureFileGuard::openValidatedLocalFile(preset.imagePath, kMaxWatermarkImageBytes);
    if (!handle.isValid()) {
        preset.isAssetMissing = true;
    }
}

bool WatermarkHistoryManager::save() {
    m_lastError.clear();
    if (m_storageDir.empty() || m_storageFilePath.empty()) {
        m_lastError = "水印历史存储路径未初始化";
        return false;
    }
    // 目录可能尚未创建（首次保存）：必须逐级递归创建父目录，绝不能假设只差最后一级
    if (!ensureDirectoryRecursive(m_storageDir)) {
        const DWORD createError = GetLastError();
        m_lastError = "水印历史目录创建失败（Win32=" + std::to_string(createError) +
                      "，目录=" + utf8FromWide(m_storageDir) + "）";
        common::DiagnosticLogger::instance().log(common::DiagnosticLogger::Level::Warning, m_lastError.c_str());
        return false;
    }

    CoreJson root = CoreJson::makeObject();
    root.set("version", CoreJson(static_cast<std::int64_t>(1)));

    CoreJson textArray = CoreJson::makeArray();
    for (const TextWatermarkPreset& preset : m_textPresets) {
        CoreJson item = CoreJson::makeObject();
        item.set("id", CoreJson(preset.id));
        item.set("text", CoreJson(preset.text));
        item.set("fontFamily", CoreJson(preset.fontFamily));
        item.set("fontSize", CoreJson(static_cast<std::int64_t>(preset.fontSize)));
        item.set("textColor", colorToJson(preset.textColor));
        item.set("bgColor", colorToJson(preset.bgColor));
        item.set("bounds", boundsToJson(preset.normalizedBounds));
        item.set("createdAt", CoreJson(preset.createdAt));
        textArray.pushBack(std::move(item));
    }
    root.set("textWatermarks", std::move(textArray));

    CoreJson imageArray = CoreJson::makeArray();
    for (const ImageWatermarkPreset& preset : m_imagePresets) {
        CoreJson item = CoreJson::makeObject();
        item.set("id", CoreJson(preset.id));
        item.set("imagePath", CoreJson(utf8FromWide(preset.imagePath)));
        item.set("opacity", CoreJson(preset.opacity));
        item.set("bounds", boundsToJson(preset.normalizedBounds));
        item.set("createdAt", CoreJson(preset.createdAt));
        imageArray.pushBack(std::move(item));
    }
    root.set("imageWatermarks", std::move(imageArray));

    const std::string payload = root.stringify();
    if (payload.empty() || payload.size() > kMaxHistoryFileBytes) {
        m_lastError = "水印历史序列化失败或超过大小上限";
        return false;
    }

    std::wstring tempPath;
    DWORD tempError = ERROR_SUCCESS;
    common::UniqueHandle tempFile = common::SecureFileGuard::createExclusiveTempFile(
        m_storageDir, L"watermark_history", L".json.tmp", tempPath, &tempError);
    if (!tempFile.isValid()) {
        const std::string targetPath = utf8FromWide(m_storageFilePath);
        const std::string tempDir = utf8FromWide(m_storageDir);
        m_lastError = "水印历史临时文件创建失败（Win32=" + std::to_string(tempError) +
                      "，目录=" + tempDir + "）";
        const std::string detail = "水印历史保存失败：target=" + targetPath + " tempDir=" + tempDir +
                                   " Win32=" + std::to_string(tempError);
        common::DiagnosticLogger::instance().log(common::DiagnosticLogger::Level::Warning, detail.c_str());
        return false;
    }
    const bool written = writeAll(tempFile.get(), payload) && FlushFileBuffers(tempFile.get()) != FALSE;
    tempFile.reset();
    if (!written) {
        DeleteFileW(tempPath.c_str());
        m_lastError = "水印历史临时文件写入失败";
        common::DiagnosticLogger::instance().log(common::DiagnosticLogger::Level::Warning,
                                                 (m_lastError + "：temp=" + utf8FromWide(tempPath)).c_str());
        return false;
    }
    if (!MoveFileExW(tempPath.c_str(), m_storageFilePath.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD moveError = GetLastError();
        DeleteFileW(tempPath.c_str());
        m_lastError = "水印历史原子替换失败（Win32=" + std::to_string(moveError) + "）";
        common::DiagnosticLogger::instance().log(common::DiagnosticLogger::Level::Warning,
                                                 (m_lastError + "：temp=" + utf8FromWide(tempPath) +
                                                  " target=" + utf8FromWide(m_storageFilePath))
                                                     .c_str());
        return false;
    }
    return true;
}

std::string WatermarkHistoryManager::addText(TextWatermarkPreset preset) {
    if (preset.id.empty()) {
        preset.id = generateUuid();
    }
    if (preset.id.empty() || preset.text.empty()) {
        m_lastError = "文字水印预设缺少 ID 或文本内容";
        return std::string();
    }
    if (preset.createdAt <= 0) {
        preset.createdAt = currentUnixMillis();
    }
    preset.fontSize = std::clamp(preset.fontSize, 6, 400);
    preset.normalizedBounds = clampBounds(preset.normalizedBounds);

    const std::string id = preset.id;
    m_textPresets.erase(std::remove_if(m_textPresets.begin(), m_textPresets.end(),
                                       [&id](const TextWatermarkPreset& item) { return item.id == id; }),
                        m_textPresets.end());
    m_textPresets.push_back(std::move(preset));
    sortByCreatedAtDescending();
    if (m_textPresets.size() > static_cast<std::size_t>(kMaxPresets)) {
        m_textPresets.resize(static_cast<std::size_t>(kMaxPresets));
    }
    if (!save()) {
        return std::string();
    }
    return id;
}

std::string WatermarkHistoryManager::addImage(ImageWatermarkPreset preset) {
    if (preset.id.empty()) {
        preset.id = generateUuid();
    }
    if (preset.id.empty() || preset.imagePath.empty()) {
        m_lastError = "图片水印预设缺少 ID 或图片路径";
        return std::string();
    }
    if (preset.createdAt <= 0) {
        preset.createdAt = currentUnixMillis();
    }
    preset.opacity = std::clamp(preset.opacity, 0.0, 1.0);
    preset.normalizedBounds = clampBounds(preset.normalizedBounds);
    probeImageAsset(preset);

    const std::string id = preset.id;
    m_imagePresets.erase(std::remove_if(m_imagePresets.begin(), m_imagePresets.end(),
                                        [&id](const ImageWatermarkPreset& item) { return item.id == id; }),
                         m_imagePresets.end());
    m_imagePresets.push_back(std::move(preset));
    sortByCreatedAtDescending();
    if (m_imagePresets.size() > static_cast<std::size_t>(kMaxPresets)) {
        m_imagePresets.resize(static_cast<std::size_t>(kMaxPresets));
    }
    if (!save()) {
        return std::string();
    }
    return id;
}

bool WatermarkHistoryManager::removeById(const std::string& id) {
    if (id.empty()) {
        m_lastError = "待删除的水印预设 ID 为空";
        return false;
    }
    const auto matchesText = [&id](const TextWatermarkPreset& item) { return item.id == id; };
    const auto matchesImage = [&id](const ImageWatermarkPreset& item) { return item.id == id; };
    const auto textEnd = std::remove_if(m_textPresets.begin(), m_textPresets.end(), matchesText);
    const auto imageEnd = std::remove_if(m_imagePresets.begin(), m_imagePresets.end(), matchesImage);
    const bool found = textEnd != m_textPresets.end() || imageEnd != m_imagePresets.end();
    m_textPresets.erase(textEnd, m_textPresets.end());
    m_imagePresets.erase(imageEnd, m_imagePresets.end());
    if (!found) {
        m_lastError = "水印预设不存在";
        return false;
    }
    return save();
}

}  // namespace wpsrecorder::core
