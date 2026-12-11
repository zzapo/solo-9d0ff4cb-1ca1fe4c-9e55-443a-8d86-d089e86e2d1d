// melt_json.hpp — 极小 JSON 解析/序列化辅助（仅标准 C++17）。
// 用于冰砖工单 CLI 的请求解析与状态文件读写；不依赖第三方库。
#ifndef MELT_JSON_HPP
#define MELT_JSON_HPP

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace meltjson {

struct Value {
    enum Type { Null, Bool, Num, Str, Arr, Obj } type = Null;
    bool b = false;
    double num = 0.0;
    std::string str;
    std::vector<Value> arr;
    std::vector<std::pair<std::string, Value>> obj;

    const Value* find(const std::string& key) const {
        if (type != Obj) return nullptr;
        for (const auto& kv : obj)
            if (kv.first == key) return &kv.second;
        return nullptr;
    }
    bool has(const std::string& key) const { return find(key) != nullptr; }

    double numOr(const std::string& key, double def) const {
        const Value* v = find(key);
        if (!v || v->type != Num) return def;
        return v->num;
    }
    double numAny(std::initializer_list<const char*> keys, double def) const {
        for (const char* k : keys) {
            const Value* v = find(std::string(k));
            if (v && v->type == Num) return v->num;
        }
        return def;
    }
    std::string strOr(const std::string& key, const std::string& def) const {
        const Value* v = find(key);
        if (!v || v->type != Str) return def;
        return v->str;
    }
    std::string strAny(std::initializer_list<const char*> keys,
                       const std::string& def) const {
        for (const char* k : keys) {
            const Value* v = find(std::string(k));
            if (v && v->type == Str) return v->str;
        }
        return def;
    }
    bool boolOr(const std::string& key, bool def) const {
        const Value* v = find(key);
        if (!v || v->type != Bool) return def;
        return v->b;
    }
    bool boolAny(std::initializer_list<const char*> keys, bool def) const {
        for (const char* k : keys) {
            const Value* v = find(std::string(k));
            if (v && v->type == Bool) return v->b;
        }
        return def;
    }
};

class Parser {
public:
    Parser(const std::string& s) : s_(s) {}
    bool parse(Value& out, std::string& err) {
        skipWs();
        if (!parseValue(out)) { err = "JSON 解析失败，位置 " + std::to_string(pos_); return false; }
        skipWs();
        if (pos_ != s_.size()) { err = "JSON 末尾有多余字符"; return false; }
        return true;
    }

private:
    const std::string& s_;
    size_t pos_ = 0;

    [[noreturn]] void fail(const std::string& msg) {
        throw std::runtime_error(msg + "（位置 " + std::to_string(pos_) + "）");
    }
    char peek() const { return pos_ < s_.size() ? s_[pos_] : '\0'; }
    char get() { return pos_ < s_.size() ? s_[pos_++] : '\0'; }
    void skipWs() {
        while (pos_ < s_.size()) {
            char c = s_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') ++pos_;
            else break;
        }
    }
    bool eat(char c) { if (peek() == c) { ++pos_; return true; } return false; }

    bool parseValue(Value& v) {
        skipWs();
        char c = peek();
        if (c == '{') return parseObj(v);
        if (c == '[') return parseArr(v);
        if (c == '"') { v.type = Value::Str; return parseStr(v.str); }
        if (c == 't' || c == 'f') return parseBool(v);
        if (c == 'n') return parseNull(v);
        if (c == '-' || (c >= '0' && c <= '9')) return parseNum(v);
        return false;
    }

    bool parseObj(Value& v) {
        v.type = Value::Obj; v.obj.clear();
        ++pos_; // {
        skipWs();
        if (eat('}')) return true;
        while (true) {
            skipWs();
            if (peek() != '"') return false;
            std::string key;
            if (!parseStr(key)) return false;
            skipWs();
            if (!eat(':')) return false;
            Value val;
            if (!parseValue(val)) return false;
            v.obj.emplace_back(std::move(key), std::move(val));
            skipWs();
            if (eat(',')) continue;
            if (eat('}')) return true;
            return false;
        }
    }

    bool parseArr(Value& v) {
        v.type = Value::Arr; v.arr.clear();
        ++pos_; // [
        skipWs();
        if (eat(']')) return true;
        while (true) {
            Value val;
            if (!parseValue(val)) return false;
            v.arr.push_back(std::move(val));
            skipWs();
            if (eat(',')) continue;
            if (eat(']')) return true;
            return false;
        }
    }

    static void appendUtf8(std::string& out, unsigned cp) {
        if (cp < 0x80) out.push_back((char)cp);
        else if (cp < 0x800) {
            out.push_back((char)(0xC0 | (cp >> 6)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back((char)(0xE0 | (cp >> 12)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else {
            out.push_back((char)(0xF0 | (cp >> 18)));
            out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        }
    }

    bool parseStr(std::string& out) {
        ++pos_; // opening quote
        while (pos_ < s_.size()) {
            char c = s_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= s_.size()) return false;
                char e = s_[pos_++];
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
                        if (pos_ + 4 > s_.size()) return false;
                        unsigned cp = 0;
                        for (int k = 0; k < 4; ++k) {
                            char h = s_[pos_++];
                            cp <<= 4;
                            if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
                            else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
                            else return false;
                        }
                        if (cp >= 0xD800 && cp <= 0xDBFF) {
                            if (pos_ + 6 <= s_.size() && s_[pos_] == '\\' && s_[pos_ + 1] == 'u') {
                                pos_ += 2;
                                unsigned lo = 0;
                                for (int k = 0; k < 4; ++k) {
                                    char h = s_[pos_++];
                                    lo <<= 4;
                                    if (h >= '0' && h <= '9') lo |= (unsigned)(h - '0');
                                    else if (h >= 'a' && h <= 'f') lo |= (unsigned)(h - 'a' + 10);
                                    else if (h >= 'A' && h <= 'F') lo |= (unsigned)(h - 'A' + 10);
                                    else return false;
                                }
                                if (lo >= 0xDC00 && lo <= 0xDFFF)
                                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                                else return false;
                            } else return false;
                        }
                        appendUtf8(out, cp);
                        break;
                    }
                    default: return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool parseBool(Value& v) {
        if (s_.compare(pos_, 4, "true") == 0) { pos_ += 4; v.type = Value::Bool; v.b = true; return true; }
        if (s_.compare(pos_, 5, "false") == 0) { pos_ += 5; v.type = Value::Bool; v.b = false; return true; }
        return false;
    }
    bool parseNull(Value& v) {
        if (s_.compare(pos_, 4, "null") == 0) { pos_ += 4; v.type = Value::Null; return true; }
        return false;
    }
    bool parseNum(Value& v) {
        size_t start = pos_;
        if (peek() == '-') ++pos_;
        while (pos_ < s_.size()) {
            char c = s_[pos_];
            if ((c >= '0' && c <= '9') || c == '.' || c == 'e' || c == 'E' ||
                c == '+' || c == '-') ++pos_;
            else break;
        }
        v.type = Value::Num;
        v.num = std::strtod(s_.c_str() + start, nullptr);
        return pos_ > start;
    }
};

inline bool parse(const std::string& text, Value& out, std::string& err) {
    try {
        Parser p(text);
        return p.parse(out, err);
    } catch (const std::exception& e) {
        err = e.what();
        return false;
    }
}

inline std::string escapeString(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    for (unsigned char c : s) {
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
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back((char)c); // 原样保留 UTF-8
                }
        }
    }
    return out;
}

// 紧凑且足够精度的数字输出（整数场景也输出普通数字）
inline std::string num(double x) {
    if (!std::isfinite(x)) return "null";
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.17g", x);
    return buf;
}

} // namespace meltjson

#endif // MELT_JSON_HPP
