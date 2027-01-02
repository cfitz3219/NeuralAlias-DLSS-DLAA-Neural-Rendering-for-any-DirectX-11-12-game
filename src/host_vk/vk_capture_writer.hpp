// Saves captured pictures for the Vulkan layer's Debug menu (the DX menu's capture buttons).
// The game's threads only hand over a copy of the bytes; one background thread writes the files,
// so a capture never makes the game wait for the disk.
//
// Each picture is saved compressed (.nacap, core/capture_codec.hpp: every value within a known error).
// When nothing waits to be saved any more, each gets a .jpg to look at (float pictures clamped to
// 0..1 and gamma 2.2, which is a view, not the data). meta.txt in the folder says what each file is.
#pragma once

#include <vulkan/vulkan.h>

#if defined(_WIN32)
#include <share.h>
#endif

#include "host_dx12/capture/picture_file.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace na::vkcapture {

struct Job {
    std::filesystem::path stem; // folder and file name without extension
    uint32_t w = 0, h = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
    std::vector<uint8_t> bytes; // tightly packed rows, top row first
    std::string meta;           // one line for meta.txt
};

inline uint32_t BytesPerPixel(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_R16G16B16A16_UNORM: return 8;
    case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return 4;
    default: return 0; // a format this writer does not know: refused, and the note says so
    }
}

// The DX recorders' format codes: a saved picture reads the same whichever API made it.
inline uint32_t DxgiFormat(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_R32G32B32A32_SFLOAT: return 2;
    case VK_FORMAT_R16G16B16A16_SFLOAT: return 10;
    case VK_FORMAT_R16G16B16A16_UNORM: return 11;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32: return 24; // the second one after SwapRedBlue10
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return 26;
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return 28;
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB: return 87;
    default: return 0;
    }
}

inline void SwapRedBlue10(std::vector<uint8_t>& bytes)
{
    for (size_t i = 0; i + 4 <= bytes.size(); i += 4) {
        uint32_t v;
        std::memcpy(&v, &bytes[i], 4);
        v = (v & 0xC00FFC00u) | ((v & 1023u) << 20) | ((v >> 20) & 1023u);
        std::memcpy(&bytes[i], &v, 4);
    }
}

inline FILE* Open(const std::filesystem::path& p, const char* mode)
{
#if defined(_WIN32)
    const std::wstring wide_mode(mode, mode + std::strlen(mode));
    return _wfsopen(p.wstring().c_str(), wide_mode.c_str(), _SH_DENYWR);
#else
    return std::fopen(p.string().c_str(), mode);
#endif
}

inline bool Save(Job& j)
{
    const uint32_t bpp = BytesPerPixel(j.format);
    if (!bpp || j.bytes.size() < static_cast<size_t>(j.w) * j.h * bpp) return false;
    if (j.format == VK_FORMAT_A2R10G10B10_UNORM_PACK32) SwapRedBlue10(j.bytes);
    const na::capture::codec::Plane plane{DxgiFormat(j.format), j.w, j.h, j.w * bpp, uint64_t(j.w) * j.h * bpp};
    std::vector<uint8_t> packed;
    return na::capture::PackPicture(plane, na::capture::codec::Content::Picture, j.bytes.data(), packed) &&
           na::capture::WritePacked(j.stem, packed) != 0;
}

class Writer {
public:
    static Writer& Get()
    {
        static Writer* w = new Writer; // device teardown joins the worker before the layer can unload
        return *w;
    }
    struct Counts { uint32_t queued=0, written=0, errors=0; };
    Counts ForFolder(const std::filesystem::path& folder) const {
        std::lock_guard<std::mutex> l(mu_); auto it=by_dir_.find(folder); return it==by_dir_.end() ? Counts{} : it->second;
    }
    void Add(Job&& job)
    {
        std::lock_guard<std::mutex> l(mu_);
        const auto folder=job.stem.parent_path();
        if (by_dir_.size()>=32 && !by_dir_.count(folder)) {
            for(auto it=by_dir_.begin();it!=by_dir_.end();++it) if(it->second.queued==it->second.written+it->second.errors) {by_dir_.erase(it);break;}
        }
        auto& counts=by_dir_[folder]; ++counts.queued;
        constexpr size_t budget = 256u * 1024 * 1024;
        if (job.bytes.size() > budget - pending_bytes_) { ++counts.errors; return; }
        pending_bytes_ += job.bytes.size();
        queue_.push_back(std::move(job));
        if (!running_) {
            running_ = true;
            if (thread_.joinable()) thread_.join(); // previous worker finished its disk work
            thread_ = std::thread([this] { Run(); });
        }
    }
    void Drain() { // called only at device teardown
        std::unique_lock<std::mutex> l(mu_);
        draining_ = true; // pictures still waiting are saved; the views to look at are not worth holding the game's exit for
        done_.wait(l,[this]{ return !running_; });
        draining_ = false;
        if (thread_.joinable()) thread_.join();
    }


private:
    void Run()
    {
        for (;;) {
            Job job;
            std::filesystem::path view;
            {
                std::lock_guard<std::mutex> l(mu_);
                if (!queue_.empty()) {
                    job = std::move(queue_.front());
                    queue_.pop_front();
                } else if (!views_.empty() && !draining_) {
                    view = std::move(views_.front());
                    views_.pop_front();
                } else { views_.clear(); running_ = false; done_.notify_all(); return; }
            }
            if (!view.empty()) { na::capture::SaveView(view); continue; }
            const size_t held = job.bytes.size();
            const bool saved = Save(job);
            bool meta_ok = false;
            std::filesystem::path meta = job.stem.parent_path() / "meta.txt";
            if (FILE* f = Open(meta, "ab")) {
                std::fprintf(f, "%s: %ux%u, Vulkan format %d, %s. %s\n", job.stem.filename().u8string().c_str(), job.w, job.h, static_cast<int>(job.format),
                             saved ? "compressed data in .nacap, .jpg to look at" : "not saved", job.meta.c_str());
                meta_ok = std::ferror(f) == 0;
                if (std::fclose(f) != 0) meta_ok = false;
            }
            std::lock_guard<std::mutex> l(mu_);
            auto& counts=by_dir_[job.stem.parent_path()];
            if (saved) views_.push_back(job.stem);
            if (saved && meta_ok) ++counts.written;
            else ++counts.errors;
            pending_bytes_ -= held;
        }
    }
    mutable std::mutex mu_;
    std::map<std::filesystem::path, Counts> by_dir_;
    std::condition_variable done_;
    std::thread thread_;
    size_t pending_bytes_ = 0;
    std::deque<Job> queue_;
    std::deque<std::filesystem::path> views_;
    bool draining_ = false;
    bool running_ = false;

};

} // namespace na::vkcapture
