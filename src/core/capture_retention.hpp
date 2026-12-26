#pragma once
#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace na::capture::retention {

// Session ownership alone says nothing about files a player added later.
// Match the writer's complete filename, including its session type. Unknown
// companions protect the whole recording until their writer is accounted for.
inline bool RecorderFile(std::wstring_view kind, std::wstring_view name)
{
    if (name == L"session.json") return true;
    // A compressed picture stands where the raw one stood; the JPEG made from it only exists for shown pictures.
    std::wstring as_raw;
    const auto stands_for = [&](std::wstring_view ending, std::wstring_view raw) {
        if (name.size() <= ending.size() || name.substr(name.size() - ending.size()) != ending) return false;
        as_raw.assign(name.substr(0, name.size() - ending.size())).append(raw);
        name = as_raw;
        return true;
    };
    if (!stands_for(L".nacap", L".raw") && !stands_for(L"-backbuffer.jpg", L"-backbuffer.raw") &&
        !stands_for(L"-present.jpg", L"-present.raw") && kind == L"fgout") stands_for(L".jpg", L".raw");
    const auto take = [&](std::wstring_view prefix) {
        if (name.substr(0, prefix.size()) != prefix) return false;
        name.remove_prefix(prefix.size());
        return true;
    };
    const auto number = [&](size_t minimum) {
        const auto n = name.find_first_not_of(L"0123456789");
        if (n == name.npos || n < minimum || n > 20) return false;
        name.remove_prefix(n);
        return true;
    };
    if (kind == L"fgout")
        return name == L"presented.json" || (number(2) &&
            (name == L"-previous-real.raw" || name == L"-generated.raw" || name == L"-next-real.raw"));
    if (kind == L"frames" || kind == L"presents") {
        if (!take(L"frame") || !number(1)) return false;
        return name == L"-meta.json" || name == L"-backbuffer.raw" || name == L"-backbuffer.bmp" ||
            (kind == L"frames" && (name == L"-color.raw" || name == L"-depth.raw" ||
                                   name == L"-motion.raw" || name == L"-dlssout.raw"));
    }
    if (kind != L"j2") return false;
    if (name == L"trigger.txt" || name == L"index.csv" || name == L"frames.csv" ||
        name == L"pre-interface.json" || name == L"scene-blends.jsonl") return true;
    if (take(L"scene-blend-"))
        return number(1) && take(L"-") && number(1) && take(L"-") && number(1) && name == L".raw";
    if (take(L"pre-interface-"))
        return number(5) && (name == L"-hudfree.raw" ||
                             (take(L"-before-draw") && number(1) && name == L".raw"));
    if (!number(5) || !take(L"-")) return false;
    constexpr std::wstring_view planes[] = {
        L"meta.json", L"color.raw", L"depth.raw", L"motion.raw", L"dlssout.raw", L"present.raw",
        L"source_color.raw", L"source_depth.raw", L"provenance.raw", L"scene_color.raw",
        L"velocity_candidate_0.raw", L"velocity_candidate_1.raw", L"velocity_half_0.raw", L"velocity_half_1.raw",
        L"flow_residual.raw", L"flow_valid.raw", L"flow_mask.raw", L"hud_sheet_before_prev.raw",
        L"hud_scene.raw", L"hud_full.raw", L"hud_native.raw", L"hud_replay_check.raw", L"hud_draw_mask.raw",
        L"hud_n0.raw", L"hud_n1.raw", L"hud_l0.raw", L"hud_l1.raw", L"hud_probe_candidate.raw"
    };
    for (const auto plane : planes) if (name == plane) return true;
    return false;
}

// Builds before the texture writer made its folder on demand left an empty
// "textures" folder in every j2 recording. An empty one holds nothing a player
// added, so it must not keep the recording out of storage reclamation. The
// caller confirms that it is empty. Any other folder still protects the session.
inline bool RecorderEmptyFolder(std::wstring_view kind, std::wstring_view name)
{
    return kind == L"j2" && name == L"textures";
}

struct Candidate {
    uint64_t created;
    uint64_t bytes;
};

// Subtraction avoids wrapping when a capture estimate or reserve is unusually large.
inline bool HasRoom(uint64_t free_bytes, uint64_t reserve, uint64_t capture_bytes)
{
    return free_bytes >= reserve && free_bytes - reserve >= capture_bytes;
}

inline bool CanReclaim(uint64_t free_bytes, uint64_t reserve, uint64_t capture_bytes,
                       const std::vector<Candidate>& candidates)
{
    for (const auto& candidate : candidates) {
        if (HasRoom(free_bytes, reserve, capture_bytes)) return true;
        free_bytes += (std::min)(UINT64_MAX - free_bytes, candidate.bytes);
    }
    return HasRoom(free_bytes, reserve, capture_bytes);
}

inline bool Older(const Candidate& a, const Candidate& b)
{
    return a.created < b.created;
}

} // namespace na::capture::retention
