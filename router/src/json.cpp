#include "json.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace json {
namespace {
const Value kNull;
constexpr int kMaxDepth = 128;

struct Parser {
    std::string_view s;
    std::size_t i = 0;
    std::string err;

    bool fail(const char* what) {
        if (err.empty()) err = std::string(what) + " at byte " + std::to_string(i);
        return false;
    }
    void ws() {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i;
    }
    bool literal(std::string_view lit) {
        if (s.substr(i, lit.size()) != lit) return fail("invalid literal");
        i += lit.size();
        return true;
    }
    bool hex4(unsigned& out) {
        if (i + 4 > s.size()) return fail("short unicode escape");
        out = 0;
        for (int k = 0; k < 4; ++k) {
            char c = s[i++];
            out <<= 4;
            if (c >= '0' && c <= '9') out |= c - '0';
            else if (c >= 'a' && c <= 'f') out |= c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') out |= c - 'A' + 10;
            else return fail("bad unicode escape");
        }
        return true;
    }
    static void utf8(std::string& o, unsigned cp) {
        if (cp < 0x80) {
            o += static_cast<char>(cp);
        } else if (cp < 0x800) {
            o += static_cast<char>(0xC0 | (cp >> 6));
            o += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            o += static_cast<char>(0xE0 | (cp >> 12));
            o += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            o += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            o += static_cast<char>(0xF0 | (cp >> 18));
            o += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            o += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            o += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }
    bool string(std::string& out) {
        ++i;  // opening quote
        while (i < s.size()) {
            char c = s[i++];
            if (c == '"') return true;
            if (c != '\\') {
                out += c;
                continue;
            }
            if (i >= s.size()) break;
            char e = s[i++];
            switch (e) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': out += '\r'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'u': {
                    unsigned cp = 0;
                    if (!hex4(cp)) return false;
                    if (cp >= 0xD800 && cp < 0xDC00 && s.substr(i, 2) == "\\u") {
                        i += 2;
                        unsigned lo = 0;
                        if (!hex4(lo)) return false;
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    }
                    utf8(out, cp);
                    break;
                }
                default: out += e;
            }
        }
        return fail("unterminated string");
    }
    bool value(Value& out, int depth) {
        if (depth > kMaxDepth) return fail("nesting too deep");
        ws();
        if (i >= s.size()) return fail("unexpected end");
        char c = s[i];
        if (c == '{') {
            ++i;
            Value::Object obj;
            ws();
            if (i < s.size() && s[i] == '}') {
                ++i;
                out = Value(std::move(obj));
                return true;
            }
            for (;;) {
                ws();
                if (i >= s.size() || s[i] != '"') return fail("expected key");
                std::string key;
                if (!string(key)) return false;
                ws();
                if (i >= s.size() || s[i++] != ':') return fail("expected ':'");
                Value v;
                if (!value(v, depth + 1)) return false;
                obj.emplace_back(std::move(key), std::move(v));
                ws();
                if (i >= s.size()) return fail("unterminated object");
                if (s[i] == ',') { ++i; continue; }
                if (s[i] == '}') { ++i; break; }
                return fail("expected ',' or '}'");
            }
            out = Value(std::move(obj));
            return true;
        }
        if (c == '[') {
            ++i;
            Value::Array arr;
            ws();
            if (i < s.size() && s[i] == ']') {
                ++i;
                out = Value(std::move(arr));
                return true;
            }
            for (;;) {
                Value v;
                if (!value(v, depth + 1)) return false;
                arr.push_back(std::move(v));
                ws();
                if (i >= s.size()) return fail("unterminated array");
                if (s[i] == ',') { ++i; continue; }
                if (s[i] == ']') { ++i; break; }
                return fail("expected ',' or ']'");
            }
            out = Value(std::move(arr));
            return true;
        }
        if (c == '"') {
            std::string str;
            if (!string(str)) return false;
            out = Value(std::move(str));
            return true;
        }
        if (c == 't') { out = Value(true); return literal("true"); }
        if (c == 'f') { out = Value(false); return literal("false"); }
        if (c == 'n') { out = Value(); return literal("null"); }
        std::size_t start = i;
        while (i < s.size() && std::string_view("+-.eE0123456789").find(s[i]) != std::string_view::npos) ++i;
        if (start == i) return fail("unexpected character");
        std::string num(s.substr(start, i - start));
        char* end = nullptr;
        double d = std::strtod(num.c_str(), &end);
        if (end != num.c_str() + num.size()) return fail("bad number");
        out = Value(d);
        return true;
    }
};

void escape(std::string& out, const std::string& s) {
    out += '"';
    for (char ch : s) {
        auto c = static_cast<unsigned char>(ch);
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\u%04x", c);
            out += buf;
        } else out += ch;
    }
    out += '"';
}
}  // namespace

const Value& Value::operator[](std::string_view key) const {
    for (const auto& kv : obj_)
        if (kv.first == key) return kv.second;
    return kNull;
}

const Value& Value::at(std::size_t i) const { return i < arr_.size() ? arr_[i] : kNull; }

int Value::as_int(int def) const {
    if (!is_number() || !std::isfinite(num_) || num_ > 2147483647.0 || num_ < -2147483648.0) return def;
    return static_cast<int>(num_);
}

Value& Value::set(const std::string& key, Value v) {
    type_ = Type::Object;
    for (auto& kv : obj_)
        if (kv.first == key) {
            kv.second = std::move(v);
            return *this;
        }
    obj_.emplace_back(key, std::move(v));
    return *this;
}

Value& Value::push(Value v) {
    type_ = Type::Array;
    arr_.push_back(std::move(v));
    return *this;
}

std::string Value::dump() const {
    std::string out;
    write(out);
    return out;
}

void Value::write(std::string& out) const {
    switch (type_) {
        case Type::Null: out += "null"; break;
        case Type::Bool: out += bool_ ? "true" : "false"; break;
        case Type::Number: {
            char buf[32];
            if (!std::isfinite(num_)) {
                out += "null";
                break;
            }
            if (num_ == std::floor(num_) && std::fabs(num_) < 1e15)
                std::snprintf(buf, sizeof buf, "%.0f", num_);
            else
                std::snprintf(buf, sizeof buf, "%.10g", num_);
            out += buf;
            break;
        }
        case Type::String: escape(out, str_); break;
        case Type::Array: {
            out += '[';
            for (std::size_t k = 0; k < arr_.size(); ++k) {
                if (k) out += ',';
                arr_[k].write(out);
            }
            out += ']';
            break;
        }
        case Type::Object: {
            out += '{';
            for (std::size_t k = 0; k < obj_.size(); ++k) {
                if (k) out += ',';
                escape(out, obj_[k].first);
                out += ':';
                obj_[k].second.write(out);
            }
            out += '}';
            break;
        }
    }
}

bool parse(std::string_view text, Value& out, std::string* error) {
    if (text.substr(0, 3) == "\xEF\xBB\xBF") text.remove_prefix(3);
    Parser p{text, 0, {}};
    bool ok = p.value(out, 0);
    if (ok) {
        p.ws();
        if (p.i != text.size()) ok = p.fail("trailing data");
    }
    if (!ok && error) *error = p.err;
    return ok;
}

}  // namespace json
