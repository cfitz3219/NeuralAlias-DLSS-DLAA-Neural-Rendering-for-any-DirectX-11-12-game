#include "finders.hpp"

#include "json.hpp"
#include "pe.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <set>

namespace na::installer {

namespace {

std::string u8(const fs::path& p)
{
    const auto s = p.u8string();
    return std::string(s.begin(), s.end());
}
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
    return binary_folder(n) || n == "game" || n == "content" || n == "windowsnoeditor" || n == "windowsclient" || n == "windowsserver" || n == "data"
        || (n.size() > 2 && n.front() == '_' && n.back() == '_') // a store's own folder for one edition of a game
        || (has(n, ".") && n.find_first_not_of("0123456789.-_") == std::string::npos); // only a version number
}

// Data archives. Some formats exist only in games; the others also appear in ordinary programs.
bool ends_any(const std::string& n, std::initializer_list<const char*> list)
{
    for (const char* e : list) if (ends(n, e)) return true;
    return false;
}
bool game_archive(const std::string& n)
{
    return ends_any(n, { ".vpk", ".forge", ".rpf", ".bsa", ".ba2", ".ucas", ".utoc", ".pk3", ".pk4", ".rgssad", ".rgss3a", ".xp3", ".ggpk", ".rpa",
        ".cas", ".sga", ".sabpak", ".cpk", ".wad", ".wad.client" });
}
bool archive_ext(const std::string& n)
{
    return ends_any(n, { ".pak", ".big", ".arc", ".bdt", ".pck", ".assets", ".bundle", ".dz", ".gob", ".npk", ".blob", ".pkg", ".resources", ".toc", ".sb",
        ".archive", ".bin2", ".dat0", ".dat1", ".grp", ".vfs", ".ff", ".xpk", ".pack", ".win", ".streamed" });
}
bool browser_part(const std::string& n) { return n == "app.asar" || n == "electron.exe" || n == "chrome_elf.dll" || n == "libcef.dll" || starts(n, "chrome_"); }

// What kind of thing a sign is. Engine: only games are built with it. Store: a store's library, which the stores' own
// programs carry too. Picture: upscaling and graphics card libraries, which creative tools carry too. Those last two
// can support other signs, but never make a game on their own beside a built-in browser or in a tool.
enum Kind { Other, Engine, Store, Picture };
struct Sign { const char* name; int weight; bool prefix; Kind kind = Other; };
// File names (lower case) and what they say about a folder. Exact unless `prefix`.
const Sign kFileSigns[] = {
    // Engines, and the files only their finished games hold.
    { "unityplayer.dll", 3, false, Engine }, { "gameassembly.dll", 3, false, Engine }, { "fna.dll", 3, false, Engine }, { "monogame.framework.dll", 3, false, Engine },
    { "gameinfo.txt", 3, false, Engine }, { "data.win", 3, false, Engine }, { ".build.info", 3, false, Engine }, { "rpg_core.js", 3, false, Engine },
    { "rmmz_core.js", 3, false, Engine }, { "layout.toc", 3, false, Engine }, { "unitycrashhandler", 1, true },
    // Store and online libraries.
    { "steam_api.dll", 3, false, Store }, { "steam_api64.dll", 3, false, Store }, { "steam_appid.txt", 3, false, Store },
    { "eossdk-win64-shipping.dll", 3, false, Store }, { "eossdk-win32-shipping.dll", 3, false, Store }, { "galaxy.dll", 3, false, Store }, { "galaxy64.dll", 3, false, Store },
    { "goggame-", 3, true }, { "gog.ico", 2, false }, { "uplay_r1_loader64.dll", 3, false, Store }, { "uplay_r1_loader.dll", 3, false, Store },
    { "upc_r2_loader64.dll", 3, false, Store }, { "uplay_r2_loader64.dll", 3, false, Store }, { "installerdata.xml", 3, false }, { "discord_game_sdk.dll", 2, false, Store },
    { "xgameruntime.dll", 2, false }, { "microsoftgame.config", 3, false }, { "appxmanifest.xml", 1, false },
    // Graphics libraries.
    { "amd_ags_x64.dll", 1, false, Picture }, { "amd_ags_x86.dll", 1, false, Picture }, { "gfsdk_", 1, true, Picture }, { "nvngx_dlss.dll", 1, false, Picture },
    { "sl.interposer.dll", 1, false, Picture }, { "libxess.dll", 1, false, Picture }, { "amd_fidelityfx_", 1, true, Picture }, { "ffx_fsr", 1, true, Picture },
    { "nvapi64.dll", 1, false, Picture }, { "nvlowlatencyvk.dll", 1, false, Picture },
    { "physx", 2, true }, { "apex_", 2, true }, { "nvtt", 1, true }, { "granite", 1, true }, { "oo2core_", 2, true }, { "oo2tex", 2, true },
    // Video and sound middleware made for games.
    { "bink2w64.dll", 3, false }, { "binkw64.dll", 3, false }, { "bink2w32.dll", 3, false }, { "binkw32.dll", 3, false }, { "bink", 1, true },
    { "fmod", 2, true }, { "aksoundengine", 3, true }, { "wwise", 2, true }, { "criware", 2, true }, { "cri_", 1, true }, { "xaudio2_7.dll", 1, false },
    { "openal32.dll", 1, false }, { "xinput1_3.dll", 2, false }, { "xinput9_1_0.dll", 1, false },
    // Other add-ons a player put there for a game.
    { "reshade.ini", 3, false }, { "reshade.log", 3, false }, { "dxgi.log", 1, false }, { "enbseries.ini", 3, false },
    { "d3d9.log", 1, false }, { "specialk.ini", 3, false }, { "dxvk.conf", 2, false },
    // Crash reporters that only games carry.
    { "crashreportclient.exe", 2, false }, { "bugsplat", 1, true },
};
// Folder names and what they say.
const Sign kFolderSigns[] = {
    { "engine", 1, false }, { "paks", 3, false, Engine }, { "renpy", 3, false, Engine }, { "gameguard", 3, false }, { ".egstore", 1, false }, { "__installer", 3, false }, { "steam_settings", 3, false },
    { "reshade-shaders", 3, false }, { "shadercache", 1, false }, { "saves", 1, false }, { "savegames", 2, false }, { "mods", 1, false },
    { "movies", 1, false }, { "cinematics", 1, false }, { "maps", 1, false }, { "levels", 1, false }, { "shaders", 1, false }, { "textures", 1, false },
    { "sound", 1, false }, { "sounds", 1, false }, { "audio", 1, false }, { "music", 1, false }, { "localization", 1, false }, { "content", 1, false },
};
// Signs of an ordinary program (browser shells, office and creative tools).
const Sign kNotGame[] = {
    { "app.asar", -4, false }, { "electron.exe", -4, false }, { "qt5core.dll", -2, false }, { "qt6core.dll", -2, false },
    { "msedgewebview2.exe", -2, false }, { "python3", -1, true }, { "jvm.dll", -1, false }, { "opencolorio", -2, true }, { "openimageio", -2, true },
};

const Sign* find_sign(const Sign* list, size_t count, const std::string& n)
{
    for (size_t i = 0; i < count; ++i) if (list[i].prefix ? starts(n, list[i].name) : n == list[i].name) return &list[i];
    return nullptr;
}
template <size_t N> const Sign* find_sign(const Sign (&list)[N], const std::string& n) { return find_sign(list, N, n); }
constexpr uintmax_t kBigData = 200ull << 20;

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
    // A hidden working folder in someone's own files (".cache", ".vscode"): programs keep their parts there.
    if (const size_t users = k.find("\\users\\"); users != std::string::npos && k.find("\\.", users) != std::string::npos) return true;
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
    std::set<std::string> counted; // the same library in several folders says it once
    int archives = 0, paks = 0, big = 0, weak_folders = 0, store = 0, picture = 0;
    bool engine_folder = false, project = false, browser = false;
    const auto note = [&](int w, const std::string& what, Kind kind = Other) {
        if (!w || !counted.insert(what).second) return;
        if (kind == Store) store += w;
        else if (kind == Picture) picture += w;
        else ev.score += w;
        if (kind == Engine) ev.engine = true;
        if (ev.signs.size() < 12) ev.signs.push_back(what);
    };
    const auto file = [&](const fs::directory_entry& e, const std::string& n) {
        if (const Sign* s = find_sign(kFileSigns, n)) note(s->weight, s->name, s->kind);
        if (const Sign* s = find_sign(kNotGame, n)) note(s->weight, s->name);
        if (browser_part(n)) browser = true;
        if (game_archive(n)) note(3, "game data archives", Engine);
        else if (archive_ext(n)) ++(ends(n, ".pak") ? paks : archives);
        if (ends(n, "-shipping.exe")) note(2, "engine shipping program");
        // Worlds, sounds and pictures make files that few other programs come near. Known non-game formats are left out.
        if (big < 3 && !ends_any(n, { ".exe", ".dll", ".zip", ".7z", ".rar", ".iso", ".msi", ".cab", ".pdb", ".lib", ".vhd", ".vhdx", ".vmdk", ".vdi", ".mp4", ".mkv",
                ".avi", ".mov", ".wav", ".safetensors", ".gguf", ".onnx", ".pth", ".db", ".log", ".dmp", ".bak", ".tmp" })) {
            std::error_code e2;
            const auto size = e.file_size(e2);
            if (!e2 && size >= kBigData) ++big;
        }
    };
    const auto folder = [&](const fs::path& p, const std::string& n) {
        if (const Sign* s = find_sign(kFolderSigns, n)) {
            if (s->weight > 1) note(s->weight, s->name, s->kind);
            else if (weak_folders < 2 && !counted.count(s->name)) { ++weak_folders; note(1, s->name); } // "music" or "maps" also appear in other programs
        }
        if (n == "engine") engine_folder = true;
        if (ends(n, "_data") && (fs::is_regular_file(p / "globalgamemanagers", ec) || fs::is_regular_file(p / "data.unity3d", ec) || fs::is_directory(p / "Managed", ec)))
            note(4, "engine data folder", Engine);
        if (fs::is_directory(p / "Content" / "Paks", ec)) project = true;
        if (fs::is_regular_file(p / "js" / "rpg_core.js", ec) || fs::is_regular_file(p / "js" / "rmmz_core.js", ec)) note(4, "engine script", Engine);
    };
    const auto look = [&](const fs::path& dir, size_t most, std::vector<fs::path>* subs) {
        size_t seen = 0;
        std::error_code e;
        for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, e); !e && it != fs::directory_iterator(); it.increment(e)) {
            if (++seen > most) break;
            const std::string n = leaf(it->path());
            std::error_code e2;
            if (!it->is_directory(e2)) { file(*it, n); continue; }
            if (subs) { folder(it->path(), n); if (subs->size() < 40) subs->push_back(it->path()); }
            else if (n == "paks") note(3, n, Engine);
            else if (n == "reshade-shaders" || n == "__installer") note(2, n);
        }
    };
    // The top folder, then one level down: many games keep their libraries in a bin or data folder.
    std::vector<fs::path> subs;
    look(root, 3000, &subs);
    for (const fs::path& sub : subs) look(sub, 400, nullptr);
    // Beside the program itself, when that sits deeper.
    if (!exe.empty()) {
        const fs::path dir = exe.parent_path();
        if (path_inside(path_key(dir), path_key(root)) && dir != root && std::find(subs.begin(), subs.end(), dir) == subs.end()) look(dir, 400, nullptr);
    }
    if (project) note(engine_folder ? 4 : 3, "engine project with packed data", Engine);
    // A browser built into a program brings .pak files of its own, and folders of sounds and content are nothing
    // special beside one.
    if (browser && !ev.engine) ev.score -= weak_folders;
    else archives += paks;
    if (archives >= 3) note(2, "data archives");
    else if (archives) note(1, "a data archive");
    if (big) note(big >= 3 ? 2 : 1, "very large data files");
    // What the program itself asks Windows for: game controllers and older input are signs of a game, though a
    // program that only maps controllers asks for them too, so they never decide alone.
    if (!exe.empty()) {
        const pe::Info info = pe::read(exe);
        bool pad = false;
        for (const std::string& n : info.imports) if (starts(n, "xinput")) pad = true;
        if (pad) note(2, "game controller library");
        else if (info.imports_any("dinput8.dll")) note(1, "direct input");
        if (info.imports_any("steam_api64.dll") || info.imports_any("steam_api.dll")) note(3, "store library", Store);
        for (const std::string& n : info.imports) if (starts(n, "x3daudio")) { note(1, "3D sound"); break; }
    }
    // A program that is a browser inside and shows no engine is a store's or a service's window: its store library
    // is how it serves games, not a sign of being one.
    if (browser && !ev.engine) store = std::min(store, 1);
    // The DLSS file beside our own settings file is the copy we brought, not a sign of a game.
    if (counted.count("nvngx_dlss.dll") && fs::is_regular_file((exe.empty() ? root : exe.parent_path()) / "NeuralAliasHost.ini", ec)) --picture;
    ev.score += std::min(store, 6) + std::min(picture, 2);
    return ev;
}

namespace {
bool listed(const std::vector<std::string>& names, const std::string& stem) { return std::find(names.begin(), names.end(), stem) != names.end(); }
} // namespace

std::string not_a_game(const fs::path& root, const fs::path& exe, const Catalog& catalog, bool any_name)
{
    const std::string stem = lower(u8(exe.stem()));
    if (listed(catalog.program_homes, stem) || (any_name && listed(catalog.not_game_programs, stem))) return "its program is " + stem;
    // Whatever program was picked, a folder that holds a store's client or an editor is that program's own home.
    std::vector<fs::path> dirs{ exe.parent_path() };
    // The client's own parts sit one level inside its home. Its games sit deeper, in a folder made for games.
    fs::path beside;
    if (any_name) {
        dirs.push_back(root);
        const fs::path up = root.parent_path();
        if (up.has_relative_path() && !ends(leaf(up), "games") && leaf(root) != "games") dirs.push_back(beside = up);
    }
    for (const fs::path& dir : dirs) {
        size_t seen = 0;
        std::error_code ec;
        for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec); !ec && it != fs::directory_iterator() && ++seen < 3000; it.increment(ec)) {
            const std::string n = leaf(it->path());
            if (ends(n, ".exe") && listed(catalog.program_homes, n.substr(0, n.size() - 4)))
                return (dir == beside ? "it is a part of " : "it is the home of ") + n;
        }
    }
    return {};
}

Verdict judge(const LauncherGame& found, const Facts& facts, const Catalog& catalog)
{
    Verdict v;
    const fs::path exe = facts.found ? facts.dir / path_from_utf8(facts.exe) : found.exe_path;
    if (!exe.empty()) v.why = not_a_game(found.root, exe, catalog, true);
    v.evidence = game_evidence(found.root, exe);
    const int score = v.evidence.score + found.vouched;
    // Stays listed while NeuralAlias is installed, so it can be removed. NeuralAlias files with no installation
    // record in a folder without one sign of a game are a leftover copy, not an installation.
    if (facts.installed && (!facts.record.empty() || (v.why.empty() && score > 0))) { v.why.clear(); v.game = true; return v; }
    if (!v.why.empty()) return v;
    const bool draws = facts.dx9 || facts.dx11 || facts.dx12 || facts.other_api;
    if (score < kGameEvidence) v.why = "too few signs of a game";
    else if (facts.found && !draws && !v.evidence.engine && found.vouched < kGameEvidence) v.why = "its program draws with no graphics library";
    else v.game = true;
    return v;
}

bool store_uninstaller(std::string_view command, const Catalog& catalog)
{
    std::string text = lower(command);
    const size_t exe = text.find(".exe");
    if (exe == std::string::npos) return false;
    text.resize(exe);
    if (const size_t slash = text.find_last_of("\\/"); slash != std::string::npos) text.erase(0, slash + 1);
    return listed(catalog.store_uninstallers, text);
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
        if (depth > 0 && out.size() < limit && n != "program files" && n != "program files (x86)") out.push_back(dir);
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
        g.root = path_from_utf8(where);
        if (g.root.empty()) continue;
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
        g.root = path_from_utf8(where);
        if (g.root.empty()) continue;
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
        g.root = path_from_utf8(where);
        if (g.root.empty()) continue;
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
