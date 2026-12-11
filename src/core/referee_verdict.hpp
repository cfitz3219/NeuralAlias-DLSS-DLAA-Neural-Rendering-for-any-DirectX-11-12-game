#pragma once
// Fixed final look on independent paired blocks. Positive gain favors the candidate.
#include <array>
#include <cmath>
#include <cstdint>

namespace na::referee::verdict {

enum class Verdict { Keep, TakeBack, NotEnough };

struct Evidence {
    float mean_gain = 0;
    float sd = 0;
    uint32_t blocks = 0;
};

class Paired {
public:
    void Add(float gain)
    {
        if (!std::isfinite(gain)) return;
        ++blocks_;
        const double delta = gain - mean_;
        mean_ += delta / blocks_;
        m2_ += delta * (gain - mean_);
    }
    Evidence Get() const
    {
        return {float(mean_), blocks_ > 1 ? float(std::sqrt(m2_ / (blocks_ - 1))) : 0.f, blocks_};
    }

private:
    uint32_t blocks_ = 0;
    double mean_ = 0, m2_ = 0;
};

// A fixed baseline of comparable observations is paired in order with a
// fixed, equally sized candidate window. Group consecutive observations to
// avoid calling pixels or jitter phases separate statistical samples.
template<unsigned N, unsigned block_size>
class Windows {
    static_assert(N >= 2 * block_size && N % block_size == 0);
public:
    void Baseline(float value)
    {
        if (!std::isfinite(value)) return;
        before_[next_] = value;
        next_ = (next_ + 1) % N;
        if (seen_ < N) ++seen_;
    }
    void Begin() { observed_ = 0; }
    void Candidate(float value)
    {
        if (observed_ < N && std::isfinite(value)) after_[observed_++] = value;
    }
    bool HasBaseline() const { return seen_ >= N; }
    bool Complete() const { return observed_ >= N; }
    Evidence Measure() const
    {
        Paired measured;
        if (!Complete() || seen_ < N) return measured.Get();
        for (unsigned base = 0; base < N; base += block_size) {
            double gain = 0;
            for (unsigned i = 0; i < block_size; ++i) gain += before_[(next_ + base + i) % N] - after_[base + i];
            measured.Add(float(gain / block_size));
        }
        return measured.Get();
    }

private:
    std::array<float, N> before_{}, after_{};
    unsigned seen_ = 0, next_ = 0, observed_ = 0;
};

namespace detail {
// Transform the Student t tail with x = sqrt(df) * tan(theta). The resulting
// cosine powers can be integrated by recurrence without a statistics runtime.
inline double Tail(double t, unsigned df)
{
    constexpr double half_pi = 1.57079632679489661923;
    const double theta = std::atan(t / std::sqrt(double(df)));
    const double s = std::sin(theta), c = std::cos(theta);
    const unsigned power = df - 1;
    double part = power % 2 ? 1. - s : half_pi - theta;
    double whole = power % 2 ? 1. : half_pi;
    unsigned n = power % 2 ? 3 : 2;
    double cos_power = n == 3 ? c * c : c;
    for (; n <= power; n += 2) {
        part = ((n - 1) * part - s * cos_power) / n;
        whole *= double(n - 1) / n;
        cos_power *= c * c;
    }
    return part / (2. * whole);
}
inline double Critical(unsigned df)
{
    // The quantile decreases with df. Cap the computation conservatively.
    if (df > 200) df = 200;
    double lo = 0., hi = 64.;
    for (unsigned i = 0; i < 30; ++i) {
        const double mid = (lo + hi) * .5;
        if (Tail(mid, df) > .005) lo = mid;
        else hi = mid;
    }
    return hi;
}
} // namespace detail

inline Verdict Judge(const Evidence& e, float least_gain)
{
    if (e.blocks < 2 || !std::isfinite(e.mean_gain) || !std::isfinite(e.sd) ||
        e.sd < 0.f || !std::isfinite(least_gain)) return Verdict::NotEnough;
    const double half = detail::Critical(e.blocks - 1) * e.sd / std::sqrt(double(e.blocks));
    if (e.mean_gain - half > least_gain) return Verdict::Keep;
    if (e.mean_gain + half < least_gain) return Verdict::TakeBack;
    return Verdict::NotEnough;
}

inline Verdict Finish(const Evidence& e, float least_gain)
{
    const auto result = Judge(e, least_gain);
    return result == Verdict::NotEnough ? Verdict::TakeBack : result;
}

} // namespace na::referee::verdict
