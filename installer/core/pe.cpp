#include "pe.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>

namespace na::pe {

bool Info::imports_any(std::string_view name) const
{
    return std::find(imports.begin(), imports.end(), name) != imports.end();
}

std::string slurp(const std::filesystem::path& file, unsigned long long limit_bytes)
{
    std::error_code ec;
    const auto size = std::filesystem::file_size(file, ec);
    if (ec || size > limit_bytes) return {};
    std::ifstream in(file, std::ios::binary);
    if (!in) return {};
    std::string data((size_t)size, '\0');
    in.read(data.data(), (std::streamsize)size);
    data.resize((size_t)std::max<std::streamsize>(0, in.gcount()));
    return data;
}

bool contains_text(const std::filesystem::path& file, std::string_view text, unsigned long long limit_bytes)
{
    const std::string data = slurp(file, limit_bytes);
    if (data.empty() || text.empty()) return false;
    if (data.find(text) != std::string::npos) return true;
    std::string wide;
    for (const char c : text) { wide += c; wide += '\0'; }
    return data.find(wide) != std::string::npos;
}

std::vector<bool> find_texts(const std::filesystem::path& file, const std::vector<std::string>& texts, unsigned long long limit_bytes)
{
    std::vector<bool> hit(texts.size(), false);
    std::error_code ec;
    const auto size = std::filesystem::file_size(file, ec);
    if (ec || size > limit_bytes || texts.empty()) return hit;
    std::vector<std::string> wide(texts.size());
    size_t longest = 0;
    for (size_t i = 0; i < texts.size(); ++i) {
        for (const char c : texts[i]) { wide[i] += c; wide[i] += '\0'; }
        longest = std::max(longest, wide[i].size());
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) return hit;
    const size_t piece = 4u << 20;
    std::string buf;
    size_t kept = 0, left = texts.size();
    while (in && left) {
        buf.resize(kept + piece);
        in.read(&buf[kept], (std::streamsize)piece);
        const size_t got = (size_t)in.gcount();
        if (!got) break;
        buf.resize(kept + got);
        for (size_t i = kept; i < buf.size(); ++i) if (buf[i] >= 'A' && buf[i] <= 'Z') buf[i] = char(buf[i] + 32);
        for (size_t i = 0; i < texts.size(); ++i) {
            if (hit[i] || texts[i].empty()) continue;
            if (buf.find(texts[i]) != std::string::npos || buf.find(wide[i]) != std::string::npos) { hit[i] = true; --left; }
        }
        kept = std::min(longest, buf.size());   // carry the tail so a text across two pieces is still found
        buf.erase(0, buf.size() - kept);
    }
    return hit;
}

namespace {
struct File {
    std::ifstream in;
    bool at(uint64_t off, void* dst, size_t n)
    {
        in.clear();
        in.seekg((std::streamoff)off);
        in.read((char*)dst, (std::streamsize)n);
        return (size_t)in.gcount() == n;
    }
    template <typename T> bool get(uint64_t off, T& v) { return at(off, &v, sizeof v); }
};
struct Section { uint32_t va, vsize, raw, rawsize; };
} // namespace

Info read(const std::filesystem::path& file)
{
    Info info;
    File f;
    f.in.open(file, std::ios::binary);
    if (!f.in) return info;
    uint16_t mz = 0; uint32_t lfanew = 0, sig = 0;
    if (!f.get(0, mz) || mz != 0x5A4D || !f.get(0x3c, lfanew) || !f.get(lfanew, sig) || sig != 0x00004550) return info;
    uint16_t machine = 0, nsec = 0, optsize = 0, magic = 0;
    if (!f.get(lfanew + 4, machine) || !f.get(lfanew + 6, nsec) || !f.get(lfanew + 20, optsize)) return info;
    const uint64_t opt = lfanew + 24;
    if (!f.get(opt, magic)) return info;
    info.ok = true;
    info.bits = machine == 0x8664 ? 64 : machine == 0x014c ? 32 : 0;
    const bool plus = magic == 0x20b;
    if (magic != 0x10b && !plus) return info;
    const uint64_t dirs = opt + (plus ? 112 : 96);
    uint32_t ndirs = 0;
    if (!f.get(dirs - 4, ndirs)) return info;

    std::vector<Section> sections;
    const uint64_t table = opt + optsize;
    for (uint16_t i = 0; i < nsec && i < 96; ++i) {
        Section s{};
        const uint64_t at = table + uint64_t(i) * 40;
        if (!f.get(at + 8, s.vsize) || !f.get(at + 12, s.va) || !f.get(at + 16, s.rawsize) || !f.get(at + 20, s.raw)) break;
        sections.push_back(s);
    }
    const auto offset = [&](uint32_t rva, uint64_t& out) {
        for (const Section& s : sections) {
            const uint32_t span = std::max(s.vsize, s.rawsize);
            if (rva >= s.va && rva < s.va + span) { out = uint64_t(s.raw) + (rva - s.va); return true; }
        }
        return false;
    };
    const auto name_at = [&](uint32_t rva) {
        uint64_t off = 0;
        char buf[96] = {};
        if (!rva || !offset(rva, off)) return;
        f.at(off, buf, sizeof buf - 1); // a short read near the end of the file still leaves the name's start
        std::string name(buf, strnlen(buf, sizeof buf - 1));
        if (name.empty() || name.size() > 80) return;
        for (char& c : name) {
            if ((unsigned char)c < 0x20 || (unsigned char)c > 0x7e) return;
            if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
        }
        if (!info.imports_any(name)) info.imports.push_back(std::move(name));
    };
    // Directory 1: normal imports, 20-byte entries, name address at +12.
    // Directory 13: delay-loaded imports, 32-byte entries, name address at +4.
    const struct { uint32_t index, entry, name; } kinds[] = { { 1, 20, 12 }, { 13, 32, 4 } };
    for (const auto& k : kinds) {
        uint32_t rva = 0;
        uint64_t off = 0;
        if (k.index >= ndirs || !f.get(dirs + uint64_t(k.index) * 8, rva) || !rva || !offset(rva, off)) continue;
        for (uint32_t i = 0; i < 1024; ++i) {
            unsigned char entry[32] = {};
            if (!f.at(off + uint64_t(i) * k.entry, entry, k.entry)) break;
            bool empty = true;
            for (uint32_t b = 0; b < k.entry; ++b) if (entry[b]) { empty = false; break; }
            if (empty) break;
            uint32_t name = 0;
            std::memcpy(&name, entry + k.name, 4);
            name_at(name);
        }
    }
    return info;
}

} // namespace na::pe
