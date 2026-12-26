// The installer's promises: it only offers updates that are really newer and really ours, it
// reads launcher and catalog files without falling over on damaged ones, it does not mistake
// Steam or Chrome for a game, and it can tell a 32-bit program from a 64-bit one by reading the
// file — never by loading it. All of this runs anywhere, on made-up files.
#include "check.hpp"
#include "finders.hpp"
#include "json.hpp"
#include "library.hpp"
#include "pe.hpp"
#include "update.hpp"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace na::installer;

namespace {

std::string releases_json(const std::string& asset_name)
{
    return "[{\"tag_name\":\"v9.9.9-draft\",\"draft\":true,"
           "\"html_url\":\"https://github.com/" +
           std::string(na::update::kRepository) +
           "/releases/tag/v9.9.9-draft\",\"name\":\"draft\",\"body\":\"\",\"assets\":[]},"
           "{\"tag_name\":\"v0.9.1-beta\",\"draft\":false,"
           "\"html_url\":\"https://github.com/" +
           std::string(na::update::kRepository) +
           "/releases/tag/v0.9.1-beta\",\"name\":\"Beta\",\"body\":\"fixes\","
           "\"assets\":[{\"name\":\"" +
           asset_name + "\"}]}]";
}

// A minimal Windows program file, built byte by byte: enough header for the reader to find the
// machine kind and one imported library. Nothing here is ever loaded or run.
void write_pe(const fs::path& file, bool plus, const char* import_name)
{
    std::vector<unsigned char> bytes(0x400, 0);
    const auto put16 = [&](size_t at, uint16_t v) { std::memcpy(bytes.data() + at, &v, 2); };
    const auto put32 = [&](size_t at, uint32_t v) { std::memcpy(bytes.data() + at, &v, 4); };
    const uint32_t lfanew = 0x80;
    put16(0, 0x5A4D);           // "MZ"
    put32(0x3c, lfanew);        // where the PE header sits
    put32(lfanew, 0x00004550);  // "PE\0\0"
    put16(lfanew + 4, plus ? 0x8664 : 0x014c);
    put16(lfanew + 6, 1);       // one section
    const uint16_t optsize = plus ? 240 : 224;
    put16(lfanew + 20, optsize);
    const uint32_t opt = lfanew + 24;
    put16(opt, plus ? 0x20b : 0x10b);
    const uint32_t dirs = opt + (plus ? 112 : 96);
    put32(dirs - 4, 16);        // number of directories
    put32(dirs + 8, 0x1000);    // import directory RVA (section starts at 0x1000)
    const uint32_t section = opt + optsize;
    put32(section + 8, 0x1000);   // virtual size
    put32(section + 12, 0x1000);  // virtual address
    put32(section + 16, 0x200);   // raw size
    put32(section + 20, 0x200);   // raw offset in the file
    put32(0x200 + 12, 0x1020);    // first import descriptor names the library at RVA 0x1020
    std::memcpy(bytes.data() + 0x220, import_name, std::strlen(import_name) + 1);
    std::ofstream out(file, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
}

void write_text(const fs::path& file, const std::string& text)
{
    std::ofstream out(file, std::ios::binary);
    out << text;
}

} // namespace

int main()
{
    // ---- update check: only a genuinely newer release of this project is ever offered ----
    {
        na::update::Release r;
        NA_CHECK("the newest published release is found (drafts are skipped)",
                 na::update::NewestRelease(releases_json("NeuralAlias-Beta-abc1234.zip"), "def5678", r) &&
                     r.tag == "v0.9.1-beta" && !r.names_build);
        NA_CHECK("a release carrying this build's hash is recognised as this build, not an update",
                 na::update::NewestRelease(releases_json("NeuralAlias-Beta-abc1234.zip"), "abc1234", r) &&
                     r.names_build);
        NA_CHECK("a garbled answer from GitHub offers nothing",
                 !na::update::NewestRelease("not json", "abc1234", r));
        NA_CHECK("no releases offers nothing", !na::update::NewestRelease("[]", "abc1234", r));
        const std::string evil =
            "[{\"tag_name\":\"v1\",\"draft\":false,\"html_url\":\"https://evil.example/releases/v1\","
            "\"name\":\"x\",\"body\":\"\",\"assets\":[]}]";
        NA_CHECK("a release page that is not this project's on GitHub is refused",
                 !na::update::NewestRelease(evil, "abc1234", r));
        const std::string other =
            "[{\"tag_name\":\"v1\",\"draft\":false,\"html_url\":\"https://github.com/someone/else/releases/tag/v1\","
            "\"name\":\"x\",\"body\":\"\",\"assets\":[]}]";
        NA_CHECK("another project's release page on GitHub is refused",
                 !na::update::NewestRelease(other, "abc1234", r));
        NA_CHECK("only a build GitHub calls 'behind' counts as older",
                 na::update::BuildIsBehind("{\"status\":\"behind\"}") &&
                     !na::update::BuildIsBehind("{\"status\":\"ahead\"}") &&
                     !na::update::BuildIsBehind("garbage"));
        NA_CHECK("only plausible build hashes are ever sent anywhere",
                 na::update::PlausibleHash("abc1234") && !na::update::PlausibleHash("abc123") &&
                     !na::update::PlausibleHash("not-a-hash!"));
    }

    // ---- small parsers: damaged input is refused, never crashed on ----
    {
        na::json::Value v;
        NA_CHECK("JSON with nested values parses",
                 na::json::parse("{\"a\":[1,true,\"x\"],\"b\":{\"c\":\"deep\"}}", v) && v.get("a") &&
                     v.get("a")->a.size() == 3 && v.get("a")->a[2].s == "x" && v.get("b") &&
                     v.get("b")->str("c") == "deep" && v.str("missing", "fallback") == "fallback");
        NA_CHECK("damaged JSON is refused", !na::json::parse("{\"a\":[1,", v));
        const std::string quoted = na::json::quote("a\"b\\c\nd");
        NA_CHECK("quoted text survives a round trip", na::json::parse(quoted, v) && v.s == "a\"b\\c\nd");

        Vdf vdf;
        NA_CHECK("damaged Steam text is refused", !parse_vdf("\"AppState\" { \"appid\" ", vdf));
    }

    // ---- Steam records ----
    {
        LauncherGame game;
        const std::string acf =
            "\"AppState\" { \"appid\" \"476600\" \"name\" \"Some Game\" \"installdir\" \"SomeGame\" }";
        NA_CHECK("a Steam app manifest names the game and its folder",
                 steam_game_from_manifest(acf, fs::path("steamapps"), game) && game.id == "steam:476600" &&
                     game.name == "Some Game" &&
                     game.root.generic_string().find("SomeGame") != std::string::npos);
        NA_CHECK("a manifest without an install folder is not a game",
                 !steam_game_from_manifest("\"AppState\" { \"appid\" \"1\" \"name\" \"X\" }",
                                           fs::path("steamapps"), game));

        const std::string folders =
            "\"libraryfolders\" { \"0\" { \"path\" \"C:\\\\Steam\" } \"1\" { \"path\" \"D:\\\\SteamLibrary\" } }";
        const std::vector<fs::path> libs = steam_library_folders(folders);
        NA_CHECK("Steam library folders are read from libraryfolders.vdf, with their real paths",
                 libs.size() == 2 && libs[0].string().find("C:\\Steam") == 0 &&
                     libs[1].string().find("D:\\SteamLibrary") == 0);
    }

    // ---- catalog and build records ----
    {
        Catalog catalog;
        const std::string text =
            "{\"games\":{\"steam:1\":{\"exe\":\"game.exe\",\"verdict\":\"ok\",\"note\":\"tested\"}},"
            "\"anticheat_names\":[\"EasyAntiCheat\"],\"not_game_programs\":[\"steam\"],"
            "\"program_homes\":[\"chrome\"],\"store_uninstallers\":[\"steam\"]}";
        NA_CHECK("the catalog loads, with names lower-cased for matching",
                 load_catalog(text, catalog) && catalog.games["steam:1"].verdict == "ok" &&
                     catalog.anticheat_names.size() == 1 && catalog.anticheat_names[0] == "easyanticheat");
        NA_CHECK("a damaged catalog is refused", !load_catalog("{nope", catalog));

        const Build build = read_build(
            "{\"source_commit\":\"abc1234deadbeef\",\"files\":[{\"name\":\"nvngx_dlss.dll\"},"
            "{\"name\":\"dx11/NeuralAliasDXGI.dll\"},{\"name\":\"dx12/NeuralAliasDXGI.dll\"}]}");
        NA_CHECK("the build record says what the installer carries",
                 build.hash == "abc1234" && build.dlss && build.dx11 && build.dx12 && !build.fsr && !build.x86);
    }

    // ---- names and helpers ----
    {
        NA_CHECK("setup/crash/launcher programs in a game folder are helpers, not the game",
                 helper_program("setup") && helper_program("crashreportclient") &&
                     helper_program("gamelauncher") && !helper_program("sniperelite4"));
        NA_CHECK("a game whose own title holds a helper word keeps its program",
                 !helper_program("crash", "crashtasticracing"));
        NA_CHECK("record folder names are stable and safe", label_for("steam:476600") == "steam-476600");
        NA_CHECK("letters() keeps only letters and digits, lower-cased",
                 letters("Sniper Elite 4!") == "sniperelite4");
    }

    // ---- paths and game finding ----
    {
        NA_CHECK("path keys compare equal across slash styles and case",
                 path_key(fs::path("C:/Games/Foo/")) == path_key(fs::path("c:\\games\\foo")));
        NA_CHECK("a folder inside another is recognised, a sibling with a shared prefix is not",
                 path_inside("c:\\games\\foo\\bin", "c:\\games\\foo") &&
                     !path_inside("c:\\games\\foobar", "c:\\games\\foo"));
        NA_CHECK("Windows' own folders are never a game's home",
                 system_path(fs::path("C:/Windows/System32")) && !system_path(fs::path("D:/Games/Foo")));
        NA_CHECK("folders that hold many games are recognised by name",
                 container_name("steamlibrary") && container_name("epic games") && !container_name("documents"));
        NA_CHECK("the game's top folder is found above Binaries/Win64",
                 game_root_for_exe(fs::path("Games/Foo/Binaries/Win64/Foo.exe")).generic_string() == "Games/Foo");
        NA_CHECK("a program in the game's top folder stays there",
                 game_root_for_exe(fs::path("Games/Foo/Foo.exe")).generic_string() == "Games/Foo");
        NA_CHECK("a readable name comes from the game's folder",
                 name_for_root(fs::path("Games/Foo_Game")) == "Foo Game");
    }

    // ---- made-up folders on disk: evidence, verdicts, program files ----
    {
        const fs::path tmp = fs::current_path() / "na_installer_test_tmp";
        std::error_code ec;
        fs::remove_all(tmp, ec);
        fs::create_directories(tmp / "game");
        fs::create_directories(tmp / "empty");
        write_text(tmp / "game" / "UnityPlayer.dll", "x");
        write_text(tmp / "game" / "steam_api64.dll", "x");
        write_pe(tmp / "game" / "Foo.exe", true, "d3d11.dll");
        write_pe(tmp / "game" / "Old.exe", false, "d3d9.dll");
        write_text(tmp / "game" / "notes.txt", "NeuralAliasHost.ini lives here");

        const Evidence ev = game_evidence(tmp / "game");
        NA_CHECK("engine and store libraries count as signs of a game",
                 ev.engine && ev.score >= kGameEvidence);
        NA_CHECK("an empty folder has no signs of a game", game_evidence(tmp / "empty").score == 0);

        Catalog catalog;
        catalog.program_homes = {"steam", "chrome"};
        catalog.not_game_programs = {"update", "launcher"};
        NA_CHECK("Steam itself is never offered as a game",
                 !not_a_game(tmp / "game", tmp / "game" / "steam.exe", catalog, false).empty());
        NA_CHECK("an everyday program name is refused when the finder sees all programs",
                 !not_a_game(tmp / "game", tmp / "game" / "update.exe", catalog, true).empty());
        NA_CHECK("the same name is allowed when a launcher vouches for it",
                 not_a_game(tmp / "game", tmp / "game" / "update.exe", catalog, false).empty());
        NA_CHECK("an ordinary game program is not refused",
                 not_a_game(tmp / "game", tmp / "game" / "Foo.exe", catalog, true).empty());

        LauncherGame found;
        found.root = tmp / "game";
        Facts facts;
        facts.found = true;
        facts.dir = tmp / "game";
        facts.exe = "Foo.exe";
        facts.dx11 = true;
        NA_CHECK("a folder with game signs and a DirectX program is judged a game",
                 judge(found, facts, catalog).game);
        found.root = tmp / "empty";
        facts.dir = tmp / "empty";
        NA_CHECK("a folder with no signs of a game is not judged a game",
                 !judge(found, facts, catalog).game);

        // The wider search for games also found a store's own parts, one folder below the store's program, and a leftover
        // copy of NeuralAlias in a folder that holds no game (7bd536ef).
        catalog.program_homes.push_back("somestore");
        fs::create_directories(tmp / "SomeStore" / "overlay");
        fs::create_directories(tmp / "SomeStore" / "games" / "Foo");
        write_text(tmp / "SomeStore" / "SomeStore.exe", "x");
        for (const fs::path& dir : {tmp / "SomeStore" / "overlay", tmp / "SomeStore" / "games" / "Foo"}) {
            write_text(dir / "UnityPlayer.dll", "x");
            write_text(dir / "steam_api64.dll", "x");
            write_pe(dir / "Foo.exe", true, "d3d11.dll");
        }
        found.root = facts.dir = tmp / "SomeStore" / "overlay";
        NA_CHECK("a store's own part, beside its program, is not listed as a game", !judge(found, facts, catalog).game);
        found.root = facts.dir = tmp / "SomeStore" / "games" / "Foo";
        NA_CHECK("a game the same store installed in its games folder is still listed", judge(found, facts, catalog).game);
        found.root = facts.dir = tmp / "game";
        facts.installed = true;
        facts.record = tmp / "game" / "record.json";
        facts.exe = "update.exe";
        NA_CHECK("a game NeuralAlias is installed in stays listed, so it can be removed", judge(found, facts, catalog).game);
        found.root = facts.dir = tmp / "empty";
        facts.record.clear();
        NA_CHECK("a leftover copy of NeuralAlias in a folder without a game is not listed", !judge(found, facts, catalog).game);

        const na::pe::Info info64 = na::pe::read(tmp / "game" / "Foo.exe");
        NA_CHECK("a 64-bit program is recognised, with the libraries it asks for",
                 info64.ok && info64.bits == 64 && info64.imports_any("d3d11.dll"));
        const na::pe::Info info32 = na::pe::read(tmp / "game" / "Old.exe");
        NA_CHECK("a 32-bit program is recognised as 32-bit",
                 info32.ok && info32.bits == 32 && info32.imports_any("d3d9.dll"));
        const na::pe::Info damaged = na::pe::read(tmp / "game" / "notes.txt");
        NA_CHECK("a file that is not a Windows program is refused, not crashed on",
                 !damaged.ok && damaged.bits == 0);
        NA_CHECK("plain text inside a file is found",
                 na::pe::contains_text(tmp / "game" / "notes.txt", "NeuralAliasHost.ini"));
        NA_CHECK("text that is not there is not found",
                 !na::pe::contains_text(tmp / "game" / "notes.txt", "ReShade"));

        fs::remove_all(tmp, ec);
    }

    return na::test::summary("installer");
}
