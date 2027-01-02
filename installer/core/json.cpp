#include "json.hpp"

#include <cstdlib>

namespace na::json {

const Value* Value::get(std::string_view key) const
{
    if (type != Obj) return nullptr;
    for (const auto& kv : o) if (kv.first == key) return &kv.second;
    return nullptr;
}
std::string Value::str(std::string_view key, std::string_view fallback) const
{
    const Value* v = get(key);
    return v && v->type == Str ? v->s : std::string(fallback);
}
bool Value::boolean(std::string_view key, bool fallback) const
{
    const Value* v = get(key);
    if (!v) return fallback;
    if (v->type == Bool) return v->b;
    if (v->type == Num) return v->n != 0;
    return fallback;
}

namespace {
struct Reader {
    std::string_view t;
    size_t i = 0;
    int depth = 0;
    void ws() { while (i < t.size() && (t[i] == ' ' || t[i] == '\t' || t[i] == '\r' || t[i] == '\n')) ++i; }
    static void utf8(std::string& out, unsigned cp)
    {
        if (cp < 0x80) out += char(cp);
        else if (cp < 0x800) { out += char(0xC0 | (cp >> 6)); out += char(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) { out += char(0xE0 | (cp >> 12)); out += char(0x80 | ((cp >> 6) & 0x3F)); out += char(0x80 | (cp & 0x3F)); }
        else { out += char(0xF0 | (cp >> 18)); out += char(0x80 | ((cp >> 12) & 0x3F)); out += char(0x80 | ((cp >> 6) & 0x3F)); out += char(0x80 | (cp & 0x3F)); }
    }
    bool hex4(unsigned& v)
    {
        if (i + 4 > t.size()) return false;
        v = 0;
        for (int k = 0; k < 4; ++k) {
            const char c = t[i++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= unsigned(c - '0');
            else if (c >= 'a' && c <= 'f') v |= unsigned(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= unsigned(c - 'A' + 10);
            else return false;
        }
        return true;
    }
    bool string(std::string& out)
    {
        if (i >= t.size() || t[i] != '"') return false;
        ++i;
        while (i < t.size()) {
            const char c = t[i++];
            if (c == '"') return true;
            if (c != '\\') { out += c; continue; }
            if (i >= t.size()) return false;
            const char e = t[i++];
            switch (e) {
            case 'n': out += '\n'; break;
            case 't': out += '\t'; break;
            case 'r': out += '\r'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'u': {
                unsigned cp = 0;
                if (!hex4(cp)) return false;
                if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < t.size() && t[i] == '\\' && t[i + 1] == 'u') {
                    const size_t next = i;
                    i += 2;
                    unsigned lo = 0;
                    if (!hex4(lo)) return false;
                    if (lo >= 0xDC00 && lo < 0xE000) cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    else i = next; // not its other half: read again by itself
                }
                if (cp >= 0xD800 && cp < 0xE000) cp = 0xFFFD; // half of a two-part letter
                utf8(out, cp);
                break;
            }
            default: out += e; break; // \" \\ \/
            }
        }
        return false;
    }
    bool value(Value& v)
    {
        ws();
        if (i >= t.size() || ++depth > 64) return false;
        const char c = t[i];
        bool ok = false;
        if (c == '{') {
            ++i; v.type = Value::Obj; ws();
            if (i < t.size() && t[i] == '}') { ++i; ok = true; }
            else for (;;) {
                ws();
                std::string k;
                if (!string(k)) break;
                ws();
                if (i >= t.size() || t[i] != ':') break;
                ++i;
                Value child;
                if (!value(child)) break;
                v.o.emplace_back(std::move(k), std::move(child));
                ws();
                if (i < t.size() && t[i] == ',') { ++i; continue; }
                if (i < t.size() && t[i] == '}') { ++i; ok = true; }
                break;
            }
        } else if (c == '[') {
            ++i; v.type = Value::Arr; ws();
            if (i < t.size() && t[i] == ']') { ++i; ok = true; }
            else for (;;) {
                Value child;
                if (!value(child)) break;
                v.a.push_back(std::move(child));
                ws();
                if (i < t.size() && t[i] == ',') { ++i; continue; }
                if (i < t.size() && t[i] == ']') { ++i; ok = true; }
                break;
            }
        } else if (c == '"') {
            v.type = Value::Str;
            ok = string(v.s);
        } else if (t.compare(i, 4, "true") == 0) { v.type = Value::Bool; v.b = true; i += 4; ok = true; }
        else if (t.compare(i, 5, "false") == 0) { v.type = Value::Bool; v.b = false; i += 5; ok = true; }
        else if (t.compare(i, 4, "null") == 0) { v.type = Value::Null; i += 4; ok = true; }
        else {
            const size_t start = i;
            while (i < t.size() && (t[i] == '-' || t[i] == '+' || t[i] == '.' || t[i] == 'e' || t[i] == 'E' || (t[i] >= '0' && t[i] <= '9'))) ++i;
            if (i > start) { v.type = Value::Num; v.n = std::strtod(std::string(t.substr(start, i - start)).c_str(), nullptr); ok = true; }
        }
        --depth;
        return ok;
    }
};
} // namespace

bool parse(std::string_view text, Value& out)
{
    if (text.size() >= 3 && (unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF) text.remove_prefix(3);
    Reader r{ text };
    out = Value{};
    if (!r.value(out)) return false;
    r.ws();
    return r.i == text.size();
}

std::string quote(std::string_view text)
{
    static const char* hex = "0123456789abcdef";
    std::string out;
    out.reserve(text.size() + 2);
    out += '"';
    for (const char ch : text) {
        const unsigned char c = (unsigned char)ch;
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) { out += "\\u00"; out += hex[c >> 4]; out += hex[c & 15]; }
            else out += ch;
        }
    }
    out += '"';
    return out;
}

} // namespace na::json
