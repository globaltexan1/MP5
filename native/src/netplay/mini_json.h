// A small JSON reader for the lobby server's replies (netplay/lobby.cpp): objects, arrays, strings,
// numbers, true/false/null. Enough for short, trusted-shape messages; anything malformed reads as
// null.
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace mini_json {

struct Value {
    enum class Kind { NUL, BOOL, NUMBER, STRING, ARRAY, OBJECT } kind = Kind::NUL;
    bool boolean = false;
    double number = 0;
    std::string text;
    std::vector<Value> items;
    std::map<std::string, Value> fields;

    const Value& operator[](const std::string& key) const {
        static const Value none;
        const auto it = fields.find(key);
        return it == fields.end() ? none : it->second;
    }
    std::string str() const { return kind == Kind::STRING ? text : std::string(); }
    bool truthy() const { return kind == Kind::BOOL ? boolean : kind == Kind::NUMBER ? number != 0 : false; }
    int integer() const { return kind == Kind::NUMBER ? static_cast<int>(number) : 0; }
};

inline void skip_space(const char*& p, const char* e) {
    while (p < e && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
}

inline bool parse_value(const char*& p, const char* e, Value& out, int depth = 0);

inline bool parse_string(const char*& p, const char* e, std::string& out) {
    if (p >= e || *p != '"') return false;
    ++p;
    while (p < e && *p != '"') {
        if (*p == '\\' && p + 1 < e) {
            ++p;
            switch (*p) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'u': out += '?'; p = std::min(p + 4, e - 1); break;  // not used by the server
                default: out += *p; break;
            }
            ++p;
        } else {
            out += *p++;
        }
    }
    if (p >= e) return false;
    ++p;
    return true;
}

inline bool parse_value(const char*& p, const char* e, Value& out, int depth) {
    if (depth > 16) return false;
    skip_space(p, e);
    if (p >= e) return false;
    if (*p == '{') {
        out.kind = Value::Kind::OBJECT;
        ++p;
        skip_space(p, e);
        if (p < e && *p == '}') { ++p; return true; }
        for (;;) {
            skip_space(p, e);
            std::string key;
            if (!parse_string(p, e, key)) return false;
            skip_space(p, e);
            if (p >= e || *p != ':') return false;
            ++p;
            Value v;
            if (!parse_value(p, e, v, depth + 1)) return false;
            out.fields[key] = std::move(v);
            skip_space(p, e);
            if (p < e && *p == ',') { ++p; continue; }
            if (p < e && *p == '}') { ++p; return true; }
            return false;
        }
    }
    if (*p == '[') {
        out.kind = Value::Kind::ARRAY;
        ++p;
        skip_space(p, e);
        if (p < e && *p == ']') { ++p; return true; }
        for (;;) {
            Value v;
            if (!parse_value(p, e, v, depth + 1)) return false;
            out.items.push_back(std::move(v));
            skip_space(p, e);
            if (p < e && *p == ',') { ++p; continue; }
            if (p < e && *p == ']') { ++p; return true; }
            return false;
        }
    }
    if (*p == '"') {
        out.kind = Value::Kind::STRING;
        return parse_string(p, e, out.text);
    }
    if (e - p >= 4 && std::string(p, 4) == "true") { out.kind = Value::Kind::BOOL; out.boolean = true; p += 4; return true; }
    if (e - p >= 5 && std::string(p, 5) == "false") { out.kind = Value::Kind::BOOL; p += 5; return true; }
    if (e - p >= 4 && std::string(p, 4) == "null") { p += 4; return true; }
    const char* start = p;
    while (p < e && (std::isdigit(static_cast<unsigned char>(*p)) || *p == '-' || *p == '+' || *p == '.' || *p == 'e' || *p == 'E')) ++p;
    if (p == start) return false;
    out.kind = Value::Kind::NUMBER;
    out.number = std::strtod(std::string(start, p).c_str(), nullptr);
    return true;
}

inline Value parse(const std::string& text) {
    Value v;
    const char* p = text.data();
    if (!parse_value(p, text.data() + text.size(), v)) return Value{};
    return v;
}

// A JSON string literal for `text` (quotes added).
inline std::string quote(const std::string& text) {
    std::string out = "\"";
    for (char c : text) {
        if (c == '"' || c == '\\') out += '\\';
        if (static_cast<unsigned char>(c) >= 32) out += c;
    }
    return out + "\"";
}

}  // namespace mini_json
