#pragma once
// Pictures are only ever saved small (JPEG), by Windows' own encoder.
#include <string>
#include <vector>

#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

inline void SaveJpeg(const std::string& file, std::vector<uint8_t> rgb, int w, int h)
{
    using Microsoft::WRL::ComPtr;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    for (size_t i = 0; i + 2 < rgb.size(); i += 3) std::swap(rgb[i], rgb[i + 2]);
    ComPtr<IWICImagingFactory> f; ComPtr<IWICStream> s; ComPtr<IWICBitmapEncoder> e; ComPtr<IWICBitmapFrameEncode> p; ComPtr<IPropertyBag2> bag;
    const std::wstring name(file.begin(), file.end());
    GUID format = GUID_WICPixelFormat24bppBGR;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) || FAILED(f->CreateStream(&s))
        || FAILED(s->InitializeFromFilename(name.c_str(), GENERIC_WRITE)) || FAILED(f->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &e))
        || FAILED(e->Initialize(s.Get(), WICBitmapEncoderNoCache)) || FAILED(e->CreateNewFrame(&p, &bag))) { std::printf("could not save %s\n", file.c_str()); return; }
    PROPBAG2 option{}; option.pstrName = const_cast<wchar_t*>(L"ImageQuality");
    VARIANT v; VariantInit(&v); v.vt = VT_R4; v.fltVal = 0.9f;
    if (bag) bag->Write(1, &option, &v);
    if (FAILED(p->Initialize(bag.Get())) || FAILED(p->SetSize(static_cast<UINT>(w), static_cast<UINT>(h))) || FAILED(p->SetPixelFormat(&format))
        || FAILED(p->WritePixels(static_cast<UINT>(h), static_cast<UINT>(w * 3), static_cast<UINT>(rgb.size()), rgb.data())) || FAILED(p->Commit()) || FAILED(e->Commit()))
        std::printf("could not save %s\n", file.c_str());
}
