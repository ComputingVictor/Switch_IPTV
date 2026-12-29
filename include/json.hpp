#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace switchiptv {

class JsonValue {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };

    using Array = std::vector<JsonValue>;
    using Object = std::map<std::string, JsonValue>;

    JsonValue() = default;
    explicit JsonValue(bool value) : type_(Type::Bool), bool_(value) {}
    explicit JsonValue(double value) : type_(Type::Number), number_(value) {}
    explicit JsonValue(std::string value) : type_(Type::String), string_(std::move(value)) {}
    explicit JsonValue(Array value) : type_(Type::Array), array_(std::move(value)) {}
    explicit JsonValue(Object value) : type_(Type::Object), object_(std::move(value)) {}

    Type type() const { return type_; }
    bool is_null() const { return type_ == Type::Null; }
    bool is_bool() const { return type_ == Type::Bool; }
    bool is_number() const { return type_ == Type::Number; }
    bool is_string() const { return type_ == Type::String; }
    bool is_array() const { return type_ == Type::Array; }
    bool is_object() const { return type_ == Type::Object; }

    bool as_bool(bool fallback = false) const;
    double as_double(double fallback = 0.0) const;
    std::int64_t as_int64(std::int64_t fallback = 0) const;
    int as_int(int fallback = 0) const;
    // Converts strings, numbers, and booleans to string; returns fallback for null/object/array.
    std::string as_string(const std::string& fallback = {}) const;

    const Array& as_array() const;
    const Object& as_object() const;

    const JsonValue* find(const std::string& key) const;
    std::string string_field(const std::string& key, const std::string& fallback = {}) const;
    int int_field(const std::string& key, int fallback = 0) const;
    bool bool_field(const std::string& key, bool fallback = false) const;

    static bool parse(const std::string& text, JsonValue& out);

private:
    Type type_ = Type::Null;
    bool bool_ = false;
    double number_ = 0.0;
    std::string string_;
    Array array_;
    Object object_;
};

} // namespace switchiptv
