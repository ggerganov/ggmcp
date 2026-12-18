#include "json.hpp"

#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <sstream>

namespace ggmcp {

Json Json::null() { return Json(); }

Json Json::booleanValue(bool value) {
    Json j;
    j.type = Type::Bool;
    j.boolean = value;
    return j;
}

Json Json::integerValue(int64_t value) {
    Json j;
    j.type = Type::Number;
    j.isInt = true;
    j.integer = value;
    j.number = static_cast<double>(value);
    return j;
}

Json Json::numberValue(double value) {
    Json j;
    j.type = Type::Number;
    j.isInt = false;
    j.number = value;
    return j;
}

Json Json::stringValue(std::string value) {
    Json j;
    j.type = Type::String;
    j.string = std::move(value);
    return j;
}

Json Json::arrayValue() {
    Json j;
    j.type = Type::Array;
    return j;
}

Json Json::objectValue() {
    Json j;
    j.type = Type::Object;
    return j;
}

bool Json::isInteger() const {
    if (type != Type::Number) return false;
    if (isInt) return true;
    if (!std::isfinite(number)) return false;
    if (std::floor(number) != number) return false;
    return number >= -9223372036854775808.0 && number <= 9223372036854775807.0;
}

bool Json::asBool() const { return boolean; }

int64_t Json::asInt() const {
    if (isInt) return integer;
    return static_cast<int64_t>(number);
}

double Json::asDouble() const {
    if (isInt) return static_cast<double>(integer);
    return number;
}

const std::string& Json::asString() const { return string; }

const Json* Json::get(const std::string& key) const {
    for (auto it = object.rbegin(); it != object.rend(); ++it) {
        if (it->first == key) return &it->second;
    }
    return nullptr;
}

Json* Json::get(const std::string& key) {
    for (auto it = object.rbegin(); it != object.rend(); ++it) {
        if (it->first == key) return &it->second;
    }
    return nullptr;
}

bool Json::has(const std::string& key) const { return get(key) != nullptr; }

void Json::set(const std::string& key, Json value) {
    if (type != Type::Object) {
        type = Type::Object;
        object.clear();
    }
    for (auto& kv : object) {
        if (kv.first == key) {
            kv.second = std::move(value);
            return;
        }
    }
    object.emplace_back(key, std::move(value));
}

void Json::push(Json value) {
    if (type != Type::Array) {
        type = Type::Array;
        array.clear();
    }
    array.push_back(std::move(value));
}

static void escapeString(const std::string& value, std::string& out) {
    out.push_back('"');
    for (unsigned char c : value) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                static const char hex[] = "0123456789abcdef";
                out += "\\u00";
                out.push_back(hex[(c >> 4) & 0xF]);
                out.push_back(hex[c & 0xF]);
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
}

static void dumpValue(const Json& value, std::string& out) {
    switch (value.type) {
    case Json::Type::Null:
        out += "null";
        break;
    case Json::Type::Bool:
        out += value.boolean ? "true" : "false";
        break;
    case Json::Type::Number:
        if (!value.numberRaw.empty()) {
            out += value.numberRaw;
        } else if (value.isInt) {
            out += std::to_string(value.integer);
        } else {
            std::ostringstream oss;
            oss.precision(17);
            oss << value.number;
            out += oss.str();
        }
        break;
    case Json::Type::String:
        escapeString(value.string, out);
        break;
    case Json::Type::Array: {
        out.push_back('[');
        for (size_t i = 0; i < value.array.size(); ++i) {
            if (i) out.push_back(',');
            dumpValue(value.array[i], out);
        }
        out.push_back(']');
        break;
    }
    case Json::Type::Object: {
        out.push_back('{');
        for (size_t i = 0; i < value.object.size(); ++i) {
            if (i) out.push_back(',');
            escapeString(value.object[i].first, out);
            out.push_back(':');
            dumpValue(value.object[i].second, out);
        }
        out.push_back('}');
        break;
    }
    }
}

std::string Json::dump() const {
    std::string out;
    dumpValue(*this, out);
    return out;
}

namespace {

class Parser {
public:
    Parser(const std::string& text) : text_(text), pos_(0), depth_(0) {}

    bool parse(Json& out, std::string* error) {
        skipSpace();
        if (!parseValue(out)) {
            setError(error);
            return false;
        }
        skipSpace();
        if (pos_ != text_.size()) {
            fail("unexpected trailing characters");
            setError(error);
            return false;
        }
        return true;
    }

private:
    const std::string& text_;
    size_t pos_;
    int depth_;
    std::string error_;

    void fail(const std::string& message) {
        if (error_.empty()) {
            error_ = message + " at byte " + std::to_string(pos_);
        }
    }

    void setError(std::string* error) {
        if (error) *error = error_;
    }

    void skipSpace() {
        while (pos_ < text_.size()) {
            char c = text_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    bool parseValue(Json& out) {
        if (pos_ >= text_.size()) {
            fail("unexpected end of input");
            return false;
        }
        char c = text_[pos_];
        if (c == '{') return parseObject(out);
        if (c == '[') return parseArray(out);
        if (c == '"') {
            std::string s;
            if (!parseString(s)) return false;
            out = Json::stringValue(std::move(s));
            return true;
        }
        if (c == 't') {
            if (text_.compare(pos_, 4, "true") == 0) {
                pos_ += 4;
                out = Json::booleanValue(true);
                return true;
            }
            fail("invalid literal");
            return false;
        }
        if (c == 'f') {
            if (text_.compare(pos_, 5, "false") == 0) {
                pos_ += 5;
                out = Json::booleanValue(false);
                return true;
            }
            fail("invalid literal");
            return false;
        }
        if (c == 'n') {
            if (text_.compare(pos_, 4, "null") == 0) {
                pos_ += 4;
                out = Json::null();
                return true;
            }
            fail("invalid literal");
            return false;
        }
        if (c == '-' || (c >= '0' && c <= '9')) return parseNumber(out);
        fail("unexpected character");
        return false;
    }

    bool parseObject(Json& out) {
        if (++depth_ > 256) {
            fail("nesting too deep");
            return false;
        }
        ++pos_;
        out = Json::objectValue();
        skipSpace();
        if (pos_ < text_.size() && text_[pos_] == '}') {
            ++pos_;
            --depth_;
            return true;
        }
        while (true) {
            skipSpace();
            if (pos_ >= text_.size() || text_[pos_] != '"') {
                fail("expected object key");
                return false;
            }
            std::string key;
            if (!parseString(key)) return false;
            skipSpace();
            if (pos_ >= text_.size() || text_[pos_] != ':') {
                fail("expected ':'");
                return false;
            }
            ++pos_;
            skipSpace();
            Json value;
            if (!parseValue(value)) return false;
            out.set(key, std::move(value));
            skipSpace();
            if (pos_ >= text_.size()) {
                fail("unterminated object");
                return false;
            }
            if (text_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (text_[pos_] == '}') {
                ++pos_;
                --depth_;
                return true;
            }
            fail("expected ',' or '}'");
            return false;
        }
    }

    bool parseArray(Json& out) {
        if (++depth_ > 256) {
            fail("nesting too deep");
            return false;
        }
        ++pos_;
        out = Json::arrayValue();
        skipSpace();
        if (pos_ < text_.size() && text_[pos_] == ']') {
            ++pos_;
            --depth_;
            return true;
        }
        while (true) {
            skipSpace();
            Json value;
            if (!parseValue(value)) return false;
            out.push(std::move(value));
            skipSpace();
            if (pos_ >= text_.size()) {
                fail("unterminated array");
                return false;
            }
            if (text_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (text_[pos_] == ']') {
                ++pos_;
                --depth_;
                return true;
            }
            fail("expected ',' or ']'");
            return false;
        }
    }

    static void appendUtf8(uint32_t cp, std::string& out) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool parseHex4(uint32_t& out) {
        if (pos_ + 4 > text_.size()) {
            fail("incomplete unicode escape");
            return false;
        }
        uint32_t value = 0;
        for (int i = 0; i < 4; ++i) {
            char c = text_[pos_ + i];
            value <<= 4;
            if (c >= '0' && c <= '9') value |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') value |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') value |= static_cast<uint32_t>(c - 'A' + 10);
            else {
                fail("invalid unicode escape");
                return false;
            }
        }
        pos_ += 4;
        out = value;
        return true;
    }

    bool parseString(std::string& out) {
        ++pos_;
        out.clear();
        while (pos_ < text_.size()) {
            unsigned char c = static_cast<unsigned char>(text_[pos_++]);
            if (c == '"') return true;
            if (c < 0x20) {
                fail("unescaped control character in string");
                return false;
            }
            if (c == '\\') {
                if (pos_ >= text_.size()) {
                    fail("unterminated escape");
                    return false;
                }
                char e = text_[pos_++];
                switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!parseHex4(cp)) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        if (pos_ + 1 < text_.size() && text_[pos_] == '\\' && text_[pos_ + 1] == 'u') {
                            pos_ += 2;
                            uint32_t low = 0;
                            if (!parseHex4(low)) return false;
                            if (low >= 0xDC00 && low <= 0xDFFF) {
                                cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                            } else {
                                cp = 0xFFFD;
                            }
                        } else {
                            cp = 0xFFFD;
                        }
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        cp = 0xFFFD;
                    }
                    appendUtf8(cp, out);
                    break;
                }
                default:
                    fail("invalid escape");
                    return false;
                }
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
        fail("unterminated string");
        return false;
    }

    bool parseNumber(Json& out) {
        size_t start = pos_;
        if (text_[pos_] == '-') ++pos_;
        if (pos_ >= text_.size()) {
            fail("invalid number");
            return false;
        }
        if (text_[pos_] == '0') {
            ++pos_;
        } else if (text_[pos_] >= '1' && text_[pos_] <= '9') {
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') ++pos_;
        } else {
            fail("invalid number");
            return false;
        }
        bool hasFractionOrExponent = false;
        if (pos_ < text_.size() && text_[pos_] == '.') {
            hasFractionOrExponent = true;
            ++pos_;
            if (pos_ >= text_.size() || !(text_[pos_] >= '0' && text_[pos_] <= '9')) {
                fail("invalid number fraction");
                return false;
            }
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') ++pos_;
        }
        if (pos_ < text_.size() && (text_[pos_] == 'e' || text_[pos_] == 'E')) {
            hasFractionOrExponent = true;
            ++pos_;
            if (pos_ < text_.size() && (text_[pos_] == '+' || text_[pos_] == '-')) ++pos_;
            if (pos_ >= text_.size() || !(text_[pos_] >= '0' && text_[pos_] <= '9')) {
                fail("invalid number exponent");
                return false;
            }
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') ++pos_;
        }
        std::string raw = text_.substr(start, pos_ - start);
        out = Json();
        out.type = Json::Type::Number;
        out.numberRaw = raw;
        errno = 0;
        char* end = nullptr;
        out.number = std::strtod(raw.c_str(), &end);
        if (!hasFractionOrExponent) {
            errno = 0;
            long long value = std::strtoll(raw.c_str(), &end, 10);
            if (errno == 0 && end && *end == '\0') {
                out.isInt = true;
                out.integer = static_cast<int64_t>(value);
            }
        }
        return true;
    }
};

} // namespace

bool Json::parse(const std::string& text, Json& out, std::string* error) {
    Parser parser(text);
    return parser.parse(out, error);
}

} // namespace ggmcp
