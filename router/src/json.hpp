// Minimal JSON value, parser and serializer (no third-party dependencies).
#pragma once
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace json {

class Value {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };
    using Array = std::vector<Value>;
    using Object = std::vector<std::pair<std::string, Value>>;

    Value() = default;
    Value(std::nullptr_t) {}
    Value(bool b) : type_(Type::Bool), bool_(b) {}
    Value(int n) : type_(Type::Number), num_(n) {}
    Value(long long n) : type_(Type::Number), num_(static_cast<double>(n)) {}
    Value(unsigned long long n) : type_(Type::Number), num_(static_cast<double>(n)) {}
    Value(double n) : type_(Type::Number), num_(n) {}
    Value(const char* s) : type_(Type::String), str_(s) {}
    Value(std::string s) : type_(Type::String), str_(std::move(s)) {}
    Value(Array a) : type_(Type::Array), arr_(std::move(a)) {}
    Value(Object o) : type_(Type::Object), obj_(std::move(o)) {}

    static Value array() { return Value(Array{}); }
    static Value object() { return Value(Object{}); }

    Type type() const { return type_; }
    bool is_null() const { return type_ == Type::Null; }
    bool is_bool() const { return type_ == Type::Bool; }
    bool is_number() const { return type_ == Type::Number; }
    bool is_string() const { return type_ == Type::String; }
    bool is_array() const { return type_ == Type::Array; }
    bool is_object() const { return type_ == Type::Object; }

    // Lookups never throw: a missing key yields a null value.
    const Value& operator[](std::string_view key) const;
    const Value& at(std::size_t i) const;
    bool has(std::string_view key) const { return !(*this)[key].is_null(); }

    bool as_bool(bool def = false) const { return is_bool() ? bool_ : def; }
    double as_number(double def = 0) const { return is_number() ? num_ : def; }
    int as_int(int def = 0) const;
    std::string as_string(const std::string& def = "") const { return is_string() ? str_ : def; }
    const Array& items() const { return arr_; }
    const Object& members() const { return obj_; }

    Value& set(const std::string& key, Value v);
    Value& push(Value v);

    std::string dump() const;

private:
    void write(std::string& out) const;
    Type type_ = Type::Null;
    bool bool_ = false;
    double num_ = 0;
    std::string str_;
    Array arr_;
    Object obj_;
};

// Returns false and fills `error` on malformed input.
bool parse(std::string_view text, Value& out, std::string* error = nullptr);

}  // namespace json
