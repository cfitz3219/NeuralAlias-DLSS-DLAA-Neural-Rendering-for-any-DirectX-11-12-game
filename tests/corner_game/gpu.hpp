#pragma once
// The little the test game asks of a graphics API, and nothing about corners. gpu11.hpp and gpu12.hpp answer it.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgiformat.h>

struct Picture {
    int w = 0, h = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN; // D32_FLOAT makes a depth picture that can be read
    const char* name = "";
    std::vector<std::vector<uint32_t>> levels; // RGBA8 content, for a picture that is only read
    int id = -1;
    // Kept by the corner layer (layer.hpp): which part of it holds what was drawn last.
    float sx = 1, sy = 1;
};
struct Table { uint32_t count = 0; int id = -1; };

struct Drawing {
    const char* vs = nullptr;
    const char* ps = nullptr;
    std::vector<Picture*> targets;
    Picture* depth = nullptr;
    bool depth_write = true, blend = false;
    Picture* reads[8] = {};
    Table* table = nullptr; // t7
    uint32_t vertices = 3, instances = 1;
    float x = 0, y = 0, w = 0, h = 0; // the viewport
};

struct Gpu {
    virtual ~Gpu() = default;
    virtual const char* Name() const = 0;
    virtual const char* ShaderKind() const = 0; // the ending of the shader files
    virtual std::string Card() const = 0;
    virtual void Make(Picture&) = 0;
    virtual void Make(Table&) = 0;
    virtual int Shader(char stage, const std::vector<uint8_t>& code) = 0; // -1: the API refused it
    virtual void Constants(int slot, const void* data, size_t bytes) = 0;
    virtual void Clear(Picture&, const float colour[4]) = 0;
    virtual void Draw(const Drawing&, int vs, int ps) = 0;
    virtual void Compute(int cs, Picture* const reads[8], Table& out, uint32_t x, uint32_t y) = 0;
    virtual void Copy(Picture& to, Picture& from) = 0;
    virtual void CountBegin() = 0;
    virtual void CountEnd() = 0;
    virtual bool Blocks(int wide, int high) = 0; // one shading for so many pixels (the Fold's saving); false: not on this card
    virtual void Stamp(int which) = 0;
    virtual void Finish(uint64_t& counted, std::vector<double>& ms_between_stamps) = 0; // ends the picture and waits for it
    virtual std::vector<float> Read(Picture&) = 0; // four numbers per pixel
};

[[noreturn]] inline void Stop(const char* what, long hr = 0)
{
    std::printf("STOPPED: %s (0x%08lx)\n", what, static_cast<unsigned long>(hr));
    std::fflush(stdout);
    std::exit(3);
}
inline void Must(HRESULT hr, const char* what) { if (FAILED(hr)) Stop(what, hr); }

constexpr int kStamps = 6;

inline float Half(uint16_t h)
{
    const uint32_t e = (h >> 10) & 31, m = h & 1023;
    float v = e == 0 ? m * 5.9604645e-8f : e == 31 ? 1e9f : (1.0f + m / 1024.0f) * (e >= 15 ? static_cast<float>(1u << (e - 15)) : 1.0f / static_cast<float>(1u << (15 - e)));
    return h & 0x8000 ? -v : v;
}
// One pixel of the formats the game reads back.
inline void Unpack(DXGI_FORMAT f, const uint8_t* p, float out[4])
{
    out[0] = out[1] = out[2] = 0; out[3] = 1;
    if (f == DXGI_FORMAT_R16G16B16A16_FLOAT) { const auto* h = reinterpret_cast<const uint16_t*>(p); for (int i = 0; i < 4; ++i) out[i] = Half(h[i]); }
    else if (f == DXGI_FORMAT_R8G8B8A8_UNORM) for (int i = 0; i < 4; ++i) out[i] = p[i] / 255.0f;
    else if (f == DXGI_FORMAT_R8_UNORM) out[0] = out[1] = out[2] = p[0] / 255.0f;
    else if (f == DXGI_FORMAT_D32_FLOAT) { const float d = *reinterpret_cast<const float*>(p); out[0] = out[1] = out[2] = d; }
}
inline int PixelBytes(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : f == DXGI_FORMAT_R8_UNORM ? 1 : 4;
}
