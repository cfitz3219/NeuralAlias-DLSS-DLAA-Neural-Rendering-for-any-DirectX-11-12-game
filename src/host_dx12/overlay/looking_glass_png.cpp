#include "host_dx12/overlay/looking_glass.hpp"
#include <DirectXPackedVector.h>
#include <wincodec.h>
#include <shlobj.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <vector>

namespace na::looking_glass
{
namespace
{
float Pq(unsigned code)
{
    const float e = std::pow(float(code) / 1023.f, 1.f / 78.84375f);
    return (10000.f / 203.f) * std::pow(std::max(0.f, e - .8359375f) / (18.8515625f - 18.6875f * e), 1.f / .1593017578125f);
}
BYTE Srgb(float x)
{
    if (!std::isfinite(x))
        return 0;
    x = std::clamp(x, 0.f, 1.f);
    return BYTE(std::lround(255.f * (x <= .0031308f ? 12.92f * x : 1.055f * std::pow(x, 1.f / 2.4f) - .055f)));
}
void ConvertRow(const Export &p, const BYTE *src, BYTE *dst)
{
    const DXGI_FORMAT fmt = color::ViewFormat(p.format);
    for (UINT x = 0; x < p.width; ++x, dst += 3)
    {
        if (fmt == DXGI_FORMAT_R8G8B8A8_UNORM || fmt == DXGI_FORMAT_B8G8R8A8_UNORM)
        {
            const bool rgba = fmt == DXGI_FORMAT_R8G8B8A8_UNORM;
            const auto *sample = src + 4 * x;
            dst[0] = sample[rgba ? 2 : 0];
            dst[1] = sample[1];
            dst[2] = sample[rgba ? 0 : 2];
            continue;
        }
        float r, g, b;
        if (fmt == DXGI_FORMAT_R10G10B10A2_UNORM)
        {
            UINT v;
            std::memcpy(&v, src + 4 * x, 4);
            const UINT cr = v & 1023, cg = (v >> 10) & 1023, cb = (v >> 20) & 1023;
            if (p.encoding != color::Encoding::HDR10)
            {
                dst[2] = BYTE((cr * 255 + 511) / 1023);
                dst[1] = BYTE((cg * 255 + 511) / 1023);
                dst[0] = BYTE((cb * 255 + 511) / 1023);
                continue;
            }
            static const auto pq = [] {
                std::array<float, 1024> values{};
                for (unsigned i = 0; i < values.size(); ++i)
                    values[i] = Pq(i);
                return values;
            }();
            const float pr = pq[cr], pg = pq[cg], pb = pq[cb];
            r = 1.66049f * pr - .58764f * pg - .07285f * pb;
            g = -.12455f * pr + 1.13290f * pg - .00835f * pb;
            b = -.01815f * pr - .10058f * pg + 1.11873f * pb;
        }
        else
        {
            uint16_t v[4];
            std::memcpy(v, src + 8 * x, 8);
            using DirectX::PackedVector::XMConvertHalfToFloat;
            r = XMConvertHalfToFloat(v[0]) * 80.f / 203.f;
            g = XMConvertHalfToFloat(v[1]) * 80.f / 203.f;
            b = XMConvertHalfToFloat(v[2]) * 80.f / 203.f;
        }
        // Fixed display transform for both exposures; keep midtones, roll highlights off together.
        const float peak = std::max({r, g, b});
        const float gain = peak > .8f ? (.8f + .2f * (1.f - std::exp(-5.f * (peak - .8f)))) / peak : 1.f;
        dst[2] = Srgb(r * gain);
        dst[1] = Srgb(g * gain);
        dst[0] = Srgb(b * gain);
    }
}
} // namespace
bool WritePng(const Export &p, const wchar_t *path)
{
    if (!p.memory || !p.width || !p.height)
        return false;
    const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(init) && init != RPC_E_CHANGED_MODE)
        return false;
    struct Apartment
    {
        bool leave;
        ~Apartment()
        {
            if (leave)
                CoUninitialize();
        }
    } apartment{SUCCEEDED(init)};
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) ||
        FAILED(factory->CreateStream(&stream)) || FAILED(stream->InitializeFromFilename(path, GENERIC_WRITE)) ||
        FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) ||
        FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(encoder->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr)) ||
        FAILED(frame->SetSize(p.width, p.height)) || FAILED(frame->SetPixelFormat(&format)) ||
        !IsEqualGUID(format, GUID_WICPixelFormat24bppBGR))
        return false;
    std::vector<BYTE> row(size_t(p.width) * 3);
    BYTE *data = nullptr;
    if (FAILED(p.memory->Map(0, nullptr, reinterpret_cast<void **>(&data))))
        return false;
    bool ok = true;
    for (UINT y = 0; y < p.height && ok; ++y)
    {
        ConvertRow(p, data + p.footprint.Offset + size_t(y) * p.footprint.Footprint.RowPitch, row.data());
        ok = SUCCEEDED(frame->WritePixels(1, UINT(row.size()), UINT(row.size()), row.data()));
    }
    D3D12_RANGE no_write{};
    p.memory->Unmap(0, &no_write);
    return ok && SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
}

std::wstring SaveInPictures(const Export &p)
{
    namespace fs = std::filesystem;
    PWSTR pictures = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Pictures, KF_FLAG_CREATE, nullptr, &pictures)))
        return {};
    fs::path dir = pictures;
    CoTaskMemFree(pictures);
    wchar_t exe[MAX_PATH]{};
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH))
        return {};
    dir = dir / L"NeuralAlias" / fs::path(exe).stem();
    std::error_code error;
    fs::create_directories(dir, error);
    if (error)
        return {};
    SYSTEMTIME t{};
    GetLocalTime(&t);
    GUID id{};
    if (FAILED(CoCreateGuid(&id)))
        return {};
    wchar_t name[120]{};
    swprintf_s(name, L"Looking-Glass-%04u%02u%02u-%02u%02u%02u-%08lX.png", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
               t.wSecond, id.Data1);
    const auto final = dir / name;
    const auto part = final.wstring() + L".part";
    if (WritePng(p, part.c_str()) && MoveFileW(part.c_str(), final.c_str()))
        return final.wstring();
    DeleteFileW(part.c_str());
    return {};
}
} // namespace na::looking_glass
