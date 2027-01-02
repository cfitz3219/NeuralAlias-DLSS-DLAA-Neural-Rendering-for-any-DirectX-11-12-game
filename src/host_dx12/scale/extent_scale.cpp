#include "extent_scale.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace na::scale {
namespace {
bool valid(Extent e) { return e.width && e.height; }
float value(Dimension d, Extent e) {
    switch (d) {
    case Dimension::Width: return static_cast<float>(e.width);
    case Dimension::Height: return static_cast<float>(e.height);
    case Dimension::InverseWidth: return 1.f / e.width;
    case Dimension::InverseHeight: return 1.f / e.height;
    }
    return 0;
}
}
bool ScaleViewport(const D3D12_VIEWPORT& input, Extent from, Extent to, D3D12_VIEWPORT& result) {
    if (!valid(from) || !valid(to) || !std::isfinite(input.TopLeftX) || !std::isfinite(input.TopLeftY) ||
        !std::isfinite(input.Width) || !std::isfinite(input.Height) || input.Width < 0 || input.Height < 0 ||
        !std::isfinite(input.MinDepth) || !std::isfinite(input.MaxDepth)) return false;
    D3D12_VIEWPORT v = input;
    v.TopLeftX *= static_cast<float>(to.width) / from.width;
    v.TopLeftY *= static_cast<float>(to.height) / from.height;
    v.Width *= static_cast<float>(to.width) / from.width;
    v.Height *= static_cast<float>(to.height) / from.height;
    result = v;
    return true;
}
bool ScaleScissor(const D3D12_RECT& input, Extent from, Extent to, D3D12_RECT& result) {
    if (!valid(from) || !valid(to) || to.width > LONG_MAX || to.height > LONG_MAX ||
        input.right < input.left || input.bottom < input.top) return false;
    const auto edge = [](LONG n, uint32_t a, uint32_t b, bool upper) {
        const double scaled = static_cast<double>(n) * b / a;
        return static_cast<LONG>(std::clamp(upper ? std::ceil(scaled) : std::floor(scaled), 0., static_cast<double>(b)));
    };
    D3D12_RECT r{edge(input.left, from.width, to.width, false), edge(input.top, from.height, to.height, false),
        edge(input.right, from.width, to.width, true), edge(input.bottom, from.height, to.height, true)};
    // Empty scissors must remain empty; floor/ceil must not create a one-pixel draw.
    if (input.left == input.right) r.right = r.left;
    if (input.top == input.bottom) r.bottom = r.top;
    result = r;
    return true;
}
bool PatchConstants(const void* source, size_t bytes, const std::vector<ConstantPatch>& patches,
    std::vector<uint8_t>& destination, std::string& error)
{
    error.clear();
    if ((!source && bytes) || bytes > D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16ull) {
        error = "invalid constant buffer"; return false;
    }
    struct Write { uint32_t offset, bits; };
    std::vector<Write> writes;
    for (const auto& p : patches) {
        if (!valid(p.native) || !valid(p.reduced) || p.offset > bytes || bytes - p.offset < sizeof(uint32_t) || (p.offset & 3)) {
            error = "constant patch outside its explicit binding"; return false;
        }
        uint32_t old_bits = 0, new_bits = 0;
        std::memcpy(&old_bits, static_cast<const uint8_t*>(source) + p.offset, sizeof old_bits);
        if (p.scalar == Scalar::UInt) {
            if (p.dimension != Dimension::Width && p.dimension != Dimension::Height) {
                error = "integer inverse extent is unsupported"; return false;
            }
            const uint32_t expected = p.dimension == Dimension::Width ? p.native.width : p.native.height;
            if (old_bits != expected) { error = "constant patch does not match this execution's dimensions"; return false; }
            new_bits = p.dimension == Dimension::Width ? p.reduced.width : p.reduced.height;
        } else {
            float old = 0;
            std::memcpy(&old, &old_bits, sizeof old);
            const float expected = value(p.dimension, p.native), replacement = value(p.dimension, p.reduced);
            if (!std::isfinite(old) || std::fabs(old - expected) > std::max(std::fabs(expected) * 1e-6f, 1e-9f)) {
                error = "constant patch does not match this execution's dimensions"; return false;
            }
            std::memcpy(&new_bits, &replacement, sizeof new_bits);
        }
        const auto prior = std::find_if(writes.begin(), writes.end(), [&](const Write& w) { return w.offset == p.offset; });
        if (prior != writes.end() && prior->bits != new_bits) { error = "conflicting constant patch roles"; return false; }
        writes.push_back({p.offset, new_bits});
    }
    std::vector<uint8_t> next(bytes);
    if (bytes) std::memcpy(next.data(), source, bytes);
    for (const auto& w : writes) std::memcpy(next.data() + w.offset, &w.bits, sizeof w.bits);
    destination = std::move(next);
    return true;
}
} // namespace na::scale
