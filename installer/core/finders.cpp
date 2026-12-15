#include "finders.hpp"

#include "json.hpp"
#include "pe.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>

namespace na::installer {

namespace {

std::string u8(const fs::path& p)
{
    const auto s = p.u8string();
    return std::string(s.begin(), s.end());
}
fs::path from_u8(std::string_view s) { return fs::u8path(s.begin(), s.end()); }
bool has(std::string_view hay, std::string_view needle) { return hay.find(needle) != std::string_view::npos; }
bool starts(std::string_view s, std::string_view p) { return s.size() >= p.size() && s.compare(0, p.size(), p) == 0; }
bool ends(std::string_view s, std::string_view p) { return s.size() >= p.size() && s.compare(s.size() - p.size(), p.size(), p) == 0; }
std::string leaf(const fs::path& p) { return lower(u8(p.filename())); }

// Folders a game's program often sits in below the game's own top folder.
bool binary_folder(const std::string& n)
{
    static const char* const kNames[] = { "bin", "bin64", "bin32", "binaries", "binary", "win64", "win32", "x64", "x86", "x86_64", "amd64", "win_x64",
        "win_x86", "windows", "windows_x64", "retail", "shipping", "release", "final", "exe", "executable", "executables", "program", "launch", "system",
        "system64", "game_bin", "bin_x64", "bin_x86", "binaries_x64", "pc", "client", "gamebin" };
    for (const char* k : kNames) if (n == k) return true;
    return false;
}

// Folders that hold many games side by side: a game's program never climbs into one of these.
bool holder_folder(const std::string& n)
{
    return n == "common" || n == "games" || n == "game library" || n == "steamapps" || n == "steamlibrary" || n == "program files" || n == "program files (x86)"
        || n == "xboxgames" || n == "epic games" || n == "gog games" || n == "library" || n == "modifiablewindowsapps" || n == "apps";
}

// Names a game root can't usefully be called by.
bool plain_folder(const std::string& n)
{
    return binary_folder(n) || n == "game" || n == "content" || n == "windowsnoeditor" || n == "windowsclient" || n == "windowsserver" || n == "data";
}

// Data archive extensions games pack their worlds in; ordinary programs rarely ship many of them.
bool archive_ext(const std::string& n)
{
    static const char* const kExt[] = { ".pak", ".vpk", ".wad", ".forge", ".rpf", ".big", ".arc", ".bdt", ".pck", ".assets", ".bsa", ".ba2", ".cpk",
        ".bundle", ".dz", ".sga", ".gob", ".pk3", ".pk4", ".rgssad", ".xp3", ".npk", ".blob", ".pkg", ".ucas", ".utoc", ".resources", ".toc", ".sb", ".cas",
        ".archive", ".bin2", ".dat1", ".sabpak", ".grp", ".vfs", ".ff", ".xpk", ".idx" };
    for (const char* e : kExt) if (ends(n, e)) return true;
    return false;
}

struct Sign { const char* name; int weight; bool prefix; };
// File names (lower case) and what they say about a folder. Exact unless `prefix`.
const Sign kFileSigns[] = {
    // Engines.
    { "unityplayer.dll", 3, false }, { "gameassembly.dll", 3, false }, { "unitycrashhandler64.exe", 3, false }, { "unitycrashhandler32.exe", 3, false },
    // Store and online libraries only games ship.
    { "steam_api.dll", 3, false }, { "steam_api64.dll", 3, false }, { "steam_appid.txt", 3, false },
    { "eossdk-win64-shipping.dll", 3, false }, { "eossdk-win32-shipping.dll", 3, false }, { "galaxy.dll", 3, false }, { "galaxy64.dll", 3, false },
    { "goggame-", 3, true }, { "gog.ico", 2, false }, { "uplay_r1_loader64.dll", 3, false }, { "uplay_r1_loader.dll", 3, false },
    { "upc_r2_loader64.dll", 3, false }, { "uplay_r2_loader64.dll", 3, false }, { "installerdata.xml", 3, false }, { "discord_game_sdk.dll", 3, false },
    { "xgameruntime.dll", 2, false }, { "microsoftgame.config", 3, false }, { "appxmanifest.xml", 1, false },
    // Graphics middleware made for games.
    { "amd_ags_x64.dll", 3, false }, { "amd_ags_x86.dll", 3, false }, { "gfsdk_", 3, true }, { "nvngx_dlss.dll", 3, false }, { "sl.interposer.dll", 3, false },
    { "libxess.dll", 3, false }, { "amd_fidelityfx_", 3, true }, { "ffx_fsr", 3, true }, { "nvapi64.dll", 1, false }, { "nvlowlatencyvk.dll", 2, false },
    { "physx", 2, true }, { "apex_", 2, true }, { "nvtt", 1, true }, { "granite", 1, true }, { "oo2core_", 2, true }, { "oo2tex", 2, true },
    // Video and sound middleware made for games.
    { "bink2w64.dll", 3, false }, { "binkw64.dll", 3, false }, { "bink2w32.dll", 3, false }, { "binkw32.dll", 3, false }, { "bink", 1, true },
    { "fmod", 2, true }, { "aksoundengine", 3, true }, { "wwise", 2, true }, { "criware", 2, true }, { "cri_", 1, true }, { "xaudio2_7.dll", 1, false },
    { "openal32.dll", 1, false }, { "xinput1_3.dll", 2, false }, { "xinput9_1_0.dll", 1, false },
    // Other add-ons a player put there for a game.
    { "reshade.ini", 3, false }, { "reshade.log", 3, false }, { "reshade-shaders", 3, false }, { "dxgi.log", 1, false }, { "enbseries.ini", 3, false },
    { "d3d9.log", 1, false }, { "specialk.ini", 3, false }, { "dxvk.conf", 2, false },
    // Crash reporters that only games carry.
    { "crashreportclient.exe", 2, false }, { "unitycrashhandler", 2, true }, { "bugsplat", 1, true },
};
// Folder names and what they say.
const Sign kFolderSigns[] = {
    { "engine", 1, false }, { "paks", 3, false }, { ".egstore", 3, false }, { "__installer", 3, false }, { "steam_settings", 3, false },
    { "reshade-shaders", 3, false }, { "shadercache", 1, false }, { "saves", 1, false }, { "savegames", 2, false }, { "mods", 1, false },
    { "movies", 1, false }, { "cinematics", 1, false }, { "maps", 1, false }, { "levels", 1, false }, { "shaders", 1, false }, { "textures", 1, false },
    { "sound", 1, false }, { "sounds", 1, false }, { "audio", 1, false }, { "music", 1, false }, { "localization", 1, false }, { "content", 1, false },
};
// Signs of an ordinary program (browser shells, office and creative tools).
const Sign kNotGame[] = {
    { "app.asar", -4, false }, { "electron.exe", -4, false }, { "chrome_elf.dll", -1, false }, { "qt5core.dll", -2, false }, { "qt6core.dll", -2, false },
    { "msedgewebview2.exe", -2, false }, { "python3", -1, true }, { "jvm.dll", -1, false },
};

int sign_weight(const Sign* list, size_t count, const std::string& n, std::string* hit)
{
    for (size_t i = 0; i < count; ++i) {
        const Sign& s = list[i];
        if (s.prefix ? starts(n, s.name) : n == s.name) { if (hit) *hit = s.name; return s.weight; }
    }
    return 0;
}

} // namespace

std::string path_key(const fs::path& p)
{
    std::string k = lower(u8(p.lexically_normal()));
    std::replace(k.begin(), k.end(), '/', '\\');
    while (k.size() > 3 && k.back() == '\\') k.pop_back();
    return k;
}

bool path_inside(std::string_view inner, std::string_view outer)
{
    if (outer.empty() || inner.size() < outer.size() || inner.compare(0, outer.size(), outer) != 0) return false;
    return inner.size() == outer.size() || inner[outer.size()] == '\\' || outer.back() == '\\';
}

bool system_path(const fs::path& p)
{
    const std::string k = path_key(p);
    static const char* const kParts[] = { "\\windows\\", "\\windowsapps\\deleted", "\\$recycle.bin", "\\system volume information", "\\programdata\\microsoft\\",
        "\\programdata\\package cache", "\\appdata\\local\\temp\\", "\\appdata\\local\\microsoft\\", "\\appdata\\roaming\\microsoft\\", "\\windows.old\\",
        "\\common files\\", "\\microsoft office", "\\microsoft visual studio", "\\windows kits\\", "\\windows defender", "\\windowspowershell",
        "\\internet explorer", "\\$windows.~", "\\nvidia corporation\\", "\\amd\\cnext", "\\intel\\", "\\dotnet\\", "\\microsoft sdks", "\\reference assemblies",
        "\\msbuild\\", "\\windows nt\\", "\\windows mail", "\\windows media player", "\\windows photo viewer", "\\windows sidebar", "\\microsoft\\edge",
        "\\microsoft\\onedrive", "\\packages\\microsoft.", "\\downloads\\" };
    const std::string tail = k + "\\";
    for (const char* part : kParts) if (has(tail, part)) return true;
    return false;
}

bool container_name(std::string_view n)
{
    static const char* const kWords[] = { "game", "steam", "epic", "gog", "origin", "ubisoft", "uplay", "rockstar", "battle.net", "blizzard", "amazon",
        "itch", "riot", "bethesda", "xbox", "library", "librar", "spiele", "jeux", "juegos", "giochi", "jogos", "gry", "hry", "launcher", "ea app", "ea desktop",
        "ea games", "electronic arts", "humble", "legendary", "heroic", "playnite", "lutris", "emulat", "modifiablewindowsapps", "common", "apps" };
    for (const char* w : kWords) if (has(n, w)) return true;
    return n == "ea";
}

fs::path game_root_for_exe(const fs::path& exe)
{
    std::error_code ec;
    fs::path dir = exe.parent_path();
    bool climbed = false;
    for (int i = 0; i < 4; ++i) {
        const std::string n = leaf(dir);
        const fs::path up = dir.parent_path();
        if (up.empty() || up == dir || !up.has_relative_path()) break; // never the top of a drive
        const bool bin = binary_folder(n) || (climbed && n == "game");
        if (!bin || holder_folder(leaf(up))) break;
        dir = up;
        climbed = true;
    }
    // An engine project folder (<root>\<project>\Binaries\Win64) sits beside the engine's own folder.
    const fs::path up = dir.parent_path();
    if (climbed && !up.empty() && up != dir && up.has_relative_path() && fs::is_directory(up / "Engine", ec) && leaf(dir) != "engine" && !holder_folder(leaf(up)))
        dir = up;
    return dir;
}

std::string name_for_root(const fs::path& root)
{
    fs::path at = root;
    for (int i = 0; i < 3 && plain_folder(leaf(at)) && at.has_relative_path() && at.parent_path() != at; ++i) at = at.parent_path();
    std::string name = u8(at.filename());
    std::replace(name.begin(), name.end(), '_', ' ');
    return name.empty() ? u8(root.filename()) : name;
}

Evidence game_evidence(const fs::path& root, const fs::path& exe)
{
    Evidence ev;
    std::error_code ec;
    int archives = 0;
    bool engine = false, project = false;
    const auto note = [&](int w, const std::string& what) {
        if (!w) return;
        ev.score += w;
        if (ev.signs.size() < 12) ev.signs.push_back(what);
    };
    const auto file = [&](const std::string& n) {
        std::string hit;
        if (int w = sign_weight(kFileSigns, sizeof kFileSigns / sizeof *kFileSigns, n, &hit)) note(w, hit);
        if (int w = sign_weight(kNotGame, sizeof kNotGame / sizeof *kNotGame, n, &hit)) note(w, hit);
        if (archive_ext(n)) ++archives;
        if (ends(n, "-shipping.exe")) note(3, "engine shipping program");
    };
    int weak_folders = 0; // folder names like "music" or "maps" also appear in other programs: together they count at most 2
    const auto folder = [&](const fs::path& p, const std::string& n) {
        std::string hit;
        if (int w = sign_weight(kFolderSigns, sizeof kFolderSigns / sizeof *kFolderSigns, n, &hit)) {
            if (w > 1) note(w, hit);
            else if (weak_folders < 2) { ++weak_folders; note(w, hit); }
        }
        if (n == "engine") engine = true;
        if (ends(n, "_data") && (fs::is_regular_file(p / "globalgamemanagers", ec) || fs::is_regular_file(p / "data.unity3d", ec) || fs::is_directory(p / "Managed", ec)))
            note(4, "engine data folder");
        if (fs::is_directory(p / "Content" / "Paks", ec) || fs::is_directory(p / "Binaries" / "Win64", ec)) project = true;
    };
    std::vector<fs::path> subs;
    size_t seen = 0;
    for (fs::directory_iterator it(root, fs::directory_options::skip_permission_denied, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        if (++seen > 3000) break;
        const std::string n = leaf(it->path());
        std::error_code e2;
        if (it->is_directory(e2)) { folder(it->path(), n); if (subs.size() < 40) subs.push_back(it->path()); }
        else file(n);
    }
    // One level down, files only: many games keep their libraries in a bin or data folder.
    for (const fs::path& sub : subs) {
        size_t here = 0;
        std::error_code e;
        for (fs::directory_iterator it(sub, fs::directory_options::skip_permission_denied, e); !e && it != fs::directory_iterator(); it.increment(e)) {
            if (++here > 400) break;
            std::error_code e2;
            if (it->is_directory(e2)) {
                const std::string n = leaf(it->path());
                if (n == "paks" || n == "reshade-shaders" || n == "__installer") note(2, n);
                continue;
            }
            file(leaf(it->path()));
        }
    }
    if (engine && project) note(3, "engine and project folders");
    if (archives >= 3) note(2, "data archives");
    else if (archives) note(1, "a data archive");
    // What the program itself asks Windows for: game controllers and older input are signs of a game.
    if (!exe.empty()) {
        const pe::Info info = pe::read(exe);
        for (const std::string& n : info.imports) {
            if (starts(n, "xinput")) { note(2, "game controller library"); break; }
        }
        if (info.imports_any("dinput8.dll")) note(1, "direct input");
        if (info.imports_any("steam_api64.dll") || info.imports_any("steam_api.dll")) note(3, "store library");
    }
    return ev;
}

std::vector<fs::path> sweep_drive(const fs::path& drive_root, bool system_drive, size_t limit)
{
    std::vector<fs::path> out;
    std::error_code ec;
    const auto list = [&](const fs::path& dir) {
        std::vector<fs::path> kids;
        std::error_code e;
        for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, e); !e && it != fs::directory_iterator(); it.increment(e)) {
            std::error_code e2;
            if (!it->is_directory(e2)) continue;
            const std::string n = leaf(it->path());
            if (n.empty() || n[0] == '$' || n[0] == '.' || n == "system volume information" || n == "windows" || n == "windows.old" || n == "recovery"
                || n == "perflogs" || n == "programdata" || n == "users" || n == "documents and settings" || n == "msocache" || n == "config.msi"
                || n == "boot" || n == "windowsapps" || n == "wpsystem" || n == "common files" || n == "microsoft" || n == "windows nt"
                || starts(n, "windows ") || starts(n, "microsoft") || n == "internet explorer" || n == "nvidia corporation" || n == "drivers"
                || n == "intel" || n == "amd" || n == "dell" || n == "hp" || n == "lenovo" || n == "onedrivetemp")
                continue;
            if (kids.size() < 600) kids.push_back(it->path());
        }
        return kids;
    };
    // Deepest first: a folder's games before the folder itself.
    std::function<void(const fs::path&, int)> expand = [&](const fs::path& dir, int depth) {
        if (out.size() >= limit) return;
        const std::string n = leaf(dir);
        // A Steam library anywhere: its games sit in steamapps\common.
        if (fs::is_directory(dir / "steamapps" / "common", ec)) {
            for (const fs::path& g : list(dir / "steamapps" / "common")) if (out.size() < limit) out.push_back(g);
            return;
        }
        if (n == "steamapps") {
            for (const fs::path& g : list(dir / "common")) if (out.size() < limit) out.push_back(g);
            return;
        }
        bool holder = depth == 0 || container_name(n) || n == "program files" || n == "program files (x86)";
        // A publisher's folder holds its games one level down and has no program of its own at the top.
        if (!holder && depth <= 2) {
            bool program = false;
            std::error_code e;
            size_t looked = 0;
            for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, e); !e && it != fs::directory_iterator() && ++looked < 400; it.increment(e))
                if (ends(leaf(it->path()), ".exe")) { program = true; break; }
            holder = !program;
        }
        if (holder && depth < 4) for (const fs::path& k : list(dir)) expand(k, depth + 1);
        if (depth > 0 && out.size() < limit) out.push_back(dir);
    };
    if (!system_drive) { expand(drive_root, 0); return out; }
    // The Windows drive: only folders made for programs and games, never the whole drive.
    for (const fs::path& top : list(drive_root)) {
        const std::string n = leaf(top);
        if (n == "program files" || n == "program files (x86)" || container_name(n) || fs::is_directory(top / "steamapps", ec)) expand(top, 1);
    }
    return out;
}

std::vector<LauncherGame> epic_installed_list(std::string_view text)
{
    std::vector<LauncherGame> out;
    json::Value root;
    if (!json::parse(text, root)) return out;
    const json::Value* list = root.get("InstallationList");
    if (!list || list->type != json::Value::Arr) return out;
    for (const json::Value& e : list->a) {
        const std::string where = e.str("InstallLocation"), app = e.str("AppName");
        if (where.empty() || app.empty()) continue;
        LauncherGame g;
        g.id = "epic:" + app;
        g.root = from_u8(where);
        g.name = name_for_root(g.root);
        out.push_back(std::move(g));
    }
    return out;
}

std::vector<LauncherGame> legendary_installed(std::string_view text)
{
    std::vector<LauncherGame> out;
    json::Value root;
    if (!json::parse(text, root) || root.type != json::Value::Obj) return out;
    for (const auto& kv : root.o) {
        const json::Value& e = kv.second;
        const std::string where = e.str("install_path"), title = e.str("title"), exe = e.str("executable"), platform = lower(e.str("platform"));
        if (where.empty() || (!platform.empty() && platform != "windows" && platform != "win32")) continue;
        LauncherGame g;
        g.id = "epic:" + kv.first;
        g.root = from_u8(where);
        g.name = title.empty() ? name_for_root(g.root) : title;
        g.exe_hint = exe;
        out.push_back(std::move(g));
    }
    return out;
}

std::vector<LauncherGame> heroic_gog_installed(std::string_view text)
{
    std::vector<LauncherGame> out;
    json::Value root;
    if (!json::parse(text, root)) return out;
    const json::Value* list = root.get("installed");
    if (!list || list->type != json::Value::Arr) return out;
    for (const json::Value& e : list->a) {
        const std::string where = e.str("install_path"), app = e.str("appName"), platform = lower(e.str("platform"));
        if (where.empty() || app.empty() || (!platform.empty() && platform != "windows")) continue;
        LauncherGame g;
        g.id = "gog:" + app;
        g.root = from_u8(where);
        g.name = name_for_root(g.root);
        out.push_back(std::move(g));
    }
    return out;
}

std::vector<std::string> gaming_root_folders(std::string_view bytes)
{
    // "RGBX", a count, then folder names as wide text, each ending in a zero.
    std::vector<std::string> out;
    if (bytes.size() < 10 || bytes.compare(0, 4, "RGBX") != 0) return out;
    std::string cur;
    for (size_t i = 8; i + 1 < bytes.size(); i += 2) {
        const uint32_t c = (unsigned char)bytes[i] | ((uint32_t)(unsigned char)bytes[i + 1] << 8);
        if (c == 0) { if (!cur.empty()) out.push_back(cur); cur.clear(); if (out.size() >= 16) break; continue; }
        if (c < 0x20) { cur.clear(); continue; }
        if (c < 0x80) cur += char(c);
        else if (c < 0x800) { cur += char(0xC0 | (c >> 6)); cur += char(0x80 | (c & 0x3F)); }
        else { cur += char(0xE0 | (c >> 12)); cur += char(0x80 | ((c >> 6) & 0x3F)); cur += char(0x80 | (c & 0x3F)); }
    }
    if (!cur.empty()) out.push_back(cur);
    for (std::string& f : out) { std::replace(f.begin(), f.end(), '/', '\\'); while (!f.empty() && f.front() == '\\') f.erase(0, 1); }
    out.erase(std::remove_if(out.begin(), out.end(), [](const std::string& f) { return f.empty() || f.find(':') != std::string::npos; }), out.end());
    return out;
}

} // namespace na::installer
