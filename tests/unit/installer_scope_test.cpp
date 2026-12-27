// What a player gets is decided by the settings file the installer writes. Older and unfinished routes are still in the
// program, and share code with the two routes players use; they stay asleep only because that file says so. This reads
// the real install script and checks both kinds of game, so none of them can wake up by accident.
#include "test_support.hpp"
#include <algorithm>
#include <fstream>
#include <iterator>
#include <map>
#include <string>

namespace {
using Settings = std::map<std::string, std::string>; // "section/key" -> value

// The three blocks of text the script writes: the shared head, then DirectX 12's or DirectX 11's part.
std::string Block(const std::string& script, size_t& at)
{
    const size_t open = script.find("@\"\n", at);
    if (open == std::string::npos) return {};
    const size_t close = script.find("\n\"@", open);
    if (close == std::string::npos) return {};
    at = close + 3;
    return script.substr(open + 3, close - open - 3) + "\n";
}
void Add(Settings& out, const std::string& text)
{
    std::string section;
    for (size_t from = 0; from < text.size();) {
        const size_t end = text.find('\n', from);
        const std::string line = text.substr(from, end - from);
        from = end + 1;
        if (!line.empty() && line.front() == '[') section = line.substr(1, line.find(']') - 1);
        else if (const size_t eq = line.find('='); eq != std::string::npos) {
            const std::string key = section + "/" + line.substr(0, eq);
            CHECK(!out.count(key)); // Windows reads the first of two, so a second one would be silently dead
            out[key] = line.substr(eq + 1);
        }
    }
}
struct Written { Settings dx11, dx12; };
Written Read()
{
    std::ifstream f(NA_INSTALLER_ENGINE, std::ios::binary);
    std::string script{std::istreambuf_iterator<char>(f), {}};
    script.erase(std::remove(script.begin(), script.end(), '\r'), script.end());
    size_t at = script.find("$head = @\"");
    CHECK(at != std::string::npos);
    const std::string head = Block(script, at), dx12 = Block(script, at), dx11 = Block(script, at);
    CHECK(!head.empty() && !dx12.empty() && !dx11.empty());
    Written w;
    Add(w.dx11, head); Add(w.dx11, dx11);
    Add(w.dx12, head); Add(w.dx12, dx12);
    return w;
}
void Off(const Settings& s, const char* key)
{
    const auto it = s.find(key);
    CHECK(it != s.end() && it->second == "0"); // written out: a missing line would leave it to the program's default
}
} // namespace

int main() { return test::run({
    {"each kind of game gets its own route and not the other one", [] {
        const Written w = Read();
        CHECK(w.dx11.at("native11/enabled") == "1");
        CHECK(!w.dx12.count("native11/enabled"));
        CHECK(w.dx12.at("observe/producers") == "1");
        Off(w.dx11, "observe/producers");
        CHECK(w.dx11.at("j2/enabled") == "1" && w.dx12.at("j2/enabled") == "1");
    }},
    {"games that have DLSS, FSR or XeSS of their own are left alone", [] {
        const Written w = Read();
        for (const Settings* s : {&w.dx11, &w.dx12})
            for (const char* key : {"route_a/enabled", "fsr/enabled", "fsr/replace", "xess/enabled", "xess/replace"}) Off(*s, key);
    }},
    {"the older ways to make the picture smaller stay off", [] {
        const Written w = Read();
        for (const Settings* s : {&w.dx11, &w.dx12})
            for (const char* key : {"layer2/enabled", "present/render_small", "present/native_hud", "j2/native_scale",
                                    "j2/scale_mode", "j2/window", "j2/read_hook"}) Off(*s, key);
        Off(w.dx11, "dx11on12/enabled");
    }},
    {"Frame Generation and Neural Rendering wait for the player", [] {
        const Written w = Read();
        for (const Settings* s : {&w.dx11, &w.dx12}) { Off(*s, "fg/enabled"); Off(*s, "nr/enabled"); }
    }},
    {"the switch that turns NeuralAlias off for one game is there, and on", [] { // README tells players to set it to 0
        const Written w = Read();
        CHECK(w.dx11.at("host/enabled") == "1" && w.dx12.at("host/enabled") == "1");
    }},
    {"nothing switches Vulkan on", [] {
        const Written w = Read();
        for (const Settings* s : {&w.dx11, &w.dx12})
            for (const auto& [key, value] : *s) CHECK(key.rfind("vulkan/", 0) != 0);
    }},
}); }
