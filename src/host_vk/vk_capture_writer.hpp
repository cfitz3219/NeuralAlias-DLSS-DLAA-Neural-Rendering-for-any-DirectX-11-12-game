// Saves captured pictures for the Vulkan layer's Debug menu (the DX menu's capture buttons).
// The game's threads only hand over a copy of the bytes; one background thread writes the files,
// so a capture never makes the game wait for the disk.
//
// Each picture is saved as a .bmp to look at (8 and 10 bit pictures as they are; float pictures
// clamped to 0..1 and gamma 2.2, which is a view, not the data) and, for float pictures, as a
// .raw with the exact bytes. meta.txt in the folder says what each file is.
#pragma once

#include <vulkan/vulkan.h>

#if defined(_WIN32)
#include <share.h>
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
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

inline float HalfToFloat(uint16_t v)
{
    const uint32_t sign = (v >> 15) & 1u, exp = (v >> 10) & 31u, man = v & 1023u;
    float f;
    if (exp == 0) f = std::ldexp(static_cast<float>(man), -24);
    else if (exp == 31) f = man ? 0.f : 65504.f;
    else f = std::ldexp(static_cast<float>(man + 1024u), static_cast<int>(exp) - 25);
    return sign ? -f : f;
}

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

// One pixel as 8-bit blue, green, red. False: this format has no .bmp view here.
inline bool ToBgr8(VkFormat f, const uint8_t* p, uint8_t out[3])
{
    const auto unit = [](float v) { return static_cast<uint8_t>(std::lround(std::pow(std::clamp(v, 0.f, 1.f), 1.f / 2.2f) * 255.f)); };
    switch (f) {
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB: out[0] = p[0]; out[1] = p[1]; out[2] = p[2]; return true;
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32: out[0] = p[2]; out[1] = p[1]; out[2] = p[0]; return true;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32: {
        uint32_t v;
        std::memcpy(&v, p, 4);
        const uint8_t low = static_cast<uint8_t>((v & 1023u) >> 2), mid = static_cast<uint8_t>(((v >> 10) & 1023u) >> 2), high = static_cast<uint8_t>(((v >> 20) & 1023u) >> 2);
        const bool red_low = f == VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        out[0] = red_low ? high : low;
        out[1] = mid;
        out[2] = red_low ? low : high;
        return true;
    }
    case VK_FORMAT_R16G16B16A16_SFLOAT: {
        uint16_t c[3];
        std::memcpy(c, p, 6);
        out[0] = unit(HalfToFloat(c[2]));
        out[1] = unit(HalfToFloat(c[1]));
        out[2] = unit(HalfToFloat(c[0]));
        return true;
    }
    case VK_FORMAT_R16G16B16A16_UNORM: {
        uint16_t c[3];
        std::memcpy(c, p, 6);
        out[0] = static_cast<uint8_t>(c[2] >> 8);
        out[1] = static_cast<uint8_t>(c[1] >> 8);
        out[2] = static_cast<uint8_t>(c[0] >> 8);
        return true;
    }
    default: return false;
    }
}

inline bool IsFloat(VkFormat f) { return f == VK_FORMAT_R16G16B16A16_SFLOAT || f == VK_FORMAT_R32G32B32A32_SFLOAT || f == VK_FORMAT_B10G11R11_UFLOAT_PACK32; }

inline FILE* Open(const std::filesystem::path& p, const char* mode)
{
#if defined(_WIN32)
    const std::wstring wide_mode(mode, mode + std::strlen(mode));
    return _wfsopen(p.wstring().c_str(), wide_mode.c_str(), _SH_DENYWR);
#else
    return std::fopen(p.string().c_str(), mode);
#endif
}

inline bool WriteBmp(const Job& j)
{
    const uint32_t bpp = BytesPerPixel(j.format);
    uint8_t probe[3];
    if (!bpp || j.bytes.size() < static_cast<size_t>(j.w) * j.h * bpp || !ToBgr8(j.format, j.bytes.data(), probe)) return false;
    std::filesystem::path path = j.stem;
    path += ".bmp";
    FILE* f = Open(path, "wb");
    if (!f) return false;
    const uint32_t row = (j.w * 3u + 3u) & ~3u, data = row * j.h;
    uint8_t head[54] = {'B', 'M'};
    const auto put = [&](size_t at, uint32_t v) { std::memcpy(head + at, &v, 4); };
    put(2, 54 + data);
    put(10, 54);
    put(14, 40);
    put(18, j.w);
    put(22, static_cast<uint32_t>(-static_cast<int32_t>(j.h))); // top row first
    head[26] = 1;
    head[28] = 24;
    put(34, data);
    bool ok = std::fwrite(head, 1, sizeof head, f) == sizeof head;
    std::vector<uint8_t> line(row, 0);
    const uint8_t* p = j.bytes.data();
    for (uint32_t y = 0; y < j.h && ok; ++y) {
        for (uint32_t x = 0; x < j.w; ++x, p += bpp) ToBgr8(j.format, p, &line[static_cast<size_t>(x) * 3]);
        ok = std::fwrite(line.data(), 1, row, f) == row;
    }
    return std::fclose(f) == 0 && ok;
}

inline bool WriteRaw(const Job& j)
{
    std::filesystem::path path = j.stem;
    path += ".raw";
    FILE* f = Open(path, "wb");
    if (!f) return false;
    const bool ok = std::fwrite(j.bytes.data(), 1, j.bytes.size(), f) == j.bytes.size();
    return std::fclose(f) == 0 && ok;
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
        done_.wait(l,[this]{ return !running_; });
        if (thread_.joinable()) thread_.join();
    }


private:
    void Run()
    {
        for (;;) {
            Job job;
            {
                std::lock_guard<std::mutex> l(mu_);
                if (queue_.empty()) { running_ = false; done_.notify_all(); return; }
                job = std::move(queue_.front());
                queue_.pop_front();
            }
            const bool bmp = WriteBmp(job);
            const bool needs_raw = IsFloat(job.format) || !bmp;
            const bool raw = needs_raw && WriteRaw(job);
            bool meta_ok = false;
            std::filesystem::path meta = job.stem.parent_path() / "meta.txt";
            if (FILE* f = Open(meta, "ab")) {
                std::fprintf(f, "%s: %ux%u, Vulkan format %d, %s%s. %s\n", job.stem.filename().u8string().c_str(), job.w, job.h, static_cast<int>(job.format),
                             bmp ? ".bmp to look at" : "no .bmp for this format", raw ? ", .raw holds the exact bytes" : needs_raw ? ", .raw write failed" : "", job.meta.c_str());
                meta_ok = std::ferror(f) == 0;
                if (std::fclose(f) != 0) meta_ok = false;
            }
            std::lock_guard<std::mutex> l(mu_);
            auto& counts=by_dir_[job.stem.parent_path()];
            if ((needs_raw ? raw : bmp) && meta_ok) ++counts.written;
            else ++counts.errors;
            pending_bytes_ -= job.bytes.size();
        }
    }
    mutable std::mutex mu_;
    std::map<std::filesystem::path, Counts> by_dir_;
    std::condition_variable done_;
    std::thread thread_;
    size_t pending_bytes_ = 0;
    std::deque<Job> queue_;
    bool running_ = false;

};

} // namespace na::vkcapture
