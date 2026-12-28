// The leading colour of the game's picture, for the menu's own colours, and how even the picture is behind the menu's bar.
// Every pixel is first turned into the menu's own kind of colour, as FromScreen in the shader does it: an HDR picture holds
// light, not colour values, and a colour of a dim room or of a bright sky is as strong as on an SDR screen only after that.
//
// Pure arithmetic: no graphics API.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace na::glass {

struct Rgb { float r = 0, g = 0, b = 0; };

namespace hue {
inline float PqToNits(float v)
{
    const float p = std::pow((std::max)(v, 0.0f), 1.0f / 78.84375f);
    return 10000.0f * std::pow((std::max)(p - 0.8359375f, 0.0f) / (18.8515625f - 18.6875f * p), 1.0f / 0.1593017578125f);
}
inline float Encode(float v) { return v <= 0.0031308f ? 12.92f * v : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f; }
}
// `screen`: 0 SDR, 1 HDR10 (PQ), 2 scRGB; `white`: nits of the menu's white. The hue and the relative strength of a colour
// brighter than white stay.
inline Rgb MenuColour(Rgb c, uint32_t screen, float white)
{
    if (!screen) return c;
    white = (std::max)(white, 80.0f);
    if (screen == 1) {
        const float r = hue::PqToNits(c.r), g = hue::PqToNits(c.g), b = hue::PqToNits(c.b); // Rec. 2020 to 709
        c = {(1.6605f * r - 0.5876f * g - 0.0728f * b) / white, (-0.1246f * r + 1.1329f * g - 0.0083f * b) / white,
             (-0.0182f * r - 0.1006f * g + 1.1187f * b) / white};
    } else c = {c.r * 80.0f / white, c.g * 80.0f / white, c.b * 80.0f / white};
    if (!std::isfinite(c.r) || !std::isfinite(c.g) || !std::isfinite(c.b)) return {};
    c = {(std::max)(c.r, 0.0f), (std::max)(c.g, 0.0f), (std::max)(c.b, 0.0f)};
    const float peak = (std::max)({c.r, c.g, c.b});
    if (peak > 1.0f) c = {c.r / peak, c.g / peak, c.b / peak};
    return {hue::Encode(c.r), hue::Encode(c.g), hue::Encode(c.b)};
}

// A mean of hue weighted by how colourful each pixel is.
class GameHue {
public:
    static constexpr double kGrey = 0.025; // strength below this: a grey picture has no leading colour
    void Add(const Rgb& c, bool behind_bar)
    {
        const float mx = (std::max)({c.r, c.g, c.b}), mn = (std::min)({c.r, c.g, c.b}), chroma = mx - mn;
        ++count_;
        if (behind_bar) { ++bar_; bar_sum_ += mx; bar_squares_ += double(mx) * mx; }
        if (chroma < 0.02f) return;
        float h = mx == c.r ? (c.g - c.b) / chroma : mx == c.g ? 2.0f + (c.b - c.r) / chroma : 4.0f + (c.r - c.g) / chroma;
        h *= 1.0471976f; // 60 degrees in radians
        x_ += double(chroma) * std::cos(h);
        y_ += double(chroma) * std::sin(h);
    }
    bool any() const { return count_ != 0; }
    double strength() const { return count_ ? std::sqrt(x_ * x_ + y_ * y_) / double(count_) : 0; }
    float degrees() const { const double d = std::atan2(y_, x_) * 57.29577951; return float(d < 0 ? d + 360.0 : d); }
    // Of the brightest channel behind the bar: its mean, and how much it differs from place to place (0: one flat colour).
    double bar_mean() const { return bar_ ? bar_sum_ / double(bar_) : 0; }
    double bar_spread() const { return bar_ ? std::sqrt((std::max)(0.0, bar_squares_ / double(bar_) - bar_mean() * bar_mean())) : 0; }
private:
    double x_ = 0, y_ = 0, bar_sum_ = 0, bar_squares_ = 0;
    uint64_t count_ = 0, bar_ = 0;
};

} // namespace na::glass
