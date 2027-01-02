#pragma once
// Sits between the test game and the graphics API, where the program would sit. The game never learns of it. It decides
// by itself, per drawing, what goes into a corner, remembers which pictures hold their content there, and hands out the
// shader that fits (core/corner_dxbc.hpp, core/corner_dxil.hpp).
#include "gpu.hpp"

#include "core/corner_dxbc.hpp"
#include "core/corner_dxil.hpp"

#include <fstream>
#include <iterator>
#include <map>

// Blocks: the Fold's saving at its best (one shading per 2x1 or 2x2 pixels of the world), with none of its own costs.
enum class Mode { Plain, Corner, CornerNoNear, Untranslated, Blocks, BlocksEverywhere };

struct Layer {
    Gpu& gpu;
    std::string folder;
    int screen_w = 0, screen_h = 0;   // the game's screen
    int corner_w = 0, corner_h = 0;   // what the world is drawn into
    Mode mode = Mode::Plain;
    bool world = false;               // before the hand-over
    std::map<std::string, std::vector<uint8_t>> files;
    std::map<std::string, int> made;
    int changed = 0, unchanged = 0, refused = 0;
    double rewrite_ms = 0;

    Layer(Gpu& g, std::string shaders) : gpu(g), folder(std::move(shaders)) {}
    bool Corners() const { return world && (mode == Mode::Corner || mode == Mode::CornerNoNear || mode == Mode::Untranslated); }
    bool no_blocks = false;           // this card cannot shade in blocks

    const std::vector<uint8_t>& File(const std::string& name)
    {
        auto& f = files[name];
        if (f.empty()) {
            std::ifstream in(folder + "/" + name + gpu.ShaderKind(), std::ios::binary);
            f.assign(std::istreambuf_iterator<char>(in), {});
            if (f.empty()) Stop(("no shader file " + name).c_str());
        }
        return f;
    }
    // The shader for this drawing: the game's own, or its version for these corners.
    int Pick(const char* name, const na::corner::Plan& plan)
    {
        if (!name) return -1;
        std::string key = name;
        if (!plan.Empty()) {
            char s[128];
            std::snprintf(s, sizeof s, "|%.7g,%.7g", plan.sx, plan.sy); key += s;
            for (const auto& r : plan.reads) { std::snprintf(s, sizeof s, "|%u:%ux%u:%.7g,%.7g:%u", r.slot, r.width, r.height, r.sx, r.sy, r.near_x); key += s; }
        }
        const auto it = made.find(key);
        if (it != made.end()) return it->second;
        const std::vector<uint8_t>& code = File(name);
        std::vector<uint8_t> mine;
        const std::vector<uint8_t>* use = &code;
        if (!plan.Empty()) {
            LARGE_INTEGER a, b, f; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&a);
            const bool dxil = !std::strcmp(gpu.ShaderKind(), ".12");
            const auto r = dxil ? na::corner::RewriteDxil(code.data(), code.size(), plan, &mine) : na::corner::RewriteDxbc(code.data(), code.size(), plan, &mine);
            QueryPerformanceCounter(&b);
            rewrite_ms += static_cast<double>(b.QuadPart - a.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart);
            if (r == na::corner::Result::Changed) { ++changed; use = &mine; }
            else if (r == na::corner::Result::Unchanged) ++unchanged;
            else { ++refused; std::printf("  %s could not be changed (%d)\n", name, static_cast<int>(r)); }
        }
        const int id = gpu.Shader(name[0], *use);
        if (id < 0) Stop(("the API refused the shader " + key).c_str());
        return made[key] = id;
    }
    // A picture shaped like the screen: the screen itself, or a half, quarter or eighth of it.
    bool ScreenShaped(const Picture& p) const { return p.w && screen_w % p.w == 0 && screen_h % p.h == 0 && screen_w / p.w == screen_h / p.h && screen_w / p.w <= 8; }

    na::corner::Plan PlanFor(Picture* const reads[8], const Picture* target, bool scaled)
    {
        na::corner::Plan plan;
        if (mode == Mode::Untranslated) return plan;
        if (scaled) { plan.sx = static_cast<float>(corner_w) / static_cast<float>(screen_w); plan.sy = static_cast<float>(corner_h) / static_cast<float>(screen_h); }
        for (uint32_t i = 0; i < 8; ++i) {
            const Picture* p = reads[i];
            if (!p || (p->sx == 1 && p->sy == 1)) continue;
            na::corner::Read r;
            r.slot = i; r.width = static_cast<uint32_t>(p->w); r.height = static_cast<uint32_t>(p->h); r.sx = p->sx; r.sy = p->sy;
            if (scaled && target && mode != Mode::CornerNoNear && p->w % target->w == 0 && p->h % target->h == 0) { r.near_x = static_cast<uint32_t>(p->w / target->w); r.near_y = static_cast<uint32_t>(p->h / target->h); }
            plan.reads.push_back(r);
        }
        return plan;
    }
    void Clear(Picture& p, float r, float g = 0, float b = 0, float a = 1) { const float c[4] = {r, g, b, a}; gpu.Clear(p, c); }
    void Draw(Drawing d)
    {
        Picture* first = !d.targets.empty() ? d.targets[0] : d.depth;
        if (d.w == 0) { d.w = static_cast<float>(first->w); d.h = static_cast<float>(first->h); }
        const bool scaled = Corners() && ScreenShaped(*first);
        const na::corner::Plan plan = Corners() ? PlanFor(d.reads, first, scaled) : na::corner::Plan{};
        if (scaled) {
            const float sx = static_cast<float>(corner_w) / static_cast<float>(screen_w), sy = static_cast<float>(corner_h) / static_cast<float>(screen_h);
            using na::corner::Edge;
            d.x = Edge(d.x, sx); d.y = Edge(d.y, sy); d.w = Edge(d.w, sx); d.h = Edge(d.h, sy);
            for (Picture* t : d.targets) { t->sx = sx; t->sy = sy; }
            if (d.depth) { d.depth->sx = sx; d.depth->sy = sy; }
        } else {
            for (Picture* t : d.targets) t->sx = t->sy = 1;
            if (d.depth && d.depth_write) d.depth->sx = d.depth->sy = 1;
        }
        const bool blocks = world && ScreenShaped(*first) && (mode == Mode::BlocksEverywhere || (mode == Mode::Blocks && d.targets.size() > 1));
        if (blocks && !gpu.Blocks(2, corner_h * 5 < screen_h * 3 ? 2 : 1)) no_blocks = true;
        gpu.Draw(d, Pick(d.vs, na::corner::Plan{}), Pick(d.ps, plan));
        if (blocks) gpu.Blocks(1, 1);
    }
    // A compute pass keeps all its groups and writes as before; only what it reads from corners is found there.
    void Compute(const char* cs, Picture* const reads[8], Table& out, uint32_t x, uint32_t y)
    {
        gpu.Compute(Pick(cs, Corners() ? PlanFor(reads, nullptr, false) : na::corner::Plan{}), reads, out, x, y);
    }
    void Copy(Picture& to, Picture& from) { gpu.Copy(to, from); to.sx = from.sx; to.sy = from.sy; }
    // A count of drawn pixels, as the game expects it.
    double Counted(uint64_t n) const { return mode == Mode::Plain || mode >= Mode::Blocks ? static_cast<double>(n) : static_cast<double>(n) * screen_w / corner_w * screen_h / corner_h; }
};
