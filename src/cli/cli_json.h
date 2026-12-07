/*
 * AutoRemesher headless CLI - a small ordered JSON DOM for the glTF container.
 *
 * glTF is JSON plus a binary blob.  Reading it used to be a handful of string
 * searches (jsonIntField / extractJsonArray in cli_mesh_io.cpp) because the only
 * thing the writer needed was the skin accessors.  Patching a whole scene -
 * keeping unknown extensions, node hierarchies, skins and animations verbatim
 * while replacing one mesh - is not something string surgery can do safely, so
 * the CLI carries its own minimal DOM instead of a third-party parser.
 *
 * Properties that matter here:
 *   - object member order is preserved (a glTF diff should stay readable);
 *   - a number parsed from text keeps its original token, so a document that is
 *     read and written without edits round-trips bit for bit;
 *   - no exceptions, no locale, no I/O: parse() takes a string, dump() returns
 *     one.  Errors are "JSON: <what> at byte N".
 *
 * The parser accepts the full JSON grammar (RFC 8259) including \uXXXX escapes
 * and surrogate pairs, and limits nesting to avoid a stack overflow on a
 * hostile file.  It is deliberately small: this is a glTF reader, not a library.
 */
#ifndef AUTO_REMESHER_CLI_JSON_H
#define AUTO_REMESHER_CLI_JSON_H

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace cli {

struct JsonValue {
    enum class Kind { Null,
        Bool,
        Number,
        String,
        Array,
        Object };

    Kind kind = Kind::Null;
    bool boolean = false;
    double number = 0.0;
    // The token a parsed number came from.  Empty for computed numbers, which
    // dump() formats itself; keeping it makes an untouched document identical.
    std::string raw;
    std::string text;
    std::vector<JsonValue> items;
    std::vector<std::pair<std::string, JsonValue>> members;

    static JsonValue makeNull();
    static JsonValue makeBool(bool value);
    static JsonValue makeNumber(double value);
    static JsonValue makeInt(long long value);
    static JsonValue makeUInt(unsigned long long value);
    static JsonValue makeFixed(double value, int precision);
    static JsonValue makeOptionalFixed(bool have, double value, int precision);
    static JsonValue makeString(std::string_view value);
    static JsonValue makeArray();
    static JsonValue makeObject();

    bool isNull() const { return Kind::Null == kind; }
    bool isBool() const { return Kind::Bool == kind; }
    bool isNumber() const { return Kind::Number == kind; }
    bool isString() const { return Kind::String == kind; }
    bool isArray() const { return Kind::Array == kind; }
    bool isObject() const { return Kind::Object == kind; }

    // Object access.  find() returns nullptr when the member is absent or this
    // is not an object; set() replaces in place and keeps the member order.
    JsonValue* find(std::string_view key);
    const JsonValue* find(std::string_view key) const;
    JsonValue& set(std::string_view key, JsonValue value);
    void remove(std::string_view key);

    // Array access.
    size_t size() const { return items.size(); }
    JsonValue& push(JsonValue value);
    const JsonValue& at(size_t index) const;
    JsonValue& at(size_t index);

    // Scalar access with a fallback: a missing/mistyped field must not throw.
    double asNumber(double fallback = 0.0) const;
    long long asInt(long long fallback = 0) const;
    bool asBool(bool fallback = false) const;
    std::string asString(const std::string& fallback = std::string()) const;
};

bool parseJson(std::string_view text, JsonValue* out, std::string* error);
std::string dumpJson(const JsonValue& value);

} // namespace cli

#endif
