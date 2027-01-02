// The desktop installer's library logic, on made-up game folders: reading launcher files, picking the game's
// program, telling DirectX 11 from 12, finding our own install and another add-on, and the bar's colour.
#include "json.hpp"
#include "finders.hpp"
#include "library.hpp"
#include "pe.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace na;
using namespace na::installer;

static int g_failed = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAILED line %d: %s\n", __LINE__, #x); ++g_failed; } } while (0)

static void put(std::string& b, size_t at, uint32_t v, int bytes) { for (int i = 0; i < bytes; ++i) b[at + i] = char((v >> (8 * i)) & 0xFF); }
// A smallest-possible 64-bit program file that asks for the given libraries (normal imports) and, optionally,
// one more as a delay-loaded import. `pad` grows the file, since the installer picks the largest program.
static void write_pe(const fs::path& file, const std::vector<std::string>& imports, const std::string& delayed = {}, size_t pad = 200 * 1024, uint16_t machine = 0x8664, const std::string& extra = {})
{
    std::string b(0x400, '\0');
    b[0] = 'M'; b[1] = 'Z';
    put(b, 0x3c, 0x80, 4);
    std::memcpy(&b[0x80], "PE\0\0", 4);
    put(b, 0x84, machine, 2);
    put(b, 0x86, 1, 2);        // one section
    put(b, 0x94, 240, 2);      // optional header size (PE32+)
    const size_t opt = 0x98;
    put(b, opt, 0x20b, 2);
    put(b, opt + 108, 16, 4);  // number of directories
    const size_t dirs = opt + 112;
    const size_t sect = opt + 240;
    const uint32_t va = 0x1000, raw = 0x400;
    std::string body(0x800, '\0');
    size_t names = 0x400;
    size_t at = 0;
    for (const std::string& n : imports) {
        put(body, at + 12, uint32_t(va + names), 4);
        put(body, at + 16, 1, 4);
        std::memcpy(&body[names], n.c_str(), n.size());
        names += n.size() + 1;
        at += 20;
    }
    put(b, dirs + 8, va, 4); put(b, dirs + 12, uint32_t(at + 20), 4);
    if (!delayed.empty()) {
        const size_t d = 0x300;
        put(body, d, 1, 4);
        put(body, d + 4, uint32_t(va + names), 4);
        std::memcpy(&body[names], delayed.c_str(), delayed.size());
        put(b, dirs + 13 * 8, uint32_t(va + d), 4); put(b, dirs + 13 * 8 + 4, 64, 4);
    }
    std::memcpy(&b[sect], ".rdata\0\0", 8);
    put(b, sect + 8, uint32_t(body.size()), 4); put(b, sect + 12, va, 4); put(b, sect + 16, uint32_t(body.size()), 4); put(b, sect + 20, raw, 4);
    fs::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary);
    out << b << body << extra << std::string(pad, 'x');
}
static void write_text(const fs::path& file, const std::string& text)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << text;
}

int main()
{
    const fs::path tmp = fs::temp_directory_path() / "na-installer-core-test";
    std::error_code ec;
    fs::remove_all(tmp, ec);

    // JSON
    {
        json::Value v;
        CHECK(json::parse("\xEF\xBB\xBF{ \"a\": [1, true, null, \"x\\u00e9\\n\"], \"b\": {\"c\": \"d\"} }", v));
        CHECK(v.get("a") && v.get("a")->a.size() == 4 && v.get("a")->a[3].s == "x\xC3\xA9\n");
        CHECK(v.get("b")->str("c") == "d");
        CHECK(!json::parse("{\"a\":", v));
        CHECK(json::quote("a\"b\\c\n") == "\"a\\\"b\\\\c\\n\"");
    }
    // Steam's files
    {
        const char* lib = "\"libraryfolders\"\n{\n\t\"0\"\n\t{\n\t\t\"path\"\t\t\"C:\\\\Program Files (x86)\\\\Steam\"\n\t\t\"apps\" { \"10\" \"1\" }\n\t}\n\t\"1\"\n\t{\n\t\t\"path\"\t\t\"D:\\\\SteamLibrary\"\n\t}\n}\n";
        const auto folders = steam_library_folders(lib);
        CHECK(folders.size() == 2);
        if (folders.size() == 2) CHECK(folders[1].u8string() == fs::u8path("D:\\SteamLibrary").u8string());
        LauncherGame g;
        CHECK(steam_game_from_manifest("\"AppState\"\n{\n\t\"appid\"\t\t\"476600\"\n\t\"name\"\t\t\"Some Game\"\n\t\"installdir\"\t\t\"Some Game Dir\"\n}\n", tmp / "steamapps", g));
        CHECK(g.id == "steam:476600" && g.name == "Some Game" && g.root == tmp / "steamapps" / "common" / "Some Game Dir");
        CHECK(!steam_game_from_manifest("\"AppState\" { \"appid\" \"1\" }", tmp, g));
        write_text(tmp / "steam" / "appcache" / "librarycache" / "42" / "abcdef" / "library_600x900.jpg", "jpg");
        CHECK(steam_cover(tmp / "steam", "42").filename() == "library_600x900.jpg");
        CHECK(steam_cover(tmp / "steam", "43").empty());
    }
    // Program files
    {
        write_pe(tmp / "pe" / "a.exe", { "KERNEL32.dll", "d3d11.dll" }, "D3D12.dll");
        const pe::Info info = pe::read(tmp / "pe" / "a.exe");
        CHECK(info.ok && info.bits == 64);
        CHECK(info.imports_any("d3d11.dll") && info.imports_any("d3d12.dll") && info.imports_any("kernel32.dll"));
        write_pe(tmp / "pe" / "b.exe", { "d3d9.dll" }, {}, 1000, 0x014c);
        CHECK(pe::read(tmp / "pe" / "b.exe").bits == 32);
        write_text(tmp / "pe" / "c.exe", "not a program");
        CHECK(!pe::read(tmp / "pe" / "c.exe").ok);
    }

    Catalog cat;
    CHECK(load_catalog("{\"games\":{\"t:known\":{\"verdict\":\"ok\"},\"t:taa\":{\"verdict\":\"no\",\"forced_aa\":\"TAA\"},\"t:pick\":{\"exe\":\"second.exe\",\"verdict\":\"ok\",\"note\":\"Campaign only.\"}},"
                       "\"anticheat_names\":[\"EasyAntiCheat\"],\"addon_names\":[\"ReShade\"]}", cat));
    Build build = read_build("{\"source_commit\":\"0123456789abcdef\",\"files\":[{\"name\":\"dx11\\\\NeuralAliasDXGI.dll\"},{\"name\":\"dx12/NeuralAliasDXGI.dll\"},{\"name\":\"nvngx_dlss.dll\"},{\"name\":\"fsr316/amd_fidelityfx_upscaler_dx12.dll\"}]}");
    CHECK(build.hash == "0123456" && build.dlss && build.fsr && build.dx11 && build.dx12 && !build.x86);

    const auto game = [&](const char* id, const char* folder) { LauncherGame g; g.id = id; g.name = folder; g.root = tmp / "games" / folder; return g; };

    // The largest program that asks for DirectX is the game; a bigger set-up program is not.
    {
        const LauncherGame g = game("t:known", "plain");
        write_pe(g.root / "bin" / "game.exe", { "d3d11.dll", "dxgi.dll" }, {}, 400 * 1024);
        write_pe(g.root / "bin" / "small.exe", { "d3d11.dll" }, {}, 200 * 1024);
        write_pe(g.root / "setup_big.exe", { "d3d11.dll" }, {}, 900 * 1024);
        write_pe(g.root / "tool.exe", { "kernel32.dll" }, {}, 800 * 1024);
        const Facts f = inspect(g, cat);
        CHECK(f.found && f.exe == "game.exe" && f.dir == g.root / "bin" && f.bits == 64 && f.dx11 && !f.dx12 && !f.installed && f.foreign.empty());
        const std::string j = game_json(g, f, cat, build, "covers/x.jpg");
        json::Value v;
        CHECK(json::parse(j, v));
        CHECK(v.str("api") == "DX11" && !v.has("block") && !v.has("cav") && !v.has("inst") && v.str("cover") == "covers/x.jpg");
    }
    // DirectX 12 through a delay-loaded import; never tried = yellow.
    {
        const LauncherGame g = game("t:new", "twelve");
        write_pe(g.root / "g12.exe", { "d3d11.dll" }, "d3d12.dll");
        const Facts f = inspect(g, cat);
        json::Value v;
        CHECK(f.dx11 && f.dx12 && json::parse(game_json(g, f, cat, build, ""), v));
        CHECK(v.str("api") == "DX11/12" && v.get("cav") && v.get("cav")->str("why") == "Not tried yet on this game.");
    }
    // The renderer sits in a library beside the program.
    {
        const LauncherGame g = game("t:new", "engine-lib");
        write_pe(g.root / "player.exe", { "kernel32.dll" });
        write_pe(g.root / "Renderer.dll", { "d3d11.dll" }, {}, 600 * 1024);
        const Facts f = inspect(g, cat);
        CHECK(f.found && f.exe == "player.exe" && f.dx11);
    }
    // The catalog names which program; its note shows as a caveat.
    {
        const LauncherGame g = game("t:pick", "two-programs");
        write_pe(g.root / "first.exe", { "d3d11.dll" }, {}, 900 * 1024);
        write_pe(g.root / "second.exe", { "d3d11.dll" }, {}, 300 * 1024);
        const Facts f = inspect(g, cat);
        json::Value v;
        CHECK(f.exe == "second.exe" && json::parse(game_json(g, f, cat, build, ""), v));
        CHECK(v.get("cav") && v.get("cav")->str("why") == "Campaign only.");
    }
    // Cases met on a real library (2026-12-04). A tiny program named like the game beats a large .NET set-up in Support.
    {
        const LauncherGame g = game("t:new", "Far Away Dawn");
        write_pe(g.root / "bin" / "FarAwayDawn.exe", { "kernel32.dll" }, {}, 100 * 1024);
        write_pe(g.root / "bin" / "FA_m64.dll", { "d3d11.dll", "d3d12.dll" }, {}, 600 * 1024);
        write_pe(g.root / "Support" / "Software" / "NDP461-KB-x86-x64-ENU.exe", { "kernel32.dll" }, {}, 900 * 1024, 0x14c);
        write_pe(g.root / "ConnectInstaller.exe", { "kernel32.dll" }, {}, 2000 * 1024, 0x14c);
        const Facts f = inspect(g, cat);
        CHECK(f.found && f.exe == "FarAwayDawn.exe" && f.bits == 64 && f.dx11 && f.dx12);
    }
    // A program that names no DirectX library in its import table but holds the name inside (plain or wide text).
    {
        const LauncherGame g = game("t:new", "late-loader");
        write_pe(g.root / "bf.exe", { "kernel32.dll" }, {}, 600 * 1024, 0x8664, "xxD3D11.DLLxx");
        write_pe(g.root / "bf_x86.exe", { "kernel32.dll" }, {}, 500 * 1024, 0x14c, "xxd3d11.dllxx");
        write_pe(g.root / "web-plugin.exe", { "kernel32.dll" }, {}, 300 * 1024, 0x14c);
        Facts f = inspect(g, cat);
        CHECK(f.exe == "bf.exe" && f.bits == 64 && f.dx11 && !f.dx12);
        const LauncherGame w = game("t:new", "wide-loader");
        std::string wide;
        for (const char c : std::string("d3d12.dll")) { wide += c; wide += '\0'; }
        write_pe(w.root / "van.exe", { "dxgi.dll" }, {}, 600 * 1024, 0x8664, wide);
        f = inspect(w, cat);
        CHECK(f.exe == "van.exe" && f.dx12 && !f.dx11);
    }
    // A 64-bit game without imports beside a 32-bit launcher that imports DirectX: the game named like its folder wins.
    {
        const LauncherGame g = game("t:new", "Total Fun THREE REALMS");
        write_pe(g.root / "Three_Realms.exe", { "kernel32.dll" }, {}, 700 * 1024, 0x8664, "d3d11.dll");
        write_pe(g.root / "launcher" / "launcher.exe", { "d3d9.dll", "d3d11.dll", "dxgi.dll" }, {}, 500 * 1024, 0x14c);
        const Facts f = inspect(g, cat);
        CHECK(f.exe == "Three_Realms.exe" && f.bits == 64 && f.dx11);
    }
    // A linked library that names another API (video, a browser) does not block a game; the program's own import does.
    {
        const LauncherGame g = game("t:new", "hidden-renderer");
        write_pe(g.root / "hidden.exe", { "kernel32.dll", "videoplay.dll" }, {}, 600 * 1024);
        write_pe(g.root / "videoplay.dll", { "opengl32.dll", "d3d9.dll" }, {}, 100 * 1024);
        Build both;
        both.dx11 = both.dx12 = true;
        const Facts f = inspect(g, cat);
        const std::string told = game_json(g, f, cat, both, "");
        CHECK(!f.dx11 && !f.dx12 && !f.older_api_itself && told.find("\"block\"") == std::string::npos && told.find("\"cav\"") != std::string::npos);
        const LauncherGame o = game("t:new", "older-renderer");
        write_pe(o.root / "older.exe", { "kernel32.dll", "d3d9.dll" }, {}, 600 * 1024);
        CHECK(game_json(o, inspect(o, cat), cat, both, "").find("does not use DirectX 11 or 12") != std::string::npos);
    }
    // A server or benchmark program larger than the game is not the game.
    {
        const LauncherGame g = game("t:new", "Two Programs");
        write_pe(g.root / "tp.exe", { "d3d11.dll" }, {}, 400 * 1024);
        write_pe(g.root / "TwoProgramsServer.exe", { "d3d11.dll" }, {}, 900 * 1024);
        CHECK(inspect(g, cat).exe == "tp.exe");
    }
    // Our settings file from an older package: wide text, and no line naming the program. The game is still the
    // program that shows DirectX, not the first one in the folder, and the build is read.
    {
        const LauncherGame g = game("t:new", "old-install");
        write_pe(g.root / "dowser.exe", { "kernel32.dll" }, {}, 300 * 1024);
        write_pe(g.root / "hx4.exe", { "d3d11.dll", "dxgi.dll" }, {}, 600 * 1024);
        write_pe(g.root / "dxgi.dll", { "kernel32.dll" }, {}, 1024, 0x8664, "NeuralAliasHost.ini");
        const std::string ini = "[host]\r\nbuild_commit=b27f78ecd6d5881b9f304e41494acd1eee13a55b\r\n";
        std::string wide = "\xFF\xFE";
        for (const char c : ini) { wide += c; wide += '\0'; }
        write_text(g.root / "NeuralAliasHost.ini", wide);
        const Facts f = inspect(g, cat);
        CHECK(f.exe == "hx4.exe" && f.installed && f.build == "b27f78e" && f.dx11);
    }
    // Two builds of one game beside our file: the DirectX 12 one wins over a slightly larger Vulkan one that only
    // names DirectX 9. And a game whose programs come after tens of thousands of data files is still read.
    {
        const LauncherGame g = game("t:new", "two-renderers");
        write_pe(g.root / "bin" / "Sn5_vulkan.exe", { "d3d9.dll" }, {}, 700 * 1024);
        write_pe(g.root / "bin" / "Sn5_dx12.exe", { "d3d12.dll", "d3d9.dll", "dxgi.dll" }, {}, 690 * 1024);
        write_pe(g.root / "bin" / "dxgi.dll", { "kernel32.dll" }, {}, 1024, 0x8664, "NeuralAliasHost.ini");
        write_text(g.root / "bin" / "NeuralAliasHost.ini", "[host]\r\nbuild_commit=446a274000\r\n");
        Facts f = inspect(g, cat);
        CHECK(f.exe == "Sn5_dx12.exe" && f.dx12 && f.installed && f.build == "446a274");
        const LauncherGame m = game("t:new", "many-files");
        for (int d = 0; d < 30; ++d) for (int i = 0; i < 60; ++i) write_text(m.root / "aaa-gfx" / ("d" + std::to_string(d)) / (std::to_string(i) + ".dds"), "x");
        write_pe(m.root / "zz4.exe", { "d3d11.dll" });
        f = inspect(m, cat);
        CHECK(f.found && f.exe == "zz4.exe" && f.dx11);
    }
    // A game that ships DLSS itself is refused with its own reason, wherever the file sits (also deep inside an
    // engine folder). Our own DLSS folder does not count, and an existing install still shows as installed.
    {
        const LauncherGame g = game("t:known", "ships-dlss");
        write_pe(g.root / "bin" / "x64" / "play.exe", { "d3d12.dll" });
        write_text(g.root / "bin" / "x64" / "nvngx_dlss.dll", "x");
        json::Value v;
        Facts f = inspect(g, cat);
        CHECK(f.own_dlss && json::parse(game_json(g, f, cat, build, ""), v));
        CHECK(v.get("block") && v.get("block")->str("why") == "This game has its own DLSS installation already.");
        const LauncherGame u = game("t:known", "engine-dlss");
        write_pe(u.root / "Game" / "Binaries" / "Win64" / "Game-Win64-Shipping.exe", { "d3d12.dll" });
        write_text(u.root / "Engine" / "Plugins" / "Runtime" / "Nvidia" / "DLSS" / "Binaries" / "ThirdParty" / "Win64" / "nvngx_dlss.dll", "x");
        f = inspect(u, cat);
        CHECK(f.found && f.exe == "Game-Win64-Shipping.exe" && f.own_dlss);
        const LauncherGame o = game("t:known", "our-dlss-only");
        write_pe(o.root / "play.exe", { "d3d11.dll" });
        write_text(o.root / "NeuralAlias-DLSS" / "nvngx_dlss.dll", "x");
        write_text(o.root / "NeuralAliasOlder" / "nvngx_dlss.dll", "x");
        f = inspect(o, cat);
        CHECK(f.found && !f.own_dlss && json::parse(game_json(o, f, cat, build, ""), v) && !v.has("block"));
    }
    // A tool the launcher lists that the catalog marks as not a game is left out.
    {
        Catalog hide;
        CHECK(load_catalog("{\"games\":{\"t:tool\":{\"verdict\":\"hide\"}}}", hide));
        const LauncherGame g = game("t:tool", "stress-tool");
        write_pe(g.root / "tool.exe", { "d3d11.dll" });
        CHECK(!inspect(g, hide).found);
    }
    // Anti-cheat on disk is a warning; an entry in our list never refuses a game; another add-on, 32-bit and DirectX 9 are refusals.
    {
        LauncherGame g = game("t:known", "anticheat");
        write_pe(g.root / "ac.exe", { "d3d12.dll" });
        write_text(g.root / "EasyAntiCheat" / "x.bin", "x");
        json::Value v;
        Facts f = inspect(g, cat);
        CHECK(!f.anticheat.empty() && json::parse(game_json(g, f, cat, build, ""), v) && v.get("cav") && !v.has("block"));

        g = game("t:taa", "taa");
        write_pe(g.root / "t.exe", { "d3d11.dll" });
        f = inspect(g, cat);
        CHECK(json::parse(game_json(g, f, cat, build, ""), v) && v.get("cav") && !v.has("block"));

        g = game("t:known", "reshade");
        write_pe(g.root / "r.exe", { "d3d11.dll" });
        write_pe(g.root / "dxgi.dll", { "kernel32.dll" }, {}, 1000, 0x8664, "ReShade");
        f = inspect(g, cat);
        CHECK(f.foreign == "ReShade" && !f.installed && json::parse(game_json(g, f, cat, build, ""), v) && v.get("block"));

        g = game("t:known", "old32");
        write_pe(g.root / "o.exe", { "d3d11.dll" }, {}, 200 * 1024, 0x014c);
        f = inspect(g, cat);
        CHECK(f.bits == 32 && json::parse(game_json(g, f, cat, build, ""), v) && v.get("block"));

        g = game("t:known", "nine");
        write_pe(g.root / "n.exe", { "d3d9.dll" });
        f = inspect(g, cat);
        CHECK(json::parse(game_json(g, f, cat, build, ""), v) && v.get("block") && v.str("api") == "DX9");

        g = game("t:known", "xbox");
        g.xbox = true;
        write_pe(g.root / "x.exe", { "d3d12.dll" });
        f = inspect(g, cat);
        CHECK(json::parse(game_json(g, f, cat, build, ""), v) && v.get("block"));
    }
    // Our own install is found from our file in the folder, with its build, parts and record.
    {
        const LauncherGame g = game("t:known", "installed");
        write_pe(g.root / "bin" / "main.exe", { "d3d11.dll" }, {}, 300 * 1024);
        write_pe(g.root / "bin" / "other.exe", { "d3d11.dll" }, {}, 900 * 1024);
        std::string wide;
        for (const char c : std::string("NeuralAliasHost.ini")) { wide += c; wide += '\0'; }
        write_pe(g.root / "bin" / "dxgi.dll", { "kernel32.dll" }, {}, 1000, 0x8664, wide);
        const fs::path rec = tmp / "runs" / "t-known";
        write_text(rec / "manifest.json", "{\"sourceCommit\":\"abcdef0123\",\"files\":[{\"path\":\"X\\\\bin\\\\dxgi.dll\"},{\"path\":\"X\\\\bin\\\\NeuralAlias-DLSS\\\\nvngx_dlss.dll\"},{\"path\":\"X\\\\bin\\\\fsr316\\\\a.dll\"}]}");
        write_text(g.root / "bin" / "NeuralAliasHost.ini", "[host]\r\nbuild_commit=abcdef0123456\r\nexecutable=main.exe\r\nstartup_log=" + (rec / "startup.log").u8string() + "\r\n");
        Facts f = inspect(g, cat);
        CHECK(f.installed && f.exe == "main.exe" && f.build == "abcdef0" && f.record == rec / "manifest.json" && f.parts.size() == 2 && f.foreign.empty());
        json::Value v;
        CHECK(json::parse(game_json(g, f, cat, build, ""), v) && v.get("inst") && v.get("inst")->str("b") == "abcdef0" && v.get("inst")->get("parts")->a.size() == 2);
        // an uninstalled record no longer counts as the record, but our file in the folder still counts as installed
        write_text(rec / "manifest.json", "{\"restoredUtc\":\"x\",\"files\":[]}");
        f = inspect(g, cat);
        CHECK(f.installed && f.record.empty());
    }
    // The saved list gives a game back as it was read; whether we are installed is always looked at afresh.
    {
        Entry e;
        e.game = game("t:known", "saved \xC3\xA9");
        write_pe(e.game.root / "play.exe", { "d3d12.dll" });
        e.game.hand = "Steam";
        e.game.vouched = 3;
        e.facts = inspect(e.game, cat);
        e.root_key = path_key(e.game.root);
        e.dir_key = path_key(e.facts.dir);
        e.stamp = program_stamp(e.facts);
        CHECK(e.facts.found && !e.stamp.empty());
        std::vector<Entry> back;
        const std::string text = save_list({ e });
        CHECK(load_list(text, back) && back.size() == 1);
        if (back.size() == 1) {
            Entry& b = back[0];
            CHECK(b.game.id == e.game.id && b.game.root == e.game.root && b.game.hand == "Steam" && b.game.vouched == 3 && b.facts.found && b.facts.dx12 && b.facts.bits == 64);
            CHECK(b.stamp == program_stamp(b.facts) && game_json(b.game, b.facts, cat, build, "") == game_json(e.game, e.facts, cat, build, ""));
            write_pe(e.game.root / "dxgi.dll", { "kernel32.dll" }, {}, 1024, 0x8664, "NeuralAliasHost.ini");
            write_text(e.game.root / "NeuralAliasHost.ini", "[host]\r\nbuild_commit=446a274000\r\n");
            refresh_install(b.facts);
            CHECK(b.facts.installed && b.facts.build == "446a274");
            fs::remove(e.game.root / "dxgi.dll");
            refresh_install(b.facts);
            CHECK(!b.facts.installed && b.facts.build.empty() && b.facts.parts.empty());
            write_pe(e.game.root / "play.exe", { "d3d12.dll" }, {}, 900 * 1024);
            CHECK(program_stamp(b.facts) != b.stamp); // an updated game is read again
            fs::remove(e.game.root / "play.exe");
            CHECK(program_stamp(b.facts).empty());
        }
        std::vector<Entry> none;
        CHECK(!load_list("", none) && !load_list("{\"rules\":1,\"games\":[", none) && !load_list("{\"rules\":0,\"games\":[{}]}", none) && none.empty());
    }
    // NeuralAlias files without an installation record beside a program with no other sign of a game: a copy made for
    // a test, not a game. The DLSS file is ours there, so it is no sign either.
    {
        LauncherGame g = game("", "test-copy");
        g.generic = true;
        write_pe(g.root / "glow.exe", { "d3d11.dll" });
        write_pe(g.root / "dxgi.dll", { "kernel32.dll" }, {}, 1024, 0x8664, "NeuralAliasHost.ini");
        write_text(g.root / "NeuralAliasHost.ini", "[host]\r\nexecutable=glow.exe\r\n");
        write_text(g.root / "nvngx_dlss.dll", "x");
        CHECK(!judge(g, inspect(g, cat), cat).game);
        write_text(g.root / "steam_api64.dll", "x"); // one real sign: it stays, so it can be removed
        CHECK(judge(g, inspect(g, cat), cat).game);
    }
    CHECK(label_for("steam:476600") == "steam-476600" && label_for("folder:C:\\Games\\My Game!") == "folder-C-Games-My-Game");

    fs::remove_all(tmp, ec);
    if (g_failed) { std::printf("%d check(s) failed\n", g_failed); return 1; }
    std::printf("installer core: all checks passed\n");
    return 0;
}
