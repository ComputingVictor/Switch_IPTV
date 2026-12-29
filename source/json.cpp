#include "json.hpp"

#include <cctype>
#include <cmath>
#include <cstdlib>

namespace switchiptv {
namespace {

const JsonValue::Array kEmptyArray{};
const JsonValue::Object kEmptyObject{};

void append_utf8(std::string& out, std::uint32_t codepoint) {
    if (codepoint <= 0x7F) {
        out.push_back(static_cast<char>(codepoint));
    } else if (codepoint <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | ((codepoint >> 6) & 0x1F)));
        out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
    } else if (codepoint <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | ((codepoint >> 12) & 0x0F)));
        out.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
    } else if (codepoint <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | ((codepoint >> 18) & 0x07)));
        out.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
    }
}

class Parser {
public:
    explicit Parser(const std::string& input) : s_(input) {
        // Strip UTF-8 BOM if present.
        if (s_.size() >= 3 && static_cast<unsigned char>(s_[0]) == 0xEF &&
            static_cast<unsigned char>(s_[1]) == 0xBB && static_cast<unsigned char>(s_[2]) == 0xBF) {
            pos_ = 3;
        }
    }

    bool parse(JsonValue& out) {
        skip_ws();
        if (!parse_value(out, 0)) return false;
        skip_ws();
        return pos_ == s_.size();
    }

private:
    static constexpr int kMaxDepth = 64;

    void skip_ws() {
        while (pos_ < s_.size()) {
            const unsigned char c = static_cast<unsigned char>(s_[pos_]);
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos_;
            else break;
        }
    }

    bool match(const char* literal) {
        std::size_t i = 0;
        while (literal[i] != '\0') {
            if (pos_ + i >= s_.size() || s_[pos_ + i] != literal[i]) return false;
            ++i;
        }
        pos_ += i;
        return true;
    }

    bool parse_hex4(std::uint32_t& out) {
        if (pos_ + 4 > s_.size()) return false;
        std::uint32_t value = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = s_[pos_++];
            value <<= 4;
            if (c >= '0' && c <= '9') value |= static_cast<std::uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') value |= static_cast<std::uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') value |= static_cast<std::uint32_t>(c - 'A' + 10);
            else return false;
        }
        out = value;
        return true;
    }

    bool parse_string(std::string& out) {
        if (pos_ >= s_.size() || s_[pos_] != '"') return false;
        ++pos_;
        out.clear();
        while (pos_ < s_.size()) {
            const char c = s_[pos_++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) return false;
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (pos_ >= s_.size()) return false;
            const char esc = s_[pos_++];
            switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    std::uint32_t cp = 0;
                    if (!parse_hex4(cp)) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        if (pos_ + 2 <= s_.size() && s_[pos_] == '\\' && s_[pos_ + 1] == 'u') {
                            pos_ += 2;
                            std::uint32_t low = 0;
                            if (!parse_hex4(low)) return false;
                            if (low >= 0xDC00 && low <= 0xDFFF) {
                                cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                            }
                        }
                    }
                    append_utf8(out, cp);
                    break;
                }
                default:
                    // Tolerate non-standard escape sequences from PHP/Xtream servers.
                    out.push_back(esc);
                    break;
            }
        }
        return false;
    }

    bool parse_number(JsonValue& out) {
        const std::size_t start = pos_;
        if (pos_ < s_.size() && s_[pos_] == '-') ++pos_;
        if (pos_ >= s_.size()) return false;
        if (s_[pos_] == '0') {
            ++pos_;
        } else if (std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        } else {
            return false;
        }
        if (pos_ < s_.size() && s_[pos_] == '.') {
            ++pos_;
            if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) return false;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) return false;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        const std::string token = s_.substr(start, pos_ - start);
        char* end = nullptr;
        const double value = std::strtod(token.c_str(), &end);
        if (!end || end != token.c_str() + token.size()) return false;
        out = JsonValue(value);
        return true;
    }

    bool parse_array(JsonValue& out, int depth) {
        if (depth >= kMaxDepth) return false;
        ++pos_; // '['
        JsonValue::Array arr;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            ++pos_;
            out = JsonValue(std::move(arr));
            return true;
        }
        while (pos_ < s_.size()) {
            skip_ws();
            JsonValue item;
            if (!parse_value(item, depth + 1)) return false;
            arr.push_back(std::move(item));
            skip_ws();
            if (pos_ < s_.size() && s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (pos_ < s_.size() && s_[pos_] == ']') {
                ++pos_;
                out = JsonValue(std::move(arr));
                return true;
            }
            return false;
        }
        return false;
    }

    bool parse_object(JsonValue& out, int depth) {
        if (depth >= kMaxDepth) return false;
        ++pos_; // '{'
        JsonValue::Object obj;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            ++pos_;
            out = JsonValue(std::move(obj));
            return true;
        }
        while (pos_ < s_.size()) {
            skip_ws();
            std::string key;
            if (!parse_string(key)) return false;
            skip_ws();
            if (pos_ >= s_.size() || s_[pos_] != ':') return false;
            ++pos_;
            skip_ws();
            JsonValue val;
            if (!parse_value(val, depth + 1)) return false;
            obj[std::move(key)] = std::move(val);
            skip_ws();
            if (pos_ < s_.size() && s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (pos_ < s_.size() && s_[pos_] == '}') {
                ++pos_;
                out = JsonValue(std::move(obj));
                return true;
            }
            return false;
        }
        return false;
    }

    bool parse_value(JsonValue& out, int depth) {
        if (pos_ >= s_.size()) return false;
        const char c = s_[pos_];
        if (c == '"') {
            std::string value;
            if (!parse_string(value)) return false;
            out = JsonValue(std::move(value));
            return true;
        }
        if (c == '{') return parse_object(out, depth);
        if (c == '[') return parse_array(out, depth);
        if (c == 't' && match("true")) { out = JsonValue(true); return true; }
        if (c == 'f' && match("false")) { out = JsonValue(false); return true; }
        if (c == 'n' && match("null")) { out = JsonValue(); return true; }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) return parse_number(out);
        return false;
    }

    const std::string& s_;
    std::size_t pos_ = 0;
};

} // namespace

bool JsonValue::as_bool(bool fallback) const {
    if (type_ == Type::Bool) return bool_;
    if (type_ == Type::Number) return number_ != 0.0;
    if (type_ == Type::String) {
        if (string_ == "1" || string_ == "true" || string_ == "TRUE") return true;
        if (string_ == "0" || string_ == "false" || string_ == "FALSE") return false;
    }
    return fallback;
}

double JsonValue::as_double(double fallback) const {
    if (type_ == Type::Number) return number_;
    if (type_ == Type::String && !string_.empty()) {
        char* end = nullptr;
        const double value = std::strtod(string_.c_str(), &end);
        if (end && end != string_.c_str()) return value;
    }
    return fallback;
}

std::int64_t JsonValue::as_int64(std::int64_t fallback) const {
    if (type_ == Type::Number) return static_cast<std::int64_t>(number_);
    if (type_ == Type::String && !string_.empty()) {
        char* end = nullptr;
        const long long value = std::strtoll(string_.c_str(), &end, 10);
        if (end && end != string_.c_str()) return static_cast<std::int64_t>(value);
    }
    return fallback;
}

int JsonValue::as_int(int fallback) const {
    return static_cast<int>(as_int64(fallback));
}

std::string JsonValue::as_string(const std::string& fallback) const {
    if (type_ == Type::String) return string_;
    if (type_ == Type::Number) {
        if (std::isfinite(number_) && std::floor(number_) == number_ &&
            number_ >= -9007199254740992.0 && number_ <= 9007199254740992.0) {
            return std::to_string(static_cast<std::int64_t>(number_));
        }
        return std::to_string(number_);
    }
    if (type_ == Type::Bool) return bool_ ? "true" : "false";
    return fallback;
}

const JsonValue::Array& JsonValue::as_array() const {
    return type_ == Type::Array ? array_ : kEmptyArray;
}

const JsonValue::Object& JsonValue::as_object() const {
    return type_ == Type::Object ? object_ : kEmptyObject;
}

const JsonValue* JsonValue::find(const std::string& key) const {
    if (type_ != Type::Object) return nullptr;
    const auto it = object_.find(key);
    return it == object_.end() ? nullptr : &it->second;
}

std::string JsonValue::string_field(const std::string& key, const std::string& fallback) const {
    const auto* v = find(key);
    return v ? v->as_string(fallback) : fallback;
}

int JsonValue::int_field(const std::string& key, int fallback) const {
    const auto* v = find(key);
    return v ? v->as_int(fallback) : fallback;
}

bool JsonValue::bool_field(const std::string& key, bool fallback) const {
    const auto* v = find(key);
    return v ? v->as_bool(fallback) : fallback;
}

bool JsonValue::parse(const std::string& text, JsonValue& out) {
    Parser parser(text);
    return parser.parse(out);
}

} // namespace switchiptv
