// What the desktop installer knows about one game, and how it gets there from files on disk.
// Nothing here names a game: facts come from the game's own folder, and anything learned from our own tests
// lives in the catalog file (data), keyed by the launcher's own id for the game.
#pragma once
#include "json.hpp"

#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace na::installer {

namespace fs = std::filesystem;

// ---- launcher files -------------------------------------------------------------------------------------------
// Valve's text format (libraryfolders.vdf, appmanifest_*.acf): quoted keys with a quoted value or a { block }.
struct Vdf {
    std::string value;
    std::vector<std::pair<std::string, Vdf>> kids;
    const Vdf* get(std::string_view key) const; // key match ignores case, as Steam does
    std::string str(std::string_view key) const;
};
bool parse_vdf(std::string_view text, Vdf& out);

struct LauncherGame {
    std::string id;        // e.g. "steam:476600", "epic:<name>", "folder:<path>"
    std::string name;
    fs::path root;         // the game's install folder
    std::string exe_hint;  // the launcher's own idea of the program, relative to root; may be empty
    fs::path cover;        // a cover picture on disk; may be empty
    bool xbox = false;     // a game in a protected Windows folder (WindowsApps): nothing can be added beside it
    fs::path exe_path;     // the exact program, when the hand that found the game knows it (shortcut, Windows' records, the player)
    std::string hand;      // which hand found it first (shown in the scan log, never in the window)
    bool added = false;    // the player added it themselves
    bool generic = false;  // found by a hand that also sees programs that are not games: needs game evidence
    int vouched = 0;       // game evidence the hand's own record carries (Windows listing it as a game, for example)
    std::string caveat;    // something to know before installing, shown yellow when nothing more important applies
};
// Library folders named by Steam's libraryfolders.vdf text (the Steam folder itself is added by the caller).
std::vector<fs::path> steam_library_folders(std::string_view libraryfolders_vdf);
// One game from an appmanifest_*.acf text; false for anything that is not an installed game entry.
bool steam_game_from_manifest(std::string_view acf, const fs::path& steamapps, LauncherGame& out);
// Steam keeps covers in appcache/librarycache, in a layout that has changed over the years.
fs::path steam_cover(const fs::path& steam_root, std::string_view appid);

// ---- the catalog: what our own tests have shown, as data ------------------------------------------------------
struct CatalogEntry {
    std::string exe;                      // which program to sit beside, when the folder holds several
    std::vector<std::string> also_close;  // other programs of the same game that must be closed too
    std::string verdict;                  // "ok" = confirmed on a real run, "" = not tried
    std::string note;                     // a short caveat shown under the bar
};
struct Catalog {
    std::map<std::string, CatalogEntry> games;
    std::vector<std::string> anticheat_names;  // file or folder names that mean anti-cheat is present
    std::vector<std::string> addon_names;      // words found inside another add-on's dxgi.dll / d3d11.dll
    std::vector<std::string> not_game_programs; // program names (lower case, no .exe) that are launchers or tools, never games
    std::vector<std::string> program_homes;     // programs whose own folder is never a game's: store clients, editors, benchmarks
    std::vector<std::string> store_uninstallers; // programs game stores use to remove a game (Windows' program list names them)
    std::string min_nvidia_driver;             // "" = unknown: the driver note is always shown
};
bool load_catalog(std::string_view json_text, Catalog& out);

// ---- one game's folder ----------------------------------------------------------------------------------------
struct Facts {
    bool found = false;      // a game program was found
    fs::path dir;            // the folder that program sits in
    std::string exe;         // its file name
    int bits = 0;
    bool dx9 = false, dx11 = false, dx12 = false, other_api = false;
    bool older_api_itself = false; // the game's program itself is linked to an older or another API, not only a library beside it
    std::string anticheat;   // the name that was found, "" when none
    std::string foreign;     // another add-on already using our file's place ("" when none)
    bool own_dlss = false;   // the game ships DLSS itself (its own nvngx_dlss.dll somewhere in its folders)
    bool installed = false;  // NeuralAlias is beside the program
    std::string build;       // its build, 7 characters, "" when unknown
    std::vector<std::string> parts; // "dlss", "fsr"
    fs::path record;         // the installation record, empty when none survives
};
// `most_files` keeps a first look short in folders that are probably not a game's.
Facts inspect(const LauncherGame& game, const Catalog& catalog, size_t most_files = 200000);

// ---- the saved list -------------------------------------------------------------------------------------------
// One game of the library, and everything needed to show it again without reading its folder.
struct Entry {
    LauncherGame game;
    Facts facts;
    std::string cover_url;
    std::string root_key; // the game's top folder, through any link (finders.hpp path_key)
    std::string dir_key;  // the folder its program sits in, the same way
    std::string stamp;    // size and time of the game's program when its folder was read
};
// Size and time of the game's program now, "" when it is gone.
std::string program_stamp(const Facts& facts);
std::string save_list(const std::vector<Entry>& all);
// False when there is no list, it is damaged, or an installer that judged folders by other rules wrote it.
bool load_list(std::string_view text, std::vector<Entry>& out);
// Whether NeuralAlias is installed beside the program right now. Looks at our own files only.
void refresh_install(Facts& facts);

// What this installer carries.
struct Build {
    std::string hash;   // 7 characters
    bool dlss = false, fsr = false, dx11 = false, dx12 = false, x86 = false;
};
Build read_build(std::string_view package_json);

// The game as the window wants it (one JSON object). `cover_url` is where the window can load the cover from.
std::string game_json(const LauncherGame& game, const Facts& facts, const Catalog& catalog, const Build& build, std::string_view cover_url);
// Programs in game folders that are not the game: set-up, crash reporting, launchers, redistributables. `title`
// (letters only, lower case) lets a game whose own name holds such a word keep its program.
bool helper_program(std::string_view stem_lower, std::string_view title = {});
// Letters and digits only, lower case.
std::string letters(std::string_view text);
// "steam:476600" -> "steam-476600": the name of this game's record folder.
std::string label_for(std::string_view id);
// A path from UTF-8 text. Empty when the text is damaged: Windows would throw, and end the search it happens in.
fs::path path_from_utf8(std::string_view text);
// Lower case, ASCII only (file names and library names).
std::string lower(std::string_view text);

} // namespace na::installer
