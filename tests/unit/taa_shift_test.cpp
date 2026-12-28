// The game's own sample shift read from its cameras (core/temporal_aa.hpp ShiftTracker): a camera without an unjittered
// copy, once proven, goes on being read while other cameras of the frame come and go. One lost picture is one picture
// with the game's TAA between two of DLAA's, which is seen as a flicker.
#include "test_support.hpp"
#include "core/temporal_aa.hpp"
#include <cmath>
#include <vector>
using namespace na::taa;
namespace {
constexpr uint32_t kW = 2560, kH = 1440;
Mat Mul(const Mat& a, const Mat& b)
{
    Mat r{};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            for (int k = 0; k < 4; ++k) r[i * 4 + j] += a[i * 4 + k] * b[k * 4 + j];
    return r;
}
// Column vectors; the picture moved by (x, y) pixels.
Mat Camera(double fov, double zn, double zf, double x, double y)
{
    Mat p{};
    const double f = 1 / std::tan(fov / 2);
    p[0] = f * double(kH) / kW;
    p[5] = f;
    p[2] = 2 * x / kW;
    p[6] = -2 * y / kH;
    p[10] = zn / (zf - zn);
    p[11] = zf * zn / (zf - zn);
    p[14] = 1;
    return p;
}
Mat View(uint64_t frame)
{
    const double a = 0.013 * double(frame), c = std::cos(a), s = std::sin(a);
    return {c, 0, s, 3 - 0.02 * double(frame), 0, 1, 0, 1.7, -s, 0, c, 5, 0, 0, 0, 1};
}
double Radical(uint32_t i, uint32_t base)
{
    double f = 1, r = 0;
    for (; i; i /= base) { f /= base; r += f * (i % base); }
    return r;
}
void Put(std::vector<uint8_t>& bytes, size_t at, const Mat& m)
{
    float f[16];
    for (int i = 0; i < 16; ++i) f[i] = float(m[i]);
    std::memcpy(bytes.data() + at, f, sizeof f);
}
} // namespace
int main()
{
    return test::run({
        {"a proven camera is read on every picture while other cameras come and go", [] {
            ShiftTracker t;
            int read = 0, wrong = 0;
            for (uint64_t fr = 1; fr < 900; ++fr) {
                const uint32_t i = uint32_t(fr % 8) + 1;
                const double jx = Radical(i, 2) - 0.5, jy = Radical(i, 3) - 0.5;
                std::vector<uint8_t> main(256), other(256);
                Put(main, 64, Mul(Camera(1.0, 0.1, 5000, jx, jy), View(fr)));
                // Two of one other camera, a sample's size apart, in another buffer every few pictures: never told.
                Put(other, 0, Mul(Camera(0.7, 0.3, 900, 0.3, 0.2), View(fr + 500)));
                Put(other, 128, Mul(Camera(0.7, 0.3, 900, -0.2, 0.4), View(fr + 500)));
                std::vector<MatrixSpot> spots;
                FindSpots(main.data(), main.size(), 42, spots);
                if (fr > 300) FindSpots(other.data(), other.size(), 1000 + fr / 6, spots);
                t.Frame(fr, spots, kW, kH, false);
                double x = 0, y = 0;
                if (!t.Current(fr, &x, &y)) continue;
                read += fr > 300;
                wrong += std::fabs(x - jx) > 2e-3 || std::fabs(y - jy) > 2e-3;
            }
            CHECK(read == 599);
            CHECK(wrong == 0);
        }},
    });
}
