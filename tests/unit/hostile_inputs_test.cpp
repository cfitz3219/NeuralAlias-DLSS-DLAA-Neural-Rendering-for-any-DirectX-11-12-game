// Files and shaders come from other programs, and some arrive cut short, damaged or made to do harm. Every reader must
// then answer "no" or leave the bad part out: never crash, never read past the end, never ask for endless memory.
// The damage is made by a fixed-seed generator, so a failure repeats. CI also runs this under AddressSanitizer and
// UBSan, which see a read past the end that would otherwise go unnoticed.
#include "test_support.hpp"
#include "core/dxbc_centroid.hpp"
#include "core/dxbc_inputs.hpp"
#include "core/pipeline_store.hpp"
#include "core/referee_memory.hpp"
#include "finders.hpp"
#include "json.hpp"
#include "library.hpp"
#include "pe.hpp"
#include "update.hpp"
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
using namespace na;
namespace fs = std::filesystem;

namespace {
struct Random { // xorshift: the same numbers on every machine
    uint64_t s = 0x9E3779B97F4A7C15ull;
    uint32_t operator()(size_t below) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return static_cast<uint32_t>((s >> 11) % below); }
};
// One to four faults: a changed bit, a byte of the kind that upsets readers, a piece gone, a piece twice, or cut short.
template <typename Bytes> Bytes Damage(const Bytes& good, Random& r)
{
    static constexpr unsigned char nasty[] = {0, 0xFF, 0x7F, 0x80, '"', '\\', '{', '}', '[', ']', ',', 'u', 0xC0, 0xED, '\n', '9'};
    Bytes b = good;
    for (unsigned n = 1 + r(4); n && !b.empty(); --n) {
        const size_t at = r(b.size()), len = 1 + r(std::min<size_t>(b.size() - at, 40));
        using Byte = typename Bytes::value_type;
        switch (r(6)) {
        case 0: b[at] = Byte(b[at] ^ (1 << r(8))); break;
        case 1: b[at] = Byte(nasty[r(sizeof nasty)]); break;
        case 2: b.erase(b.begin() + std::ptrdiff_t(at), b.begin() + std::ptrdiff_t(at + len)); break;
        case 3: { const Bytes piece(b.begin() + std::ptrdiff_t(at), b.begin() + std::ptrdiff_t(at + len)); b.insert(b.begin() + std::ptrdiff_t(at), piece.begin(), piece.end()); break; }
        case 4: b.resize(at); break;
        default: std::memset(b.data() + at, 0xFF, std::min<size_t>(len, 4)); break; // a huge number
        }
    }
    b.shrink_to_fit(); // so that a read past the end is really past the end
    return b;
}
bool Utf8(std::string_view s)
{
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = (unsigned char)s[i];
        const size_t n = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xF0 && c < 0xF5 ? 4 : 0;
        if (!n || i + n > s.size()) return false;
        uint32_t cp = n == 1 ? c : c & (0xFFu >> (n + 1));
        for (size_t k = 1; k < n; ++k) { if (((unsigned char)s[i + k] & 0xC0) != 0x80) return false; cp = cp << 6 | ((unsigned char)s[i + k] & 0x3F); }
        if ((cp >= 0xD800 && cp < 0xE000) || cp > 0x10FFFF || (n == 3 && cp < 0x800) || (n == 4 && cp < 0x10000)) return false;
        i += n;
    }
    return true;
}
fs::path Folder(const char* name)
{
    const fs::path p = fs::temp_directory_path() / (std::string("na_hostile_") + name);
    fs::remove_all(p);
    fs::create_directories(p);
    return p;
}
void Write(const fs::path& p, const std::string& bytes) { std::ofstream(p, std::ios::binary).write(bytes.data(), std::streamsize(bytes.size())); }
void Put32(std::vector<uint8_t>& b, size_t at, uint32_t v) { if (b.size() < at + 4) b.resize(at + 4); std::memcpy(&b[at], &v, 4); }

const std::string kManifest = "\"AppState\"\n{\n\t\"appid\"\t\"480\"\n\t\"name\"\t\"A \\\"Game\\\"\"\n\t\"installdir\"\t\"A Game\"\n\t\"UserConfig\"\n\t{\n\t\t\"language\"\t\"english\"\n\t}\n}\n";
const std::string kLibraries = "\"libraryfolders\"\n{\n\t\"0\"\n\t{\n\t\t\"path\"\t\"C:\\\\Steam\"\n\t}\n\t\"1\"\t\"D:\\\\Old\"\n}\n";
const std::string kEpic = R"({"InstallationList":[{"InstallLocation":"C:\\Games\\One","AppName":"one"},{"InstallLocation":"D:\\Two","AppName":"two"}]})";
const std::string kLegendary = R"({"one":{"install_path":"C:\\Games\\One","title":"One \u00e9 \ud83d\ude00","executable":"one.exe","platform":"Windows"},"mac":{"install_path":"/x","platform":"Mac"}})";
const std::string kHeroic = R"({"installed":[{"install_path":"C:\\GOG\\One","appName":"1","platform":"windows"},{"install_path":"/y","appName":"2","platform":"linux"}]})";

// A small DXIL pixel shader with one plainly interpolated input, written the way the shader compiler's bitcode is.
struct Bitcode {
    std::vector<uint8_t> bytes;
    size_t bits = 0;
    void fixed(uint64_t v, unsigned w) { for (unsigned i = 0; i < w; ++i, ++bits) { if (bits % 8 == 0) bytes.push_back(0); if (v >> i & 1) bytes.back() |= uint8_t(1u << bits % 8); } }
    void vbr(uint64_t v, unsigned w) { const uint64_t hi = uint64_t{1} << (w - 1); while (v >= hi) { fixed((v & (hi - 1)) | hi, w); v >>= w - 1; } fixed(v, w); }
    void align() { while (bits % 32) fixed(0, 1); }
    size_t enter(unsigned outer, unsigned block) { fixed(1, outer); vbr(block, 8); vbr(3, 4); align(); fixed(0, 32); return bytes.size(); }
    void leave(size_t start) { fixed(0, 3); align(); const uint32_t words = uint32_t((bytes.size() - start) / 4); std::memcpy(&bytes[start - 4], &words, 4); }
    void record(unsigned code, std::initializer_list<uint64_t> ops) { fixed(3, 3); vbr(code, 6); vbr(ops.size(), 6); for (uint64_t o : ops) vbr(o, 6); }
};
std::vector<uint8_t> DxilPart(const Bitcode& code) // the part alone, header included
{
    std::vector<uint8_t> p(8 + 24);
    std::memcpy(&p[0], "DXIL", 4); std::memcpy(&p[16], "DXIL", 4);
    Put32(p, 4, uint32_t(24 + code.bytes.size())); Put32(p, 8 + 16, 16); Put32(p, 8 + 20, uint32_t(code.bytes.size()));
    p.insert(p.end(), code.bytes.begin(), code.bytes.end());
    p.shrink_to_fit();
    return p;
}
Bitcode Shader()
{
    Bitcode b;
    for (const unsigned c : {0x42u, 0x43u, 0xC0u, 0xDEu}) b.fixed(c, 8);
    const size_t module = b.enter(2, 8);
    size_t in = b.enter(3, 17); b.record(7, {8}); b.leave(in);                                         // the type "8-bit number"
    in = b.enter(3, 11); b.record(1, {0}); b.record(2, {}); b.record(4, {4}); b.record(4, {6}); b.leave(in); // 0, linear 2, centroid 3
    in = b.enter(3, 15);
    for (uint64_t v : {0, 1, 2}) b.record(2, {0, v});
    b.record(3, {0, 0, 0, 1, 0, 2}); // one input: an ordinary value (1 -> "0"), interpolated linearly (2 -> "2")
    b.record(3, {4}); b.record(3, {5}); b.record(3, {0, 0, 6});
    b.fixed(3, 3); b.vbr(4, 6); b.vbr(14, 6); for (const char c : std::string("dx.entryPoints")) b.vbr(uint64_t(c), 6);
    b.record(10, {6});
    b.leave(in);
    b.leave(module);
    return b;
}
std::vector<uint8_t> Container(const std::vector<std::vector<uint8_t>>& parts)
{
    std::vector<uint8_t> c(32 + parts.size() * 4);
    std::memcpy(&c[0], "DXBC", 4);
    Put32(c, 20, 1); Put32(c, 28, uint32_t(parts.size()));
    for (size_t i = 0; i < parts.size(); ++i) { Put32(c, 32 + i * 4, uint32_t(c.size())); c.insert(c.end(), parts[i].begin(), parts[i].end()); }
    Put32(c, 24, uint32_t(c.size()));
    dxbc::Checksum(c.data(), c.size(), &c[4]);
    c.shrink_to_fit();
    return c;
}
std::vector<uint8_t> OldProgram() // ps_5_0: a texture, an interpolated input, a sampled and a fetched read, return
{
    const uint32_t w[] = {0x50, 0, 0x04001858, 0x00107000, 3, 0x5555, 0x03001062, 0x00101032, 1,
        0x09000045, 0x001000f2, 0, 0x00101046, 1, 0x00107e46, 3, 0x00106000, 0,
        0x0700002d, 0x001000f2, 0, 0x00100e46, 0, 0x00107e46, 3, 0x0100003e};
    std::vector<uint8_t> p(8 + sizeof w);
    std::memcpy(&p[0], "SHEX", 4); Put32(p, 4, sizeof w); std::memcpy(&p[8], w, sizeof w); Put32(p, 12, uint32_t(std::size(w)));
    return p;
}
} // namespace

int main() { return test::run({
    // What the readers do with good files, so that the damaged ones below start from something real.
    {"the lists of Epic, Legendary and Heroic name their Windows games", [] {
        const auto epic = installer::epic_installed_list(kEpic), legendary = installer::legendary_installed(kLegendary), heroic = installer::heroic_gog_installed(kHeroic);
        CHECK(epic.size() == 2 && epic[0].id == "epic:one" && legendary.size() == 1 && heroic.size() == 1 && heroic[0].id == "gog:1");
        CHECK(legendary[0].name == "One \xC3\xA9 \xF0\x9F\x98\x80" && legendary[0].exe_hint == "one.exe");
        CHECK(installer::steam_library_folders(kLibraries).size() == 2);
    }},
    {"the Xbox app's folder record is read, and never points to another drive", [] {
        std::string b = "RGBX"; b += std::string("\1\0\0\0", 4);
        for (const char c : std::string("Games/Xbox")) { b += c; b += '\0'; }
        b += std::string(2, '\0');
        for (const char c : std::string("C:x")) { b += c; b += '\0'; }
        const auto folders = installer::gaming_root_folders(b);
        CHECK(folders.size() == 1 && folders[0] == "Games\\Xbox");
    }},

    // One bad record must cost that game only. Windows refuses to make a folder name of broken text by throwing, which
    // ended the whole search of that launcher: every game after the bad one was missing from the list.
    {"a game record with broken letters is skipped, the others stay", [] {
        installer::LauncherGame g;
        const std::string broken = "\"AppState\"{\"appid\"\"1\"\"name\"\"x\"\"installdir\"\"Gam\xE9\"}";
        CHECK(!installer::steam_game_from_manifest(broken, "steamapps", g));
        CHECK(installer::steam_library_folders("\"libraryfolders\"{\"0\"{\"path\"\"C:\\\\Gam\xFF\"}\"1\"{\"path\"\"D:\\\\Good\"}}").size() == 1);
        CHECK(installer::epic_installed_list("{\"InstallationList\":[{\"InstallLocation\":\"C:\\\\\xC3\",\"AppName\":\"a\"},{\"InstallLocation\":\"D:\\\\ok\",\"AppName\":\"b\"}]}").size() == 1);
        CHECK(installer::legendary_installed("{\"a\":{\"install_path\":\"C:\\\\\xED\xA0\x80\"},\"b\":{\"install_path\":\"D:\\\\ok\"}}").size() == 1);
        CHECK(installer::heroic_gog_installed("{\"installed\":[{\"install_path\":\"C:\\\\\x80\",\"appName\":\"a\"},{\"install_path\":\"D:\\\\ok\",\"appName\":\"b\"}]}").size() == 1);
    }},
    {"half of a two-part letter never becomes broken text", [] {
        for (const char* t : {R"("\ud83d")", R"("\ud83dx")", R"("\ud83d\u0041")", R"("\ud83d\ud83d")", R"("\ude00")"}) {
            json::Value v;
            CHECK(json::parse(t, v) && Utf8(v.s));
        }
    }},
    {"a Steam record cannot name a folder outside Steam's own", [] {
        for (const char* dir : {"..", "../../Windows", "a/../../b", "/etc"}) {
            installer::LauncherGame g;
            CHECK(!installer::steam_game_from_manifest(std::string("\"AppState\"{\"appid\"\"1\"\"name\"\"x\"\"installdir\"\"") + dir + "\"}", "steamapps", g));
        }
    }},
    {"endless nesting is refused", [] {
        json::Value v; installer::Vdf d;
        CHECK(!json::parse(std::string(200000, '['), v));
        std::string deep; for (int i = 0; i < 100000; ++i) deep += "\"a\"{";
        CHECK(!installer::parse_vdf(deep, d));
    }},
    {"60,000 damaged texts: launcher records, catalog, build record, GitHub's answer", [] {
        const std::string release = "[{\"draft\":false,\"tag_name\":\"v1\",\"html_url\":\"https://github.com/" + std::string(update::kRepository) + "/releases/tag/v1\",\"assets\":[{\"name\":\"a-0123456.zip\"}]}]";
        const std::string catalog = R"({"games":{"steam:1":{"exe":"a.exe","also_close":["b.exe"],"verdict":"ok"}},"anticheat_names":["x"],"min_nvidia_driver":"1"})";
        const std::string build = R"({"source_commit":"0123456789","files":[{"name":"dx11\\NeuralAliasDXGI.dll","sha256":"00"}]})";
        Random r;
        for (int i = 0; i < 10000; ++i) {
            installer::LauncherGame g; installer::Catalog c; update::Release rel; json::Value v;
            if (installer::steam_game_from_manifest(Damage(kManifest, r), "steamapps", g)) CHECK(!g.root.empty() && Utf8(g.root.u8string()));
            for (const auto& p : installer::steam_library_folders(Damage(kLibraries, r))) CHECK(Utf8(p.u8string()));
            for (const std::string* t : {&kEpic, &kLegendary, &kHeroic}) {
                const std::string bad = Damage(*t, r);
                for (const auto& list : {installer::epic_installed_list(bad), installer::legendary_installed(bad), installer::heroic_gog_installed(bad)})
                    for (const auto& one : list) CHECK(!one.root.empty() && Utf8(one.root.u8string()));
            }
            installer::load_catalog(Damage(catalog, r), c);
            CHECK(installer::read_build(Damage(build, r)).hash.size() <= 7);
            if (update::NewestRelease(Damage(release, r), "0123456", rel)) CHECK(rel.page.rfind("https://github.com/" + std::string(update::kRepository) + "/releases/", 0) == 0);
            const std::string said = Damage(kLegendary, r);
            CHECK(json::parse(json::quote(said), v) && v.s == said); // any text survives being quoted
        }
    }},
    {"4,000 damaged Windows programs", [] {
        const fs::path dir = Folder("pe");
        std::vector<uint8_t> p(0x400);
        p[0] = 'M'; p[1] = 'Z'; Put32(p, 0x3c, 0x80); Put32(p, 0x80, 0x4550); Put32(p, 0x84, 0x00018664); Put32(p, 0x94, 0xF0); Put32(p, 0x98, 0x20b);
        Put32(p, 0x98 + 108, 16); Put32(p, 0x98 + 112 + 8, 0x1000);
        Put32(p, 0x188 + 8, 0x200); Put32(p, 0x188 + 12, 0x1000); Put32(p, 0x188 + 16, 0x200); Put32(p, 0x188 + 20, 0x200);
        Put32(p, 0x200 + 12, 0x1040); std::memcpy(&p[0x240], "d3d11.dll", 10);
        const std::string good(p.begin(), p.end());
        Write(dir / "a.exe", good);
        const auto info = pe::read(dir / "a.exe");
        CHECK(info.ok && info.bits == 64 && info.imports_any("d3d11.dll"));
        Random r;
        for (int i = 0; i < 4000; ++i) {
            Write(dir / "a.exe", Damage(good, r));
            const auto bad = pe::read(dir / "a.exe");
            CHECK(bad.imports.size() <= 2048);
            for (const auto& n : bad.imports) CHECK(!n.empty() && n.size() <= 80);
        }
        fs::remove_all(dir);
    }},

    // Shaders: the game hands these to Direct3D, and we read them on the way.
    {"a new-style shader's input is moved onto the surface, and nothing else changes", [] {
        const auto good = Container({DxilPart(Shader())});
        std::vector<uint8_t> out;
        CHECK(dxbc::CentroidInputs(good.data(), good.size(), &out) == dxbc::Centroid::Changed && out.size() == good.size());
        unsigned changed = 0;
        for (size_t i = 20; i < good.size(); ++i) for (unsigned b = 0; b < 8; ++b) changed += (good[i] ^ out[i]) >> b & 1;
        CHECK(changed == 1); // constant number 2 became 3
        std::vector<uint8_t> again;
        CHECK(dxbc::CentroidInputs(out.data(), out.size(), &again) == dxbc::Centroid::Unchanged); // its checksum is right, too
    }},
    {"a shader that claims an endless block of data is refused, without asking for endless memory", [] {
        Bitcode b;
        for (const unsigned c : {0x42u, 0x43u, 0xC0u, 0xDEu}) b.fixed(c, 8);
        const size_t module = b.enter(2, 8);
        b.fixed(2, 3); b.vbr(2, 5); b.fixed(1, 1); b.vbr(1, 8); b.fixed(0, 1); b.fixed(5, 3); // an abbreviation: a code, then data
        b.fixed(4, 3); b.vbr(uint64_t{1} << 61, 6);                                             // 2^61 bytes; times 8 that is 0
        b.align();
        b.leave(module);
        const auto bad = Container({DxilPart(b)});
        std::vector<uint8_t> out;
        CHECK(dxbc::CentroidInputs(bad.data(), bad.size(), &out) == dxbc::Centroid::NewStyle && out.empty());
    }},
    {"a shader whose summary part is cut short is refused before it is read", [] {
        std::vector<uint8_t> summary(16); std::memcpy(&summary[0], "PSV0", 4); Put32(summary, 4, 8); Put32(summary, 8, 36);
        const auto bad = Container({DxilPart(Shader()), summary});
        std::vector<uint8_t> out;
        CHECK(dxbc::CentroidInputs(bad.data(), bad.size(), &out) == dxbc::Centroid::NewStyle && out.empty());
    }},
    {"an old-style shader tells which textures it samples and which it fetches", [] {
        const auto good = Container({OldProgram()});
        dxbc::PixelInputs in;
        CHECK(dxbc::ReadPixelInputs(good.data(), good.size(), in));
        CHECK(in.slots[0] == 8 && in.sampled[0] == 8 && in.fetched[0] == 8);
    }},
    {"40,000 damaged shaders, old and new", [] {
        Random r;
        for (const auto& good : {Container({OldProgram()}), Container({DxilPart(Shader())})})
            for (int i = 0; i < 20000; ++i) {
                auto bad = Damage(good, r);
                dxbc::PixelInputs in; std::vector<uint8_t> out;
                dxbc::ReadPixelInputs(bad.data(), bad.size(), in);
                if (bad.size() >= 32) { // a right size and checksum, so that the damage gets past the first check
                    Put32(bad, 24, uint32_t(bad.size()));
                    dxbc::Checksum(bad.data(), bad.size(), &bad[4]);
                }
                const auto said = dxbc::CentroidInputs(bad.data(), bad.size(), &out);
                if (said == dxbc::Centroid::Changed || said == dxbc::Centroid::ChangedPartly) CHECK(out.size() == bad.size());
                else CHECK(out.empty());
            }
    }},

    // Our own saved files, after a crash or a failing disk.
    {"the saved shader list comes back whole, and damaged it gives only recipes that are intact", [] {
        const fs::path dir = Folder("pipelines");
        using namespace pipelines;
        const std::vector<uint8_t> blob(100, 7), body{1, 2, 3, 4, 5};
        const Key blob_key = Fingerprint(blob.data(), blob.size()), key = Fingerprint(body.data(), body.size());
        const std::vector<Key> needs{blob_key};
        const std::vector<Store::NewBlob> new_blobs{{blob_key, blob}};
        const std::vector<Store::NewRecipe> new_recipes{{key, needs, body}}, alone{{key, {}, body}};
        { Store s(dir); CHECK(s.Append(new_blobs, new_recipes) && s.SaveUses(4, {{key, 3}})); }
        { Store s(dir); Contents c; CHECK(s.Load(c) && c.recipes.size() == 1 && c.blobs.size() == 1 && c.session == 4 && c.recipes[0].last == 3); }
        const std::string recipes = pe::slurp(dir / "recipes.bin"), uses = pe::slurp(dir / "uses.bin");
        Random r;
        for (int i = 0; i < 2000; ++i) {
            Write(dir / "recipes.bin", Damage(recipes, r));
            Write(dir / "uses.bin", Damage(uses, r));
            Store s(dir); Contents c;
            if (!s.Load(c)) continue;
            for (const auto& one : c.recipes) {
                CHECK(Fingerprint(one.body.data, one.body.size) == one.key);
                for (const Key& k : one.uses) CHECK(c.blobs.count(k) && Fingerprint(c.blobs[k].data, c.blobs[k].size) == k);
            }
            CHECK(s.Append({}, alone)); // and it can be used again at once
        }
        fs::remove_all(dir);
    }},
    {"20,000 damaged Referee memories: read whole or not at all", [] {
        referee::Memory m;
        m.NoteChoice(true, "small-window", true); m.NoteChoice(false, "flow-half", false); m.NoteCoverage(true, 0, true);
        const std::string good = m.Encode("game", "runtime");
        Random r;
        for (int i = 0; i < 20000; ++i) {
            referee::Memory read;
            const auto said = read.Decode(Damage(good, r), "game", "runtime");
            if (said != referee::Memory::Load::Loaded) { CHECK(read.Empty()); continue; }
            referee::Memory again;
            CHECK(again.Decode(read.Encode("game", "runtime"), "game", "runtime") == referee::Memory::Load::Loaded);
        }
    }},
}); }
