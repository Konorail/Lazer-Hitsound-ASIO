#pragma once
#include <string>
#include <vector>
#include <map>
#include <cstdio>
#include <cstdint>
#include <cmath>
#include <cstdlib>
#include <cctype>

namespace webui::json {

inline std::string escape(const std::string &input) {
    std::string out;
    out.reserve(input.size() + 8);
    for (unsigned char c : input) {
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
                snprintf(buf, sizeof(buf), "\\u%04x", unsigned(c));
                out += buf;
            } else {
                out.push_back(char(c));
            }
            break;
        }
    }
    return out;
}

inline std::string str(const std::string &value) {
    return "\"" + escape(value) + "\"";
}

inline std::string boolean(bool value) {
    return value ? "true" : "false";
}

inline std::string num(long long value) {
    return std::to_string(value);
}

inline std::string unum(unsigned long long value) {
    return std::to_string(value);
}

inline std::string real(double value) {
    if (!std::isfinite(value)) return "0";
    char buf[64];
    snprintf(buf, sizeof(buf), "%.4f", value);
    return buf;
}

class ObjectBuilder {
    std::string out_ = "{";
    bool first_ = true;
    void sep(const std::string &key) {
        if (!first_) out_ += ',';
        first_ = false;
        out_ += webui::json::str(key);
        out_ += ':';
    }
public:
    ObjectBuilder &raw(const std::string &key, const std::string &jsonVal) {
        sep(key); out_ += jsonVal; return *this;
    }
    ObjectBuilder &str(const std::string &key, const std::string &val) {
        return raw(key, webui::json::str(val));
    }
    ObjectBuilder &boolean(const std::string &key, bool val) {
        return raw(key, webui::json::boolean(val));
    }
    ObjectBuilder &num(const std::string &key, long long val) {
        return raw(key, webui::json::num(val));
    }
    ObjectBuilder &unum(const std::string &key, unsigned long long val) {
        return raw(key, webui::json::unum(val));
    }
    ObjectBuilder &real(const std::string &key, double val) {
        return raw(key, webui::json::real(val));
    }
    ObjectBuilder &nullVal(const std::string &key) {
        return raw(key, "null");
    }
    std::string build() const { return out_ + "}"; }
};

class ArrayBuilder {
    std::string out_ = "[";
    bool first_ = true;
public:
    ArrayBuilder &raw(const std::string &jsonVal) {
        if (!first_) out_ += ',';
        first_ = false;
        out_ += jsonVal;
        return *this;
    }
    ArrayBuilder &str(const std::string &val) { return raw(webui::json::str(val)); }
    std::string build() const { return out_ + "]"; }
};

// Minimal strict JSON value parser for small API request bodies.
struct Value {
    enum Type { Null, Bool, Number, String, Object, Array } type = Null;
    bool boolVal = false;
    double numVal = 0.0;
    long long intVal = 0;
    bool isInt = false;
    std::string strVal;
    std::map<std::string, Value> objVal;
    std::vector<Value> arrVal;

    bool has(const std::string &key) const {
        return type == Object && objVal.find(key) != objVal.end();
    }
    const Value *get(const std::string &key) const {
        if (type != Object) return nullptr;
        auto it = objVal.find(key);
        return it == objVal.end() ? nullptr : &it->second;
    }
    bool getInt(const std::string &key, int &out) const {
        const Value *v = get(key);
        if (!v || v->type != Number || !v->isInt) return false;
        if (v->intVal < INT_MIN || v->intVal > INT_MAX) return false;
        out = int(v->intVal);
        return true;
    }
    bool getBool(const std::string &key, bool &out) const {
        const Value *v = get(key);
        if (!v || v->type != Bool) return false;
        out = v->boolVal;
        return true;
    }
    bool getString(const std::string &key, std::string &out) const {
        const Value *v = get(key);
        if (!v || v->type != String) return false;
        out = v->strVal;
        return true;
    }
};

class Parser {
    const std::string &src_;
    size_t pos_ = 0;
    int depth_ = 0;

    void skipWs() {
        while (pos_ < src_.size() && (src_[pos_] == ' ' || src_[pos_] == '\t' || src_[pos_] == '\r' || src_[pos_] == '\n'))
            ++pos_;
    }
    static void appendUtf8(std::string &out, uint32_t cp) {
        if (cp <= 0x7F) {
            out.push_back(char(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(char(0xC0 | ((cp >> 6) & 0x1F)));
            out.push_back(char(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(char(0xE0 | ((cp >> 12) & 0x0F)));
            out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(char(0x80 | (cp & 0x3F)));
        } else if (cp <= 0x10FFFF) {
            out.push_back(char(0xF0 | ((cp >> 18) & 0x07)));
            out.push_back(char(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(char(0x80 | (cp & 0x3F)));
        }
    }
    bool parseHex4(uint32_t &out) {
        if (pos_ + 4 > src_.size()) return false;
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = src_[pos_++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= uint32_t(c - '0');
            else if (c >= 'a' && c <= 'f') v |= uint32_t(10 + c - 'a');
            else if (c >= 'A' && c <= 'F') v |= uint32_t(10 + c - 'A');
            else return false;
        }
        out = v;
        return true;
    }
    bool parseString(std::string &out) {
        if (pos_ >= src_.size() || src_[pos_] != '"') return false;
        ++pos_;
        out.clear();
        while (pos_ < src_.size()) {
            char c = src_[pos_++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) return false;
            if (c == '\\') {
                if (pos_ >= src_.size()) return false;
                char esc = src_[pos_++];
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
                    uint32_t cp = 0;
                    if (!parseHex4(cp)) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF && pos_ + 2 <= src_.size() && src_[pos_] == '\\' && src_[pos_ + 1] == 'u') {
                        pos_ += 2;
                        uint32_t low = 0;
                        if (!parseHex4(low) || low < 0xDC00 || low > 0xDFFF) return false;
                        cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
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
    bool parseNumber(Value &val) {
        size_t start = pos_;
        if (pos_ < src_.size() && src_[pos_] == '-') ++pos_;
        if (pos_ >= src_.size() || !std::isdigit(static_cast<unsigned char>(src_[pos_]))) return false;
        if (src_[pos_] == '0') ++pos_;
        else while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) ++pos_;
        bool isFloat = false;
        if (pos_ < src_.size() && src_[pos_] == '.') {
            isFloat = true;
            ++pos_;
            if (pos_ >= src_.size() || !std::isdigit(static_cast<unsigned char>(src_[pos_]))) return false;
            while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) ++pos_;
        }
        if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
            isFloat = true;
            ++pos_;
            if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-')) ++pos_;
            if (pos_ >= src_.size() || !std::isdigit(static_cast<unsigned char>(src_[pos_]))) return false;
            while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) ++pos_;
        }
        std::string token = src_.substr(start, pos_ - start);
        val.type = Value::Number;
        char *end = nullptr;
        val.numVal = std::strtod(token.c_str(), &end);
        if (!end || *end != '\0') return false;
        if (!isFloat) {
            errno = 0;
            long long iv = std::strtoll(token.c_str(), &end, 10);
            if (!errno && end && *end == '\0') {
                val.intVal = iv;
                val.isInt = true;
            }
        }
        return true;
    }
    bool parseValue(Value &val) {
        skipWs();
        if (pos_ >= src_.size() || depth_ > 32) return false;
        char c = src_[pos_];
        if (c == '{') {
            ++depth_;
            ++pos_;
            val = Value{};
            val.type = Value::Object;
            skipWs();
            if (pos_ < src_.size() && src_[pos_] == '}') { ++pos_; --depth_; return true; }
            for (;;) {
                skipWs();
                std::string key;
                if (!parseString(key)) { --depth_; return false; }
                skipWs();
                if (pos_ >= src_.size() || src_[pos_] != ':') { --depth_; return false; }
                ++pos_;
                Value child;
                if (!parseValue(child)) { --depth_; return false; }
                val.objVal[std::move(key)] = std::move(child);
                skipWs();
                if (pos_ < src_.size() && src_[pos_] == ',') { ++pos_; continue; }
                if (pos_ < src_.size() && src_[pos_] == '}') { ++pos_; --depth_; return true; }
                --depth_;
                return false;
            }
        }
        if (c == '[') {
            ++depth_;
            ++pos_;
            val = Value{};
            val.type = Value::Array;
            skipWs();
            if (pos_ < src_.size() && src_[pos_] == ']') { ++pos_; --depth_; return true; }
            for (;;) {
                Value child;
                if (!parseValue(child)) { --depth_; return false; }
                val.arrVal.push_back(std::move(child));
                skipWs();
                if (pos_ < src_.size() && src_[pos_] == ',') { ++pos_; continue; }
                if (pos_ < src_.size() && src_[pos_] == ']') { ++pos_; --depth_; return true; }
                --depth_;
                return false;
            }
        }
        if (c == '"') {
            val = Value{};
            val.type = Value::String;
            return parseString(val.strVal);
        }
        if (src_.compare(pos_, 4, "true") == 0) {
            pos_ += 4; val = Value{}; val.type = Value::Bool; val.boolVal = true; return true;
        }
        if (src_.compare(pos_, 5, "false") == 0) {
            pos_ += 5; val = Value{}; val.type = Value::Bool; val.boolVal = false; return true;
        }
        if (src_.compare(pos_, 4, "null") == 0) {
            pos_ += 4; val = Value{}; val.type = Value::Null; return true;
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            return parseNumber(val);
        }
        return false;
    }
public:
    explicit Parser(const std::string &src) : src_(src) {}
    bool parse(Value &out) {
        if (!parseValue(out)) return false;
        skipWs();
        return pos_ == src_.size();
    }
};

inline bool parse(const std::string &src, Value &out) {
    Parser p(src);
    return p.parse(out);
}

} // namespace webui::json
