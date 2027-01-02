// Pictures leave the test game as JPEG only (WIC), never raw.
#pragma once
#include <wincodec.h>
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
// 32-bit pixels in memory order blue, green, red, unused; from a red-first picture with `rgba` set.
inline bool SaveJpg(const char* path, const uint8_t* px, UINT w, UINT h, UINT pitch, bool rgba, float quality = 0.92f, bool full = false)
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED); Microsoft::WRL::ComPtr<IWICImagingFactory> f; if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) return false;
    std::vector<uint8_t> b(size_t(w) * h * 3); for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) { const uint8_t* s = px + size_t(y) * pitch + size_t(x) * 4; uint8_t* d = &b[(size_t(y) * w + x) * 3]; d[0] = s[rgba ? 2 : 0]; d[1] = s[1]; d[2] = s[rgba ? 0 : 2]; }
    wchar_t wide[MAX_PATH]; MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, MAX_PATH); Microsoft::WRL::ComPtr<IWICStream> st; Microsoft::WRL::ComPtr<IWICBitmapEncoder> e; Microsoft::WRL::ComPtr<IWICBitmapFrameEncode> fr; Microsoft::WRL::ComPtr<IPropertyBag2> bag;
    if (FAILED(f->CreateStream(&st)) || FAILED(st->InitializeFromFilename(wide, GENERIC_WRITE)) || FAILED(f->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &e)) || FAILED(e->Initialize(st.Get(), WICBitmapEncoderNoCache)) || FAILED(e->CreateNewFrame(&fr, &bag))) return false;
    PROPBAG2 o{}; o.pstrName = const_cast<wchar_t*>(L"ImageQuality"); VARIANT v{}; v.vt = VT_R4; v.fltVal = quality; bag->Write(1, &o, &v); if (full) { PROPBAG2 q{}; q.pstrName = const_cast<wchar_t*>(L"JpegYCrCbSubsampling"); VARIANT u{}; u.vt = VT_UI1; u.bVal = 3; bag->Write(1, &q, &u); }
    WICPixelFormatGUID g = GUID_WICPixelFormat24bppBGR; return SUCCEEDED(fr->Initialize(bag.Get())) && SUCCEEDED(fr->SetSize(w, h)) && SUCCEEDED(fr->SetPixelFormat(&g)) && SUCCEEDED(fr->WritePixels(h, w * 3, UINT(b.size()), b.data())) && SUCCEEDED(fr->Commit()) && SUCCEEDED(e->Commit());
}

// Blue, green, red, unused.
inline bool LoadJpg(const char* path, std::vector<uint8_t>& px, UINT& w, UINT& h)
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED); Microsoft::WRL::ComPtr<IWICImagingFactory> f; Microsoft::WRL::ComPtr<IWICBitmapDecoder> d; Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> r; Microsoft::WRL::ComPtr<IWICBitmapSource> c; wchar_t wide[MAX_PATH]; MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, MAX_PATH);
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) || FAILED(f->CreateDecoderFromFilename(wide, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &d)) || FAILED(d->GetFrame(0, &r)) || FAILED(r->GetSize(&w, &h)) || FAILED(WICConvertBitmapSource(GUID_WICPixelFormat32bppBGR, r.Get(), &c))) return false;
    px.resize(size_t(w) * h * 4); return SUCCEEDED(c->CopyPixels(nullptr, w * 4, UINT(px.size()), px.data()));
}
