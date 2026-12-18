#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace ggmcp {

struct Json {
    enum class Type { Null, Bool, Number, String, Array, Object };

    Type type = Type::Null;
    bool boolean = false;
    bool isInt = false;
    int64_t integer = 0;
    double number = 0.0;
    std::string numberRaw;
    std::string string;
    std::vector<Json> array;
    std::vector<std::pair<std::string, Json>> object;

    Json() = default;
    static Json null();
    static Json booleanValue(bool value);
    static Json integerValue(int64_t value);
    static Json numberValue(double value);
    static Json stringValue(std::string value);
    static Json arrayValue();
    static Json objectValue();

    bool isNull() const { return type == Type::Null; }
    bool isBool() const { return type == Type::Bool; }
    bool isNumber() const { return type == Type::Number; }
    bool isString() const { return type == Type::String; }
    bool isArray() const { return type == Type::Array; }
    bool isObject() const { return type == Type::Object; }

    bool isInteger() const;
    bool asBool() const;
    int64_t asInt() const;
    double asDouble() const;
    const std::string& asString() const;

    const Json* get(const std::string& key) const;
    Json* get(const std::string& key);
    bool has(const std::string& key) const;
    void set(const std::string& key, Json value);
    void push(Json value);

    std::string dump() const;

    static bool parse(const std::string& text, Json& out, std::string* error = nullptr);
};

} // namespace ggmcp
