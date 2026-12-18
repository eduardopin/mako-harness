#include "harness/json.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace wh {

const Json& Json::get(const std::string& k) const {
    static const Json kNull;
    if (!is_object()) return kNull;
    auto it = obj_.find(k);
    return it == obj_.end() ? kNull : it->second;
}

std::string Json::escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char b[8];
                    std::snprintf(b, sizeof(b), "\\u%04x", unsigned(c));
                    out += b;
                } else {
                    out.push_back(char(c));
                }
        }
    }
    out.push_back('"');
    return out;
}

std::string Json::dump() const {
    switch (type_) {
        case Type::Null:   return "null";
        case Type::Bool:   return b_ ? "true" : "false";
        case Type::Number: {
            if (!std::isfinite(num_)) return "null";
            if (std::floor(num_) == num_ && std::fabs(num_) < 9e15) {
                return std::to_string(static_cast<int64_t>(num_));
            }
            char b[64];
            std::snprintf(b, sizeof(b), "%.6g", num_);
            return b;
        }
        case Type::String: return escape(str_);
        case Type::Array: {
            std::string s = "[";
            for (size_t i = 0; i < arr_.size(); ++i) {
                if (i) s.push_back(',');
                s += arr_[i].dump();
            }
            s.push_back(']');
            return s;
        }
        case Type::Object: {
            std::string s = "{";
            bool first = true;
            for (const auto& [k, v] : obj_) {
                if (!first) s.push_back(',');
                first = false;
                s += escape(k);
                s.push_back(':');
                s += v.dump();
            }
            s.push_back('}');
            return s;
        }
    }
    return "null";
}

bool Json::try_parse(const std::string& src, Json& out) {
    out = Json{};
    size_t p = 0;
    Json parsed;
    if (!parse_val(src, p, parsed, 0)) return false;
    skip_ws(src, p);
    if (p != src.size()) return false;
    out = std::move(parsed);
    return true;
}

Json Json::parse(const std::string& src) {
    Json j;
    if (!try_parse(src, j)) throw std::runtime_error("Json::parse failed");
    return j;
}

void Json::skip_ws(const std::string& s, size_t& p) {
    while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\n' || s[p] == '\r')) ++p;
}

bool Json::parse_str(const std::string& s, size_t& p, std::string& out) {
    if (p >= s.size() || s[p] != '"') return false;
    ++p;
    out.clear();
    while (p < s.size()) {
        char c = s[p++];
        if (c == '"') return true;
        if (c == '\\') {
            if (p >= s.size()) return false;
            char e = s[p++];
            switch (e) {
                case '"':  out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/'); break;
                case 'b':  out.push_back('\b'); break;
                case 'f':  out.push_back('\f'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                case 'u': {
                    if (p + 4 > s.size()) return false;
                    unsigned cp = 0;
                    for (int i = 0; i < 4; ++i) {
                        char h = s[p++];
                        cp <<= 4;
                        if (h >= '0' && h <= '9') cp |= unsigned(h - '0');
                        else if (h >= 'a' && h <= 'f') cp |= unsigned(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') cp |= unsigned(h - 'A' + 10);
                        else return false;
                    }
                    if (cp < 0x80) out.push_back(char(cp));
                    else if (cp < 0x800) {
                        out.push_back(char(0xC0 | (cp >> 6)));
                        out.push_back(char(0x80 | (cp & 0x3F)));
                    } else {
                        out.push_back(char(0xE0 | (cp >> 12)));
                        out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
                        out.push_back(char(0x80 | (cp & 0x3F)));
                    }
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

bool Json::parse_val(const std::string& s, size_t& p, Json& out, int depth) {
    if (depth > 64) return false;
    skip_ws(s, p);
    if (p >= s.size()) return false;
    char c = s[p];
    if (c == '"') {
        std::string str;
        if (!parse_str(s, p, str)) return false;
        out = Json(std::move(str));
        return true;
    }
    if (c == '{') {
        ++p;
        out = Json::object();
        skip_ws(s, p);
        if (p < s.size() && s[p] == '}') { ++p; return true; }
        while (p < s.size()) {
            skip_ws(s, p);
            std::string k;
            if (!parse_str(s, p, k)) return false;
            skip_ws(s, p);
            if (p >= s.size() || s[p] != ':') return false;
            ++p;
            Json v;
            if (!parse_val(s, p, v, depth + 1)) return false;
            out.obj_[std::move(k)] = std::move(v);
            skip_ws(s, p);
            if (p < s.size() && s[p] == ',') { ++p; continue; }
            if (p < s.size() && s[p] == '}') { ++p; return true; }
            return false;
        }
        return false;
    }
    if (c == '[') {
        ++p;
        out = Json::array();
        skip_ws(s, p);
        if (p < s.size() && s[p] == ']') { ++p; return true; }
        while (p < s.size()) {
            Json v;
            if (!parse_val(s, p, v, depth + 1)) return false;
            out.arr_.push_back(std::move(v));
            skip_ws(s, p);
            if (p < s.size() && s[p] == ',') { ++p; continue; }
            if (p < s.size() && s[p] == ']') { ++p; return true; }
            return false;
        }
        return false;
    }
    if (s.compare(p, 4, "true") == 0)  { p += 4; out = Json(true); return true; }
    if (s.compare(p, 5, "false") == 0) { p += 5; out = Json(false); return true; }
    if (s.compare(p, 4, "null") == 0)  { p += 4; out = Json(nullptr); return true; }
    if (c == '-' || (c >= '0' && c <= '9')) {
        const char* start = s.c_str() + p;
        char* end = nullptr;
        double v = std::strtod(start, &end);
        if (end == start) return false;
        p = size_t(end - s.c_str());
        out = Json(v);
        return true;
    }
    return false;
}

} // namespace wh
