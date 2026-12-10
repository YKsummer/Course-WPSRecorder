#include "layers/ICompositorLayer.h"

#include <cmath>

namespace wpsrecorder::core {
namespace {

// 归一化坐标 JSON 读写：统一保留 6 位以上有效精度，保证 < 1e-6 往返误差
float readFloat(const CoreJson& object, const char* key, float fallback) {
    const CoreJson* value = object.find(key);
    if (value == nullptr || !value->isNumber()) {
        return fallback;
    }
    return static_cast<float>(value->asDouble());
}

bool validateBounds(const RectF& bounds) {
    if (!std::isfinite(bounds.x) || !std::isfinite(bounds.y) || !std::isfinite(bounds.width) ||
        !std::isfinite(bounds.height)) {
        return false;
    }
    return bounds.x >= 0.0f && bounds.y >= 0.0f && bounds.width >= 0.0f && bounds.height >= 0.0f &&
           bounds.x + bounds.width <= 1.0001f && bounds.y + bounds.height <= 1.0001f;
}

}  // namespace

CoreJson serializeLayerCommon(const std::string& id, const std::string& type, const std::string& displayName,
                              int zOrder, bool visible, const RectF& bounds) {
    CoreJson json = CoreJson::makeObject();
    json.set("id", CoreJson(id));
    json.set("type", CoreJson(type));
    json.set("displayName", CoreJson(displayName));
    json.set("zOrder", CoreJson(zOrder));
    json.set("visible", CoreJson(visible));
    CoreJson boundsJson = CoreJson::makeObject();
    boundsJson.set("x", CoreJson(static_cast<double>(bounds.x)));
    boundsJson.set("y", CoreJson(static_cast<double>(bounds.y)));
    boundsJson.set("w", CoreJson(static_cast<double>(bounds.width)));
    boundsJson.set("h", CoreJson(static_cast<double>(bounds.height)));
    json.set("bounds", boundsJson);
    return json;
}

bool deserializeLayerCommon(const CoreJson& json, std::string& id, std::string& type, std::string& displayName,
                            int& zOrder, bool& visible, RectF& bounds) {
    if (!json.isObject()) {
        return false;
    }
    const CoreJson* idValue = json.find("id");
    const CoreJson* typeValue = json.find("type");
    const CoreJson* boundsValue = json.find("bounds");
    if (idValue == nullptr || !idValue->isString() || typeValue == nullptr || !typeValue->isString() ||
        boundsValue == nullptr || !boundsValue->isObject()) {
        return false;
    }
    RectF parsed;
    parsed.x = readFloat(*boundsValue, "x", 0.0f);
    parsed.y = readFloat(*boundsValue, "y", 0.0f);
    parsed.width = readFloat(*boundsValue, "w", 1.0f);
    parsed.height = readFloat(*boundsValue, "h", 1.0f);
    if (!validateBounds(parsed)) {
        return false;
    }

    id = idValue->asString();
    type = typeValue->asString();
    const CoreJson* nameValue = json.find("displayName");
    displayName = (nameValue != nullptr && nameValue->isString()) ? nameValue->asString() : id;
    const CoreJson* zValue = json.find("zOrder");
    zOrder = (zValue != nullptr && zValue->isNumber()) ? static_cast<int>(zValue->asInt64()) : 0;
    const CoreJson* visibleValue = json.find("visible");
    visible = (visibleValue != nullptr && visibleValue->isBool()) ? visibleValue->asBool() : true;
    bounds = parsed;
    return true;
}

}  // namespace wpsrecorder::core
