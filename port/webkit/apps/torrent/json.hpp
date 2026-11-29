/* json.hpp: the little JSON the torrent daemon's API needs (TORRENT-PLAN.md).
 *
 * Json is a value (null, bool, number, string, array, object); parse() reads
 * a request body, dump() writes a reply. Numbers are doubles (sizes up to
 * 2^53 bytes are exact). Strings are UTF-8; \u escapes are decoded,
 * surrogate pairs included. Parsing stops at a depth of 32 and refuses
 * anything after the value.
 */
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace pt {

class Json {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };
    using Array = std::vector<Json>;
    using Object = std::map<std::string, Json>;

    Json() = default;
    Json(std::nullptr_t) { }
    Json(bool b) : m_type(Type::Bool), m_bool(b) { }
    Json(int n) : m_type(Type::Number), m_number(n) { }
    Json(long n) : m_type(Type::Number), m_number(double(n)) { }
    Json(long long n) : m_type(Type::Number), m_number(double(n)) { }
    Json(unsigned n) : m_type(Type::Number), m_number(n) { }
    Json(unsigned long n) : m_type(Type::Number), m_number(double(n)) { }
    Json(unsigned long long n) : m_type(Type::Number), m_number(double(n)) { }
    Json(double n) : m_type(Type::Number), m_number(n) { }
    Json(const char* s) : m_type(Type::String), m_string(s) { }
    Json(std::string s) : m_type(Type::String), m_string(std::move(s)) { }
    Json(Array a) : m_type(Type::Array), m_array(std::move(a)) { }
    Json(Object o) : m_type(Type::Object), m_object(std::move(o)) { }

    static Json array() { return Json(Array()); }
    static Json object() { return Json(Object()); }

    Type type() const { return m_type; }
    bool isNull() const { return m_type == Type::Null; }
    bool isBool() const { return m_type == Type::Bool; }
    bool isNumber() const { return m_type == Type::Number; }
    bool isString() const { return m_type == Type::String; }
    bool isArray() const { return m_type == Type::Array; }
    bool isObject() const { return m_type == Type::Object; }

    bool boolean() const { return m_bool; }
    double number() const { return m_number; }
    const std::string& string() const { return m_string; }
    const Array& items() const { return m_array; }
    const Object& members() const { return m_object; }

    /* An object's member, or a null Json. */
    const Json& operator[](const std::string& key) const
    {
        static const Json none;
        if (m_type != Type::Object)
            return none;
        auto it = m_object.find(key);
        return it == m_object.end() ? none : it->second;
    }
    bool has(const std::string& key) const { return m_type == Type::Object && m_object.count(key); }

    /* Building: set() on an object, push() on an array. */
    Json& set(const std::string& key, Json value)
    {
        if (m_type != Type::Object) {
            *this = object();
        }
        m_object[key] = std::move(value);
        return *this;
    }
    Json& push(Json value)
    {
        if (m_type != Type::Array)
            *this = array();
        m_array.push_back(std::move(value));
        return *this;
    }

    std::string dump() const
    {
        std::string out;
        write(out);
        return out;
    }

    /* Reads one JSON value; false (and why) if the text isn't exactly one. */
    static bool parse(const std::string& text, Json& out, std::string& why)
    {
        Parser p { text.data(), text.data() + text.size(), {} };
        p.space();
        if (!p.value(out, 0)) {
            why = p.why.empty() ? "not JSON" : p.why;
            return false;
        }
        p.space();
        if (p.at != p.end) {
            why = "text after the JSON value";
            return false;
        }
        return true;
    }

    /* The length of the UTF-8 sequence at s[i], or 0 if it isn't valid
     * (overlong, a surrogate, past U+10FFFF, cut short). */
    static size_t utf8Length(const std::string& s, size_t i)
    {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80)
            return 1;
        size_t n = c >= 0xC2 && c <= 0xDF ? 2 : c >= 0xE0 && c <= 0xEF ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
        if (!n || i + n > s.size())
            return 0;
        unsigned char c1 = (unsigned char)s[i + 1];
        unsigned char lo = c == 0xE0 ? 0xA0 : c == 0xF0 ? 0x90 : 0x80;
        unsigned char hi = c == 0xED ? 0x9F : c == 0xF4 ? 0x8F : 0xBF;
        if (c1 < lo || c1 > hi)
            return 0;
        for (size_t k = 2; k < n; k++) {
            if (((unsigned char)s[i + k] & 0xC0) != 0x80)
                return 0;
        }
        return n;
    }

    /* As a JSON string: always valid UTF-8 (a byte that isn't is U+FFFD:
     * a magnet link's dn=%ff, a tracker's message). */
    static void quote(std::string& out, const std::string& s)
    {
        out += '"';
        for (size_t i = 0; i < s.size(); i++) {
            unsigned char c = (unsigned char)s[i];
            if (c >= 0x80) {
                size_t n = utf8Length(s, i);
                if (!n) {
                    out += "\xEF\xBF\xBD";
                } else {
                    out.append(s, i, n);
                    i += n - 1;
                }
                continue;
            }
            switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof buf, "\\u%04x", c);
                    out += buf;
                } else {
                    out += char(c);
                }
            }
        }
        out += '"';
    }

private:
    void write(std::string& out) const
    {
        switch (m_type) {
        case Type::Null: out += "null"; break;
        case Type::Bool: out += m_bool ? "true" : "false"; break;
        case Type::Number: {
            if (!std::isfinite(m_number)) {
                out += "null";
                break;
            }
            char buf[32];
            if (m_number == std::floor(m_number) && std::fabs(m_number) < 9007199254740992.0)
                snprintf(buf, sizeof buf, "%lld", (long long)m_number);
            else
                snprintf(buf, sizeof buf, "%.6g", m_number);
            out += buf;
            break;
        }
        case Type::String: quote(out, m_string); break;
        case Type::Array: {
            out += '[';
            bool first = true;
            for (auto& v : m_array) {
                if (!first)
                    out += ',';
                first = false;
                v.write(out);
            }
            out += ']';
            break;
        }
        case Type::Object: {
            out += '{';
            bool first = true;
            for (auto& kv : m_object) {
                if (!first)
                    out += ',';
                first = false;
                quote(out, kv.first);
                out += ':';
                kv.second.write(out);
            }
            out += '}';
            break;
        }
        }
    }

    struct Parser {
        const char* at;
        const char* end;
        std::string why;

        void space()
        {
            while (at < end && (*at == ' ' || *at == '\t' || *at == '\n' || *at == '\r'))
                at++;
        }
        bool literal(const char* word)
        {
            const char* p = at;
            for (; *word; word++, p++) {
                if (p >= end || *p != *word)
                    return false;
            }
            at = p;
            return true;
        }
        bool value(Json& out, int depth)
        {
            if (depth > 32) {
                why = "JSON nested too deep";
                return false;
            }
            if (at >= end)
                return false;
            switch (*at) {
            case 'n': out = Json(); return literal("null");
            case 't': out = Json(true); return literal("true");
            case 'f': out = Json(false); return literal("false");
            case '"': {
                std::string s;
                if (!str(s))
                    return false;
                out = Json(std::move(s));
                return true;
            }
            case '[': {
                at++;
                Array a;
                space();
                if (at < end && *at == ']') {
                    at++;
                    out = Json(std::move(a));
                    return true;
                }
                for (;;) {
                    Json v;
                    space();
                    if (!value(v, depth + 1))
                        return false;
                    a.push_back(std::move(v));
                    space();
                    if (at < end && *at == ',') {
                        at++;
                        continue;
                    }
                    if (at < end && *at == ']') {
                        at++;
                        out = Json(std::move(a));
                        return true;
                    }
                    return false;
                }
            }
            case '{': {
                at++;
                Object o;
                space();
                if (at < end && *at == '}') {
                    at++;
                    out = Json(std::move(o));
                    return true;
                }
                for (;;) {
                    space();
                    std::string key;
                    if (at >= end || *at != '"' || !str(key))
                        return false;
                    space();
                    if (at >= end || *at != ':')
                        return false;
                    at++;
                    space();
                    Json v;
                    if (!value(v, depth + 1))
                        return false;
                    o[key] = std::move(v);
                    space();
                    if (at < end && *at == ',') {
                        at++;
                        continue;
                    }
                    if (at < end && *at == '}') {
                        at++;
                        out = Json(std::move(o));
                        return true;
                    }
                    return false;
                }
            }
            default:
                return num(out);
            }
        }
        bool num(Json& out)
        {
            const char* start = at;
            if (at < end && *at == '-')
                at++;
            if (at >= end || !(*at >= '0' && *at <= '9'))
                return false;
            while (at < end && ((*at >= '0' && *at <= '9') || *at == '.' || *at == 'e' || *at == 'E' || *at == '+' || *at == '-'))
                at++;
            std::string text(start, at);
            char* stop = nullptr;
            double d = strtod(text.c_str(), &stop);
            if (!stop || *stop)
                return false;
            out = Json(d);
            return true;
        }
        static int hex(char c)
        {
            if (c >= '0' && c <= '9')
                return c - '0';
            if (c >= 'a' && c <= 'f')
                return c - 'a' + 10;
            if (c >= 'A' && c <= 'F')
                return c - 'A' + 10;
            return -1;
        }
        bool u16(uint32_t& v)
        {
            if (end - at < 4)
                return false;
            v = 0;
            for (int i = 0; i < 4; i++) {
                int h = hex(at[i]);
                if (h < 0)
                    return false;
                v = v * 16 + uint32_t(h);
            }
            at += 4;
            return true;
        }
        static void utf8(std::string& s, uint32_t cp)
        {
            if (cp < 0x80) {
                s += char(cp);
            } else if (cp < 0x800) {
                s += char(0xc0 | (cp >> 6));
                s += char(0x80 | (cp & 0x3f));
            } else if (cp < 0x10000) {
                s += char(0xe0 | (cp >> 12));
                s += char(0x80 | ((cp >> 6) & 0x3f));
                s += char(0x80 | (cp & 0x3f));
            } else {
                s += char(0xf0 | (cp >> 18));
                s += char(0x80 | ((cp >> 12) & 0x3f));
                s += char(0x80 | ((cp >> 6) & 0x3f));
                s += char(0x80 | (cp & 0x3f));
            }
        }
        bool str(std::string& s)
        {
            at++; /* the quote */
            while (at < end) {
                unsigned char c = (unsigned char)*at++;
                if (c == '"')
                    return true;
                if (c < 0x20)
                    return false;
                if (c != '\\') {
                    s += char(c);
                    continue;
                }
                if (at >= end)
                    return false;
                char e = *at++;
                switch (e) {
                case '"': s += '"'; break;
                case '\\': s += '\\'; break;
                case '/': s += '/'; break;
                case 'b': s += '\b'; break;
                case 'f': s += '\f'; break;
                case 'n': s += '\n'; break;
                case 'r': s += '\r'; break;
                case 't': s += '\t'; break;
                case 'u': {
                    uint32_t cp;
                    if (!u16(cp))
                        return false;
                    if (cp >= 0xd800 && cp < 0xdc00) {
                        uint32_t lo;
                        if (end - at < 6 || at[0] != '\\' || at[1] != 'u')
                            return false;
                        at += 2;
                        if (!u16(lo) || lo < 0xdc00 || lo >= 0xe000)
                            return false;
                        cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
                    } else if (cp >= 0xdc00 && cp < 0xe000) {
                        return false;
                    }
                    utf8(s, cp);
                    break;
                }
                default: return false;
                }
            }
            return false;
        }
    };

    Type m_type = Type::Null;
    bool m_bool = false;
    double m_number = 0;
    std::string m_string;
    Array m_array;
    Object m_object;
};

} // namespace pt
