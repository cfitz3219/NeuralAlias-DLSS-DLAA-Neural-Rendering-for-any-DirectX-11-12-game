// DLAA for DirectX 12 games: finding the camera, and adding our small shift to it.
#include "host_dx12/j2/live_dlaa_parts.hpp"

namespace na::j2 {

namespace dlaa12 {
// Record-time copy for the native HUD's draw hook (never under g.m there): the camera-carrying
// buffers and the camera's root slot.
std::mutex g_cam_pub_m;

uint64_t g_cam_pub[64];
 size_t g_cam_pub_n = 0;
 int64_t g_cam_pub_param = -1;
 bool g_cam_pub_table = false;
int64_t g_cam_pub_offset = -1;
 bool g_cam_pub_geo_valid = false;
 na::camera::VpGeometry g_cam_pub_geo{};
JitterCamera g_jit_cam;
CamDiag g_cd;
std::atomic<bool> g_camera_input_diagnostic{false};
bool g_injected = false; // the camera found this frame carries J1's jitter (g.jit.px)
SmearTest g_smear;
} // namespace dlaa12

namespace {
// A camera whose inverse the game never uploads: the tracker derives it. Stored in
// g.camera_inv_delta so every "inverse at its learned position" read is out of bounds and
// the derived path is taken; check_learned accepts the ViewProjection alone in that state.
constexpr int64_t kDerivedInverse = INT64_MIN;

constexpr uint32_t kBlockBytes = 512;    // root CBVs have no size: read this much (the producer's own bound)
constexpr size_t kMaxBlocks = 256;       // best-ranked constant blocks examined per search; SearchReach takes the rest in turns
constexpr uint32_t kMaxBlockRead = 1024; // bytes read from one constant buffer

void store_matrix(const na::camera::Matrix& m, na::camera::Layout layout, uint8_t out[64])
{
    for (size_t r = 0; r < 4; ++r)
        for (size_t c = 0; c < 4; ++c) {
            const float v = static_cast<float>(m[r * 4 + c]);
            std::memcpy(out + (layout == na::camera::Layout::RowMajor ? r * 4 + c : c * 4 + r) * 4, &v, 4);
        }
}

// Projection window: clip' = W * clip, W mapping NDC x [-1,1] -> [-1, 2sx-1] and
// y [-1,1] -> [1-2sy, 1] (the top-left sx*w x sy*h pixels, D3D viewport, y up).
// Same convention as jitter_projection (row-major storage, column vectors, row 3 = w).
na::camera::Matrix window_of(const na::camera::Matrix& m, double sx, double sy)
{
    return neural_alias::window_projection(m, sx, sy);
}

// Extra windowed copies of the main camera written this frame (window_extra_camera): their
// windowed bytes -> jittered (unwindowed) bytes, for J2's own reads, VP and inverse.
struct WindowExtra { uint8_t written[64], jittered[64]; bool vp; };

std::set<uint64_t> g_camera_resources; // buffers that have carried the camera (priority when scanning)

void publish_camera_resources_locked()
{
    std::lock_guard<std::mutex> lock(g_cam_pub_m);
    g_cam_pub_n = 0;
    for (uint64_t r : g_camera_resources) if (g_cam_pub_n < 64) g_cam_pub[g_cam_pub_n++] = r;
    g_cam_pub_param = g.camera_param; g_cam_pub_table = g.camera_table; g_cam_pub_offset = g.camera_offset;
}

std::vector<WindowExtra> g_window_extras;
uint64_t g_window_extras_frame = UINT64_MAX;

// J2's own reads see the jittered (unwindowed) camera: windowed bytes the game's blocks
// now hold are mapped back, so camera search, continuity and tracking are unchanged.
void unwindow(uint8_t* bytes, size_t n)
{
    if (!g.jit.windowed) return;
    for (size_t o = 0; o + 64 <= n; o += 16)
        for (int l = 0; l < 2; ++l) {
            if (!std::memcmp(bytes + o, g.jit.wvp[l], 64)) { std::memcpy(bytes + o, g.jit.jvp[l], 64); break; }
            if (!std::memcmp(bytes + o, g.jit.winv[l], 64)) { std::memcpy(bytes + o, g.jit.jinv[l], 64); break; }
            if (g.jit.has_proj && !std::memcmp(bytes + o, g.jit.wproj[l], 64)) { std::memcpy(bytes + o, g.jit.jproj[l], 64); break; }
            if (l == 0 && g.jit.has_prev && !std::memcmp(bytes + o, g.jit.wprev, 64)) { std::memcpy(bytes + o, g.jit.prev, 64); break; }
            if (l == 0 && g_window_extras_frame == g.frame)
                for (const auto& x : g_window_extras)
                    if (!std::memcmp(bytes + o, x.written, 64)) { std::memcpy(bytes + o, x.jittered, 64); break; }
        }
}

// P is this camera's projection when P^-1 * VP is a rigid view (VP = P * V).
bool is_projection_of(const na::camera::Matrix& p, const na::camera::Matrix& vp)
{
    na::camera::Matrix pinv{}, v{};
    if (!na::camera::Invert(p, pinv)) return false;
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            double a = 0;
            for (int k = 0; k < 4; ++k) a += pinv[r * 4 + k] * vp[k * 4 + c];
            v[r * 4 + c] = a;
        }
    na::camera::Candidate cand{};
    return na::camera::RigidView(v, cand);
}

void remember_projection(const na::camera::Matrix& p, const uint8_t* exact, na::camera::Layout layout)
{
    auto& j = g.jit;
    const auto jp = neural_alias::jitter_projection(p, neural_alias::JitterSample{j.px[0], j.px[1]}, j.ew, j.eh);
    for (int l = 0; l < 2; ++l) {
        const auto L = l ? na::camera::Layout::ColumnMajor : na::camera::Layout::RowMajor;
        store_matrix(p, L, j.proj[l]);
        store_matrix(jp, L, j.jproj[l]);
        if (j.windowed) store_matrix(window_of(jp, double(j.ew) / g.win.w, double(j.eh) / g.win.h), L, j.wproj[l]);
    }
    std::memcpy(j.proj[layout == na::camera::Layout::RowMajor ? 0 : 1], exact, 64);
    j.has_proj = true;
}

bool same_camera(const na::camera::Matrix& m)
{
    return g_jit_cam.valid && na::camera::ContinuesCamera(g_jit_cam.geo, m); // shared with the native DX11 provider
}

// A block from the camera slot starts this frame's jitter only if it continues the last main
// camera: a water reflection's mirrored camera (or a sky / light camera) can sit in the same slot
// and be bound earlier in the frame. Generous enough for real motion within one frame.
bool continues_main_camera(const na::camera::Matrix& m)
{
    na::camera::VpGeometry v{};
    if (!g_jit_cam.valid) return true;
    if (!na::camera::DecomposeViewProjection(m, v)) return false;
    if (g_jit_cam.hand && handedness(m) == -g_jit_cam.hand) return false; // mirrored: a reflection
    const auto& p = g_jit_cam.geo;
    double dot = 0, d2 = 0;
    for (int j = 0; j < 3; ++j) {
        dot += v.forward[j] * p.forward[j];
        d2 += (v.position[j] - p.position[j]) * (v.position[j] - p.position[j]);
    }
    const double step = na::camera::StepLimit(25.0, (std::min)(v.near_plane, p.near_plane));
    return std::acos(std::clamp(dot, -1.0, 1.0)) <= 0.25 && d2 <= step * step && na::camera::SameLens(p, v);
}

bool begin_jitter(uint64_t res, uint64_t off, const std::vector<uint8_t>& in_bytes, bool slot)
{
    const size_t n = in_bytes.size();
    const bool windowed = window_now();
    const uint32_t jw = windowed ? g.win.ew : g.rw, jh = windowed ? g.win.eh : g.rh; // extent the sample is taken at
    if (g.camera_offset < 0 || static_cast<uint64_t>(g.camera_offset) + 64 > n || !jw || !jh) return false;
    // jitter_batch has normalized this exact buffer range using the write ledger.
    const auto& bytes = in_bytes;
    for (auto layout : {na::camera::Layout::RowMajor, na::camera::Layout::ColumnMajor}) {
        const auto m = na::camera::LoadMatrix(bytes, static_cast<size_t>(g.camera_offset), layout);
        na::camera::Candidate c{};
        if (!na::camera::ViewProjection(m, c)) continue;
        if (!slot && !same_camera(m)) continue;
        if (slot && !continues_main_camera(m)) { ++g.stats.jitter_slot_other_camera; continue; }
        // The inverse at its learned position. A block from the camera slot must
        // carry it; another block (an earlier pass with a smaller constant buffer)
        // may start the frame from the ViewProjection alone, the inverse being
        // computed; the game's own inverse copy is adopted when the slot block shows it.
        const int64_t io = g.camera_offset + g.camera_inv_delta;
        const bool inv_here = io >= 0 && static_cast<uint64_t>(io) + 64 <= n;
        na::camera::Matrix inv{};
        if (inv_here) {
            inv = na::camera::LoadMatrix(bytes, static_cast<size_t>(io), layout);
            if (!na::camera::IsInversePair(m, inv)) {
                if (slot) continue;
                if (!na::camera::Invert(m, inv)) continue;
            }
        } else {
            if ((slot && g.camera_inv_delta != kDerivedInverse) || !na::camera::Invert(m, inv)) continue;
        }
        remember_main_camera(m);
        const uint32_t phases = windowed ? JitterPhasesFor(jw, g.win.w) : jitter_phases();
        neural_alias::JitterSample js = jitter_sample(++g.jit.phase, phases);
        if (!windowed) { // a folded scene's sample covers a whole block (core/fold_shading.hpp)
            const auto fold_block = g_fold.spacing.block;
            const auto fold_pick = g_fold.spacing.pick;
            const auto own = taa12_own(g.frame, js.x_pixels, js.y_pixels);
            js.x_pixels = own.px[0] + na::fold::KeptPixelCentring(fold_block.x, fold_pick.x);
            js.y_pixels = own.px[1] + na::fold::KeptPixelCentring(fold_block.y, fold_pick.y);
        }
        std::array<double, 16> src{};
        for (int i = 0; i < 16; ++i) src[i] = m[i];
        const auto jm = neural_alias::jitter_projection(src, js, jw, jh);
        na::camera::Matrix jvp{}, jinv{};
        for (int i = 0; i < 16; ++i) jvp[i] = jm[i];
        if (!na::camera::Invert(jvp, jinv)) return false;
        const double sx = windowed ? double(jw) / double(g.win.w) : 1.0, sy = windowed ? double(jh) / double(g.win.h) : 1.0;
        na::camera::Matrix wvp{}, winv{};
        if (windowed) {
            wvp = window_of(jvp, sx, sy);
            if (!na::camera::Invert(wvp, winv)) return false;
        }
        auto& j = g.jit;
        // The previous frame's camera bytes (games keep it for their own reprojection):
        // its windowed copy keeps those passes consistent with this frame's corner.
        const bool prev_ok = j.frame && j.frame + 1 == g.frame && j.layout == (layout == na::camera::Layout::RowMajor ? 0 : 1);
        if (prev_ok) std::memcpy(j.prev, j.vp[j.layout], 64);
        j.has_prev = prev_ok && windowed;
        if (j.has_prev) {
            const std::vector<uint8_t> pb(j.prev, j.prev + 64);
            store_matrix(window_of(na::camera::LoadMatrix(pb, 0, layout), sx, sy), layout, j.wprev);
            if (!std::memcmp(j.prev, bytes.data() + g.camera_offset, 64)) j.has_prev = false; // a still camera: the current VP
        }
        j.frame = g.frame;
        j.windowed = windowed;
        j.ew = jw;
        j.eh = jh;
        j.applied = false;
        j.res = res;
        j.off = off;
        j.px[0] = js.x_pixels;
        j.px[1] = js.y_pixels;
        j.layout = layout == na::camera::Layout::RowMajor ? 0 : 1;
        for (int l = 0; l < 2; ++l) {
            const auto L = l ? na::camera::Layout::ColumnMajor : na::camera::Layout::RowMajor;
            store_matrix(m, L, j.vp[l]);
            store_matrix(inv, L, j.inv[l]);
            store_matrix(jvp, L, j.jvp[l]);
            store_matrix(jinv, L, j.jinv[l]);
            if (windowed) {
                store_matrix(wvp, L, j.wvp[l]);
                store_matrix(winv, L, j.winv[l]);
            }
        }
        // Keep the bytes exactly as the game stored them for matching (float round trip).
        std::memcpy(j.vp[j.layout], bytes.data() + g.camera_offset, 64);
        if (inv_here && na::camera::IsInversePair(m, na::camera::LoadMatrix(bytes, static_cast<size_t>(io), layout)))
            std::memcpy(j.inv[j.layout], bytes.data() + io, 64);
        // The camera's separate projection (passes that multiply by P themselves): T * P.
        j.has_proj = false;
        const int64_t po = g.camera_proj_delta == INT64_MIN ? -1 : g.camera_offset + g.camera_proj_delta;
        if (po >= 0 && static_cast<uint64_t>(po) + 64 <= n) {
            const auto pm = na::camera::LoadMatrix(bytes, static_cast<size_t>(po), layout);
            if (is_projection_of(pm, m)) {
                remember_projection(pm, bytes.data() + po, layout);
            }
        }
        j.valid = true;
        return true;
    }
    return false;
}

// Projection window: matrices the game DERIVED from its camera (inverse projection,
// clip->UV / pixel transforms of VP or P, the inverse VP times a UV->clip transform, and
// the same of the previous VP) are rebased onto the windowed camera, in any bound block.
// Generic: core/projection_window.hpp derive_rebase recognises only screen-like transforms
// of THIS frame's camera (canonical values, rebuilt to float precision), so another
// camera, a camera pan or arbitrary data is never touched.
// Blocks already scanned for a separate projection without finding one: content hash per block.
std::map<std::pair<uint64_t, uint64_t>, uint64_t> g_p_scan_negative;

struct DerivedBase { na::camera::Matrix b{}, binv{}, bnew{}, bnewinv{}; const char* name = ""; };
struct DerivedBases { uint64_t frame = UINT64_MAX; uint32_t phase = 0; bool projection = false; int count = 0; DerivedBase base[3]; } g_derived;

void build_derived_bases()
{
    auto& d = g_derived;
    if (d.frame == g.frame && d.phase == g.jit.phase && d.projection == g.jit.has_proj) return;
    d.frame = g.frame;
    d.phase = g.jit.phase;
    d.projection = g.jit.has_proj;
    d.count = 0;
    const auto L = g.jit.layout ? na::camera::Layout::ColumnMajor : na::camera::Layout::RowMajor;
    auto add = [&](const uint8_t* orig, const uint8_t* rep, const char* name) {
        const std::vector<uint8_t> ob(orig, orig + 64), rb(rep, rep + 64);
        DerivedBase& x = d.base[d.count];
        x.b = na::camera::LoadMatrix(ob, 0, L);
        x.bnew = na::camera::LoadMatrix(rb, 0, L);
        x.name = name;
        if (na::camera::Invert(x.b, x.binv) && na::camera::Invert(x.bnew, x.bnewinv)) ++d.count;
    };
    add(g.jit.vp[g.jit.layout], g.jit.wvp[g.jit.layout], "VP");
    if (g.jit.has_proj) add(g.jit.proj[g.jit.layout], g.jit.wproj[g.jit.layout], "P");
    if (g.jit.has_prev) add(g.jit.prev, g.jit.wprev, "prevVP");
}

template <class JB>
void window_derived(const JB& k, std::vector<uint8_t>& view, std::vector<bool>& touched)
{
    build_derived_bases();
    const auto& d = g_derived;
    if (!d.count) return;
    const neural_alias::DerivedSpace space{double(g.win.w), double(g.win.h)};
    const size_t n = view.size();
    for (size_t o = 0; o + 64 <= n; o += 16) {
        if (touched[o / 16]) continue;
        // Cheap reject: a camera-derived matrix is never mostly zero or non-finite.
        const float* f = reinterpret_cast<const float*>(view.data() + o);
        int nz = 0;
        bool finite = true;
        for (int i = 0; i < 16; ++i) { if (!std::isfinite(f[i])) { finite = false; break; } if (f[i] != 0) ++nz; }
        if (!finite || nz < 4) continue;
        for (int l = 0; l < 2; ++l) {
            const auto L = l ? na::camera::Layout::ColumnMajor : na::camera::Layout::RowMajor;
            const auto m = na::camera::LoadMatrix(view, o, L);
            int form = 0, bi = 0;
            std::array<double, 16> out{};
            for (; bi < d.count && !form; ++bi) {
                const DerivedBase& x = d.base[bi];
                form = neural_alias::derive_rebase(m, x.b, x.binv, x.bnew, x.bnewinv, space, out);
            }
            if (!form) continue;
            --bi;
            uint8_t rep[64];
            na::camera::Matrix om{};
            for (int i = 0; i < 16; ++i) om[i] = out[i];
            store_matrix(om, L, rep);
            if (std::memcmp(rep, view.data() + o, 64) &&
                g.jitter_writes.Apply(k.res, k.off + o, view.data() + o, rep, [&] {
                    return na::observe::WriteBuffer(k.res, k.off + o, rep, 64) == 64;
                })) {
                ++g.stats.jitter_writes;
                if (form == 1) ++g.stats.window_derived_forward; else ++g.stats.window_derived_inverse;
                // First kinds seen, for the log: e.g. "inv(P)+272c".
                char tag[40];
                std::snprintf(tag, sizeof tag, "%s(%s)+%u%s ", form == 1 ? "scr" : "inv", d.base[bi].name,
                              static_cast<unsigned>(o), l ? "c" : "r");
                auto& note = g.stats.window_derived_note;
                const size_t used = std::strlen(note), add = std::strlen(tag);
                if (!std::strstr(note, tag) && used + add < sizeof note) std::memcpy(note + used, tag, add + 1);
            }
            touched[o / 16] = true;
            break;
        }
    }
}

// Projection window: a block holding ANOTHER copy of the main camera (same camera within
// same_camera's bounds, e.g. last frame's copy still bound, or the camera updated between passes
// while panning) gets the same jitter and window at its learned offsets, with its inverse and
// projection. Left full size, its draws land unpacked.
bool window_extra_camera(uint64_t res, uint64_t off, std::vector<uint8_t>& view)
{
    const size_t n = view.size();
    const int64_t vo = g.camera_offset;
    if (vo < 0 || static_cast<uint64_t>(vo) + 64 > n || !g.jit.ew || !g.jit.eh || !g.win.w || !g.win.h) return false;
    const auto L = g.jit.layout ? na::camera::Layout::ColumnMajor : na::camera::Layout::RowMajor;
    const auto m = na::camera::LoadMatrix(view, static_cast<size_t>(vo), L);
    na::camera::Candidate c{};
    if (!na::camera::ViewProjection(m, c) || !same_camera(m)) return false;
    const double sx = double(g.jit.ew) / g.win.w, sy = double(g.jit.eh) / g.win.h;
    const neural_alias::JitterSample js{g.jit.px[0], g.jit.px[1]};
    auto jittered = [&](const na::camera::Matrix& src) {
        std::array<double, 16> a{};
        for (int i = 0; i < 16; ++i) a[i] = src[i];
        const auto j = neural_alias::jitter_projection(a, js, g.jit.ew, g.jit.eh);
        na::camera::Matrix jm{};
        for (int i = 0; i < 16; ++i) jm[i] = j[i];
        return jm;
    };
    auto windowed = [&](const na::camera::Matrix& src) { return window_of(jittered(src), sx, sy); };
    if (g_window_extras_frame != g.frame) { g_window_extras.clear(); g_window_extras_frame = g.frame; }
    auto remember = [&](const na::camera::Matrix& w, const na::camera::Matrix& j, bool is_vp) {
        if (g_window_extras.size() >= 32) return;
        WindowExtra x{};
        store_matrix(w, L, x.written);
        store_matrix(j, L, x.jittered);
        x.vp = is_vp;
        g_window_extras.push_back(x);
    };
    auto put = [&](int64_t o, const na::camera::Matrix& mat) {
        uint8_t rep[64];
        store_matrix(mat, L, rep);
        if (g.jitter_writes.Apply(res, off + static_cast<uint64_t>(o), view.data() + o, rep, [&] {
                return na::observe::WriteBuffer(res, off + static_cast<uint64_t>(o), rep, 64) == 64;
            })) ++g.stats.jitter_writes;
    };
    const auto wm = windowed(m);
    na::camera::Matrix wminv{};
    if (!na::camera::Invert(wm, wminv)) return false;
    const auto jm = jittered(m);
    na::camera::Matrix jminv{};
    if (!na::camera::Invert(jm, jminv)) return false;
    put(vo, wm);
    remember(wm, jm, true);
    const int64_t io = vo + g.camera_inv_delta;
    if (io >= 0 && static_cast<uint64_t>(io) + 64 <= n &&
        na::camera::IsInversePair(m, na::camera::LoadMatrix(view, static_cast<size_t>(io), L))) { put(io, wminv); remember(wminv, jminv, false); }
    const int64_t po = g.camera_proj_delta == INT64_MIN ? -1 : vo + g.camera_proj_delta;
    if (po >= 0 && static_cast<uint64_t>(po) + 64 <= n) {
        const auto pm = na::camera::LoadMatrix(view, static_cast<size_t>(po), L);
        if (is_projection_of(pm, m)) put(po, windowed(pm));
    }
    ++g.stats.window_extra_cameras;
    if (g_camera_resources.size() < 64) { g_camera_resources.insert(res); publish_camera_resources_locked(); }
    return true;
}

// Replaces this frame's VP / inverse in the bound constant buffers of this batch.
// The frame's sample starts at the first block holding a VP + inverse at the
// learned offset (blocks of the learned camera slot are tried first); then every
// exact copy of that VP / inverse in ANY bound block of the batch is replaced,
// because an earlier pass (a depth pre-pass, often with its own root signature)
// must see the same jittered camera as the scene, or depth tests disagree.
void jitter_batch_impl(ID3D12CommandList* const* lists, UINT count);

void jitter_batch_impl(ID3D12CommandList* const* lists, UINT count)
{
    // Only while DLAA is producing frames: the previous game frame submitted one
    // (a batch without the scene must not count as "not running").
    const bool running = g.submitted_frame && g.frame == g.submitted_frame + 1;
    // Inline NGX parameters are fixed at recording. An earlier submitted camera
    // batch may start the sample; recording then freezes that choice. Never start
    // a new sample at submission after NGX already recorded zero jitter.
    // An engaged projection window draws every frame into the corner: it keeps jittering
    // (and windowing) through a frame without DLAA rather than show a full-size frame
    // on the windowed recordings' clipped targets.
    if (settings::ComparisonBaseline() || vpj_mode() || !g.jitter_on || !taa12_ours() || g.jitter_unseen || (g.inline_mode && g.inline_sample_locked && !g.jit.valid) ||
        g.camera_param < 0 || g.camera_offset < 0 || (!running && !window_now()) || !g.w ||
        (g_render_small.load(std::memory_order_relaxed) && g_small_stretch_streak.load(std::memory_order_relaxed) >= 3)) return;
    struct JB { uint64_t res, off; uint32_t size; bool slot, known; };
    // Every list of the batch is listed (cf65722: listing stopped at 256 blocks, so under
    // zooming later lists, camera copies included, were never seen: 31035 capped batches).
    // Blocks bound at the camera's own slot are all taken (bounded); the rest, which only
    // matter for exact copies in other root signatures, within a budget, resources that
    // carried the camera before first.
    std::map<std::pair<uint64_t, uint64_t>, JB> blocks;
    // fab5928 dropped 1500 blocks a frame to a budget and still missed 15 % of frames while
    // zooming. Read bounded observed ranges; one negative offset cannot exclude a component.
    constexpr size_t kSlotBlocks = 1024, kOtherBlocks = 4096;
    size_t slot_blocks = 0, other_blocks = 0, dropped = 0;
    for (UINT i = 0; i < count; ++i) {
        if (!lists[i]) continue;
        for (const auto& b : na::observe::ListRootConstantBuffers(lists[i])) {
            const bool slot = b.param == static_cast<uint32_t>(g.camera_param) && b.table == g.camera_table;
            const bool known = g_camera_resources.count(b.resource) != 0;
            const uint32_t sz = b.table && b.size ? b.size : kBlockBytes;
            const uint32_t bounded_size=(std::min)(sz,kMaxBlockRead);
            auto it = blocks.find({b.resource, b.offset});
            if (it != blocks.end()) {
                // One upload address can be bound through several CBV ranges.
                // A short first view must not hide a later camera/inverse.
                it->second.size=(std::max)(it->second.size,bounded_size);
                if (slot && !it->second.slot) { it->second.slot = true; ++slot_blocks; --other_blocks; }
                continue;
            }
            if (slot ? slot_blocks >= kSlotBlocks : other_blocks >= kOtherBlocks) { ++dropped; continue; }
            JB& k = blocks[{b.resource, b.offset}];
            k.res = b.resource;
            k.off = b.offset;
            k.size = bounded_size;
            k.slot = slot;
            k.known = known;
            if (slot) ++slot_blocks; else ++other_blocks;
        }
    }
    std::vector<const JB*> order;
    for (const auto& kv : blocks) order.push_back(&kv.second);
    std::stable_sort(order.begin(), order.end(), [](const JB* a, const JB* b) {
        return (a->slot ? 2 : a->known ? 1 : 0) > (b->slot ? 2 : b->known ? 1 : 0); });
    std::vector<uint8_t> bytes(kMaxBlockRead);
    // A windowed sample never carries over a Present: the next frame's camera starts its own.
    if (g.jit.valid && g.jit.windowed && g.jit.frame != g.frame && !g.inline_mode) { g.jit.valid = false; ++g.stats.window_stale_samples; }
    if (dropped) ++g.stats.jitter_blocks_capped;
    g.stats.jitter_blocks_dropped += dropped;
    g.stats.jitter_blocks_scanned += order.size();
    g.stats.jitter_slot_blocks += slot_blocks;
    // Read each bounded range once. A single-offset probe cannot exclude camera
    // copies elsewhere, nor standalone P/inverse/previous matrices. The cheap
    // byte comparisons below cover the whole range without a general solver.
    for (const JB* k : order) {
        const auto policy = k->known ? na::observe::BufferMapPolicy::Recover : na::observe::BufferMapPolicy::Observed;
        const uint32_t n = na::observe::ReadBuffer(k->res, k->off, bytes.data(), k->size, policy);
        if (n < 64) continue;
        std::vector<uint8_t> view(bytes.begin(), bytes.begin() + n);
        g.stats.jitter_rebased += g.jitter_writes.Normalize(k->res, k->off, view.data(), view.size());
        const auto holds = [&](const uint8_t (&m)[2][64]) {
            for (size_t o = 0; o + 64 <= n; o += 16)
                if (!std::memcmp(view.data() + o, m[0], 64) || !std::memcmp(view.data() + o, m[1], 64)) return true;
            return false;
        };
        if (g.jit.valid && !g.jit.has_proj) {
            // A depth/VP-only submission can start the sample before a separately
            // uploaded P is consumed. Reuse the existing projection/rigid-view
            // predicates to establish P for this exact camera, not a guessed offset.
            // Cost (the team 20cddb8 point 4): only 64-byte windows with the shape of a perspective
            // matrix (w row/column = 0,0,+-1,0 in either layout) reach the solver, and a block
            // whose exact bytes held no such window is not scanned again (any new upload changes
            // the bytes, so it is always scanned; a block holding a perspective-shaped window
            // is never cached, because a different camera sample could match it).
            uint64_t content = 1469598103934665603ull;
            for (uint32_t i = 0; i < n; ++i) { content ^= view[i]; content *= 1099511628211ull; }
            auto& seen = g_p_scan_negative[{k->res, k->off}];
            const bool skip = seen == content;
            if (skip) ++g.stats.jitter_p_scan_cached;
            const auto L = g.jit.layout ? na::camera::Layout::ColumnMajor : na::camera::Layout::RowMajor;
            const std::vector<uint8_t> vb(g.jit.vp[g.jit.layout], g.jit.vp[g.jit.layout] + 64);
            const auto vp = na::camera::LoadMatrix(vb, 0, L);
            const auto perspective_shape = [&](size_t o) {
                float f[16];
                std::memcpy(f, view.data() + o, 64);
                const auto one = [](float x) { return x == 1.0f || x == -1.0f; };
                return f[15] == 0.0f && ((one(f[11]) && f[3] == 0.0f && f[7] == 0.0f) || (one(f[14]) && f[12] == 0.0f && f[13] == 0.0f));
            };
            bool shaped = false;
            for (size_t o = 0; !skip && o + 64 <= n && !g.jit.has_proj; o += 16) {
                if (!perspective_shape(o)) continue;
                shaped = true;
                ++g.stats.jitter_p_scan_solved;
                for (auto PLayout : {na::camera::Layout::RowMajor, na::camera::Layout::ColumnMajor}) {
                    const auto p = na::camera::LoadMatrix(view, o, PLayout);
                    na::camera::Candidate candidate{};
                    if (na::camera::Projection(p, candidate) && is_projection_of(p, vp)) {
                        remember_projection(p, view.data() + o, PLayout);
                        break;
                    }
                }
            }
            if (!skip && !shaped) seen = content;
            if (g_p_scan_negative.size() > 16384) g_p_scan_negative.clear();
        }
        if (!g.jit.valid || !holds(g.jit.vp)) {
            // Projection window: EVERY copy of the main camera must be windowed, or the draws using it
            // land full size (a frame-old copy, or a camera updated between passes while panning).
            if (g.jit.valid && g.jit.windowed && window_extra_camera(k->res, k->off, view)) continue;
            const auto holds_one=[&](const uint8_t* m) {
                for(size_t o=0;o+64<=n;o+=16) if(!std::memcmp(view.data()+o,m,64)) return true;
                return false;
            };
            // Camera components can be uploaded separately. Finding the exact
            // known component is sufficient to patch it; requiring a VP beside
            // it silently skipped projection-only/inverse-only consumers.
            const bool component=g.jit.valid && (holds(g.jit.inv) ||
                (g.jit.has_proj && holds(g.jit.proj)) ||
                (g.jit.windowed && g.jit.has_prev && holds_one(g.jit.prev)));
            if (g.jit.valid && !component) { ++g.stats.other_camera_blocks; ++g.stats.jitter_blocks_probed_out; continue; }
            if (!g.jit.valid && !begin_jitter(k->res, k->off, view, k->slot)) continue;
        }
        if (k->slot) { // adopt the game's exact inverse bytes (they may differ from a computed inverse)
            const int64_t vo = g.camera_offset, io = vo + g.camera_inv_delta;
            if (io >= 0 && static_cast<uint64_t>(io) + 64 <= n && static_cast<uint64_t>(vo) + 64 <= n &&
                !std::memcmp(view.data() + vo, g.jit.vp[g.jit.layout], 64) && std::memcmp(view.data() + io, g.jit.inv[g.jit.layout], 64)) {
                const auto L = g.jit.layout ? na::camera::Layout::ColumnMajor : na::camera::Layout::RowMajor;
                if (na::camera::IsInversePair(na::camera::LoadMatrix(view, static_cast<size_t>(vo), L), na::camera::LoadMatrix(view, static_cast<size_t>(io), L)))
                    std::memcpy(g.jit.inv[g.jit.layout], view.data() + io, 64);
            }
            // ...and the camera's projection, if the frame started in a block without it.
            const int64_t po = g.camera_proj_delta == INT64_MIN ? -1 : vo + g.camera_proj_delta;
            if (!g.jit.has_proj && po >= 0 && static_cast<uint64_t>(po) + 64 <= n && static_cast<uint64_t>(vo) + 64 <= n &&
                !std::memcmp(view.data() + vo, g.jit.vp[g.jit.layout], 64)) {
                const auto L = g.jit.layout ? na::camera::Layout::ColumnMajor : na::camera::Layout::RowMajor;
                const auto vm = na::camera::LoadMatrix(view, static_cast<size_t>(vo), L);
                const auto pm = na::camera::LoadMatrix(view, static_cast<size_t>(po), L);
                if (is_projection_of(pm, vm)) {
                    remember_projection(pm, view.data() + po, L);
                }
            }
        }
        const bool w = g.jit.windowed;
        bool matched = false;
        std::vector<bool> touched(n / 16 + 1, false);
        for (size_t o = 0; o + 64 <= n; o += 16)
            for (int l = 0; l < 2; ++l) {
                const uint8_t* rep = nullptr;
                int kind = 0; // 1 vp, 2 inverse, 3 projection, 4 previous vp
                if (!std::memcmp(view.data() + o, g.jit.vp[l], 64)) { rep = w ? g.jit.wvp[l] : g.jit.jvp[l]; kind = 1; }
                else if (!std::memcmp(view.data() + o, g.jit.inv[l], 64)) { rep = w ? g.jit.winv[l] : g.jit.jinv[l]; kind = 2; }
                else if (g.jit.has_proj && !std::memcmp(view.data() + o, g.jit.proj[l], 64)) { rep = w ? g.jit.wproj[l] : g.jit.jproj[l]; kind = 3; ++g.stats.jitter_proj_writes; }
                else if (l == 0 && w && g.jit.has_prev && !std::memcmp(view.data() + o, g.jit.prev, 64)) { rep = g.jit.wprev; kind = 4; }
                if (rep && g.jitter_writes.Apply(k->res, k->off + o, view.data() + o, rep, [&] {
                    return na::observe::WriteBuffer(k->res, k->off + o, rep, 64, policy) == 64;
                })) {
                    ++g.stats.jitter_writes;
                    if (kind == 1) g.jit.applied = true;
                    if (w) {
                        if (kind == 1) { ++g.stats.window_vp_writes; g.win.last_frame = g.frame; }
                        else if (kind == 2) ++g.stats.window_inv_writes;
                        else if (kind == 3) ++g.stats.window_proj_writes;
                        else ++g.stats.window_prev_writes;
                    }
                }
                if (rep) { touched[o / 16] = true; matched = true; break; }
            }
        if (matched && g_camera_resources.size() < 64 && !g_camera_resources.count(k->res)) { g_camera_resources.insert(k->res); publish_camera_resources_locked(); }
        // Derived matrices live beside the camera (the blocks that hold it); scanning every
        // other block for them is what cost 1.2 ms a frame.
        if (w && (k->slot || matched)) window_derived(*k, view, touched);
        else if (w) ++g.stats.window_derived_skipped;
    }
    g.stats.jitter_patches = g.jitter_writes.Size();
    g.stats.jitter_patches_refused = g.jitter_writes.Refused();
}

struct Block {
    uint64_t resource = 0, offset = 0;
    uint32_t size = 0, param = 0, uses = 0, list_rank = 0;
    uint64_t held = 0; // operations it stayed bound for, all its bindings together (observe/bind_time.hpp)
    bool table = false;
};

bool g_camera_input_dumped = false; // find_camera_scan holds g.m

void dump_camera_inputs(const std::vector<const Block*>& order, na_object_id depth)
{
    if (!g_camera_input_diagnostic.load(std::memory_order_relaxed) || g_camera_input_dumped || !na::capture::j2::Armed()) return;
    g_camera_input_dumped = true;
    constexpr size_t kMaxReadBytes = 16u * 1024u * 1024u;
    const uint64_t count = (std::min)(order.size(), size_t(1024));
    const uint64_t budget = kMaxReadBytes + (5 + 9 * count) * sizeof(uint64_t) + 4096;
    wchar_t dir[MAX_PATH]{}, path[MAX_PATH]{};
    if (!na::capture::MakeDir(L"camera-inputs", dir, MAX_PATH, true, budget)) return;
    const na::capture::CaptureWriteGuard guard(dir, budget, na::capture::CaptureWriteMode::TryOnly);
    if (!guard) return;
    swprintf_s(path, L"%s\\blocks.bin", dir);
    FILE* fp = nullptr;
    if (_wfopen_s(&fp, path, L"wb") || !fp) return;
    // uint64 header: magic, version, frame, depth, count. Each block has nine
    // uint64 fields then its readable bytes: id, offset, declared size, parameter,
    // table, uses, list rank, bytes read, ordinal in the normal ranked search.
    // Capture beyond the normal search's 256 blocks/1KB to distinguish a missing
    // inverse from one outside the search budget. Still bounded to 16MB, no wait.
    const uint64_t header[]{0x314243414e, 1, g.frame, depth, count};
    std::fwrite(header, sizeof(header), 1, fp);
    std::vector<uint8_t> bytes(65536);
    size_t total = 0;
    for (size_t i = 0; i < count; ++i) {
        const auto& b = *order[i];
        const auto room = static_cast<uint32_t>((std::min)(bytes.size(), kMaxReadBytes - total));
        const uint32_t want = (std::min)(b.size, room);
        const uint32_t got = na::observe::ReadBuffer(b.resource, b.offset, bytes.data(), want);
        const uint64_t fields[]{b.resource, b.offset, b.size, b.param, b.table ? 1ull : 0ull, b.uses, b.list_rank, got, i};
        std::fwrite(fields, sizeof(fields), 1, fp);
        if (got) std::fwrite(bytes.data(), got, 1, fp);
        total += got;
    }
    std::fclose(fp);
    na::eventlog::Emit("camera_inputs", "frame=%llu blocks=%llu bytes=%zu path=%ls", (unsigned long long)g.frame,
                       (unsigned long long)count, total, path);
}

bool check_learned(const std::vector<uint8_t>& bytes, na::camera::Matrix* vp, bool* reversed)
{
    const size_t n = bytes.size();
    ++g_cd.learned_seen;
    if (g.camera_offset < 0 || static_cast<uint64_t>(g.camera_offset) + 64 > n) {++g_cd.learned_bounds;return false;}
    bool have_vp=false,have_inverse_bytes=false;
    for (auto layout : {na::camera::Layout::RowMajor, na::camera::Layout::ColumnMajor}) {
        const auto m = na::camera::LoadMatrix(bytes, static_cast<size_t>(g.camera_offset), layout);
        na::camera::Candidate c{};
        if (!na::camera::ViewProjection(m, c)) continue;
        have_vp=true;
        if (g.camera_inv_delta == kDerivedInverse) { // the game uploads no inverse: the ViewProjection is the slot's proof
            *vp = m;
            *reversed = c.reversed;
            return true;
        }
        for (int64_t d : {g.camera_inv_delta}) { // the learned inverse position (Anno: not adjacent)
            const int64_t off = g.camera_offset + d;
            if (off < 0 || static_cast<uint64_t>(off) + 64 > n) continue;
            have_inverse_bytes=true;
            if (na::camera::IsInversePair(m, na::camera::LoadMatrix(bytes, static_cast<size_t>(off), layout))) {
                *vp = m;
                *reversed = c.reversed;
                return true;
            }
        }
    }
    if(!have_vp)++g_cd.learned_shape;
    else if(!have_inverse_bytes)++g_cd.learned_bounds;
    else ++g_cd.learned_inverse;
    return false;
}

// Several blocks can hold a valid ViewProjection + inverse in the same frame: the main camera,
// a water reflection's mirrored camera, a sky camera, a light's. Ranking blocks by how often they
// are bound picks whichever dominates the frame's draws, which changes with where the player
// looks (Sniper: looking down at water or up at the sky alternated cameras: no camera, false cuts,
// unjittered frames, flicker; the tester 2026-11-01). Among the candidates the one most continuous with the
// last main camera wins (holding the matrix J1 jittered is only a tie-break).
struct CamPick {
    na::camera::Matrix vp{};
    bool reversed = false, injected = false;
    double score = 0;
    const Block* block = nullptr;
    int64_t offset = 0, inv_delta = 0, proj_delta = INT64_MIN;
};

bool holds_jittered(const std::vector<uint8_t>& bytes, size_t off)
{
    if (!g.jit.valid || off + 64 > bytes.size()) return false;
    if (!std::memcmp(bytes.data() + off, g.jit.jvp[0], 64) || !std::memcmp(bytes.data() + off, g.jit.jvp[1], 64)) return true;
    if (g_window_extras_frame == g.frame) // an extra windowed copy of the camera (same sample), already unwindowed
        for (const auto& x : g_window_extras)
            if (x.vp && !std::memcmp(bytes.data() + off, x.jittered, 64)) return true;
    return false;
}

double continuity(const na::camera::Matrix& m, bool injected)
{
    // Holding J1's jittered matrix is only a tie-break: J1 could have started on the wrong camera.
    const double bonus = injected ? -0.05 : 0.0;
    na::camera::VpGeometry v{};
    if (!g_jit_cam.valid) return bonus;
    if (!na::camera::DecomposeViewProjection(m, v)) return 1e9;
    const double mirrored = g_jit_cam.hand && handedness(m) == -g_jit_cam.hand ? 10.0 : 0.0; // a reflection's camera
    const auto& p = g_jit_cam.geo;
    double dot = 0, d2 = 0;
    for (int j = 0; j < 3; ++j) {
        dot += v.forward[j] * p.forward[j];
        d2 += (v.position[j] - p.position[j]) * (v.position[j] - p.position[j]);
    }
    const double step = na::camera::StepLimit(25.0, (std::min)(v.near_plane, p.near_plane));
    return bonus + mirrored + std::acos(std::clamp(dot, -1.0, 1.0)) + std::sqrt(d2) / step + std::abs(v.sy - p.sy) + std::abs(v.sx - p.sx);
}

// First main camera without an inverse pair (2026-11-09, Call of Duty WWII through the DX11
// bridge: the scene's view-projection is uploaded with the camera translation removed and no
// inverse anywhere in the frame's constants, so the inverse-pair proof can never start the
// camera; `loose` only continues a camera that already exists). A ViewProjection in the
// scene list's most-used constant block that keeps the same slot and moves like one camera
// over consecutive scene frames is accepted as the first main camera. Any later inverse pair
// relearns the slot as before; the interloper rule still judges the result.
// VARIANT: camera/no-inverse
// The rule itself is shared with the native DX11 provider: providers/camera/camera_admission.hpp.
// The slot is logical (root parameter, table or not, block size, byte offset inside the block),
// never the physical buffer.
na::camera::StartWithoutInverse g_boot;

// Returns true when `c` (from block `o`, this frame) completes the streak.
bool boot_camera(const Block* o, const na::camera::Candidate& c)
{
    const na::camera::StartSlot slot{uint64_t(o->param) | (o->table ? uint64_t(1) << 32 : 0), 0, o->size, c.byte_offset};
    return g_boot.Judge(slot, c.matrix, g.frame);
}

// VARIANT: camera/zoom-keeps-its-shape (the rule is providers/camera/camera_admission.hpp ZoomFollower)
// The place the camera is read from may hold the held weapon's camera as well, with the same position and direction and a
// lens of its own. In the picture in which the player aims through a scope that one is nearer to the camera's old lens than
// the camera itself, and continuity() alone would go over to it for the whole aim.
na::camera::ZoomFollower g_zoom;
uint32_t held_draws(const Block& b) { return static_cast<uint32_t>((std::min<uint64_t>)(b.held, UINT32_MAX)); }
na::camera::ZoomFollower::View lens_view(const na::camera::Matrix& m, const Block& b)
{
    na::camera::ZoomFollower::View v;
    na::camera::DecomposeViewProjection(m, v.lens);
    v.relative = na::camera::IsCameraRelative(m);
    v.draws = held_draws(b);
    return v;
}
bool lens_changed(const na::camera::VpGeometry& last, const na::camera::Matrix& m)
{
    na::camera::VpGeometry v{};
    return na::camera::DecomposeViewProjection(m, v) && !na::camera::SameLens(last, v);
}
bool main_is_relative()
{
    const auto& p = g_jit_cam.geo.position;
    return std::abs(p[0]) <= 1e-5 && std::abs(p[1]) <= 1e-5 && std::abs(p[2]) <= 1e-5;
}
const CamPick* zoomed_pick(const std::vector<CamPick>& v)
{
    if (!g_jit_cam.valid || v.size() < 2) return nullptr;
    std::vector<na::camera::ZoomFollower::View> views;
    std::vector<const CamPick*> picks;
    int same = -1;
    for (const auto& c : v) {
        if (c.injected) return nullptr; // the matrix we shifted ourselves names the camera
        if (g_jit_cam.hand && handedness(c.vp) == -g_jit_cam.hand) continue; // a reflection's camera
        if (same_camera(c.vp) && (same < 0 || c.score < picks[static_cast<size_t>(same)]->score)) same = static_cast<int>(picks.size());
        views.push_back(lens_view(c.vp, *c.block));
        picks.push_back(&c);
    }
    const int zoomed = g_zoom.Follow(g_jit_cam.geo, main_is_relative(), views, same, g.frame);
    return zoomed >= 0 ? picks[static_cast<size_t>(zoomed)] : nullptr;
}

// `searched`: the candidates come from a search and not from the learned place alone, so a single one means that it has no rival.
const CamPick* best_pick(const std::vector<CamPick>& v, bool rank, bool searched, uint32_t w, uint32_t h)
{
    const CamPick* best = nullptr;
    for (const auto& c : v) if (!best || c.score < best->score) best = &c;
    if (const CamPick* zoomed = zoomed_pick(v)) {
        best = zoomed;
        ++g.stats.camera_zoom_followed;
    }
    if (rank && best && !best->injected && best->inv_delta != kDerivedInverse) {
        std::array<na::camera::scene::Choice,4> choices{};
        std::array<const CamPick*,4> picks{};
        unsigned n = 0;
        const auto add = [&](const CamPick& c) {
            const auto& b = *c.block;
            picks[n] = &c;
            choices[n++] = {{uint64_t(b.param) | (uint64_t(b.table) << 32), 0, b.size, uint64_t(c.offset)},
                            c.vp, held_draws(b), &c == best};
        };
        add(*best);
        for (const auto& c : v) if (&c != best && !c.injected && n < 4) add(c);
        const auto source = na::observe::LiveSelectionVersion();
        const auto decision = g_ballot.selector.Pick(na::camera::scene::Retired(false), source, g.frame, w, h, choices.data(), n);
        best = picks[decision.index];
        if (decision.withhold != g_ballot.withhold || decision.index)
            na::eventlog::Emit("camera_scene_vote", "api=dx12 frame=%llu candidates=%u selected=%u sites=%u withheld=%d",
                               (unsigned long long)g.frame, n, decision.index, decision.sites, decision.withhold ? 1 : 0);
        g_ballot.frame = g.frame;
        g_ballot.winner = best->vp;
        g_ballot.withhold = decision.withhold;
        g_ballot.contested = n > 1 || (!searched && g_ballot.contested && g_ballot.source == source);
        g_ballot.source = source;
        if (n > 1 || searched) {
            g_ballot.count = n;
            for (unsigned i = 0; i < n; ++i) g_ballot.bindings[i] = choices[i].key;
        }
    }
    if (best && best != &v.front()) ++g.stats.camera_alternatives;
    if (v.size() > 1) ++g.stats.camera_contested;
    if (best) g_zoom.Took(held_draws(*best->block));
    return best;
}

bool pose_of(const na::camera::Matrix& m, na::j2::CameraPose* p)
{
    na::camera::VpGeometry geo{};
    if (!na::camera::DecomposeViewProjection(m, geo) || !(geo.sy > 0)) return false;
    p->position = geo.position; p->forward = geo.forward; p->fov = 2.0 * std::atan(1.0 / geo.sy); p->near_plane = geo.near_plane;
    return true;
}

na::j2::CameraPose g_skipped; // the last candidate a search passed over as a second camera
uint64_t g_skipped_frame = UINT64_MAX;
bool is_interloper(const na::camera::Matrix& m)
{
    na::j2::CameraPose p;
    if (!pose_of(m, &p) || !g.interlopers.IsInterloper(p, g.frame)) return false;
    g_skipped = p; g_skipped_frame = g.frame;
    return true;
}

bool find_camera_scan(ID3D12CommandList* const* lists, UINT scene, na_object_id depth_id, na::camera::Matrix* vp, bool* reversed);

// VARIANT: camera/lens-is-no-camera, camera/search-reaches-every-block (the rules are providers/camera/matrix_candidates.hpp)
na::camera::LensStandIn g_lens;
na::camera::SearchReach g_reach;
na::camera::Matrix g_last_found{}; // the camera of the last picture that had one, as found
na::camera::LensStandIn::Place lens_place(const Block& b, int64_t offset)
{
    return {uint64_t(b.param) | (uint64_t(b.table) << 32), b.size, uint64_t(offset)};
}
// The camera this picture uses, whichever way it was found.
void took_camera(const CamPick& p, uint64_t frame)
{
    g_last_found = p.vp;
    const auto at = lens_place(*p.block, p.offset);
    if (g_lens.IsLens(p.vp, at)) { g_lens.TookLens(); return; }
    g_lens.TookReal(frame, at);
    g_reach.Found();
    if (p.inv_delta != kDerivedInverse) g_reach.Carried({p.block->resource, p.block->offset});
}

// VARIANT: camera/last-frame-copy (the rule is providers/camera/last_frame_copy.hpp)
// The learned matrix turns out to be the game's copy of last frame's camera: the place moves on to the live one in the same
// block, with its inverse where the block holds it. True when it moved.
na::camera::LastFrameCopy g_late_camera;
bool take_live_camera(const Block& o, const na::camera::Snapshot& s)
{
    const uint64_t place = uint64_t(o.param) | (uint64_t(o.table) << 32) | (uint64_t(o.size) << 33);
    const auto copy = static_cast<size_t>(g.camera_offset);
    const size_t live = g_late_camera.Judge(place, g.frame, s.bytes.data(), s.bytes.size(), copy);
    if (live == na::camera::LastFrameCopy::kNone) return false;
    const int64_t before[]{g.camera_offset, g.camera_inv_delta, g.camera_proj_delta};
    g.camera_offset = static_cast<int64_t>(live);
    g.camera_inv_delta = kDerivedInverse;
    g.camera_proj_delta = INT64_MIN;
    for (const auto& c : na::camera::FindMatrices(s).candidates)
        if (c.kind == na::camera::Kind::ViewProjection && c.byte_offset == live && c.has_inverse_pair)
            g.camera_inv_delta = static_cast<int64_t>(c.inverse_byte_offset) - g.camera_offset;
    na::camera::Matrix vp{};
    bool reversed = false;
    if (!check_learned(s.bytes, &vp, &reversed)) {
        g_late_camera.Forget(place, copy);
        g.camera_offset = before[0]; g.camera_inv_delta = before[1]; g.camera_proj_delta = before[2];
        return false;
    }
    g.stats.camera_offset = live;
    na::eventlog::Emit("camera_last_frame_copy", "api=dx12 frame=%llu param=%u table=%d size=%u copy=%zu live=%zu inverse=%d",
                       (unsigned long long)g.frame, o.param, o.table ? 1 : 0, o.size, copy, live, g.camera_inv_delta == kDerivedInverse ? 0 : 1);
    return true;
}

constexpr const char* kSmearModes[] = {"0-normal", "1-no-motion", "2-current-frame-only", "3-no-sharpening",
                                       "4-preset-L", "5-game-motion-forced", "6-normal-again"};

constexpr int kSmearModeCount = 7;
constexpr uint64_t kSmearSettle = 150, kSmearBurst = 8, kSmearTimeout = 600;

void smear_status(const char* what)
{
    std::snprintf(g_smear.status, sizeof g_smear.status, "%s", what);
}

bool find_camera_scan(ID3D12CommandList* const* lists, UINT scene, na_object_id depth_id, na::camera::Matrix* vp, bool* reversed)
{
    struct Clock {
        LARGE_INTEGER t0{};
        Clock() { QueryPerformanceCounter(&t0); }
        ~Clock() { LARGE_INTEGER t1{}; QueryPerformanceCounter(&t1); g_camera_ticks += static_cast<uint64_t>(t1.QuadPart - t0.QuadPart); }
    } const clock;
    g_cd = {};
    g_injected = false;
    // Lists to search: the scene list, then earlier lists using the depth, then the others.
    std::vector<std::pair<uint32_t, UINT>> order_lists;
    for (int i = static_cast<int>(scene); i >= 0; --i) {
        if (!lists[i]) continue;
        const uint32_t rank = static_cast<UINT>(i) == scene ? 0u : (na::observe::ListReferences(lists[i], depth_id) ? 1u : 2u);
        order_lists.push_back({rank, static_cast<UINT>(i)});
    }
    std::stable_sort(order_lists.begin(), order_lists.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::map<std::pair<uint64_t, uint64_t>, Block> blocks;
    for (const auto& ol : order_lists) {
        const auto binds = na::observe::ListRootConstantBuffers(lists[ol.second]);
        if (binds.empty()) continue;
        ++g_cd.lists;
        g_cd.binds += binds.size();
        for (const auto& b : binds) {
            Block& k = blocks[{b.resource, b.offset}];
            if (!k.uses) {
                k.resource = b.resource;
                k.offset = b.offset;
                k.size = b.table && b.size ? b.size : kBlockBytes;
                k.param = b.param;
                k.table = b.table;
                k.list_rank = ol.first;
            }
            k.size=(std::max)(k.size,b.table && b.size ? b.size : kBlockBytes);
            ++k.uses;
            k.held += b.held;
        }
        if (binds.size() >= na::observe::kBindingsKept) ++g_cd.full;
    }
    std::vector<const Block*> order;
    order.reserve(blocks.size());
    for (const auto& kv : blocks) order.push_back(&kv.second);
    const auto learned = [](const Block* b) { return g.camera_param >= 0 && b->param == static_cast<uint32_t>(g.camera_param) && b->table == g.camera_table; };
    std::stable_sort(order.begin(), order.end(), [&](const Block* a, const Block* b) {
        if (learned(a) != learned(b)) return learned(a);
        if (a->list_rank != b->list_rank) return a->list_rank < b->list_rank;
        if (a->held != b->held) return a->held > b->held;
        if (a->uses != b->uses) return a->uses > b->uses;
        // Equally used blocks keep the order of their places, not of their addresses: those change with every buffer
        // the game takes in turns, and the start rule wants one place several pictures in a row.
        return a->param != b->param ? a->param < b->param : a->table < b->table;
    });
    dump_camera_inputs(order, depth_id);
    std::vector<const Block*> beyond; // read when the best-ranked ones hold no camera
    for (const size_t i : g_reach.Beyond(order.size(), kMaxBlocks, g.frame, [&](size_t i) {
             return na::camera::SearchReach::Address{order[i]->resource, order[i]->offset}; })) beyond.push_back(order[i]);
    const size_t ranked = g_reach.Ranked(order.size(), kMaxBlocks, g.frame);
    if (order.size() > kMaxBlocks) order.resize(kMaxBlocks);
    g_cd.blocks = order.size();
    std::vector<uint8_t> bytes(kMaxBlockRead);
    const auto read_block = [&](const Block* o, na::camera::Snapshot& s, bool recovering = false) {
        const uint32_t want = o->size < kMaxBlockRead ? o->size : kMaxBlockRead;
        const auto policy = recovering || g_camera_resources.count(o->resource)
            ? na::observe::BufferMapPolicy::Recover : na::observe::BufferMapPolicy::Observed;
        const uint32_t n = na::observe::ReadBuffer(o->resource, o->offset, bytes.data(), want, policy);
        if (n < 128) return false;
        ++g_cd.read;
        // An in-process read at submission time, inside the submitting call:
        // its scope is known (FindMatrices rejects snapshots without one).
        s.session = s.epoch = 1;
        s.submission = s.content_version = g.frame;
        s.resource = o->resource;
        s.base_offset = 0; // offsets are relative to the block
        s.complete = s.lifetime_valid = s.constants = true;
        s.sync = na::camera::Sync::AppSyncUnknown;
        s.bytes.assign(bytes.begin(), bytes.begin() + n);
        unwindow(s.bytes.data(), s.bytes.size());
        return true;
    };
    const uint32_t width = g.scene_w ? g.scene_w : g.w, height = g.scene_h ? g.scene_h : g.h;
    const bool viewport_pair = camera_setting() == 1 && vpj_mode() && !window_now() && !window_frame_now() && width && height;
    const bool rank = viewport_pair && na::settings::Get().referee_enabled.load(std::memory_order_relaxed);
    // 1. The learned slot: every block bound there this frame is a candidate (bounded).
    std::vector<CamPick> picks;
    for (const Block* o : order) {
        if (!learned(o) || picks.size() >= 8) break;
        na::camera::Snapshot s{};
        if (!read_block(o, s)) continue;
        CamPick c;
        if (!check_learned(s.bytes, &c.vp, &c.reversed)) continue;
        if (picks.empty() && take_live_camera(*o, s)) check_learned(s.bytes, &c.vp, &c.reversed);
        c.injected = holds_jittered(s.bytes, static_cast<size_t>(g.camera_offset));
        c.offset = g.camera_offset;
        c.inv_delta = g.camera_inv_delta;
        if (viewport_pair && !c.injected && !na::camera::scene::Fits(c.vp, width, height)) continue;
        c.score = continuity(c.vp, c.injected);
        c.block = o;
        if (is_interloper(c.vp)) { ++g.stats.camera_interloper_picks; continue; } // the main camera may be among the others
        picks.push_back(c);
    }
    // The learned place holds a lens alone: now and then, and at once where its own block shows a camera, the rest is searched.
    std::vector<CamPick> lenses; // stand in for the camera where nothing else is found
    const bool lens_only = !picks.empty() && std::all_of(picks.begin(), picks.end(), [&](const CamPick& c) {
        return g_lens.IsLens(c.vp, lens_place(*c.block, c.offset)); });
    bool look = !g_lens.Standing();
    if (lens_only) {
        look = g_lens.Look(g.frame);
        na::camera::Snapshot s{};
        na::camera::Candidate camera{};
        if (!look && read_block(picks.front().block, s))
            look = na::camera::FindPairedViewProjection(s.bytes, camera, [&](const na::camera::Candidate& c) {
                return !na::camera::LensAlone(c.matrix) && (!viewport_pair || na::camera::scene::Fits(c.matrix, width, height)); });
        if (look) lenses.swap(picks);
    } else if (!picks.empty()) {
        picks.erase(std::remove_if(picks.begin(), picks.end(), [&](const CamPick& c) {
            return g_lens.IsLens(c.vp, lens_place(*c.block, c.offset)); }), picks.end());
    } else if (!look) look = g_lens.Look(g.frame);
    // The camera's block may be bound somewhere else on this picture. Its address is then tried at the learned offset; one
    // that has not changed since the last picture may be that picture's block, and the search decides.
    if (picks.empty() && lenses.empty() && g.camera_offset >= 0 && g.camera_inv_delta != kDerivedInverse && !g_lens.Standing()) {
        const auto moved = [&](const std::vector<const Block*>& from) {
            for (const Block* o : from) {
                if (picks.size() >= na::camera::SearchReach::kRecent) break;
                if (learned(o) || !g_reach.Recent({o->resource, o->offset})) continue;
                na::camera::Snapshot s{};
                CamPick c;
                if (!read_block(o, s) || !check_learned(s.bytes, &c.vp, &c.reversed) || c.vp == g_last_found) continue;
                c.injected = holds_jittered(s.bytes, static_cast<size_t>(g.camera_offset));
                c.offset = g.camera_offset;
                c.inv_delta = g.camera_inv_delta;
                if (viewport_pair && !c.injected && !na::camera::scene::Fits(c.vp, width, height)) continue;
                if (!c.injected && !same_camera(c.vp)) continue; // only the camera going on; anything else is searched for
                c.score = continuity(c.vp, c.injected);
                c.block = o;
                if (!is_interloper(c.vp)) picks.push_back(c);
            }
        };
        moved(order);
        moved(beyond);
    }
    // Revisit the other offsets during a contest. An uncontested learned
    // camera keeps the existing fast path.
    const bool contest = rank && !picks.empty() && g_ballot.frame + 4 >= g.frame &&
                         (fold_frame_mode() != na::fold::Mode::Off || na::camera::scene::LookNow(g.frame, g_ballot.withhold)) &&
                         g_ballot.source == na::observe::LiveSelectionVersion() &&
                         (g_ballot.contested || g_ballot.withhold);
    std::vector<CamPick> fallback;
    if (contest) fallback.swap(picks);
    if (const CamPick* p = picks.empty() ? nullptr : best_pick(picks, rank, false, width, height)) {
        ++g.stats.camera_learned_hits;
        took_camera(*p, g.frame);
        *vp = p->vp;
        *reversed = p->reversed;
        g_injected = p->injected;
        return true;
    }
    g_full_scan_frame = g.frame;
    // 2. A full search; a few candidates are compared the same way before the slot is relearned.
    struct BlockNote { uint32_t param, size, uses, read; bool table; uint32_t vp, inv, proj, view; uint64_t resource,offset; };
    std::vector<BlockNote> notes;
    CamPick loose;               // a ViewProjection WITHOUT its inverse that continues the main camera
    bool have_loose = false;     // (accepted for this frame only; the slot is not relearned from it)
    std::vector<CamPick> lone;   // the ViewProjections without an inverse at the main camera's place, whatever their lens
    int lone_same = -1;          // ... and the first of them that has the camera's
    bool boot_seen = false;      // the first ViewProjection of the best-ranked block was judged this frame
    bool have_boot = false;      // ... and completed its streak: the first main camera
    CamPick boot;
    const auto scan_block = [&](const Block* o, bool recovering) {
        na::camera::Snapshot s{};
        const bool read_ok = read_block(o, s, recovering);
        const bool noted = !recovering && notes.size() < 12;
        if (noted) notes.push_back({o->param, o->size, o->uses, read_ok ? static_cast<uint32_t>(s.bytes.size()) : 0u, o->table, 0, 0, 0, 0,o->resource,o->offset});
        if (!read_ok) return;
        const auto scan = na::camera::FindMatrices(s);
        g_cd.cands += scan.candidates.size();
        for (const auto& c : scan.candidates) {
            if (noted) {
                BlockNote& bn = notes.back();
                if (c.kind == na::camera::Kind::ViewProjection) { ++bn.vp; if (c.has_inverse_pair) ++bn.inv; }
                else if (c.kind == na::camera::Kind::Projection) ++bn.proj;
                else ++bn.view;
            }
            if (c.kind == na::camera::Kind::ViewProjection) {
                ++g_cd.vp;
                if (viewport_pair && !na::camera::scene::Fits(c.matrix, width, height) &&
                    !holds_jittered(s.bytes, static_cast<size_t>(c.byte_offset))) continue;
            }
            if (!recovering && c.kind == na::camera::Kind::ViewProjection && !c.has_inverse_pair && !boot_seen && !g_jit_cam.valid && !is_interloper(c.matrix)) {
                boot_seen = true; // the best-ranked block's first camera-shaped matrix, once per frame
                if (boot_camera(o, c)) {
                    boot.vp = c.matrix; boot.reversed = c.reversed; boot.injected = holds_jittered(s.bytes, static_cast<size_t>(c.byte_offset));
                    boot.block = o; boot.offset = static_cast<int64_t>(c.byte_offset); boot.inv_delta = kDerivedInverse;
                    have_boot = true;
                }
            }
            if (!recovering && c.kind == na::camera::Kind::ViewProjection && !c.has_inverse_pair && g_jit_cam.valid) {
                // Why a lone matrix in the camera's direction was not taken: it has another lens (the log's other_lens).
                na::camera::VpGeometry seen{};
                if (na::camera::ContinuesButForLens(g_jit_cam.geo, c.matrix, &seen)) {
                    ++g.stats.camera_other_lens;
                    g.stats.camera_other_lens_sx = static_cast<float>(seen.sx); g.stats.camera_other_lens_sy = static_cast<float>(seen.sy);
                    g.stats.camera_lens_sx = static_cast<float>(g_jit_cam.geo.sx); g.stats.camera_lens_sy = static_cast<float>(g_jit_cam.geo.sy);
                }
            }
            const bool lone_same_here = !recovering && c.kind == na::camera::Kind::ViewProjection && !c.has_inverse_pair && lone_same < 0 && same_camera(c.matrix);
            if (!recovering && c.kind == na::camera::Kind::ViewProjection && !c.has_inverse_pair && g_jit_cam.valid &&
                (lone_same_here || (lone.size() < 24 && na::camera::ContinuesButForLens(g_jit_cam.geo, c.matrix))) && !is_interloper(c.matrix)) {
                CamPick k;
                k.vp = c.matrix;
                k.reversed = c.reversed;
                k.injected = holds_jittered(s.bytes, static_cast<size_t>(c.byte_offset));
                k.block = o;
                if (lone_same_here) lone_same = static_cast<int>(lone.size());
                lone.push_back(k);
            }
            if (c.kind != na::camera::Kind::ViewProjection || !c.has_inverse_pair) continue;
            if (is_interloper(c.matrix)) { ++g.stats.camera_interloper_picks; continue; } // never relearn the slot from it
            CamPick k;
            k.vp = c.matrix;
            k.reversed = c.reversed;
            k.block = o;
            k.offset = static_cast<int64_t>(c.byte_offset);
            k.inv_delta = static_cast<int64_t>(c.inverse_byte_offset) - static_cast<int64_t>(c.byte_offset);
            for (const auto& pc : scan.candidates)
                if (pc.kind == na::camera::Kind::Projection && pc.layout == c.layout && is_projection_of(pc.matrix, c.matrix)) {
                    k.proj_delta = static_cast<int64_t>(pc.byte_offset) - static_cast<int64_t>(c.byte_offset);
                    break;
                }
            k.injected = holds_jittered(s.bytes, static_cast<size_t>(c.byte_offset));
            k.score = continuity(k.vp, k.injected);
            if (g_lens.IsLens(k.vp, lens_place(*o, k.offset))) { // the camera may follow it in the same block
                if (lenses.size() < 4) lenses.push_back(k);
                continue;
            }
            picks.push_back(k);
            if (!rank || picks.size() >= 4) break;
        }
    };
    // A contest is held on the game's thread, picture after picture: the most used blocks have to do. Where the camera in use
    // stands refuted all of them are read for the first pictures of a turn.
    constexpr unsigned kContestBlocks = 16;
    const bool wide = g_ballot.withhold && g.frame % 64 < 8;
    unsigned contested = 0;
    for (size_t at = 0; at < ranked; ++at) {
        const Block* o = order[at];
        if (picks.size() >= 4 || (!look && lenses.size() >= 4) || (contest && !wide && contested >= kContestBlocks)) break;
        if (contest && !g_ballot.withhold) {
            const uint64_t slot = uint64_t(o->param) | (uint64_t(o->table) << 32);
            bool seen = false;
            for (unsigned i = 0; i < g_ballot.count; ++i)
                seen |= g_ballot.bindings[i].slot == slot && g_ballot.bindings[i].count == o->size;
            if (!seen) continue;
        }
        ++contested;
        scan_block(o, false);
    }
    if (look && picks.empty() && !have_boot && !contest) {
        boot_seen = true; // the start rule wants one place in a row: these change from picture to picture
        for (const Block* o : beyond) {
            if (picks.size() >= 4) break;
            scan_block(o, false);
        }
        if (picks.empty()) g_reach.Missed();
    }
    if (!lone.empty()) {
        // The first one with the camera's lens, or the camera through another one.
        std::vector<na::camera::ZoomFollower::View> views;
        for (const auto& k : lone) views.push_back(lens_view(k.vp, *k.block));
        const int zoomed = picks.empty() ? g_zoom.Follow(g_jit_cam.geo, main_is_relative(), views, lone_same, g.frame) : -1;
        const int pick = zoomed >= 0 ? zoomed : lone_same;
        if (pick >= 0) {
            loose = lone[static_cast<size_t>(pick)];
            have_loose = true;
        }
    }
    if (picks.empty() && !lenses.empty() && !(have_loose && !g_lens.Standing()) && g_lens.MayStandIn(g.frame)) picks.swap(lenses);
    if (contest && picks.empty()) {
        const auto* prior = best_pick(fallback, rank, true, width, height);
        took_camera(*prior, g.frame);
        *vp = prior->vp;
        *reversed = prior->reversed;
        g_injected = prior->injected;
        return true;
    }
    bool map_recovered = false;
    if (picks.empty() && lenses.empty() && !have_boot && !have_loose) {
        // An upload ring can be persistently mapped before Map observation is
        // ready. Retry the strongest bound ranges with a temporary CPU map.
        // Only an inverse pair can teach this path; normal picks keep priority.
        constexpr size_t kRecoveryBlocks = 32;
        for (size_t i = 0; i < (std::min)(order.size(), kRecoveryBlocks) && picks.size() < 4; ++i)
            scan_block(order[i], true);
        map_recovered = !picks.empty();
    }
    const CamPick* p = picks.empty() ? nullptr : best_pick(picks, rank, true, width, height);
    if (!p && have_boot) {
        // The first main camera, proven by persistence instead of an inverse pair. The slot is
        // learned from it so the next frames read it first; the tracker inverts it itself. The
        // streak is kept: a retry of this frame, or a lost next frame, resumes from it.
        ++g.stats.camera_bootstrapped;
        p = &boot;
    }
    if (!p && have_loose) {
        // The main camera's ViewProjection without an inverse beside it (a smaller per-view
        // block): the tracker inverts it itself; the inverse pair was only a validation, and
        // continuity with the last main camera validates it instead. The slot is left as learned.
        ++g.stats.camera_inverse_computed;
        if (lens_changed(g_jit_cam.geo, loose.vp)) ++g.stats.camera_zoom_followed;
        g_zoom.Took(held_draws(*loose.block));
        *vp = loose.vp;
        *reversed = loose.reversed;
        g_last_found = loose.vp;
        g_reach.Found(); // it is where this search looked: the next one looks there too
        g_injected = loose.injected; // VP-only blocks retain exact patched-sample provenance too
        return true;
    }
    if (!p) {
        // Why the camera was lost (diagnostics for frames like Sniper's steep views).
        if (!g_cd.read) ++g.stats.camera_lost_unread;
        else if (!g_cd.vp) ++g.stats.camera_lost_no_vp;
        else ++g.stats.camera_lost_no_inverse;
        if (g_cd.blocks >= kMaxBlocks) ++g.stats.camera_lost_capped;
        // What the frame held (the last loss only; the status log writes it).
        char* t = g.stats.camera_lost_evidence;
        size_t cap = sizeof g.stats.camera_lost_evidence;
        int n = std::snprintf(t, cap, "frame=%llu lists=%zu full=%zu binds=%zu blocks=%zu read=%zu vp=%zu cands=%zu learned{param=%lld table=%d off=%lld inv=%lld checked=%zu bounds=%zu shape=%zu inverse=%zu} main_cam=%d blocks[param/table size uses read vp/inv/proj/view resource@offset]:",
                              static_cast<unsigned long long>(g.frame), g_cd.lists, g_cd.full, g_cd.binds, g_cd.blocks, g_cd.read, g_cd.vp, g_cd.cands,
                              static_cast<long long>(g.camera_param), g.camera_table ? 1 : 0, static_cast<long long>(g.camera_offset),
                              static_cast<long long>(g.camera_inv_delta),g_cd.learned_seen,g_cd.learned_bounds,g_cd.learned_shape,g_cd.learned_inverse, g_jit_cam.valid ? 1 : 0);
        for (const auto& bn : notes) {
            if (n < 0 || static_cast<size_t>(n) >= cap) break;
            const int m = std::snprintf(t + n, cap - static_cast<size_t>(n), " %u/%d %u %u %u %u/%u/%u/%u %llu@%llu", bn.param, bn.table ? 1 : 0, bn.size, bn.uses, bn.read, bn.vp, bn.inv, bn.proj, bn.view,(unsigned long long)bn.resource,(unsigned long long)bn.offset);
            if (m < 0) break;
            n += m;
        }
        return false;
    }
    took_camera(*p, g.frame);
    g.camera_offset = p->offset;
    g.camera_inv_delta = p->inv_delta;
    g.camera_proj_delta = p->proj_delta;
    g.stats.camera_proj_delta = g.camera_proj_delta == INT64_MIN ? 0 : g.camera_proj_delta;
    g.stats.camera_inv_delta = g.camera_inv_delta;
    ++g.stats.camera_scans;
    g.camera_param = static_cast<int64_t>(p->block->param);
    g.camera_table = p->block->table;
    if (map_recovered && g_camera_resources.size() < 64 && g_camera_resources.insert(p->block->resource).second)
        na::eventlog::Emit("camera_map_recovery", "resource=%llu param=%u table=%u offset=%llu",
                           static_cast<unsigned long long>(p->block->resource), p->block->param,
                           p->block->table ? 1u : 0u, static_cast<unsigned long long>(p->offset));
    publish_camera_resources_locked();
    g.stats.camera_offset = static_cast<uint64_t>(p->offset);
    *vp = p->vp;
    *reversed = p->reversed;
    g_injected = p->injected;
    return true;
}
} // namespace

namespace dlaa12 {
// CPU cost of J1/window camera work on the game's submit thread.
void jitter_batch(ID3D12CommandList* const* lists, UINT count)
{
    LARGE_INTEGER a, b, f;
    QueryPerformanceCounter(&a);
    jitter_batch_impl(lists, count);
    QueryPerformanceCounter(&b);
    QueryPerformanceFrequency(&f);
    const uint64_t us = static_cast<uint64_t>((b.QuadPart - a.QuadPart) * 1000000 / f.QuadPart);
    g.stats.jitter_cpu_us += us;
    if (us > g.stats.jitter_cpu_max_us) g.stats.jitter_cpu_max_us = us;
}

// J1 coverage diagnostics: work drawn AFTER this frame's DLAA that still uses the
// jittered camera or the (jittered) scene depth gets the shake without DLAA
// resolving it (shimmer). Counted per list.
void count_post_dlaa(ID3D12CommandList* const* lists, UINT first, UINT count, na_object_id depth_id)
{
    const size_t lo = g.camera_offset >= 0 ? static_cast<size_t>(g.camera_offset) : 0;
    std::vector<uint8_t> bytes(64);
    for (UINT i = first; i < count; ++i) {
        if (!lists[i]) continue;
        if (depth_id && na::observe::ListReferences(lists[i], depth_id)) ++g.stats.post_depth_lists;
        if (g.camera_offset < 0) continue;
        for (const auto& b : na::observe::ListRootConstantBuffers(lists[i])) {
            const auto policy = g_camera_resources.count(b.resource) ? na::observe::BufferMapPolicy::Recover : na::observe::BufferMapPolicy::Observed;
            if (na::observe::ReadBuffer(b.resource, b.offset + lo, bytes.data(), 64, policy) != 64) continue;
            if (!std::memcmp(bytes.data(), g.jit.jvp[0], 64) || !std::memcmp(bytes.data(), g.jit.jvp[1], 64)) { ++g.stats.post_camera_lists; break; }
            if (g.jit.windowed && (!std::memcmp(bytes.data(), g.jit.wvp[0], 64) || !std::memcmp(bytes.data(), g.jit.wvp[1], 64))) {
                ++g.stats.post_camera_lists; ++g.stats.window_post_lists; break; // drawn on the full-size output with the corner camera
            }
        }
    }
}

// Considered on every translated DX11 game; a block qualifies by content only
// (no game or executable name). The pixel
// constants of the scene-producing list carry the current world pose; the
// VP-only slot on the list reading the scene can lag that pose by a frame.
na::wwii::SceneCameraReceipt wwii_scene_camera(ID3D12CommandList* list, uint64_t color,
                                              uint64_t depth, uint32_t writes)
{
    if (!writes || !na::observe::ListRendersTo(list, color, depth)) return {};
    if (camera_setting() == 0) return {}; // never look for one
    const auto binds = na::observe::ListRootConstantBuffers(list);
    std::map<std::pair<uint64_t, uint64_t>, Block> candidates;
    for (const auto& b : binds) {
        if (!b.table || b.param != 0 || (b.size != 1280 && b.size != 1536)) continue;
        auto& block = candidates[{b.resource, b.offset}];
        block.resource = b.resource; block.offset = b.offset; block.size = b.size;
        ++block.uses;
    }
    if (candidates.empty()) return {};
    std::vector<const Block*> order;
    order.reserve(candidates.size());
    for (const auto& candidate : candidates) order.push_back(&candidate.second);
    constexpr size_t max_reads = 16;
    const size_t reads = std::min(order.size(), max_reads);
    std::partial_sort(order.begin(), order.begin() + reads, order.end(),
        [](const Block* a, const Block* b) { return a->uses > b->uses; });
    std::vector<uint8_t> bytes(1024);
    for (size_t i = 0; i < reads; ++i) {
        const auto& block = *order[i];
        bytes.resize(1024);
        bytes.resize(na::observe::ReadBuffer(block.resource, block.offset, bytes.data(), 1024));
        na::wwii::SceneCamera camera;
        if (na::wwii::DecodeSceneCamera(bytes, block.size, g.scene_w, g.scene_h, camera))
            return {g.frame, color, depth, writes, camera};
    }
    return {};
}

// Once per native DLAA evaluation, before it is recorded (g.m held).
void smear_step()
{
    if (g_smear.requested.exchange(false) && !g_smear.running) {
        const auto frames = static_cast<uint32_t>(kSmearModeCount * kSmearBurst);
        if (na::capture::MakeDir(L"smear", g_smear.base, MAX_PATH, true, na::capture::EstimateCaptureBytes(frames))) {
            g_smear.running = true; g_smear.mode = 0; g_smear.evals = 0; g_smear.capturing = false;
            na::eventlog::Emit("smear_test", "start dir=%ls", g_smear.base);
        } else smear_status("Smear test: the captures folder could not be created.");
    }
    if (!g_smear.running) return;
    ++g_smear.evals;
    char st[200];
    const auto prev = na::capture::j2::GetStats();
    const bool writer_idle = prev.written + prev.discarded + prev.errors >= prev.recorded; // the last burst is on disk: 8 free slots
    if (!g_smear.capturing && g_smear.evals >= kSmearSettle && !na::capture::j2::Armed() && (writer_idle || g_smear.evals >= kSmearSettle + kSmearTimeout)) {
        wchar_t dir[MAX_PATH];
        swprintf_s(dir, L"%s\\%hs", g_smear.base, kSmearModes[g_smear.mode]);
        CreateDirectoryW(dir, nullptr);
        na::capture::j2::Request(static_cast<uint32_t>(kSmearBurst), dir);
        g_smear.capturing = true;
    } else if (g_smear.capturing && (!na::capture::j2::Armed() || g_smear.evals >= kSmearSettle + kSmearTimeout)) {
        const auto cs = na::capture::j2::GetStats();
        na::eventlog::Emit("smear_test", "mode=%s recorded=%u written=%u dropped_busy=%u evals=%llu", kSmearModes[g_smear.mode],
                           cs.recorded, cs.written, cs.dropped_busy, static_cast<unsigned long long>(g_smear.evals));
        ++g_smear.mode; g_smear.evals = 0; g_smear.capturing = false;
        if (g_smear.mode >= kSmearModeCount) {
            g_smear.running = false;
            na::eventlog::Emit("smear_test", "done dir=%ls", g_smear.base);
            smear_status("Smear test finished. Exit the game and run Results.");
            return;
        }
    }
    std::snprintf(st, sizeof st, "Smear test running: step %d of %d (%s). Keep the view still.", g_smear.mode + 1, kSmearModeCount,
                  kSmearModes[g_smear.mode] + 2);
    smear_status(st);
}

// The all-ones bias mask, created and cleared once per size in `l`; NPSR when it returns true.
bool smear_ones(ID3D12GraphicsCommandList* l, uint32_t rw, uint32_t rh)
{
    if (g_smear.ones_ready && g_smear.ones_w == rw && g_smear.ones_h == rh) return true;
    g_smear.ones.Reset(); g_smear.ones_ready = false;
    if (!g_smear.rtv) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1;
        if (FAILED(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_smear.rtv)))) return false;
    }
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = rw; rd.Height = rh; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R16_FLOAT; rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (FAILED(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                 IID_PPV_ARGS(&g_smear.ones))))
        return false;
    const auto h = g_smear.rtv->GetCPUDescriptorHandleForHeapStart();
    g.device->CreateRenderTargetView(g_smear.ones.Get(), nullptr, h);
    const float one[4] = {1.f, 1.f, 1.f, 1.f};
    l->ClearRenderTargetView(h, one, 0, nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {g_smear.ones.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    l->ResourceBarrier(1, &b);
    g_smear.ones_w = rw; g_smear.ones_h = rh; g_smear.ones_ready = true;
    return true;
}

// The scan, then the interloper rule: a known second camera is never the main camera (the frame
// then keeps the last main camera, no history reset); every chosen camera updates the rule.
// `judged` receives the committed rule updated by this camera; the caller commits it only when
// the frame enters history (with the tracker), so a failed attempt teaches it nothing.
bool find_camera(ID3D12CommandList* const* lists, UINT scene, na_object_id depth_id, na::camera::Matrix* vp, bool* reversed,
                 na::j2::InterloperFilter* judged)
{
    *judged = g.interlopers;
    if (camera_setting() == 0) return false; // never look for one: no block is read
    g_skipped_frame = UINT64_MAX;
    if (!find_camera_scan(lists, scene, depth_id, vp, reversed)) {
        // Only the second camera was there: a refusal like the one below, counted, because one that stays is the main camera.
        if (g_skipped_frame == g.frame) judged->Judge(g_skipped, g.frame);
        return false;
    }
    na::j2::CameraPose p;
    if (!pose_of(*vp, &p)) return true;
    const uint64_t learned_before = judged->Learned();
    const auto verdict = judged->Judge(p, g.frame);
    if (judged->Learned() != learned_before)
        na::eventlog::Emit("camera_interloper", "learned known=%u pos=%.4g,%.4g,%.4g fov=%.4g", judged->KnownCount(),
                           p.position[0], p.position[1], p.position[2], p.fov);
    if (verdict != na::j2::InterloperFilter::Verdict::Interloper) return true;
    ++g.stats.camera_interlopers;
    const uint64_t r = judged->Rejected();
    if (r == 1 || r % 256 == 0) // one line per 256: the menu flips several times a second
        na::eventlog::Emit("camera_interloper", "rejected n=%llu pos=%.4g,%.4g,%.4g fov=%.4g", static_cast<unsigned long long>(r),
                           p.position[0], p.position[1], p.position[2], p.fov);
    return false;
}

// Records the DLAA list for this frame. Returns false (nothing recorded worth
// submitting) when a precondition fails.
// inl: record INTO this game command list (inline insertion, during the game's
// recording) instead of J2's own list; *touched reports whether anything was
// recorded into it (the caller then restores the game's state).
// SE5 late-scene diagnostic. Records the first
// scene write after this frame's DLAA; note_late_frame logs it with what placed the DLAA.
void note_late_writer(ID3D12CommandList* list, uint64_t color, uint32_t skip_writes, uint32_t where, uint32_t writes)
{
    if (g.late_frame == g.frame) { g.late_writes += writes; return; }
    g.late_frame = g.frame; g.late_where = where; g.late_writes = writes; g.late_pso = 0; g.late_depth = false;
    std::vector<na::j2::ColorEvent> events;
    if (!list || !na::observe::ListColorEvents(list, color, events)) return;
    uint32_t seen = 0;
    for (const auto& e : events) {
        if (!e.write) continue;
        seen += e.repeat; if (seen <= skip_writes) continue;
        g.late_pso = e.producer; g.late_depth = e.with_depth; return;
    }
}
} // namespace dlaa12

void StartSmearTest() { g_smear.requested.store(true); }
bool SmearTestRunning() { std::lock_guard<std::mutex> lock(g.m); return g_smear.running || g_smear.requested.load(); }

void SmearTestStatus(char* text, size_t capacity)
{
    if (!text || !capacity) return;
    std::lock_guard<std::mutex> lock(g.m);
    std::snprintf(text, capacity, "%s", g_smear.requested.load() && !g_smear.running ? "Smear test starts with the next DLAA frame." : g_smear.status);
}

} // namespace na::j2
