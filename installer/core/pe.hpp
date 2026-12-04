// Reads what the installer needs from a Windows program file without loading it: 32 or 64-bit, and which
// libraries it asks Windows for (normal and delay-loaded). Plain file reads, so it also runs in tests off Windows.
#pragma once
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace na::pe {

struct Info {
    bool ok = false;
    int bits = 0;                      // 32 or 64, 0 when it is neither
    std::vector<std::string> imports;  // library names, lower case, e.g. "d3d11.dll"
    bool imports_any(std::string_view name) const;
};

Info read(const std::filesystem::path& file);
// True when the file holds the text as plain bytes or as Windows wide text. Files over the limit count as "no".
bool contains_text(const std::filesystem::path& file, std::string_view text, unsigned long long limit_bytes = 96ull << 20);
// Which of the texts the file holds, ignoring letter case, as plain bytes or as Windows wide text. Read in pieces,
// so large programs are fine; files over the limit answer "none". `texts` must be lower case.
std::vector<bool> find_texts(const std::filesystem::path& file, const std::vector<std::string>& texts, unsigned long long limit_bytes = 768ull << 20);
// Whole file as bytes; empty when it cannot be read or is over the limit.
std::string slurp(const std::filesystem::path& file, unsigned long long limit_bytes = 16ull << 20);

} // namespace na::pe
