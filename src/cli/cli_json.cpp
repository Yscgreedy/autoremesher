#include "cli_json.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace cli {

JsonValue JsonValue::makeNull()
{
    return JsonValue();
}

JsonValue JsonValue::makeBool(bool value)
{
    JsonValue result;
    result.kind = Kind::Bool;
    result.boolean = value;
    return result;
}

JsonValue JsonValue::makeNumber(double value)
{
    JsonValue result;
    result.kind = Kind::Number;
    result.number = value;
    return result;
}

JsonValue JsonValue::makeInt(long long value)
{
    JsonValue result;
    result.kind = Kind::Number;
    result.number = static_cast<double>(value);
    char buffer[32];
    snprintf(buffer, sizeof(buffer), "%lld", value);
    result.raw = buffer;
    return result;
}

JsonValue JsonValue::makeUInt(unsigned long long value)
{
    JsonValue result;
    result.kind = Kind::Number;
    result.number = static_cast<double>(value);
    char buffer[32];
    snprintf(buffer, sizeof(buffer), "%llu", value);
    result.raw = buffer;
    return result;
}

JsonValue JsonValue::makeFixed(double value, int precision)
{
    if (!std::isfinite(value))
        return makeNull();
    JsonValue result;
    result.kind = Kind::Number;
    result.number = value;
    char buffer[64];
    snprintf(buffer, sizeof(buffer), "%.*f", precision, value);
    result.raw = buffer;
    return result;
}

JsonValue JsonValue::makeOptionalFixed(bool have, double value, int precision)
{
    return have ? makeFixed(value, precision) : makeNull();
}

JsonValue JsonValue::makeString(std::string_view value)
{
    JsonValue result;
    result.kind = Kind::String;
    result.text.assign(value);
    return result;
}

JsonValue JsonValue::makeArray()
{
    JsonValue result;
    result.kind = Kind::Array;
    return result;
}

JsonValue JsonValue::makeObject()
{
    JsonValue result;
    result.kind = Kind::Object;
    return result;
}

JsonValue* JsonValue::find(std::string_view key)
{
    if (!isObject())
        return nullptr;
    for (auto& [memberKey, memberValue] : members) {
        if (memberKey == key)
            return &memberValue;
    }
    return nullptr;
}

const JsonValue* JsonValue::find(std::string_view key) const
{
    if (!isObject())
        return nullptr;
    for (const auto& [memberKey, memberValue] : members) {
        if (memberKey == key)
            return &memberValue;
    }
    return nullptr;
}

JsonValue& JsonValue::set(std::string_view key, JsonValue value)
{
    if (!isObject()) {
        *this = makeObject();
    }
    for (auto& [memberKey, memberValue] : members) {
        if (memberKey == key) {
            memberValue = std::move(value);
            return memberValue;
        }
    }
    members.emplace_back(std::string(key), std::move(value));
    return members.back().second;
}

void JsonValue::remove(std::string_view key)
{
    if (!isObject())
        return;
    for (auto it = members.begin(); it != members.end(); ++it) {
        if (it->first == key) {
            members.erase(it);
            return;
        }
    }
}

JsonValue& JsonValue::push(JsonValue value)
{
    if (!isArray()) {
        *this = makeArray();
    }
    items.push_back(std::move(value));
    return items.back();
}

const JsonValue& JsonValue::at(size_t index) const
{
    static const JsonValue empty;
    return index < items.size() ? items[index] : empty;
}

JsonValue& JsonValue::at(size_t index)
{
    static JsonValue empty;
    if (index >= items.size())
        return empty;
    return items[index];
}

double JsonValue::asNumber(double fallback) const
{
    if (isNumber())
        return number;
    return fallback;
}

long long JsonValue::asInt(long long fallback) const
{
    if (!isNumber() || !std::isfinite(number))
        return fallback;
    return static_cast<long long>(number);
}

bool JsonValue::asBool(bool fallback) const
{
    if (isBool())
        return boolean;
    return fallback;
}

std::string JsonValue::asString(const std::string& fallback) const
{
    if (isString())
        return text;
    return fallback;
}

namespace {

    const int kMaxDepth = 200;

    void appendUtf8(unsigned int codepoint, std::string* out)
    {
        if (codepoint < 0x80) {
            out->push_back(static_cast<char>(codepoint));
        } else if (codepoint < 0x800) {
            out->push_back(static_cast<char>(0xC0 | (codepoint >> 6)));
            out->push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
        } else if (codepoint < 0x10000) {
            out->push_back(static_cast<char>(0xE0 | (codepoint >> 12)));
            out->push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
            out->push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
        } else {
            out->push_back(static_cast<char>(0xF0 | (codepoint >> 18)));
            out->push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F)));
            out->push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
            out->push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
        }
    }

    class JsonParser {
    public:
        explicit JsonParser(std::string_view text)
            : m_text(text)
        {
        }

        bool parse(JsonValue* out, std::string* error)
        {
            skipSpace();
            if (!parseValue(out, 0))
                return fail(error);
            skipSpace();
            if (m_pos != m_text.size()) {
                m_error = "trailing characters";
                return fail(error);
            }
            return true;
        }

    private:
        bool fail(std::string* error)
        {
            if (nullptr != error)
                *error = "JSON: " + m_error + " at byte " + std::to_string(m_pos);
            return false;
        }

        void skipSpace()
        {
            while (m_pos < m_text.size()) {
                const char c = m_text[m_pos];
                if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
                    ++m_pos;
                else
                    break;
            }
        }

        bool literal(const char* text, size_t length)
        {
            if (m_text.substr(m_pos, length) != std::string_view(text, length)) {
                m_error = std::string("expected ") + text;
                return false;
            }
            m_pos += length;
            return true;
        }

        bool parseValue(JsonValue* out, int depth)
        {
            if (depth > kMaxDepth) {
                m_error = "nesting too deep";
                return false;
            }
            skipSpace();
            if (m_pos >= m_text.size()) {
                m_error = "unexpected end of input";
                return false;
            }
            const char c = m_text[m_pos];
            switch (c) {
            case '{':
                return parseObject(out, depth);
            case '[':
                return parseArray(out, depth);
            case '"': {
                std::string text;
                if (!parseString(&text))
                    return false;
                *out = JsonValue::makeString(text);
                return true;
            }
            case 't':
                if (!literal("true", 4))
                    return false;
                *out = JsonValue::makeBool(true);
                return true;
            case 'f':
                if (!literal("false", 5))
                    return false;
                *out = JsonValue::makeBool(false);
                return true;
            case 'n':
                if (!literal("null", 4))
                    return false;
                *out = JsonValue::makeNull();
                return true;
            default:
                return parseNumber(out);
            }
        }

        bool parseObject(JsonValue* out, int depth)
        {
            ++m_pos; // '{'
            *out = JsonValue::makeObject();
            skipSpace();
            if (m_pos < m_text.size() && m_text[m_pos] == '}') {
                ++m_pos;
                return true;
            }
            for (;;) {
                skipSpace();
                std::string key;
                if (m_pos >= m_text.size() || m_text[m_pos] != '"') {
                    m_error = "expected an object key";
                    return false;
                }
                if (!parseString(&key))
                    return false;
                skipSpace();
                if (m_pos >= m_text.size() || m_text[m_pos] != ':') {
                    m_error = "expected ':'";
                    return false;
                }
                ++m_pos;
                JsonValue value;
                if (!parseValue(&value, depth + 1))
                    return false;
                out->set(key, std::move(value));
                skipSpace();
                if (m_pos >= m_text.size()) {
                    m_error = "unterminated object";
                    return false;
                }
                if (m_text[m_pos] == ',') {
                    ++m_pos;
                    continue;
                }
                if (m_text[m_pos] == '}') {
                    ++m_pos;
                    return true;
                }
                m_error = "expected ',' or '}'";
                return false;
            }
        }

        bool parseArray(JsonValue* out, int depth)
        {
            ++m_pos; // '['
            *out = JsonValue::makeArray();
            skipSpace();
            if (m_pos < m_text.size() && m_text[m_pos] == ']') {
                ++m_pos;
                return true;
            }
            for (;;) {
                JsonValue value;
                if (!parseValue(&value, depth + 1))
                    return false;
                out->items.push_back(std::move(value));
                skipSpace();
                if (m_pos >= m_text.size()) {
                    m_error = "unterminated array";
                    return false;
                }
                if (m_text[m_pos] == ',') {
                    ++m_pos;
                    continue;
                }
                if (m_text[m_pos] == ']') {
                    ++m_pos;
                    return true;
                }
                m_error = "expected ',' or ']'";
                return false;
            }
        }

        bool parseString(std::string* out)
        {
            ++m_pos; // '"'
            out->clear();
            while (m_pos < m_text.size()) {
                const unsigned char c = static_cast<unsigned char>(m_text[m_pos]);
                if (c == '"') {
                    ++m_pos;
                    return true;
                }
                if (c < 0x20) {
                    m_error = "control character in a string";
                    return false;
                }
                if (c != '\\') {
                    out->push_back(static_cast<char>(c));
                    ++m_pos;
                    continue;
                }
                ++m_pos;
                if (m_pos >= m_text.size()) {
                    m_error = "unterminated escape";
                    return false;
                }
                const char escape = m_text[m_pos++];
                switch (escape) {
                case '"':
                    out->push_back('"');
                    break;
                case '\\':
                    out->push_back('\\');
                    break;
                case '/':
                    out->push_back('/');
                    break;
                case 'b':
                    out->push_back('\b');
                    break;
                case 'f':
                    out->push_back('\f');
                    break;
                case 'n':
                    out->push_back('\n');
                    break;
                case 'r':
                    out->push_back('\r');
                    break;
                case 't':
                    out->push_back('\t');
                    break;
                case 'u': {
                    unsigned int codepoint = 0;
                    if (!parseHex4(&codepoint))
                        return false;
                    if (codepoint >= 0xD800 && codepoint <= 0xDBFF) {
                        if (m_text.substr(m_pos, 2) != "\\u") {
                            m_error = "unpaired high surrogate";
                            return false;
                        }
                        m_pos += 2;
                        unsigned int low = 0;
                        if (!parseHex4(&low))
                            return false;
                        if (low < 0xDC00 || low > 0xDFFF) {
                            m_error = "invalid low surrogate";
                            return false;
                        }
                        codepoint = 0x10000 + ((codepoint - 0xD800) << 10) + (low - 0xDC00);
                    } else if (codepoint >= 0xDC00 && codepoint <= 0xDFFF) {
                        m_error = "unpaired low surrogate";
                        return false;
                    }
                    appendUtf8(codepoint, out);
                    break;
                }
                default:
                    m_error = "unknown escape";
                    return false;
                }
            }
            m_error = "unterminated string";
            return false;
        }

        bool parseHex4(unsigned int* out)
        {
            if (m_pos + 4 > m_text.size()) {
                m_error = "truncated \\u escape";
                return false;
            }
            unsigned int value = 0;
            for (int i = 0; i < 4; ++i) {
                const char c = m_text[m_pos + i];
                value <<= 4;
                if (c >= '0' && c <= '9')
                    value |= static_cast<unsigned int>(c - '0');
                else if (c >= 'a' && c <= 'f')
                    value |= static_cast<unsigned int>(c - 'a' + 10);
                else if (c >= 'A' && c <= 'F')
                    value |= static_cast<unsigned int>(c - 'A' + 10);
                else {
                    m_error = "invalid hex digit";
                    return false;
                }
            }
            m_pos += 4;
            *out = value;
            return true;
        }

        bool parseNumber(JsonValue* out)
        {
            const size_t start = m_pos;
            if (m_pos < m_text.size() && m_text[m_pos] == '-')
                ++m_pos;
            if (m_pos >= m_text.size()) {
                m_error = "truncated number";
                return false;
            }
            if (m_text[m_pos] == '0') {
                ++m_pos;
            } else if (m_text[m_pos] >= '1' && m_text[m_pos] <= '9') {
                while (m_pos < m_text.size() && m_text[m_pos] >= '0' && m_text[m_pos] <= '9')
                    ++m_pos;
            } else {
                m_error = "unexpected character";
                return false;
            }
            if (m_pos < m_text.size() && m_text[m_pos] == '.') {
                ++m_pos;
                if (m_pos >= m_text.size() || m_text[m_pos] < '0' || m_text[m_pos] > '9') {
                    m_error = "expected a digit after '.'";
                    return false;
                }
                while (m_pos < m_text.size() && m_text[m_pos] >= '0' && m_text[m_pos] <= '9')
                    ++m_pos;
            }
            if (m_pos < m_text.size() && (m_text[m_pos] == 'e' || m_text[m_pos] == 'E')) {
                ++m_pos;
                if (m_pos < m_text.size() && (m_text[m_pos] == '+' || m_text[m_pos] == '-'))
                    ++m_pos;
                if (m_pos >= m_text.size() || m_text[m_pos] < '0' || m_text[m_pos] > '9') {
                    m_error = "expected a digit in the exponent";
                    return false;
                }
                while (m_pos < m_text.size() && m_text[m_pos] >= '0' && m_text[m_pos] <= '9')
                    ++m_pos;
            }
            const std::string_view token = m_text.substr(start, m_pos - start);
            char stackBuf[64];
            std::string heapBuf;
            const char* numPtr = nullptr;
            if (token.size() < sizeof(stackBuf)) {
                std::memcpy(stackBuf, token.data(), token.size());
                stackBuf[token.size()] = '\0';
                numPtr = stackBuf;
            } else {
                heapBuf.assign(token);
                numPtr = heapBuf.c_str();
            }
            char* end = nullptr;
            const double value = strtod(numPtr, &end);
            if (end == numPtr || *end != '\0') {
                m_error = "invalid number";
                return false;
            }
            *out = JsonValue::makeNumber(value);
            out->raw.assign(token.data(), token.size());
            return true;
        }

        std::string_view m_text;
        size_t m_pos = 0;
        std::string m_error;
    };

    std::string formatNumber(double value)
    {
        if (!std::isfinite(value))
            return "0";
        if (std::fabs(value) < 9007199254740992.0 && value == static_cast<double>(static_cast<long long>(value))) {
            char buffer[32];
            snprintf(buffer, sizeof(buffer), "%lld", static_cast<long long>(value));
            return buffer;
        }
        char buffer[40];
        snprintf(buffer, sizeof(buffer), "%.9g", value);
        return buffer;
    }

    void dumpString(std::string_view text, std::string* out)
    {
        out->push_back('"');
        for (const unsigned char c : text) {
            switch (c) {
            case '"':
                *out += "\\\"";
                break;
            case '\\':
                *out += "\\\\";
                break;
            case '\b':
                *out += "\\b";
                break;
            case '\f':
                *out += "\\f";
                break;
            case '\n':
                *out += "\\n";
                break;
            case '\r':
                *out += "\\r";
                break;
            case '\t':
                *out += "\\t";
                break;
            default:
                if (c < 0x20) {
                    char buffer[8];
                    snprintf(buffer, sizeof(buffer), "\\u%04x", c);
                    *out += buffer;
                } else {
                    out->push_back(static_cast<char>(c));
                }
            }
        }
        out->push_back('"');
    }

    void dumpValue(const JsonValue& value, std::string* out)
    {
        switch (value.kind) {
        case JsonValue::Kind::Null:
            *out += "null";
            break;
        case JsonValue::Kind::Bool:
            *out += value.boolean ? "true" : "false";
            break;
        case JsonValue::Kind::Number:
            *out += value.raw.empty() ? formatNumber(value.number) : value.raw;
            break;
        case JsonValue::Kind::String:
            dumpString(value.text, out);
            break;
        case JsonValue::Kind::Array: {
            out->push_back('[');
            for (size_t i = 0; i < value.items.size(); ++i) {
                if (i > 0)
                    out->push_back(',');
                dumpValue(value.items[i], out);
            }
            out->push_back(']');
            break;
        }
        case JsonValue::Kind::Object: {
            out->push_back('{');
            for (size_t i = 0; i < value.members.size(); ++i) {
                if (i > 0)
                    out->push_back(',');
                dumpString(value.members[i].first, out);
                out->push_back(':');
                dumpValue(value.members[i].second, out);
            }
            out->push_back('}');
            break;
        }
        }
    }

} // namespace

bool parseJson(std::string_view text, JsonValue* out, std::string* error)
{
    if (nullptr == out)
        return false;
    JsonParser parser(text);
    return parser.parse(out, error);
}

std::string dumpJson(const JsonValue& value)
{
    std::string out;
    dumpValue(value, &out);
    return out;
}

} // namespace cli
