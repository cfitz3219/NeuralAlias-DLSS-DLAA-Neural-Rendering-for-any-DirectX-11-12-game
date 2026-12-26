#include "host_dx12/capture/picture_file.hpp"

#if defined(_WIN32)
#include "host_dx12/background/efficiency.hpp"

#include <windows.h>
// intsafe.h, which Windows' picture headers bring in, states FAILED and SUCCEEDED again. Ours (diag/failure_trace.hpp,
// put in before every file) stand aside for it and hold for the rest of this file.
#pragma push_macro("FAILED")
#pragma push_macro("SUCCEEDED")
#undef FAILED
#undef SUCCEEDED
#include <intsafe.h>
#pragma pop_macro("SUCCEEDED")
#pragma pop_macro("FAILED")
#include <wincodec.h>
#include <wrl/client.h>
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <system_error>
#include <thread>

namespace na::capture {
namespace {

// Helper threads for the bands of one picture. The caller always works too and needs none of them,
// so a machine that refuses a thread only takes longer. Helpers leave after a few idle seconds.
class Crew {
public:
    static Crew& Get() { static Crew* crew = new Crew; return *crew; } // helpers may outlive static teardown

    void operator()(uint32_t count, const std::function<void(uint32_t)>& work)
    {
        auto job = std::make_shared<Job>();
        job->count = count;
        job->work = &work;
        if (count > 1) {
            std::lock_guard<std::mutex> lock(m_);
            job_ = job;
            ++turn_;
            const uint32_t wanted = std::clamp(std::thread::hardware_concurrency() / 8u, 1u, 4u);
            while (alive_ < wanted) {
                try { std::thread([this] { Help(); }).detach(); } catch (const std::system_error&) { break; }
                ++alive_;
            }
        }
        wake_.notify_all();
        job->Work();
        std::unique_lock<std::mutex> lock(job->m);
        job->all.wait(lock, [&] { return job->done == job->count; });
        if (job->failed) throw std::bad_alloc(); // on the caller's thread, never on a helper's
    }

private:
    struct Job {
        uint32_t count = 0;
        const std::function<void(uint32_t)>* work = nullptr; // read only for a band that is still to be done
        std::atomic<uint32_t> next{0};
        std::mutex m;
        std::condition_variable all;
        uint32_t done = 0;
        bool failed = false;
        void Work()
        {
            for (uint32_t i; (i = next.fetch_add(1)) < count;) {
                bool ok = true;
                try { (*work)(i); } catch (...) { ok = false; }
                std::lock_guard<std::mutex> lock(m);
                failed |= !ok;
                if (++done == count) all.notify_all();
            }
        }
    };
    void Help()
    {
#if defined(_WIN32)
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        na::background::PreferEfficiencyCores();
#endif
        uint64_t seen = 0;
        for (;;) {
            std::shared_ptr<Job> job;
            {
                std::unique_lock<std::mutex> lock(m_);
                if (!wake_.wait_for(lock, std::chrono::seconds(5), [&] { return turn_ != seen; })) {
                    --alive_;
                    return;
                }
                seen = turn_;
                job = job_;
            }
            job->Work();
        }
    }
    std::mutex m_;
    std::condition_variable wake_;
    std::shared_ptr<Job> job_;
    uint64_t turn_ = 0;
    uint32_t alive_ = 0;
};

FILE* open_file(const std::filesystem::path& path, bool write)
{
#if defined(_WIN32)
    FILE* file = nullptr;
    return _wfopen_s(&file, path.c_str(), write ? L"wb" : L"rb") == 0 ? file : nullptr;
#else
    return std::fopen(path.c_str(), write ? "wb" : "rb");
#endif
}

bool read_all(const std::filesystem::path& path, std::vector<uint8_t>& out)
{
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    FILE* file = error ? nullptr : open_file(path, false);
    if (!file) return false;
    out.resize(static_cast<size_t>(size));
    const bool ok = std::fread(out.data(), 1, out.size(), file) == out.size();
    std::fclose(file);
    return ok;
}

// One pixel as 8-bit blue, green, red. Floats are clamped to 0..1 with gamma 2.2: a view, not the data.
class Viewer {
public:
    explicit Viewer(uint32_t dxgi) : layout_(codec::LayoutOf(dxgi)), blue_first_(dxgi >= 87 && dxgi <= 93)
    {
        if (layout_.kind == codec::Kind::Half && layout_.count == 4) {
            shown_.resize(65536);
            for (uint32_t v = 0; v < 65536; ++v) {
                const float f = codec::detail::HalfToFloat(v);
                shown_[v] = f > 0 ? static_cast<uint8_t>(std::lround(std::pow((std::min)(f, 1.0f), 1.0f / 2.2f) * 255.0f)) : uint8_t(0);
            }
        }
    }
    bool Can() const
    {
        return !shown_.empty() || (layout_.kind == codec::Kind::Unsigned && layout_.count == 4 && (layout_.bits[0] == 8 || layout_.bits[0] == 10));
    }
    void Row(const uint8_t* in, uint32_t width, uint8_t* out) const
    {
        for (uint32_t x = 0; x < width; ++x, in += layout_.stride, out += 3) {
            if (!shown_.empty()) {
                uint16_t c[3];
                std::memcpy(c, in, 6);
                for (int i = 0; i < 3; ++i) out[i] = shown_[c[2 - i]];
            } else if (layout_.bits[0] == 10) {
                uint32_t v;
                std::memcpy(&v, in, 4);
                for (int i = 0; i < 3; ++i) out[i] = static_cast<uint8_t>(((v >> (20 - 10 * i)) & 1023u) >> 2);
            } else {
                for (int i = 0; i < 3; ++i) out[i] = in[blue_first_ ? i : 2 - i];
            }
        }
    }
private:
    codec::Layout layout_;
    bool blue_first_;
    std::vector<uint8_t> shown_;
};

#if defined(_WIN32)
bool write_jpeg(const std::filesystem::path& path, uint32_t width, uint32_t height, const std::function<void(uint32_t, uint8_t*)>& row)
{
    using Microsoft::WRL::ComPtr;
    const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(init) && init != RPC_E_CHANGED_MODE) return false;
    struct Apartment { bool leave; ~Apartment() { if (leave) CoUninitialize(); } } apartment{SUCCEEDED(init)};
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> options;
    WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) ||
        FAILED(factory->CreateStream(&stream)) || FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) ||
        FAILED(factory->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &encoder)) ||
        FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) || FAILED(encoder->CreateNewFrame(&frame, &options)))
        return false;
    wchar_t name[] = L"ImageQuality";
    PROPBAG2 option{};
    option.pstrName = name;
    VARIANT quality;
    VariantInit(&quality);
    quality.vt = VT_R4;
    quality.fltVal = 0.92f;
    if (FAILED(options->Write(1, &option, &quality)) || FAILED(frame->Initialize(options.Get())) ||
        FAILED(frame->SetSize(width, height)) || FAILED(frame->SetPixelFormat(&format)) ||
        !IsEqualGUID(format, GUID_WICPixelFormat24bppBGR))
        return false;
    constexpr uint32_t kRows = 32;
    std::vector<uint8_t> rows(size_t(width) * 3 * kRows);
    for (uint32_t y = 0; y < height; y += kRows) {
        const uint32_t count = (std::min)(kRows, height - y);
        for (uint32_t i = 0; i < count; ++i) row(y + i, rows.data() + size_t(i) * width * 3);
        if (FAILED(frame->WritePixels(count, width * 3, count * width * 3, rows.data()))) return false;
    }
    return SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
}
#else
bool write_bmp(const std::filesystem::path& path, uint32_t width, uint32_t height, const std::function<void(uint32_t, uint8_t*)>& row)
{
    FILE* file = open_file(path, true);
    if (!file) return false;
    const uint32_t pitch = (width * 3 + 3) & ~3u, size = pitch * height;
    uint8_t head[54] = {'B', 'M'};
    const auto put = [&](size_t at, uint32_t v) { std::memcpy(head + at, &v, 4); };
    put(2, 54 + size); put(10, 54); put(14, 40); put(18, width);
    put(22, static_cast<uint32_t>(-static_cast<int32_t>(height))); // top row first
    head[26] = 1; head[28] = 24;
    put(34, size);
    bool ok = std::fwrite(head, 1, sizeof head, file) == sizeof head;
    std::vector<uint8_t> line(pitch);
    for (uint32_t y = 0; y < height && ok; ++y) { row(y, line.data()); ok = std::fwrite(line.data(), 1, pitch, file) == pitch; }
    return std::fclose(file) == 0 && ok;
}
#endif

} // namespace

codec::Content ContentOf(std::string_view plane)
{
    using codec::Content;
    if (plane == "motion") return Content::Motion;
    if (plane.find("depth") != plane.npos) return Content::Depth;
    // Masks, provenance codes, flow measurements and candidates the search is still judging are data: no picture's rounding.
    for (const std::string_view name : {"color", "source_color", "scene_color", "dlssout", "present", "backbuffer", "hud_sheet_before_prev",
                                        "hud_scene", "hud_full", "hud_native", "hud_replay_check", "hud_n0", "hud_n1", "hud_l0", "hud_l1",
                                        "hud_probe_candidate"})
        if (plane == name) return Content::Picture;
    return Content::Data;
}

bool PackPicture(const codec::Plane& plane, codec::Content content, const void* data, std::vector<uint8_t>& out, double pixels_per_unit)
{
    try {
        return codec::Encode(plane, codec::RuleFor(plane.format, content, pixels_per_unit), static_cast<const uint8_t*>(data), out,
                             [](uint32_t count, auto&& work) { Crew::Get()(count, work); });
    } catch (const std::bad_alloc&) { // a game short of memory loses the picture, not the game
        return false;
    }
}

uint64_t WritePacked(const std::filesystem::path& stem, const std::vector<uint8_t>& packed)
{
    std::filesystem::path path = stem;
    path += ".nacap";
    FILE* file = open_file(path, true);
    if (!file) return 0;
    bool ok = std::fwrite(packed.data(), 1, packed.size(), file) == packed.size();
    ok = std::fclose(file) == 0 && ok;
    if (ok) return packed.size();
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    return 0;
}

bool SaveView(const std::filesystem::path& stem)
try {
    std::filesystem::path path = stem;
    path += ".nacap";
    std::vector<uint8_t> packed, raw;
    codec::Plane plane;
    codec::Rule rule;
    if (!read_all(path, packed) || !codec::Decode(packed.data(), packed.size(), plane, rule, raw,
                                                  [](uint32_t count, auto&& work) { Crew::Get()(count, work); })) return false;
    const Viewer viewer(plane.format);
    if (!viewer.Can()) return false;
    const auto row = [&](uint32_t y, uint8_t* out) { viewer.Row(raw.data() + size_t(y) * plane.row_pitch, plane.width, out); };
    path = stem;
#if defined(_WIN32)
    path += ".jpg";
    const bool ok = write_jpeg(path, plane.width, plane.height, row);
#else
    path += ".bmp";
    const bool ok = write_bmp(path, plane.width, plane.height, row);
#endif
    std::error_code ignored;
    if (!ok) std::filesystem::remove(path, ignored);
    return ok;
} catch (const std::exception&) {
    return false;
}

} // namespace na::capture
