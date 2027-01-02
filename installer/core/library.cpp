#include "library.hpp"

#include "pe.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>

namespace na::installer {

std::string letters(std::string_view text)
{
    std::string out;
    for (const char ch : text) {
        const char c = (ch >= 'A' && ch <= 'Z') ? char(ch + 32) : ch;
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out += c;
    }
    return out;
}

std::string lower(std::string_view text)
{
    std::string out(text);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return out;
}
static bool contains(std::string_view hay, std::string_view needle) { return hay.find(needle) != std::string_view::npos; }
static std::string u8(const fs::path& p)
{
    const auto s = p.u8string();
    return std::string(s.begin(), s.end());
}
fs::path path_from_utf8(std::string_view s)
{
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = (unsigned char)s[i];
        const size_t n = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xF0 && c < 0xF5 ? 4 : 0;
        if (!n || i + n > s.size()) return {};
        for (size_t k = 1; k < n; ++k) if (((unsigned char)s[i + k] & 0xC0) != 0x80) return {};
        const unsigned char second = n > 1 ? (unsigned char)s[i + 1] : 0; // overlong forms, halves of letters, past the last letter
        if ((c == 0xE0 && second < 0xA0) || (c == 0xED && second > 0x9F) || (c == 0xF0 && second < 0x90) || (c == 0xF4 && second > 0x8F)) return {};
        i += n;
    }
    return fs::u8path(s.begin(), s.end());
}

// ---- Valve text format ----------------------------------------------------------------------------------------
const Vdf* Vdf::get(std::string_view key) const
{
    const std::string want = lower(key);
    for (const auto& kv : kids) if (lower(kv.first) == want) return &kv.second;
    return nullptr;
}
std::string Vdf::str(std::string_view key) const
{
    const Vdf* v = get(key);
    return v ? v->value : std::string();
}
namespace {
struct VdfReader {
    std::string_view t;
    size_t i = 0;
    void skip()
    {
        for (;;) {
            while (i < t.size() && (unsigned char)t[i] <= ' ') ++i;
            if (i + 1 < t.size() && t[i] == '/' && t[i + 1] == '/') { while (i < t.size() && t[i] != '\n') ++i; continue; }
            return;
        }
    }
    bool token(std::string& out)
    {
        skip();
        if (i >= t.size() || t[i] != '"') return false;
        ++i;
        while (i < t.size() && t[i] != '"') {
            if (t[i] == '\\' && i + 1 < t.size()) { ++i; out += t[i] == 'n' ? '\n' : t[i] == 't' ? '\t' : t[i]; }
            else out += t[i];
            ++i;
        }
        if (i >= t.size()) return false;
        ++i;
        return true;
    }
    bool block(Vdf& node, int depth)
    {
        for (;;) {
            skip();
            if (i >= t.size()) return depth == 0;
            if (t[i] == '}') { ++i; return depth > 0; }
            std::string key;
            if (!token(key)) return false;
            skip();
            Vdf child;
            if (i < t.size() && t[i] == '{') { ++i; if (depth > 32 || !block(child, depth + 1)) return false; }
            else if (!token(child.value)) return false;
            node.kids.emplace_back(std::move(key), std::move(child));
        }
    }
};
} // namespace
bool parse_vdf(std::string_view text, Vdf& out)
{
    if (text.size() >= 3 && (unsigned char)text[0] == 0xEF) text.remove_prefix(3);
    out = Vdf{};
    VdfReader r{ text };
    return r.block(out, 0);
}

std::vector<fs::path> steam_library_folders(std::string_view text)
{
    std::vector<fs::path> out;
    Vdf root;
    if (!parse_vdf(text, root)) return out;
    const Vdf* folders = root.get("libraryfolders");
    if (!folders) folders = root.get("LibraryFolders");
    if (!folders) return out;
    for (const auto& kv : folders->kids) {
        std::string path = kv.second.kids.empty() ? kv.second.value : kv.second.str("path"); // old files list the path as the value
        if (path.empty() || (kv.second.kids.empty() && kv.first.find_first_not_of("0123456789") != std::string::npos)) continue;
        if (fs::path folder = path_from_utf8(path); !folder.empty()) out.push_back(std::move(folder));
    }
    return out;
}

bool steam_game_from_manifest(std::string_view acf, const fs::path& steamapps, LauncherGame& out)
{
    Vdf root;
    if (!parse_vdf(acf, root)) return false;
    const Vdf* app = root.get("AppState");
    if (!app) return false;
    const std::string id = app->str("appid"), name = app->str("name"), dir = app->str("installdir");
    if (id.empty() || name.empty() || dir.empty()) return false;
    const fs::path folder = path_from_utf8(dir);
    if (folder.empty() || folder.has_root_path()) return false;
    for (const fs::path& part : folder) if (part == "..") return false; // games are inside Steam's folder
    out = LauncherGame{};
    out.id = "steam:" + id;
    out.name = name;
    out.root = steamapps / "common" / folder;
    return true;
}

fs::path steam_cover(const fs::path& steam_root, std::string_view appid)
{
    std::error_code ec;
    const fs::path cache = steam_root / "appcache" / "librarycache";
    const std::string id(appid);
    const char* names[] = { "library_600x900.jpg", "library_capsule.jpg", "library_600x900_2x.jpg" };
    const fs::path flat = cache / (id + "_library_600x900.jpg");
    if (fs::is_regular_file(flat, ec)) return flat;
    const fs::path dir = cache / id;
    if (!fs::is_directory(dir, ec)) return {};
    for (const char* n : names) if (fs::is_regular_file(dir / n, ec)) return dir / n;
    for (const auto& sub : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec)) {
        if (!sub.is_directory(ec)) continue;
        for (const char* n : names) if (fs::is_regular_file(sub.path() / n, ec)) return sub.path() / n;
    }
    return {};
}

// ---- catalog --------------------------------------------------------------------------------------------------
static std::vector<std::string> strings(const json::Value* v, bool lower_case)
{
    std::vector<std::string> out;
    if (v && v->type == json::Value::Arr)
        for (const auto& e : v->a) if (e.type == json::Value::Str && !e.s.empty()) out.push_back(lower_case ? lower(e.s) : e.s);
    return out;
}
bool load_catalog(std::string_view text, Catalog& out)
{
    json::Value root;
    out = Catalog{};
    if (!json::parse(text, root) || root.type != json::Value::Obj) return false;
    if (const json::Value* games = root.get("games"); games && games->type == json::Value::Obj) {
        for (const auto& kv : games->o) {
            CatalogEntry e;
            e.exe = kv.second.str("exe");
            e.also_close = strings(kv.second.get("also_close"), false);
            e.verdict = kv.second.str("verdict");
            e.note = kv.second.str("note");
            out.games[kv.first] = std::move(e);
        }
    }
    out.anticheat_names = strings(root.get("anticheat_names"), true);
    out.addon_names = strings(root.get("addon_names"), false);
    out.not_game_programs = strings(root.get("not_game_programs"), true);
    out.program_homes = strings(root.get("program_homes"), true);
    out.store_uninstallers = strings(root.get("store_uninstallers"), true);
    out.min_nvidia_driver = root.str("min_nvidia_driver");
    return true;
}

// ---- one game's folder ----------------------------------------------------------------------------------------
namespace {
// Programs that sit in game folders and are not the game: set-up, crash reporting, launchers, redistributables.
const char* const kHelperWords[] = { "unins", "setup", "install", "crash", "redist", "vcredist", "vc_redist", "dxsetup", "dxwebsetup",
    "dotnet", "updater", "helper", "launcher", "anticheat", "battleye", "beservice", "touchup", "activation", "cleanup",
    "subprocess", "bootstrapper", "prereq", "dotnetfx", "netframework", "reporter", "report", "dedicated", "server", "benchmark" };
bool helper_name(const std::string& stem, std::string_view title = {})
{
    // A game whose own name holds such a word keeps its program ("crash" in a racing game's title, for example).
    for (const char* w : kHelperWords) if (contains(stem, w) && (title.empty() || !contains(title, w))) return true;
    return false;
}
// Return whether this particular module imports a competing graphics API.
bool note_apis(const pe::Info& info, Facts& f)
{
    bool other = false;
    for (const std::string& n : info.imports) {
        if (n == "d3d11.dll") f.dx11 = true;
        else if (n == "d3d12.dll") f.dx12 = true;
        else if (n == "d3d9.dll" || n == "d3d8.dll" || n == "ddraw.dll") f.dx9 = other = true;
        else if (n == "vulkan-1.dll" || n == "opengl32.dll") f.other_api = other = true;
    }
    return other;
}
std::string ini_value(const std::string& text, std::string_view key)
{
    const std::string want = std::string(key) + "=";
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string_view line(text.data() + at, end - at);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.remove_suffix(1);
        if (line.size() >= want.size() && line.substr(0, want.size()) == want) return std::string(line.substr(want.size()));
        at = end + 1;
    }
    return {};
}
// Text files PowerShell wrote may be UTF-8 or Windows wide text (older packages wrote the settings file wide).
std::string narrow(std::string data)
{
    if (data.size() >= 2 && (unsigned char)data[0] == 0xFF && (unsigned char)data[1] == 0xFE) {
        std::string out;
        for (size_t i = 2; i + 1 < data.size(); i += 2) {
            uint32_t c = (unsigned char)data[i] | ((uint32_t)(unsigned char)data[i + 1] << 8);
            if (c >= 0xD800 && c < 0xDC00 && i + 3 < data.size()) {
                const uint32_t lo = (unsigned char)data[i + 2] | ((uint32_t)(unsigned char)data[i + 3] << 8);
                if (lo >= 0xDC00 && lo < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00); i += 2; }
            }
            if (c < 0x80) out += char(c);
            else if (c < 0x800) { out += char(0xC0 | (c >> 6)); out += char(0x80 | (c & 0x3F)); }
            else if (c < 0x10000) { out += char(0xE0 | (c >> 12)); out += char(0x80 | ((c >> 6) & 0x3F)); out += char(0x80 | (c & 0x3F)); }
            else { out += char(0xF0 | (c >> 18)); out += char(0x80 | ((c >> 12) & 0x3F)); out += char(0x80 | ((c >> 6) & 0x3F)); out += char(0x80 | (c & 0x3F)); }
        }
        return out;
    }
    if (data.size() >= 3 && (unsigned char)data[0] == 0xEF && (unsigned char)data[1] == 0xBB && (unsigned char)data[2] == 0xBF) data.erase(0, 3);
    return data;
}
std::string read_ini(const fs::path& file) { return narrow(pe::slurp(file, 1u << 20)); }
const char* const kOursMarker = "NeuralAliasHost.ini";

struct Candidate {
    fs::path path;
    uintmax_t size = 0;
    int depth = 0;
    bool looked = false, searched = false, text11 = false, text12 = false;
    pe::Info info;
    const pe::Info& read() { if (!looked) { info = pe::read(path); looked = true; } return info; }
    // Many games name no DirectX library in their import table and load it while running; the name is then still
    // written inside the program.
    void search() { if (!searched) { const auto hit = pe::find_texts(path, { "d3d11.dll", "d3d12.dll" }); text11 = hit[0]; text12 = hit[1]; searched = true; } }
    bool imports_directx() { read(); return info.imports_any("d3d11.dll") || info.imports_any("d3d12.dll") || info.imports_any("dxgi.dll") || info.imports_any("d3d9.dll"); }
};


// The game's program among several. In order: a program named like the game (its folder or its title), then the
// largest program that shows DirectX (in its import table, or by name inside the three largest), then the largest.
// Set-up, crash and launcher programs never count. A 64-bit program wins over a 32-bit one of the same standing.
Candidate* choose(std::vector<Candidate*> pool, const std::vector<std::string>& titles)
{
    pool.erase(std::remove_if(pool.begin(), pool.end(), [&](Candidate* c) {
        const std::string stem = lower(u8(c->path.stem()));
        for (const std::string& t : titles) if (!t.empty() && !helper_name(stem, t)) return false; // the game's own name holds the word
        return helper_name(stem);
    }), pool.end());
    std::sort(pool.begin(), pool.end(), [](const Candidate* a, const Candidate* b) { return a->size > b->size; });
    const auto best64 = [](std::vector<Candidate*>& some) -> Candidate* {
        for (Candidate* c : some) if (c->read().bits == 64) return c;
        return some.empty() ? nullptr : some.front();
    };
    std::vector<Candidate*> named;
    for (Candidate* c : pool) {
        const std::string stem = letters(u8(c->path.stem()));
        if (stem.size() < 4) continue;
        for (const std::string& t : titles)
            if (!t.empty() && (t.find(stem) != std::string::npos || (t.size() >= 4 && stem.find(t) != std::string::npos))) { named.push_back(c); break; }
        if (named.size() >= 6) break;
    }
    if (Candidate* c = best64(named)) return c;

    std::vector<Candidate*> sized;
    for (Candidate* c : pool) if (c->size >= 150 * 1024 && sized.size() < 12) sized.push_back(c);
    // Strong: the program shows DirectX 11 or 12 itself. Weak: only DirectX 9 or the shared DXGI library, which
    // a Vulkan or launcher program may also name.
    std::vector<Candidate*> strong, weak;
    for (size_t i = 0; i < sized.size(); ++i) {
        Candidate* c = sized[i];
        bool modern = c->read().imports_any("d3d11.dll") || c->info.imports_any("d3d12.dll");
        if (!modern && i < 3 && c->info.ok) { c->search(); modern = c->text11 || c->text12; }
        if (modern) strong.push_back(c);
        else if (c->imports_directx()) weak.push_back(c);
    }
    for (std::vector<Candidate*>* shown : { &strong, &weak }) {
        if (shown->empty()) continue;
        if (shown->front()->read().bits == 64) return shown->front();
        for (Candidate* c : *shown) if (c->read().bits == 64 && c->size * 4 >= shown->front()->size) return c;
        return shown->front();
    }
    return best64(sized);
}


void read_install(Facts& f)
{
    std::error_code ec;
    const fs::path dll = f.dir / "dxgi.dll";
    if (!fs::is_regular_file(dll, ec) || !pe::contains_text(dll, kOursMarker)) return;
    f.installed = true;
    const std::string ini = read_ini(f.dir / "NeuralAliasHost.ini");
    const std::string commit = ini_value(ini, "build_commit");
    f.build = commit.substr(0, std::min<size_t>(7, commit.size()));
    const std::string startup = ini_value(ini, "startup_log");
    json::Value record;
    bool have_record = false;
    if (!startup.empty()) {
        const fs::path manifest = path_from_utf8(startup).parent_path() / "manifest.json";
        if (fs::is_regular_file(manifest, ec) && json::parse(narrow(pe::slurp(manifest, 8u << 20)), record) && !record.has("restoredUtc")) {
            f.record = manifest;
            have_record = true;
            if (f.build.empty()) { const std::string c = record.str("sourceCommit"); f.build = c.substr(0, std::min<size_t>(7, c.size())); }
        }
    }
    bool dlss = false, fsr = false;
    const std::string listed = ini_value(ini, "installed_parts");
    if (!listed.empty()) { dlss = contains(listed, "dlss"); fsr = contains(listed, "fsr"); }
    else if (have_record) {
        if (const json::Value* files = record.get("files"); files && files->type == json::Value::Arr)
            for (const auto& file : files->a) {
                const std::string p = lower(file.str("path"));
                if (contains(p, "nvngx_dlss.dll")) dlss = true;
                if (contains(p, "fsr316")) fsr = true;
            }
    } else {
        dlss = fs::exists(f.dir / "NeuralAlias-DLSS" / "nvngx_dlss.dll", ec) || fs::exists(f.dir / "nvngx_dlss.dll", ec);
        fsr = fs::is_directory(f.dir / "fsr316", ec);
    }
    if (dlss) f.parts.push_back("dlss");
    if (fsr) f.parts.push_back("fsr");
    if (f.parts.empty()) f.parts.push_back("dlss");
}
} // namespace

// Raise this when inspect() or judge() answer differently than before: the next start then reads every game again.
constexpr int kListRules = 1;

std::string program_stamp(const Facts& f)
{
    std::error_code ec;
    const fs::path exe = f.dir / path_from_utf8(f.exe);
    if (f.exe.empty() || !fs::is_regular_file(exe, ec)) return {};
    const auto size = fs::file_size(exe, ec);
    if (ec) return {};
    const auto time = fs::last_write_time(exe, ec);
    return ec ? std::string() : std::to_string(size) + "|" + std::to_string((long long)time.time_since_epoch().count());
}

void refresh_install(Facts& f)
{
    f.installed = false;
    f.build.clear();
    f.parts.clear();
    f.record.clear();
    read_install(f);
}

std::string save_list(const std::vector<Entry>& all)
{
    using json::quote;
    std::string out = "{\"rules\":" + std::to_string(kListRules) + ",\"games\":[";
    bool first = true;
    for (const Entry& e : all) {
        const LauncherGame& g = e.game;
        const Facts& f = e.facts;
        out += first ? "\n{" : ",\n{";
        first = false;
        const auto text = [&](const char* key, const std::string& v) { if (!v.empty()) out += quote(key) + ":" + quote(v) + ","; };
        const auto flag = [&](const char* key, bool v) { if (v) out += quote(key) + ":true,"; };
        text("name", g.name); text("root", u8(g.root)); text("exe_hint", g.exe_hint); text("cover", u8(g.cover)); text("exe_path", u8(g.exe_path));
        text("hand", g.hand); text("caveat", g.caveat);
        flag("xbox", g.xbox); flag("added", g.added); flag("generic", g.generic);
        text("dir", u8(f.dir)); text("exe", f.exe); text("anticheat", f.anticheat); text("foreign", f.foreign);
        flag("dx9", f.dx9); flag("dx11", f.dx11); flag("dx12", f.dx12); flag("other_api", f.other_api); flag("older_api", f.older_api_itself); flag("own_dlss", f.own_dlss);
        text("cover_url", e.cover_url); text("root_key", e.root_key); text("dir_key", e.dir_key); text("stamp", e.stamp);
        out += "\"vouched\":" + std::to_string(g.vouched) + ",\"bits\":" + std::to_string(f.bits) + ",\"id\":" + quote(g.id) + "}";
    }
    return out + "]}";
}

bool load_list(std::string_view text, std::vector<Entry>& out)
{
    json::Value root;
    if (text.empty() || !json::parse(text, root) || root.type != json::Value::Obj) return false;
    const auto number = [](const json::Value& v, const char* key) { const json::Value* n = v.get(key); return n && n->type == json::Value::Num && n->n >= 0 && n->n < 1000 ? (int)n->n : 0; };
    const json::Value* games = root.get("games");
    if (number(root, "rules") != kListRules || !games || games->type != json::Value::Arr || games->a.empty()) return false;
    for (const json::Value& v : games->a) {
        Entry e;
        LauncherGame& g = e.game;
        Facts& f = e.facts;
        g.id = v.str("id"); g.name = v.str("name"); g.root = path_from_utf8(v.str("root")); g.exe_hint = v.str("exe_hint");
        g.cover = path_from_utf8(v.str("cover")); g.exe_path = path_from_utf8(v.str("exe_path")); g.hand = v.str("hand"); g.caveat = v.str("caveat");
        g.xbox = v.boolean("xbox"); g.added = v.boolean("added"); g.generic = v.boolean("generic"); g.vouched = number(v, "vouched");
        f.dir = path_from_utf8(v.str("dir")); f.exe = v.str("exe"); f.anticheat = v.str("anticheat"); f.foreign = v.str("foreign"); f.bits = number(v, "bits");
        f.dx9 = v.boolean("dx9"); f.dx11 = v.boolean("dx11"); f.dx12 = v.boolean("dx12"); f.other_api = v.boolean("other_api");
        f.older_api_itself = v.boolean("older_api"); f.own_dlss = v.boolean("own_dlss");
        e.cover_url = v.str("cover_url"); e.root_key = v.str("root_key"); e.dir_key = v.str("dir_key"); e.stamp = v.str("stamp");
        if (g.id.empty() || g.root.empty() || f.dir.empty() || f.exe.empty() || e.root_key.empty() || e.dir_key.empty()) continue;
        f.found = true;
        out.push_back(std::move(e));
    }
    return !out.empty();
}

bool helper_program(std::string_view stem_lower, std::string_view title) { return helper_name(std::string(stem_lower), title); }

Facts inspect(const LauncherGame& game, const Catalog& catalog, size_t most_files)
{
    Facts f;
    std::error_code ec;
    if (!fs::is_directory(game.root, ec)) return f;
    const auto entry = catalog.games.find(game.id);
    if (entry != catalog.games.end() && entry->second.verdict == "hide") return f; // a tool a launcher lists, not a game
    const std::string wanted = lower(entry != catalog.games.end() && !entry->second.exe.empty() ? entry->second.exe : game.exe_hint);

    std::vector<Candidate> exes;
    fs::path ours_dir;
    // Level by level, so the programs near the top of the game's folder are always seen, however many thousand
    // data files a game keeps in its subfolders.
    size_t seen = 0;
    std::vector<fs::path> dlss_dirs; // where the folder keeps DLSS files
    // Past four levels (and inside an engine folder) only folders that usually hold libraries are followed: that is
    // where a game keeps its own DLSS file, and it keeps the walk short.
    const auto library_folder = [](const std::string& n) {
        for (const char* w : { "engine", "plugins", "plugin", "binaries", "bin", "runtime", "nvidia", "dlss", "ngx", "streamline", "thirdparty", "win64", "x64", "retail", "shipping" })
            if (n == w) return true;
        return contains(n, "dlss") || contains(n, "streamline");
    };
    struct Dir { fs::path path; bool programs; };
    std::vector<Dir> level{ { game.root, true } };
    for (int depth = 0; depth <= 9 && !level.empty() && seen <= most_files; ++depth) {
        std::vector<Dir> next;
        for (const Dir& dir : level) {
            std::error_code walk;
            for (fs::directory_iterator it(dir.path, fs::directory_options::skip_permission_denied, walk); !walk && it != fs::directory_iterator(); it.increment(walk)) {
                if (++seen > most_files) break;
                const std::string name = lower(u8(it->path().filename()));
                if (it->is_directory(ec)) {
                    for (const std::string& ac : catalog.anticheat_names) if (f.anticheat.empty() && contains(name, ac)) f.anticheat = u8(it->path().filename());
                    if (name.compare(0, 11, "neuralalias") == 0) continue; // our own folders (our DLSS copy lives in one)
                    const bool skip = name == "redist" || name == "_commonredist" || name == "__installer" || name == "directx" || name == "vcredist" || name == "dotnet"
                        || name == "prerequisites" || name == "installers" || (name == "support" && depth == 0);
                    if (skip) continue;
                    const bool engine = name == "engine" && depth == 0;
                    if (dir.programs && !engine && depth < 4) next.push_back({ it->path(), true });
                    else if (library_folder(name)) next.push_back({ it->path(), false });
                    continue;
                }
                if (!it->is_regular_file(ec)) continue;
                if (name == "nvngx_dlss.dll" || name == "sl.dlss.dll") {
                    f.own_dlss = true;
                    dlss_dirs.push_back(name == "nvngx_dlss.dll" ? it->path().parent_path() : fs::path());
                }
                if (!dir.programs) continue;
                // Only programs and drivers count: a sound or a picture may carry the same word in its name.
                const std::string ext = name.size() > 4 ? name.substr(name.size() - 4) : std::string();
                if (f.anticheat.empty() && (ext == ".exe" || ext == ".dll" || ext == ".sys")) {
                    for (const std::string& ac : catalog.anticheat_names) if (f.anticheat.empty() && contains(name, ac)) f.anticheat = u8(it->path().filename());
                    // A game has no other use for a Windows driver of its own, whatever its name.
                    if (f.anticheat.empty() && ext == ".sys" && pe::read(it->path()).ok) f.anticheat = u8(it->path().filename());
                }
                if (name == "neuralaliashost.ini" && ours_dir.empty()) ours_dir = it->path().parent_path();
                if (name.size() > 4 && name.compare(name.size() - 4, 4, ".exe") == 0) {
                    Candidate c;
                    c.path = it->path();
                    c.size = it->file_size(ec);
                    c.depth = depth;
                    exes.push_back(std::move(c));
                }
            }
        }
        level = std::move(next);
    }

    // Which program is the game: the catalog's or the launcher's own answer first; then the program NeuralAlias is
    // already beside; otherwise the choice above.
    const std::vector<std::string> titles = { letters(u8(game.root.filename())), letters(game.name) };
    Candidate* pick = nullptr;
    // The exact program, when the player or one of Windows' own records named it: it may sit deeper than the walk goes.
    if (!game.exe_path.empty() && fs::is_regular_file(game.exe_path, ec)) {
        const std::string full = lower(u8(game.exe_path));
        for (Candidate& c : exes) if (lower(u8(c.path)) == full) { pick = &c; break; }
        if (!pick) {
            Candidate c;
            c.path = game.exe_path;
            c.size = fs::file_size(game.exe_path, ec);
            exes.push_back(std::move(c));
            pick = &exes.back();
        }
        // Our own tests (the catalog) know better than a record, but never better than the player's own choice.
        const bool catalog_exe = entry != catalog.games.end() && !entry->second.exe.empty();
        if (!game.added && catalog_exe && lower(u8(pick->path.filename())) != lower(entry->second.exe)) pick = nullptr;
    }
    if (!pick && !wanted.empty()) {
        const std::string leaf = lower(u8(path_from_utf8(wanted).filename()));
        for (Candidate& c : exes) if (lower(u8(c.path.filename())) == leaf) { pick = &c; break; }
    }
    if (!pick && !ours_dir.empty()) {
        const std::string named = lower(ini_value(read_ini(ours_dir / "NeuralAliasHost.ini"), "executable"));
        std::vector<Candidate*> beside;
        for (Candidate& c : exes) if (c.path.parent_path() == ours_dir) { beside.push_back(&c); if (!named.empty() && lower(u8(c.path.filename())) == named) pick = &c; }
        if (!pick) pick = choose(beside, titles);
    }
    if (!pick) {
        std::vector<Candidate*> all;
        for (Candidate& c : exes) all.push_back(&c);
        pick = choose(all, titles);
    }
    if (!pick) return f;

    f.found = true;
    f.dir = pick->path.parent_path();
    f.exe = u8(pick->path.filename());
    f.bits = pick->read().bits;
    f.older_api_itself = note_apis(pick->read(), f);
    // A linked engine can supply a second API even if the EXE imports one.
    // Unlinked neighbours are a last resort for plug-in based games only.
    std::vector<fs::path> renderers;
    std::vector<fs::path> neighbours;
    bool engine_player = false;
    if (!f.dx12 && f.bits) {
        for (const auto& e : fs::directory_iterator(f.dir, fs::directory_options::skip_permission_denied, ec)) {
            if (!e.is_regular_file(ec)) continue;
            const std::string name = lower(u8(e.path().filename()));
            if (name.size() < 5 || name.compare(name.size() - 4, 4, ".dll") != 0 || name == "dxgi.dll" || name == "d3d11.dll") continue;
            if (!pick->info.imports_any(name)) {
                if (!f.dx11 && neighbours.size() < 60 && e.file_size(ec) >= 512 * 1024)
                    neighbours.push_back(e.path());
                continue;
            }
            const auto lib = pe::read(e.path());
            if (!lib.ok) continue;
            if (lib.bits != f.bits) {
                // Preserve the unsupported-renderer exclusion without
                // crediting any Direct3D imports from an incompatible DLL.
                Facts incompatible;
                if (note_apis(lib, incompatible)) f.other_api = true;
                continue;
            }
            // An engine's own player library is the renderer. A linked helper that merely imports
            // another API (video, browser or interface code) is not proof of how the game draws.
            if (name == "unityplayer.dll") engine_player = true;
            if (note_apis(lib, f) || name == "unityplayer.dll" || lib.imports_any("d3d11.dll"))
                renderers.push_back(e.path());
        }
    }
    // Still nothing: the program loads DirectX while running. Its name is then written inside the program.
    if (!f.dx11 && !f.dx12) {
        pick->search();
        f.dx11 = pick->text11;
        f.dx12 = pick->text12;
    }
    read_install(f);
    // A DLSS file beside our own settings file, in a game whose program never asks for DLSS, is what an earlier
    // NeuralAlias left behind, not the game's own.
    if (f.own_dlss && !f.installed) {
        bool ours = !dlss_dirs.empty();
        for (const fs::path& dir : dlss_dirs) if (dir.empty() || !fs::is_regular_file(dir / kOursMarker, ec)) ours = false;
        if (ours) {
            const auto asks = pe::find_texts(pick->path, { "nvngx_dlss", "nvsdk_ngx", "sl.interposer" });
            f.own_dlss = std::find(asks.begin(), asks.end(), true) != asks.end();
        }
    }
    if (!f.installed) {
        for (const char* n : { "dxgi.dll", "d3d11.dll" }) {
            const fs::path other = f.dir / n;
            if (!fs::is_regular_file(other, ec)) continue;
            f.foreign = "Another add-on";
            const std::string data = pe::slurp(other, 64u << 20);
            for (const std::string& word : catalog.addon_names) {
                std::string wide;
                for (const char c : word) { wide += c; wide += '\0'; }
                if (data.find(word) != std::string::npos || data.find(wide) != std::string::npos) { f.foreign = word; break; }
            }
            break;
        }
    }
    // UnityPlayer, for example, imports OpenGL but resolves Direct3D at runtime.
    // Skip expensive reads when an existing add-on or native DLSS already blocks installation.
    if (f.foreign.empty() && (f.installed || !f.own_dlss)) {
        // The bundled DirectX 12 runtime answers the question for free: look before reading whole libraries.
        if (f.dx11 && !f.dx12 && fs::is_regular_file(f.dir / "D3D12" / "D3D12Core.dll", ec)) f.dx12 = true;
        for (const auto& renderer : renderers) {
            if (f.dx12) break; // the DX12 build can also present DX11
            // Both names must come from the same library and the same Direct3D version.
            const auto hit = pe::find_texts(renderer, { "d3d11.dll", "d3d11createdevice", "d3d12.dll", "d3d12createdevice" });
            f.dx11 |= hit[0] && hit[1];
            f.dx12 |= hit[2] && hit[3];
        }
    }
    // No engine player was identified, so the renderer may be a plug-in the game loads while running.
    // When the program or a linked library already names an older or other API, only a dedicated DirectX
    // library counts: browser and overlay libraries import several APIs at once and say nothing about the
    // game, while a renderer plug-in beside a program that keeps an old API import is still a DirectX game.
    if (!f.dx11 && !f.dx12 && !engine_player) {
        const bool competing = f.dx9 || f.other_api;
        for (const auto& path : neighbours) {
            const auto lib = pe::read(path);
            if (!lib.ok || lib.bits != f.bits) continue;
            Facts own;
            const bool mixed = note_apis(lib, own);
            if (!competing) note_apis(lib, f);
            else if (!mixed) { f.dx11 = f.dx11 || own.dx11; f.dx12 = f.dx12 || own.dx12; }
        }
    }
    // Decide on the dual host only after collecting all sources of DX11 evidence.
    if (f.dx11 && !f.dx12) {
        if (fs::is_regular_file(f.dir / "D3D12" / "D3D12Core.dll", ec)) f.dx12 = true;
        else if (pick->info.ok) { pick->search(); f.dx12 = pick->text12; }
    }
    return f;
}

Build read_build(std::string_view package_json)
{
    Build b;
    json::Value root;
    if (!json::parse(package_json, root)) return b;
    const std::string commit = root.str("source_commit");
    b.hash = commit.substr(0, std::min<size_t>(7, commit.size()));
    if (const json::Value* files = root.get("files"); files && files->type == json::Value::Arr) {
        for (const auto& file : files->a) {
            std::string n = lower(file.str("name"));
            std::replace(n.begin(), n.end(), '\\', '/');
            if (n == "nvngx_dlss.dll") b.dlss = true;
            else if (n == "fsr316/amd_fidelityfx_upscaler_dx12.dll") b.fsr = true;
            else if (n == "dx11/neuralaliasdxgi.dll") b.dx11 = true;
            else if (n == "dx12/neuralaliasdxgi.dll") b.dx12 = true;
            else if (n == "x86/neuralaliasdxgi.dll") b.x86 = true;
        }
    }
    return b;
}

std::string label_for(std::string_view id)
{
    std::string out;
    bool cut = false;
    for (const char c : id) {
        if (out.size() >= 48) { cut = true; break; }
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) out += c;
        else if (!out.empty() && out.back() != '-') out += '-';
    }
    while (!out.empty() && out.back() == '-') out.pop_back();
    // Games found by their folder have long ids that can begin alike: a short fingerprint of the whole id keeps
    // their record folders apart. Launcher ids are short and keep the names they always had.
    if (cut && (id.rfind("path:", 0) == 0 || id.rfind("added:", 0) == 0)) {
        uint32_t h = 2166136261u;
        for (const char c : id) { h ^= (unsigned char)c; h *= 16777619u; }
        char tail[16];
        std::snprintf(tail, sizeof tail, "-%08x", (unsigned)h);
        out = out.substr(0, 40) + tail;
    }
    return out.empty() ? "game" : out;
}

std::string game_json(const LauncherGame& game, const Facts& f, const Catalog& catalog, const Build& build, std::string_view cover_url)
{
    using json::quote;
    const auto it = catalog.games.find(game.id);
    const CatalogEntry none;
    const CatalogEntry& known = it != catalog.games.end() ? it->second : none;
    std::string api;
    if (f.dx11 && f.dx12) api = "DX11/12";
    else if (f.dx12) api = "DX12";
    else if (f.dx11) api = "DX11";
    else if (f.dx9 && f.older_api_itself) api = "DX9";

    std::string out = "{\"id\":" + quote(game.id) + ",\"n\":" + quote(game.name) + ",\"api\":" + quote(api) + ",\"cover\":" + quote(cover_url);
    if (game.added) out += ",\"added\":true";
    const auto reason = [&](const char* kind, const std::string& why, const std::string& tip, bool risk = false) {
        out += std::string(",\"") + kind + "\":{\"why\":" + quote(why) + (tip.empty() ? "" : ",\"tip\":" + quote(tip)) + (risk ? ",\"risk\":true" : "") + "}";
    };
    if (f.installed) {
        out += ",\"inst\":{\"b\":" + quote(f.build) + ",\"parts\":[";
        for (size_t i = 0; i < f.parts.size(); ++i) out += (i ? "," : "") + quote(f.parts[i]);
        out += "]}";
    }
    // One reason, the first that applies. Red: it cannot be installed. Yellow: it can, with something to know.
    // Red only for what was read in the game's own folder just now, never for an entry in our list: what a game
    // does once it runs (its own anti-aliasing among it) is the running program's to handle.
    if (game.xbox)
        reason("block", "Xbox app games sit in a protected Windows folder.", "This Xbox app game is in a protected Windows folder, so NeuralAlias can't add its file there.");
    else if (f.own_dlss && !f.installed)
        reason("block", "This game has its own DLSS installation already.", "");
    else if (!f.foreign.empty())
        reason("block", f.foreign + " is already in this game's folder. Remove it first.",
               "Another add-on (" + f.foreign + ") already uses dxgi.dll in this game's folder. NeuralAlias never replaces it. Remove it first, then press Sync.");
    else if (f.bits == 32 && !build.x86)
        reason("block", "This is a 32-bit game. This build of NeuralAlias is for 64-bit games.", "");
    else if (!f.dx11 && !f.dx12 && f.older_api_itself) // a library that names one (video, browser) proves nothing: yellow below
        reason("block", "This game does not use DirectX 11 or 12.", "");
    else if ((f.dx12 && !build.dx12) || (!f.dx12 && !build.dx11))
        reason("block", "This build of NeuralAlias has no program for this kind of game.", "");
    else if (!f.anticheat.empty())
        reason("cav", "This game has anti-cheat. Don't play online with NeuralAlias installed.",
               "You can install NeuralAlias here. Online, the anti-cheat could flag it and put your account at risk, so uninstall it before you play online.", true);
    else if (!known.note.empty())
        reason("cav", known.note, "");
    else if (!game.caveat.empty())
        reason("cav", game.caveat, "");
    else if (known.verdict != "ok" && api.empty())
        reason("cav", "NeuralAlias can't tell if this game uses DirectX 11 or 12.", "Not tried yet. NeuralAlias only works in DirectX 11 and 12 games, and this one does not show which it uses.");
    else if (known.verdict != "ok")
        reason("cav", "Not tried yet on this game.", "");
    out += "}";
    return out;
}

} // namespace na::installer
