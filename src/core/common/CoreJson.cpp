#include "common/CoreJson.h"

#include <charconv>
#include <cmath>
#include <cstdint>

namespace wpsrecorder::core {
namespace {

constexpr int kMaxDepth = 64;

void appendUtf8(std::string& out, std::uint32_t codePoint) {
    if (codePoint <= 0x7Fu) {
        out.push_back(static_cast<char>(codePoint));
    } else if (codePoint <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (codePoint >> 6)));
        out.push_back(static_cast<char>(0x80u | (codePoint & 0x3Fu)));
    } else if (codePoint <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (codePoint >> 12)));
        out.push_back(static_cast<char>(0x80u | ((codePoint >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (codePoint & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (codePoint >> 18)));
        out.push_back(static_cast<char>(0x80u | ((codePoint >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((codePoint >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (codePoint & 0x3Fu)));
    }
}

void appendEscapedString(std::string& out, const std::string& value) {
    static const char kHexDigits[] = "0123456789abcdef";
    out.push_back('"');
    for (const char rawChar : value) {
        const unsigned char ch = static_cast<unsigned char>(rawChar);
        switch (ch) {
            case '"':
                out.append("\\\"");
                break;
            case '\\':
                out.append("\\\\");
                break;
            case '\b':
                out.append("\\b");
                break;
            case '\f':
                out.append("\\f");
                break;
            case '\n':
                out.append("\\n");
                break;
            case '\r':
                out.append("\\r");
                break;
            case '\t':
                out.append("\\t");
                break;
            default:
                if (ch < 0x20u) {
                    out.append("\\u00");
                    out.push_back(kHexDigits[(ch >> 4) & 0x0Fu]);
                    out.push_back(kHexDigits[ch & 0x0Fu]);
                } else {
                    out.push_back(rawChar);
                }
                break;
        }
    }
    out.push_back('"');
}

std::string formatDouble(double value) {
    if (!std::isfinite(value)) {
        return "null";  // JSON 无 NaN/Inf 表示法，非有限值按 null 输出
    }
    char buffer[64] = {};
    const std::to_chars_result result = std::to_chars(buffer, buffer + sizeof(buffer) - 1, value);
    if (result.ec != std::errc()) {
        return "null";
    }
    std::string text(buffer, static_cast<std::size_t>(result.ptr - buffer));
    // 整数值的 double（如 3.0）需保留小数点，确保反序列化后仍判定为 Double
    if (text.find_first_of(".eE") == std::string::npos) {
        text.append(".0");
    }
    return text;
}

class Parser {
public:
    Parser(std::string_view text, std::string* error) : m_text(text), m_error(error) {}

    bool parseDocument(CoreJson& out) {
        skipWhitespace();
        if (!parseValue(out, 0)) {
            return false;
        }
        skipWhitespace();
        if (m_pos != m_text.size()) {
            return fail("unexpected trailing characters");
        }
        return true;
    }

private:
    bool fail(const char* message) {
        if (m_error != nullptr) {
            *m_error = std::string(message) + " at offset " + std::to_string(m_pos);
        }
        return false;
    }

    void skipWhitespace() {
        while (m_pos < m_text.size()) {
            const char ch = m_text[m_pos];
            if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') {
                ++m_pos;
            } else {
                break;
            }
        }
    }

    bool consume(char expected) {
        if (m_pos >= m_text.size() || m_text[m_pos] != expected) {
            return false;
        }
        ++m_pos;
        return true;
    }

    bool parseValue(CoreJson& out, int depth) {
        if (depth > kMaxDepth) {
            return fail("nesting too deep");
        }
        if (m_pos >= m_text.size()) {
            return fail("unexpected end of input");
        }
        switch (m_text[m_pos]) {
            case '{':
                return parseObject(out, depth);
            case '[':
                return parseArray(out, depth);
            case '"': {
                std::string text;
                if (!parseString(text)) {
                    return false;
                }
                out = CoreJson(std::move(text));
                return true;
            }
            case 't':
                if (m_text.substr(m_pos, 4) == "true") {
                    m_pos += 4;
                    out = CoreJson(true);
                    return true;
                }
                return fail("invalid literal");
            case 'f':
                if (m_text.substr(m_pos, 5) == "false") {
                    m_pos += 5;
                    out = CoreJson(false);
                    return true;
                }
                return fail("invalid literal");
            case 'n':
                if (m_text.substr(m_pos, 4) == "null") {
                    m_pos += 4;
                    out = CoreJson();
                    return true;
                }
                return fail("invalid literal");
            default:
                return parseNumber(out);
        }
    }

    bool parseObject(CoreJson& out, int depth) {
        if (!consume('{')) {
            return fail("expected '{'");
        }
        CoreJson object = CoreJson::makeObject();
        skipWhitespace();
        if (consume('}')) {
            out = std::move(object);
            return true;
        }
        while (true) {
            skipWhitespace();
            std::string key;
            if (!parseString(key)) {
                return false;
            }
            skipWhitespace();
            if (!consume(':')) {
                return fail("expected ':'");
            }
            skipWhitespace();
            CoreJson value;
            if (!parseValue(value, depth + 1)) {
                return false;
            }
            object.set(std::move(key), std::move(value));
            skipWhitespace();
            if (consume(',')) {
                continue;
            }
            if (consume('}')) {
                out = std::move(object);
                return true;
            }
            return fail("expected ',' or '}'");
        }
    }

    bool parseArray(CoreJson& out, int depth) {
        if (!consume('[')) {
            return fail("expected '['");
        }
        CoreJson array = CoreJson::makeArray();
        skipWhitespace();
        if (consume(']')) {
            out = std::move(array);
            return true;
        }
        while (true) {
            skipWhitespace();
            CoreJson value;
            if (!parseValue(value, depth + 1)) {
                return false;
            }
            array.pushBack(std::move(value));
            skipWhitespace();
            if (consume(',')) {
                continue;
            }
            if (consume(']')) {
                out = std::move(array);
                return true;
            }
            return fail("expected ',' or ']'");
        }
    }

    bool parseHex4(std::uint32_t& value) {
        if (m_pos + 4 > m_text.size()) {
            return fail("truncated \\u escape");
        }
        value = 0;
        for (int i = 0; i < 4; ++i) {
            const char ch = m_text[m_pos + static_cast<std::size_t>(i)];
            std::uint32_t digit = 0;
            if (ch >= '0' && ch <= '9') {
                digit = static_cast<std::uint32_t>(ch - '0');
            } else if (ch >= 'a' && ch <= 'f') {
                digit = static_cast<std::uint32_t>(ch - 'a') + 10u;
            } else if (ch >= 'A' && ch <= 'F') {
                digit = static_cast<std::uint32_t>(ch - 'A') + 10u;
            } else {
                return fail("invalid hex digit in \\u escape");
            }
            value = (value << 4) | digit;
        }
        m_pos += 4;
        return true;
    }

    bool parseString(std::string& out) {
        if (!consume('"')) {
            return fail("expected string");
        }
        out.clear();
        while (m_pos < m_text.size()) {
            const unsigned char ch = static_cast<unsigned char>(m_text[m_pos]);
            if (ch == '"') {
                ++m_pos;
                return true;
            }
            if (ch < 0x20u) {
                return fail("raw control character in string");
            }
            if (ch != '\\') {
                out.push_back(static_cast<char>(ch));
                ++m_pos;
                continue;
            }
            ++m_pos;
            if (m_pos >= m_text.size()) {
                return fail("truncated escape sequence");
            }
            const char esc = m_text[m_pos++];
            switch (esc) {
                case '"':
                    out.push_back('"');
                    break;
                case '\\':
                    out.push_back('\\');
                    break;
                case '/':
                    out.push_back('/');
                    break;
                case 'b':
                    out.push_back('\b');
                    break;
                case 'f':
                    out.push_back('\f');
                    break;
                case 'n':
                    out.push_back('\n');
                    break;
                case 'r':
                    out.push_back('\r');
                    break;
                case 't':
                    out.push_back('\t');
                    break;
                case 'u': {
                    std::uint32_t codePoint = 0;
                    if (!parseHex4(codePoint)) {
                        return false;
                    }
                    if (codePoint >= 0xD800u && codePoint <= 0xDBFFu) {
                        if (m_pos + 2 > m_text.size() || m_text[m_pos] != '\\' || m_text[m_pos + 1] != 'u') {
                            return fail("lone high surrogate");
                        }
                        m_pos += 2;
                        std::uint32_t lowSurrogate = 0;
                        if (!parseHex4(lowSurrogate)) {
                            return false;
                        }
                        if (lowSurrogate < 0xDC00u || lowSurrogate > 0xDFFFu) {
                            return fail("invalid low surrogate");
                        }
                        codePoint = 0x10000u + ((codePoint - 0xD800u) << 10) + (lowSurrogate - 0xDC00u);
                    } else if (codePoint >= 0xDC00u && codePoint <= 0xDFFFu) {
                        return fail("lone low surrogate");
                    }
                    appendUtf8(out, codePoint);
                    break;
                }
                default:
                    return fail("invalid escape sequence");
            }
        }
        return fail("unterminated string");
    }

    bool parseNumber(CoreJson& out) {
        const std::size_t start = m_pos;
        bool isDouble = false;
        if (m_pos < m_text.size() && m_text[m_pos] == '-') {
            ++m_pos;
        }
        if (m_pos >= m_text.size()) {
            return fail("truncated number");
        }
        if (m_text[m_pos] == '0') {
            ++m_pos;
            if (m_pos < m_text.size() && m_text[m_pos] >= '0' && m_text[m_pos] <= '9') {
                return fail("leading zero not allowed");
            }
        } else if (m_text[m_pos] >= '1' && m_text[m_pos] <= '9') {
            while (m_pos < m_text.size() && m_text[m_pos] >= '0' && m_text[m_pos] <= '9') {
                ++m_pos;
            }
        } else {
            return fail("invalid number");
        }
        if (m_pos < m_text.size() && m_text[m_pos] == '.') {
            isDouble = true;
            ++m_pos;
            const std::size_t fractionStart = m_pos;
            while (m_pos < m_text.size() && m_text[m_pos] >= '0' && m_text[m_pos] <= '9') {
                ++m_pos;
            }
            if (m_pos == fractionStart) {
                return fail("missing fraction digits");
            }
        }
        if (m_pos < m_text.size() && (m_text[m_pos] == 'e' || m_text[m_pos] == 'E')) {
            isDouble = true;
            ++m_pos;
            if (m_pos < m_text.size() && (m_text[m_pos] == '+' || m_text[m_pos] == '-')) {
                ++m_pos;
            }
            const std::size_t exponentStart = m_pos;
            while (m_pos < m_text.size() && m_text[m_pos] >= '0' && m_text[m_pos] <= '9') {
                ++m_pos;
            }
            if (m_pos == exponentStart) {
                return fail("missing exponent digits");
            }
        }

        const std::string_view token = m_text.substr(start, m_pos - start);
        if (!isDouble) {
            std::int64_t intValue = 0;
            const std::from_chars_result result =
                std::from_chars(token.data(), token.data() + token.size(), intValue);
            if (result.ec == std::errc() && result.ptr == token.data() + token.size()) {
                out = CoreJson(intValue);
                return true;
            }
        }
        double doubleValue = 0.0;
        const std::from_chars_result result =
            std::from_chars(token.data(), token.data() + token.size(), doubleValue);
        if (result.ec != std::errc() || result.ptr != token.data() + token.size()) {
            return fail("number out of range");
        }
        out = CoreJson(doubleValue);
        return true;
    }

    std::string_view m_text;
    std::string* m_error = nullptr;
    std::size_t m_pos = 0;
};

}  // namespace

CoreJson::CoreJson(bool value) : m_type(Type::Bool), m_boolValue(value) {}

CoreJson::CoreJson(int value) : m_type(Type::Int64), m_intValue(value) {}

CoreJson::CoreJson(std::int64_t value) : m_type(Type::Int64), m_intValue(value) {}

CoreJson::CoreJson(double value) : m_type(Type::Double), m_doubleValue(value) {}

CoreJson::CoreJson(const char* value) : m_type(Type::String), m_stringValue(value != nullptr ? value : "") {}

CoreJson::CoreJson(std::string value) : m_type(Type::String), m_stringValue(std::move(value)) {}

CoreJson CoreJson::makeArray() {
    CoreJson value;
    value.m_type = Type::Array;
    return value;
}

CoreJson CoreJson::makeObject() {
    CoreJson value;
    value.m_type = Type::Object;
    return value;
}

std::int64_t CoreJson::asInt64() const {
    switch (m_type) {
        case Type::Int64:
            return m_intValue;
        case Type::Double:
            return static_cast<std::int64_t>(m_doubleValue);
        case Type::Bool:
            return m_boolValue ? 1 : 0;
        default:
            return 0;
    }
}

double CoreJson::asDouble() const {
    switch (m_type) {
        case Type::Double:
            return m_doubleValue;
        case Type::Int64:
            return static_cast<double>(m_intValue);
        case Type::Bool:
            return m_boolValue ? 1.0 : 0.0;
        default:
            return 0.0;
    }
}

std::size_t CoreJson::size() const {
    switch (m_type) {
        case Type::Array:
            return m_arrayValue.size();
        case Type::Object:
            return m_objectValue.size();
        case Type::String:
            return m_stringValue.size();
        default:
            return 0;
    }
}

void CoreJson::pushBack(CoreJson value) {
    if (m_type != Type::Array) {
        return;
    }
    m_arrayValue.push_back(std::move(value));
}

void CoreJson::set(std::string key, CoreJson value) {
    if (m_type != Type::Object) {
        return;
    }
    for (ObjectEntry& entry : m_objectValue) {
        if (entry.first == key) {
            entry.second = std::move(value);
            return;
        }
    }
    m_objectValue.emplace_back(std::move(key), std::move(value));
}

const CoreJson* CoreJson::find(std::string_view key) const {
    if (m_type != Type::Object) {
        return nullptr;
    }
    for (const ObjectEntry& entry : m_objectValue) {
        if (entry.first == key) {
            return &entry.second;
        }
    }
    return nullptr;
}

CoreJson* CoreJson::find(std::string_view key) {
    if (m_type != Type::Object) {
        return nullptr;
    }
    for (ObjectEntry& entry : m_objectValue) {
        if (entry.first == key) {
            return &entry.second;
        }
    }
    return nullptr;
}

bool CoreJson::remove(std::string_view key) {
    if (m_type != Type::Object) {
        return false;
    }
    for (auto it = m_objectValue.begin(); it != m_objectValue.end(); ++it) {
        if (it->first == key) {
            m_objectValue.erase(it);
            return true;
        }
    }
    return false;
}

bool CoreJson::stringify(std::string& out) const {
    switch (m_type) {
        case Type::Null:
            out.append("null");
            return true;
        case Type::Bool:
            out.append(m_boolValue ? "true" : "false");
            return true;
        case Type::Int64:
            out.append(std::to_string(m_intValue));
            return true;
        case Type::Double:
            out.append(formatDouble(m_doubleValue));
            return true;
        case Type::String:
            appendEscapedString(out, m_stringValue);
            return true;
        case Type::Array:
            out.push_back('[');
            for (std::size_t i = 0; i < m_arrayValue.size(); ++i) {
                if (i != 0) {
                    out.push_back(',');
                }
                if (!m_arrayValue[i].stringify(out)) {
                    return false;
                }
            }
            out.push_back(']');
            return true;
        case Type::Object:
            out.push_back('{');
            for (std::size_t i = 0; i < m_objectValue.size(); ++i) {
                if (i != 0) {
                    out.push_back(',');
                }
                appendEscapedString(out, m_objectValue[i].first);
                out.push_back(':');
                if (!m_objectValue[i].second.stringify(out)) {
                    return false;
                }
            }
            out.push_back('}');
            return true;
        default:
            return false;
    }
}

std::string CoreJson::stringify() const {
    std::string text;
    text.reserve(64);
    stringify(text);
    return text;
}

bool CoreJson::parse(std::string_view text, CoreJson& out, std::string* error) {
    Parser parser(text, error);
    CoreJson parsed;
    if (!parser.parseDocument(parsed)) {
        return false;
    }
    out = std::move(parsed);
    return true;
}

bool CoreJson::operator==(const CoreJson& other) const {
    if (m_type != other.m_type) {
        return false;
    }
    switch (m_type) {
        case Type::Null:
            return true;
        case Type::Bool:
            return m_boolValue == other.m_boolValue;
        case Type::Int64:
            return m_intValue == other.m_intValue;
        case Type::Double:
            return m_doubleValue == other.m_doubleValue;
        case Type::String:
            return m_stringValue == other.m_stringValue;
        case Type::Array:
            return m_arrayValue == other.m_arrayValue;
        case Type::Object:
            return m_objectValue == other.m_objectValue;
        default:
            return false;
    }
}

}  // namespace wpsrecorder::core
