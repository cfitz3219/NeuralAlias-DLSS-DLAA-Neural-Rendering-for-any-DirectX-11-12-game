// The last gate before DLSS or FSR runs, on both DirectX routes: na::dlss::Validate, called by every
// na::dlss::Evaluate. It needs Windows headers but no graphics card: the pictures are never opened here.
#include "check.hpp"
#include "host_dx12/dlss/dlss_backend.hpp"

#include <cstring>
#include <limits>

using na::dlss::EvalDesc;
using na::dlss::Quality;

namespace {
ID3D12Resource* Picture(uintptr_t v) { return reinterpret_cast<ID3D12Resource*>(v); }

EvalDesc Good(uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh, Quality q)
{
    EvalDesc d;
    d.color = Picture(0x10); d.depth = Picture(0x20); d.motion = Picture(0x30); d.output = Picture(0x40);
    d.render_w = rw; d.render_h = rh; d.out_w = ow; d.out_h = oh;
    d.jitter_x = .25f; d.jitter_y = -.25f;
    d.quality = q;
    return d;
}
template <class F> bool Refused(const char* reason, F change)
{
    EvalDesc d = Good(1920, 1080, 1920, 1080, Quality::DLAA);
    change(d);
    const char* why = na::dlss::Validate(d);
    return why && std::strstr(why, reason);
}
} // namespace

int main()
{
    const float nan = std::numeric_limits<float>::quiet_NaN();
    NA_CHECK("DLAA at the picture's own size is accepted",
             !na::dlss::Validate(Good(1920, 1080, 1920, 1080, Quality::DLAA)));
    NA_CHECK("Quality from a smaller picture is accepted",
             !na::dlss::Validate(Good(1280, 720, 1920, 1080, Quality::MaxQuality)));
    NA_CHECK("a picture that is not the screen's shape does not stop DLSS",
             !na::dlss::Validate(Good(1280, 800, 1920, 1080, Quality::MaxQuality)));

    NA_CHECK("no colour is refused", Refused("needs colour", [](EvalDesc& d) { d.color = nullptr; }));
    NA_CHECK("no depth is refused", Refused("needs colour", [](EvalDesc& d) { d.depth = nullptr; }));
    NA_CHECK("no motion is refused", Refused("needs colour", [](EvalDesc& d) { d.motion = nullptr; }));
    NA_CHECK("no output is refused", Refused("needs colour", [](EvalDesc& d) { d.output = nullptr; }));
    NA_CHECK("an empty size is refused", Refused("empty", [](EvalDesc& d) { d.render_h = 0; }));
    NA_CHECK("a picture larger than the output is refused", Refused("smaller", [](EvalDesc& d) { d.out_w = 1280; }));
    NA_CHECK("DLAA at another size than the output is refused",
             Refused("DLAA needs", [](EvalDesc& d) { d.render_w = 1280; d.render_h = 720; }));
    NA_CHECK("jitter that is not a number is refused", Refused("jitter", [&](EvalDesc& d) { d.jitter_x = nan; }));
    NA_CHECK("jitter beyond one pixel is refused", Refused("jitter", [](EvalDesc& d) { d.jitter_y = 1.5f; }));
    NA_CHECK("a motion scale of nothing is refused", Refused("Motion", [](EvalDesc& d) { d.mv_scale_x = 0.f; }));
    NA_CHECK("a motion scale that is not a number is refused", Refused("Motion", [&](EvalDesc& d) { d.mv_scale_y = nan; }));
    NA_CHECK("a pre-exposure of nothing is refused", Refused("Pre-exposure", [](EvalDesc& d) { d.pre_exposure = 0.f; }));
    return na::test::summary("dlss_inputs");
}
