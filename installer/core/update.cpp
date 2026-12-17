#include "update.hpp"

#include "json.hpp"

namespace na::update {
namespace {
bool safe_tag(std::string_view t)
{
    if (t.empty() || t.size() > 64) return false;
    for (const char c : t)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_')) return false;
    return true;
}
std::string lower(std::string_view t)
{
    std::string out(t);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return out;
}
} // namespace

bool NewestRelease(std::string_view releases_json, std::string_view build_hash, Release& out)
{
    json::Value root;
    if (!json::parse(releases_json, root) || root.type != json::Value::Arr) return false;
    const std::string prefix = "https://github.com/" + std::string(kRepository) + "/releases/";
    for (const json::Value& r : root.a) {
        if (r.type != json::Value::Obj || r.boolean("draft")) continue;
        const std::string tag = r.str("tag_name");
        const std::string page = r.str("html_url");
        if (!safe_tag(tag) || page.compare(0, prefix.size(), prefix) != 0 || page.size() > 300) return false;
        for (const char c : page)
            if (c <= ' ' || c == '"' || c == '\\' || c == '<' || c == '>') return false;
        out.tag = tag;
        out.page = page;
        std::string words = tag + "\n" + r.str("name") + "\n" + r.str("body");
        if (const json::Value* assets = r.get("assets"); assets && assets->type == json::Value::Arr)
            for (const json::Value& a : assets->a) words += "\n" + a.str("name");
        const std::string hash = lower(build_hash.substr(0, 7));
        out.names_build = hash.size() == 7 && lower(words).find(hash) != std::string::npos;
        return true; // the newest one only: an older release is never offered
    }
    return false;
}

bool BuildIsBehind(std::string_view compare_json)
{
    json::Value root;
    return json::parse(compare_json, root) && root.type == json::Value::Obj && root.str("status") == "behind";
}

bool PlausibleHash(std::string_view hash)
{
    if (hash.size() < 7 || hash.size() > 40) return false;
    for (const char c : hash)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
    return true;
}

} // namespace na::update
