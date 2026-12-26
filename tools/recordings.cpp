// na_recordings: NeuralAlias's compressed recordings (.nacap, core/capture_codec.hpp) for the offline tools.
//
//   na_recordings unpack <file or folder> <out folder> [name]   back to the .raw layout older tools read
//   na_recordings pack   <folder> <out folder> [name]           an older raw recording, compressed
//   na_recordings views  <folder>                               a .jpg beside every picture that can be looked at
//   na_recordings info   <file or folder>                       size, format and largest error of each picture
//
// [name] keeps only the pictures whose file name contains it ("00004-motion"), so one frame need not
// unpack a whole recording. Files that are not pictures (json, csv, txt) are copied along. Nothing is ever deleted or overwritten in
// the folder that is read.
#include "host_dx12/capture/picture_file.hpp"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>

namespace fs = std::filesystem;
namespace cap = na::capture;

namespace {

bool read(const fs::path& path, std::vector<uint8_t>& out)
{
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return false;
    out.resize(static_cast<size_t>(in.tellg()));
    in.seekg(0);
    in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size()));
    return bool(in);
}
bool write(const fs::path& path, const std::vector<uint8_t>& data)
{
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    out.close();
    return bool(out);
}

// "key": number after `from` in a recording's description.
double number(const std::string& text, const char* key, size_t from, size_t to, double otherwise)
{
    const std::string quoted = std::string("\"") + key + "\":";
    const size_t at = text.find(quoted, from);
    if (at == std::string::npos || at >= to) return otherwise;
    return std::strtod(text.c_str() + text.find_first_not_of(" [", at + quoted.size()), nullptr);
}

// The description of "<frame>-<plane>.raw" in "<frame>-meta.json".
bool describe(const fs::path& raw, cap::codec::Plane& plane, std::string& name, double& scale)
{
    const std::string file = raw.stem().string();
    const size_t dash = file.find('-');
    if (dash == std::string::npos) return false;
    name = file.substr(dash + 1);
    std::ifstream in(raw.parent_path() / (file.substr(0, dash) + "-meta.json"), std::ios::binary);
    if (!in) return false;
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const size_t at = text.find("{\"name\": \"" + name + "\"");
    if (at == std::string::npos) return false;
    const size_t end = text.find('}', at);
    plane.format = static_cast<uint32_t>(number(text, "dxgi_format", at, end, 0));
    plane.width = static_cast<uint32_t>(number(text, "width", at, end, 0));
    plane.height = static_cast<uint32_t>(number(text, "height", at, end, 0));
    plane.row_pitch = static_cast<uint32_t>(number(text, "row_pitch", at, end, 0));
    plane.bytes = static_cast<uint64_t>(number(text, "bytes", at, end, 0));
    const size_t mv = text.find("\"mv_scale\":");
    if (mv != std::string::npos) {
        const char* p = text.c_str() + text.find('[', mv) + 1;
        char* next = nullptr;
        const double x = std::fabs(std::strtod(p, &next));
        scale = (std::max)(x, std::fabs(std::strtod(next + (*next == ',' ? 1 : 0), nullptr)));
    }
    return plane.width && plane.bytes;
}

std::string precision(const cap::codec::Rule& r)
{
    char text[96];
    switch (r.mode) {
    case cap::codec::Mode::Exact: return "exact";
    case cap::codec::Mode::Relative: std::snprintf(text, sizeof text, "within %.3g %% of each value", 100 * std::ldexp(1.0, -r.amount - 1)); break;
    case cap::codec::Mode::Absolute: std::snprintf(text, sizeof text, "within %.3g units", std::ldexp(1.0, r.amount - 1)); break;
    case cap::codec::Mode::Ends: std::snprintf(text, sizeof text, "within %.3g %% of the distance to 0 or 1", 100 * std::ldexp(1.0, -r.amount - 1)); break;
    case cap::codec::Mode::Step: std::snprintf(text, sizeof text, "within %d steps", r.amount / 2); break;
    }
    return text;
}

} // namespace

int main(int argc, char** argv)
try {
    const std::string what = argc > 1 ? argv[1] : "";
    const bool unpack = what == "unpack", pack = what == "pack", views = what == "views", info = what == "info";
    if (argc < (unpack || pack ? 4 : 3) || !(unpack || pack || views || info)) {
        std::fprintf(stderr, "na_recordings unpack <file or folder> <out folder> [name]\n"
                             "na_recordings pack   <folder> <out folder> [name]\n"
                             "na_recordings views  <folder>\n"
                             "na_recordings info   <file or folder>\n");
        return 2;
    }
    const fs::path in = fs::u8path(argv[2]), out = unpack || pack ? fs::u8path(argv[3]) : fs::path();
    const std::string only = (unpack || pack) && argc > 4 ? argv[4] : "";
    if (!fs::exists(in)) { std::fprintf(stderr, "not found: %s\n", argv[2]); return 1; }
    if (!out.empty()) {
        fs::create_directories(out);
        if (fs::equivalent(out, fs::is_directory(in) ? in : fs::absolute(in).parent_path())) {
            std::fprintf(stderr, "the out folder must be another folder than the one that is read\n");
            return 1;
        }
    }
    std::vector<fs::path> files;
    if (fs::is_directory(in)) { for (const auto& e : fs::directory_iterator(in)) if (e.is_regular_file()) files.push_back(e.path()); }
    else files.push_back(in);
    std::sort(files.begin(), files.end());

    uint64_t large = 0, small = 0;
    int done = 0, failed = 0;
    for (const auto& path : files) {
        const std::string name = path.filename().string(), ending = path.extension().string();
        const bool packed_file = ending == ".nacap", raw_file = ending == ".raw";
        if (!only.empty() && (packed_file || raw_file) && name.find(only) == std::string::npos) continue;
        std::vector<uint8_t> packed, raw;
        cap::codec::Plane plane;
        cap::codec::Rule rule;
        if (pack && raw_file) {
            std::string plane_name;
            double scale = 1;
            const bool known = describe(path, plane, plane_name, scale);
            bool ok = known && read(path, raw) && raw.size() == plane.bytes &&
                      cap::PackPicture(plane, cap::ContentOf(plane_name), raw.data(), packed, scale);
            // Written, then read back from the disk and unpacked, before it may stand for the original.
            if (ok) {
                std::vector<uint8_t> again, restored;
                fs::path target = out / path.stem();
                target += ".nacap";
                ok = cap::WritePacked(out / path.stem(), packed) && read(target, again) &&
                     cap::codec::Decode(again.data(), again.size(), plane, rule, restored) && restored.size() == raw.size();
            }
            if (!ok) { std::printf("FAILED  %s%s\n", name.c_str(), known ? "" : " (no description of it)"); ++failed; continue; }
        } else if (packed_file && !pack) {
            if (views) { done += cap::SaveView(path.parent_path() / path.stem()); continue; }
            if (!read(path, packed) || !cap::codec::Decode(packed.data(), packed.size(), plane, rule, raw) ||
                (unpack && !write(out / (path.stem().string() + ".raw"), raw))) {
                std::printf("FAILED  %s\n", name.c_str());
                ++failed;
                continue;
            }
        } else {
            if ((pack || unpack) && !raw_file && !packed_file) fs::copy_file(path, out / path.filename(), fs::copy_options::overwrite_existing);
            continue;
        }
        ++done;
        large += plane.bytes;
        small += packed.size();
        std::printf("%-40s %5ux%-5u format %-3u %8.2f MB raw %8.2f MB kept  %s\n", name.c_str(), plane.width, plane.height, plane.format,
                    double(plane.bytes) / 1e6, double(packed.size()) / 1e6, precision(rule).c_str());
    }
    if (views) std::printf("%d pictures to look at\n", done);
    else std::printf("%d pictures: %.1f MB raw, %.1f MB kept (%.1f to 1)%s\n", done, double(large) / 1e6, double(small) / 1e6,
                     small ? double(large) / double(small) : 0.0, failed ? "; SOME FAILED, see above" : "");
    return failed ? 1 : 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "stopped: %s\n", e.what());
    return 1;
}
