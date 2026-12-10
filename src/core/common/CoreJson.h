#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// 轻量严格 JSON 值对象：零第三方依赖，服务于图层 serialize()/deserialize()
// 与后续 CLI --status / 管道 JSON 通信；不追求性能极致，但保证往返无损。
namespace wpsrecorder::core {

class CoreJson {
public:
    enum class Type : std::uint8_t { Null = 0, Bool, Int64, Double, String, Array, Object };

    using Array = std::vector<CoreJson>;
    using ObjectEntry = std::pair<std::string, CoreJson>;
    using Object = std::vector<ObjectEntry>;

    CoreJson() = default;
    CoreJson(std::nullptr_t) {}
    explicit CoreJson(bool value);
    explicit CoreJson(int value);
    explicit CoreJson(std::int64_t value);
    explicit CoreJson(double value);
    CoreJson(const char* value);
    CoreJson(std::string value);

    static CoreJson makeArray();
    static CoreJson makeObject();

    Type type() const { return m_type; }
    bool isNull() const { return m_type == Type::Null; }
    bool isBool() const { return m_type == Type::Bool; }
    bool isNumber() const { return m_type == Type::Int64 || m_type == Type::Double; }
    bool isInt64() const { return m_type == Type::Int64; }
    bool isDouble() const { return m_type == Type::Double; }
    bool isString() const { return m_type == Type::String; }
    bool isArray() const { return m_type == Type::Array; }
    bool isObject() const { return m_type == Type::Object; }

    bool asBool() const { return m_boolValue; }
    std::int64_t asInt64() const;
    double asDouble() const;
    const std::string& asString() const { return m_stringValue; }

    Array& asArray() { return m_arrayValue; }
    const Array& asArray() const { return m_arrayValue; }
    Object& asObject() { return m_objectValue; }
    const Object& asObject() const { return m_objectValue; }

    std::size_t size() const;
    void pushBack(CoreJson value);

    // 对象写入：键已存在则原地覆盖（保持插入顺序），否则追加到尾部
    void set(std::string key, CoreJson value);
    const CoreJson* find(std::string_view key) const;
    CoreJson* find(std::string_view key);
    bool contains(std::string_view key) const { return find(key) != nullptr; }
    bool remove(std::string_view key);

    std::string stringify() const;
    bool stringify(std::string& out) const;
    static bool parse(std::string_view text, CoreJson& out, std::string* error = nullptr);

    bool operator==(const CoreJson& other) const;
    bool operator!=(const CoreJson& other) const { return !(*this == other); }

private:
    Type m_type = Type::Null;
    bool m_boolValue = false;
    std::int64_t m_intValue = 0;
    double m_doubleValue = 0.0;
    std::string m_stringValue;
    Array m_arrayValue;
    Object m_objectValue;
};

}  // namespace wpsrecorder::core
