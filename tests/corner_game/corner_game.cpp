// Our own test game for drawing the world into a corner (README.md). No window: it draws, compares, times and ends.
//   corner_game -api 11|12|12old [-screen 3440x1440] [-scale 0.6667] [-work 0] [-objects 400] [-out folder]
//               [-time frames] [-debug]
#include "gpu11.hpp"
#include "gpu12.hpp"
#include "layer.hpp"
#include "jpeg.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#undef small // a Windows header makes it char

struct Float4x4 { float m[16]; };
static Float4x4 Multiply(const Float4x4& a, const Float4x4& b)
{
    Float4x4 r{};
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) for (int k = 0; k < 4; ++k) r.m[i * 4 + j] += a.m[i * 4 + k] * b.m[k * 4 + j];
    return r;
}
static Float4x4 Inverse(const Float4x4& a)
{
    double w[4][8] = {};
    for (int i = 0; i < 4; ++i) { for (int j = 0; j < 4; ++j) w[i][j] = a.m[i * 4 + j]; w[i][4 + i] = 1; }
    for (int c = 0; c < 4; ++c) {
        int p = c;
        for (int r = c; r < 4; ++r) if (std::fabs(w[r][c]) > std::fabs(w[p][c])) p = r;
        for (int j = 0; j < 8; ++j) std::swap(w[c][j], w[p][j]);
        const double d = w[c][c];
        for (int j = 0; j < 8; ++j) w[c][j] /= d;
        for (int r = 0; r < 4; ++r) if (r != c) { const double f = w[r][c]; for (int j = 0; j < 8; ++j) w[r][j] -= f * w[c][j]; }
    }
    Float4x4 o{};
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) o.m[i * 4 + j] = static_cast<float>(w[i][4 + j]);
    return o;
}
struct V3 { float x, y, z; };
static V3 Unit(V3 a) { const float l = std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z); return {a.x / l, a.y / l, a.z / l}; }
static V3 Cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
static float Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static Float4x4 Look(V3 eye, V3 at)
{
    const V3 z = Unit({at.x - eye.x, at.y - eye.y, at.z - eye.z}), x = Unit(Cross({0, 1, 0}, z)), y = Cross(z, x);
    return {{x.x, y.x, z.x, 0, x.y, y.y, z.y, 0, x.z, y.z, z.z, 0, -Dot(x, eye), -Dot(y, eye), -Dot(z, eye), 1}};
}

struct FrameNumbers {
    Float4x4 view_projection, inverse, sun_projection;
    float screen[4], eye[4], sun[4];
    uint32_t tiles[4];
    float sun_place[4];
};

// The game. Everything it knows is its own screen size.
struct Game {
    Layer& layer;
    int w, h;
    uint32_t objects, work;
    Picture colour{}, normal{}, glow{}, depth{}, ao{}, ao_across{}, light{}, behind{}, hazed{}, screen{}, finished{}, sun_depth{}, stone{};
    Table tiles{};
    float sun_seen = 1;
    float time = 0;
    double aspect;
    std::vector<double> ms;

    Game(Layer& l, int width, int height, double shape, uint32_t count, uint32_t weight) : layer(l), w(width), h(height), objects(count), work(weight), aspect(shape)
    {
        const auto make = [&](Picture& p, int pw, int ph, DXGI_FORMAT f, const char* name) { p.w = pw; p.h = ph; p.format = f; p.name = name; layer.gpu.Make(p); };
        make(colour, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, "colour"); make(normal, w, h, DXGI_FORMAT_R10G10B10A2_UNORM, "normal");
        make(glow, w, h, DXGI_FORMAT_R11G11B10_FLOAT, "glow"); make(depth, w, h, DXGI_FORMAT_D32_FLOAT, "depth");
        make(ao, w / 2, h / 2, DXGI_FORMAT_R8_UNORM, "ao"); make(ao_across, w / 2, h / 2, DXGI_FORMAT_R8_UNORM, "ao across");
        for (Picture* p : {&light, &behind, &hazed, &screen}) make(*p, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, "light");
        make(finished, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, "finished");
        make(sun_depth, 2048, 2048, DXGI_FORMAT_D32_FLOAT, "sun depth");
        uint32_t seed = 7;
        const auto next = [&] { seed = seed * 1664525u + 1013904223u; return (seed >> 16) & 255u; };
        std::vector<uint32_t> top(512 * 512);
        for (int y = 0; y < 512; ++y) for (int x = 0; x < 512; ++x) {
            const bool joint = y % 64 < 4 || (x + (y / 64 % 2) * 64) % 128 < 4;
            const uint32_t v = joint ? 60 + next() / 8 : 150 + next() / 4 + ((x / 128 + y / 64 * 3) * 37 % 40);
            top[static_cast<size_t>(y) * 512 + x] = 0xff000000u | (v * 235 / 255) << 16 | (v * 245 / 255) << 8 | v;
        }
        stone.levels.push_back(std::move(top));
        for (int s = 256; s; s /= 2) {
            const auto& up = stone.levels.back();
            std::vector<uint32_t> down(static_cast<size_t>(s) * s);
            for (int y = 0; y < s; ++y) for (int x = 0; x < s; ++x) {
                uint32_t v = 0;
                for (int c = 0; c < 32; c += 8) {
                    uint32_t sum = 2;
                    for (int k = 0; k < 4; ++k) sum += (up[static_cast<size_t>(y * 2 + k / 2) * (s * 2) + static_cast<size_t>(x * 2 + k % 2)] >> c) & 255u;
                    v |= (sum / 4) << c;
                }
                down[static_cast<size_t>(y) * s + x] = v;
            }
            stone.levels.push_back(std::move(down));
        }
        make(stone, 512, 512, DXGI_FORMAT_R8G8B8A8_UNORM, "stone");
        tiles.count = static_cast<uint32_t>(((w + 15) / 16) * ((h + 15) / 16) * 97); // kPerTile and the count
        layer.gpu.Make(tiles);
    }
    void Frame(bool timed = false)
    {
        Gpu& g = layer.gpu;
        FrameNumbers n{};
        const V3 eye{2.0f * std::sin(time * 0.5f), 2.6f, -4}, sun = Unit({1.0f, 0.31f, 1.0f}); // half behind the tall fading block
        const Float4x4 view = Look(eye, {eye.x * 0.3f, 1.6f, 14});
        const float y = 1.35f, x = static_cast<float>(y / aspect), near_z = 0.1f, far_z = 300;
        const Float4x4 projection{{x, 0, 0, 0, 0, y, 0, 0, 0, 0, far_z / (far_z - near_z), 1, 0, 0, -near_z * far_z / (far_z - near_z), 0}};
        n.view_projection = Multiply(view, projection);
        n.inverse = Inverse(n.view_projection);
        n.sun_projection = Multiply(Look({sun.x * 80, sun.y * 80, sun.z * 80 + 30}, {0, 0, 30}), {{1 / 48.0f, 0, 0, 0, 0, 1 / 48.0f, 0, 0, 0, 0, 1 / 180.0f, 0, 0, 0, 0, 1}});
        n.screen[0] = static_cast<float>(w); n.screen[1] = static_cast<float>(h); n.screen[2] = 1.0f / n.screen[0]; n.screen[3] = 1.0f / n.screen[1];
        n.eye[0] = eye.x; n.eye[1] = eye.y; n.eye[2] = eye.z; n.eye[3] = time;
        n.sun[0] = sun.x; n.sun[1] = sun.y; n.sun[2] = sun.z; n.sun[3] = sun_seen;
        n.tiles[0] = static_cast<uint32_t>((w + 15) / 16); n.tiles[1] = static_cast<uint32_t>((h + 15) / 16); n.tiles[2] = 160; n.tiles[3] = work;
        const float d[4] = {sun.x, sun.y, sun.z, 0};
        float at[4] = {};
        for (int j = 0; j < 4; ++j) for (int i = 0; i < 3; ++i) at[j] += d[i] * n.view_projection.m[i * 4 + j];
        n.sun_place[0] = at[0] / at[3]; n.sun_place[1] = at[1] / at[3]; n.sun_place[3] = 0.06f; n.sun_place[2] = static_cast<float>(0.06 / aspect);
        g.Constants(0, &n, sizeof n);
        const auto stamp = [&](int i) { if (timed) g.Stamp(i); };
        layer.world = true;
        stamp(0);
        layer.Clear(depth, 1);
        for (Picture* p : {&colour, &normal, &glow}) layer.Clear(*p, 0);
        Drawing a; a.vs = "VSWorld"; a.ps = "PSWorld"; a.targets = {&colour, &normal, &glow}; a.depth = &depth; a.reads[0] = &stone; a.vertices = 36; a.instances = objects;
        layer.Draw(a);
        stamp(1);
        layer.Clear(sun_depth, 1);
        Drawing s; s.vs = "VSSunDepth"; s.depth = &sun_depth; s.vertices = 36; s.instances = objects;
        layer.Draw(s);
        Picture* only_depth[8] = {nullptr, &depth};
        layer.Compute("CSTiles", only_depth, tiles, n.tiles[0], n.tiles[1]);
        const auto pass = [&](const char* ps, Picture& to, std::initializer_list<std::pair<int, Picture*>> reads, Table* t = nullptr) {
            Drawing p; p.vs = "VSScreen"; p.ps = ps; p.targets = {&to}; p.table = t;
            for (const auto& [slot, picture] : reads) p.reads[slot] = picture;
            layer.Draw(p);
        };
        pass("PSAo", ao, {{1, &depth}});
        pass("PSBlurAcross", ao_across, {{1, &depth}, {2, &ao}});
        pass("PSBlurDown", ao, {{1, &depth}, {2, &ao_across}});
        stamp(2);
        pass("PSLight", light, {{1, &depth}, {2, &ao}, {3, &colour}, {4, &normal}, {5, &glow}, {6, &sun_depth}}, &tiles);
        stamp(3);
        layer.Copy(behind, light);
        Drawing glass; glass.vs = "VSGlass"; glass.ps = "PSGlass"; glass.targets = {&light}; glass.depth = &depth; glass.depth_write = false; glass.blend = true;
        glass.reads[1] = &depth; glass.reads[3] = &behind; glass.vertices = 6; glass.instances = 5;
        layer.Draw(glass);
        g.CountBegin();
        Drawing disc; disc.vs = "VSSun"; disc.ps = nullptr; disc.depth = &depth; disc.depth_write = false; disc.vertices = 6;
        layer.Draw(disc);
        g.CountEnd();
        pass("PSHaze", hazed, {{1, &depth}, {3, &light}});
        stamp(4);
        layer.world = false; // ------------------------------------------------ the hand-over: DLSS would run here
        const float corner[4] = {hazed.sx, hazed.sy, na::corner::LastPlace(static_cast<uint32_t>(w), hazed.sx, 0), na::corner::LastPlace(static_cast<uint32_t>(h), hazed.sy, 0)};
        g.Constants(1, corner, sizeof corner);
        pass("PSEnlarge", screen, {{0, &hazed}});
        pass("PSFinish", finished, {{0, &screen}});
        stamp(5);
        uint64_t counted = 0;
        g.Finish(counted, ms);
        sun_seen = static_cast<float>(std::min(1.0, layer.Counted(counted) / (n.sun_place[2] * w * n.sun_place[3] * h)));
    }
};

struct Match { double decibels = 0, clearly_off = 0, worst_block = 0; };
// Two pictures as an eye would weigh them: brightness squeezed into 0..1. Blocks of 8 x 8 pixels are compared by their
// average, which finds a part of wrong brightness and forgives a pattern that starts at another pixel.
static float Seen(float v) { v = std::max(v, 0.0f); return v / (1 + v); }
static Match Compare(const std::vector<float>& a, int aw, const std::vector<float>& b, int bw, int w, int h, std::vector<uint8_t>* picture)
{
    double sum = 0; size_t off = 0;
    std::vector<double> blocks(static_cast<size_t>((w + 7) / 8) * ((h + 7) / 8) * 3, 0.0);
    if (picture) picture->assign(static_cast<size_t>(w) * h * 3, 0);
    for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
        float most = 0;
        for (int c = 0; c < 3; ++c) {
            const float way = Seen(a[(static_cast<size_t>(y) * aw + x) * 4 + c]) - Seen(b[(static_cast<size_t>(y) * bw + x) * 4 + c]), d = std::fabs(way);
            blocks[(static_cast<size_t>(y / 8) * ((w + 7) / 8) + x / 8) * 3 + c] += way / 64;
            sum += static_cast<double>(d) * d; most = std::max(most, d);
            if (picture) (*picture)[(static_cast<size_t>(y) * w + x) * 3 + c] = static_cast<uint8_t>(std::min(255.0f, d * 255 * 4));
        }
        off += most > 0.1f;
    }
    Match m;
    m.decibels = sum > 0 ? 10 * std::log10(3.0 * w * h / sum) : 99;
    m.clearly_off = 100.0 * static_cast<double>(off) / (static_cast<double>(w) * h);
    for (const double v : blocks) m.worst_block = std::max(m.worst_block, 100 * std::fabs(v));
    return m;
}
static void Save(const std::string& file, const std::vector<float>& p, int stride, int w, int h, bool squeeze)
{
    std::vector<uint8_t> b(static_cast<size_t>(w) * h * 3);
    for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) for (int c = 0; c < 3; ++c) {
        const float v = p[(static_cast<size_t>(y) * stride + x) * 4 + c];
        b[(static_cast<size_t>(y) * w + x) * 3 + c] = static_cast<uint8_t>(std::min(255.0f, std::pow(squeeze ? Seen(v) : v, squeeze ? 1 / 2.2f : 1.0f) * 255 + 0.5f));
    }
    SaveJpeg(file, b, w, h);
}

int main(int argc, char** argv)
{
    std::string api = "11", out;
    int screen_w = 3440, screen_h = 1440, frames = 0;
    double scale = 2.0 / 3.0;
    uint32_t objects = 400, work = 0;
    bool debug = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const char* v = i + 1 < argc ? argv[i + 1] : "";
        if (a == "-debug") { debug = true; continue; }
        if (a == "-api") api = v; else if (a == "-screen") std::sscanf(v, "%dx%d", &screen_w, &screen_h); else if (a == "-scale") scale = std::atof(v);
        else if (a == "-work") work = static_cast<uint32_t>(std::atoi(v)); else if (a == "-objects") objects = static_cast<uint32_t>(std::atoi(v));
        else if (a == "-time") frames = std::atoi(v); else if (a == "-out") out = v; else { std::printf("what is %s?\n", argv[i]); return 2; }
        ++i;
    }
    std::string here = argv[0];
    here = here.find_last_of("/\\") == std::string::npos ? "." : here.substr(0, here.find_last_of("/\\"));
    std::unique_ptr<Gpu> gpu;
    if (api == "11") gpu = std::make_unique<Gpu11>(debug); else gpu = std::make_unique<Gpu12>(debug, api == "12old");
    Layer layer(*gpu, here + "/shaders");
    layer.screen_w = screen_w; layer.screen_h = screen_h;
    // Whole eighths, so that halves and quarters of the picture end on a whole pixel too; and a little more than asked for, so
    // that at half size the next full-size pixel is never this drawn one again.
    layer.corner_w = (static_cast<int>(screen_w * scale / 8) + 1) * 8; layer.corner_h = (static_cast<int>(screen_h * scale / 8) + 1) * 8;
    std::printf("%s on %s, screen %dx%d, world %dx%d, work %u\n", gpu->Name(), gpu->Card().c_str(), screen_w, screen_h, layer.corner_w, layer.corner_h, work);
    const double aspect = static_cast<double>(screen_w) / screen_h;
    Game game(layer, screen_w, screen_h, aspect, objects, work);          // the game as the player set it
    Game small(layer, layer.corner_w, layer.corner_h, aspect, objects, work); // the same game honestly run small: the truth
    small.time = game.time = 1.3f;
    int bad = 0;
    if (!frames) {
        const auto settle = [&](Game& g, Mode m) { layer.mode = m; g.sun_seen = 1; for (int i = 0; i < 2; ++i) g.Frame(); };
        settle(game, Mode::Plain);
        const auto full_end = gpu->Read(game.finished);
        settle(small, Mode::Plain);
        const auto truth = gpu->Read(small.hazed), truth_ao = gpu->Read(small.ao), truth_light = gpu->Read(small.light);
        const auto truth_sun = small.sun_seen;
        if (!out.empty()) { Save(out + "/full.jpg", full_end, screen_w, screen_w, screen_h, false); Save(out + "/small.jpg", truth, small.w, small.w, small.h, true); }
        const struct { Mode mode; const char* name; } tries[] = {{Mode::Corner, "corner"}, {Mode::CornerNoNear, "corner-without-near-rule"}, {Mode::Untranslated, "corner-untranslated"}};
        for (const auto& t : tries) {
            settle(game, t.mode);
            const auto picture = gpu->Read(game.hazed), ao = gpu->Read(game.ao), light = gpu->Read(game.light);
            std::vector<uint8_t> difference;
            const Match m = Compare(picture, game.w, truth, small.w, small.w, small.h, &difference), d = Compare(ao, game.w / 2, truth_ao, small.w / 2, small.w / 2, small.h / 2, nullptr);
            const Match lit = Compare(light, game.w, truth_light, small.w, small.w, small.h, nullptr);
            std::printf("%-26s picture %5.1f dB, %6.3f%% clearly off, worst block %5.1f%% | before the haze %5.1f dB, %6.3f%%, %5.1f%% | dark corners %5.1f dB, %6.3f%% | sun %.3f (small: %.3f)\n",
                t.name, m.decibels, m.clearly_off, m.worst_block, lit.decibels, lit.clearly_off, lit.worst_block, d.decibels, d.clearly_off, game.sun_seen, truth_sun);
            if (t.mode == Mode::Corner && (m.clearly_off > 0.5 || layer.refused)) bad = 1;
            if (!out.empty()) {
                Save(out + "/" + t.name + ".jpg", picture, game.w, small.w, small.h, true);
                SaveJpeg(out + "/" + t.name + "-difference-x4.jpg", difference, small.w, small.h);
                Save(out + "/" + t.name + "-finished.jpg", gpu->Read(game.finished), game.w, game.w, game.h, false);
            }
        }
        std::printf("shaders changed %d, needing no change %d, refused %d, %.2f ms for all of them\n", layer.changed, layer.unchanged, layer.refused, layer.rewrite_ms);
    } else {
        std::printf("%-22s %8s %8s %8s %8s %8s | world before the hand-over, ms (middle of %d)\n", "", "world", "helpers", "light", "glass", "after", frames);
        const struct { Game& g; Mode mode; const char* name; } tries[] = {{game, Mode::Plain, "full size"}, {game, Mode::Blocks, "Fold at its best"}, {game, Mode::BlocksEverywhere, "Fold, every pass"}, {game, Mode::Corner, "corner"}, {small, Mode::Plain, "really small"}, {game, Mode::Plain, "full size again"}};
        for (const auto& t : tries) {
            layer.mode = t.mode;
            layer.no_blocks = false;
            std::vector<std::vector<double>> all(kStamps);
            for (int i = 0; i < frames + 20; ++i) {
                t.g.Frame(true);
                if (i < 20 || t.g.ms.size() != kStamps - 1) continue;
                double before = 0;
                for (int k = 0; k < kStamps - 1; ++k) { all[static_cast<size_t>(k)].push_back(t.g.ms[static_cast<size_t>(k)]); if (k < 4) before += t.g.ms[static_cast<size_t>(k)]; }
                all[kStamps - 1].push_back(before);
            }
            std::printf("%-22s", layer.no_blocks ? "(no blocks here)" : t.name);
            for (size_t k = 0; k < all.size(); ++k) {
                if (all[k].empty()) Stop("the card gave no times");
                std::nth_element(all[k].begin(), all[k].begin() + static_cast<ptrdiff_t>(all[k].size() / 2), all[k].end());
                std::printf(k + 1 == all.size() ? " | %.3f\n" : " %8.3f", all[k][all[k].size() / 2]);
            }
        }
        // Changing the level back and forth: is the first picture after a change slower than the others?
        LARGE_INTEGER f, a, b; QueryPerformanceFrequency(&f);
        const auto wall = [&] { QueryPerformanceCounter(&a); game.Frame(); QueryPerformanceCounter(&b); return static_cast<double>(b.QuadPart - a.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart); };
        for (const Mode to : {Mode::Corner, Mode::Plain}) {
            std::vector<double> first, steady;
            for (int k = 0; k < 12; ++k) {
                layer.mode = to == Mode::Corner ? Mode::Plain : Mode::Corner;
                for (int i = 0; i < 6; ++i) game.Frame();
                layer.mode = to;
                first.push_back(wall());
                for (int i = 0; i < 6; ++i) steady.push_back(wall());
            }
            std::sort(first.begin(), first.end()); std::sort(steady.begin(), steady.end());
            std::printf("change to %-9s the first picture takes %.2f ms (slowest of 12: %.2f), the ones after it %.2f ms (slowest of 72: %.2f)\n", to == Mode::Corner ? "corner:" : "full:",
                first[6], first.back(), steady[36], steady.back());
        }
        std::printf("the changed shaders took %.2f ms to make\n", layer.rewrite_ms);
    }
    std::fflush(stdout);
    return bad;
}
