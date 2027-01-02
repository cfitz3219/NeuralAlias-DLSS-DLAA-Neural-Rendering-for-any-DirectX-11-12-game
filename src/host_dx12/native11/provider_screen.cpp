// Watching DirectX 11 games: passes over the whole screen that read the scene or its depth.
#include "host_dx12/native11/provider_parts.hpp"

namespace na::native11 {

namespace provider11 {
CreatePixelShaderFn g_create_ps = nullptr;
std::atomic<uint64_t> g_ps_known{0}, g_ps_unknown{0};
std::atomic<uint64_t> g_ps_on_surface{0}, g_ps_on_surface_same{0}, g_ps_on_surface_refused{0};
} // namespace provider11

namespace provider11 {
ScreenCheck::Mark CheckScreenReader(ID3D11DeviceContext* c, Ctx* x)
{
    // While DLAA goes in or over the game's temporal pass, the hand-over is that pass's own (TaaBeforePass), and the
    // screen check neither fires nor learns from a pass whose result DLAA's picture stands in for.
    if (TaaHoldsHandover()) return {};
    if (!x || x->deferred || x->rt_count != 1 || !x->rt0 || (x->depth && x->depth_test) ||
        (x->screen_slots.none() && x->post.slots.none()) || x->vp_n != 1 ||
        !g_screen_enabled.load(std::memory_order_relaxed)) return {};

    std::unique_lock<ModelMutex> lock(g_mu);
    const auto& scene = g_model.Current();
    const auto draws = g_model.SceneDrawsThisFrame();
    ResourceInfo output{};
    if (!g_model.InfoOf(x->rt0, output) || output.samples != 1 || scene.color_info.samples != 1) return {};
    const bool native_output = g_model.IsDisplayExtent(output);
    const bool same_size_post = output.width == scene.color_info.width && output.height == scene.color_info.height;
    const bool scale_search = g_discover_scale.load(std::memory_order_relaxed);
    const bool scaled = scale_search && (g_model.IsDisplayExtent(scene.color_info) || g_model.IsReducedPicture(scene.color_info)) &&
        (native_output || same_size_post) &&
        !x->vp_x && !x->vp_y && x->vp_w == float(output.width) && x->vp_h == float(output.height);
    const bool inspect = scaled || scene.screen_region || g_screen.MayInspect();
    const Id lit = scene.screen_region ? 0 : g_lit.Predicted(g_model);
    const uint64_t lit_write = lit ? g_model.LitWrite(g_lit.Peer(lit), lit) : 0;
    const bool missed_ordinal = !scene.screen_region && !g_model.FiredThisFrame() && g_model.LearnedPointKind() == 1 &&
        !g_screen.Adaptive() && !g_screen.Verified(scene.color, scene.depth);
    if ((!inspect && !missed_ordinal && !lit_write) || !draws || !scene.valid() || scene.color != x->screen_color || x->rt0 == scene.color ||
        scene.color == g_backbuffer || !g_swap || x->raster_queries ||
        IdOf(g_color_ref.Get()) != scene.color || g_color_view.mip || g_color_view.slice) return {};
    // A compositor may draw the active picture into an alignment-padded target.
    // Qualify that reader by its on-screen pixels, with a bounded extent check.
    const auto close_extent = [](uint32_t a, uint32_t b) {
        return a && b && uint64_t((std::min)(a, b)) * 100 >= uint64_t((std::max)(a, b)) * 98;
    };
    const auto& source_size = scene.color_info;
    const bool direct_region = scene.screen_region && x->rt0 == g_backbuffer &&
        referee::PaddedLayouts(source_size.width, source_size.height, output.width, output.height) != 0;
    if (!scaled && !direct_region && (!close_extent(output.width, source_size.width) ||
                           !close_extent(output.height, source_size.height))) return {};
    const auto covers_picture = [](float viewport, uint32_t extent) {
        // Alignment padding can leave a few unused rows in a full-size texture.
        // The exact presented pixels still qualify the reader.
        return viewport <= float(extent) && viewport >= .98f * float(extent);
    };
    const bool full_view = !x->vp_x && !x->vp_y &&
        covers_picture(x->vp_w, output.width) && covers_picture(x->vp_h, output.height);
    const bool centered_view = direct_region && x->vp_w == float(source_size.width) &&
        x->vp_h == float(source_size.height) &&
        std::fabs(2.f * x->vp_x + x->vp_w - float(output.width)) <= 1.f &&
        std::fabs(2.f * x->vp_y + x->vp_h - float(output.height)) <= 1.f;
    if (!full_view && !centered_view) return {};

    Inside own;
    ComPtr<ID3D11Predicate> predicate;
    BOOL predicate_value = FALSE;
    c->GetPredication(&predicate, &predicate_value);
    if (predicate) return {};
    if (scaled) {
        ComPtr<ID3D11RasterizerState> raster;
        c->RSGetState(&raster);
        D3D11_RASTERIZER_DESC rs{};
        if (raster) raster->GetDesc(&rs);
        if (rs.ScissorEnable) {
            UINT count = 1;
            D3D11_RECT clip{};
            c->RSGetScissorRects(&count, &clip);
            if (!count || clip.left > 0 || clip.top > 0 ||
                clip.right < LONG(output.width) || clip.bottom < LONG(output.height)) return {};
        }
    }
    ComPtr<ID3D11PixelShader> shader;
    c->PSGetShader(&shader, nullptr, nullptr);
    if (!shader) return {};
    ComPtr<ID3D11RenderTargetView> target;
    if (x->world_bound.on) target = x->world_bound.high[0]; // the small pictures are bound in its place (world/targets-stay-bound)
    else c->OMGetRenderTargets(1, &target, nullptr);
    if (!target) return {};
    D3D11_RENDER_TARGET_VIEW_DESC target_view{};
    target->GetDesc(&target_view);
    if (target_view.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D || target_view.Texture2D.MipSlice) return {};
    ComPtr<ID3D11Resource> destination;
    target->GetResource(&destination);
    if (IdOf(destination.Get()) != x->rt0) return {};
    const bool follow_post = scaled && native_output && x->post.resource && x->post.frame == g_frame &&
        x->post.root_proof && x->post.root_proof == g_screen.Proof();
    for (UINT slot = 0; slot < x->screen_slots.size(); ++slot) {
        if (!x->screen_slots.test(slot) && !(follow_post && x->post.slots.test(slot))) continue;
        ComPtr<ID3D11ShaderResourceView> view;
        c->PSGetShaderResources(slot, 1, &view); // the runtime may have automatically unbound it
        if (!view) continue;
        const Id bound = ResourceOfView(view.Get());
        D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
        view->GetDesc(&desc);
        if (desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || desc.Texture2D.MostDetailedMip) continue;
        if (follow_post && bound == x->post.resource) {
            ComPtr<ID3D11Resource> source;
            view->GetResource(&source);
            if (IncarnationOf(source.Get()) != x->post.incarnation) continue;
            g_post_screen.SetScene(x->post.incarnation, x->post.root_proof);
            ScreenCheck::Reader end{IncarnationOf(destination.Get()), IncarnationOf(shader.Get()), slot, uint32_t(target_view.Format)};
            end.scaled = true;
            if (g_post_screen.Matches(end)) {
                g_post_screen.NoteDelivery(true, draws);
                static uint64_t reported = 0;
                if (reported != g_post_screen.Proof()) {
                    reported = g_post_screen.Proof();
                    na::eventlog::Emit("native11_scaled_compositor",
                        "frame=%llu upstream_proof=%llu proof=%llu input=%llu target=%llu extent=%ux%u shader=%llu ps_slot=%u",
                        (unsigned long long)g_frame, (unsigned long long)x->post.root_proof, (unsigned long long)reported,
                        (unsigned long long)x->post.incarnation, (unsigned long long)end.output, output.width, output.height,
                        (unsigned long long)end.shader, slot);
                }
            } else if (!g_screen.AwaitingSamples() && !g_lit.screen.AwaitingSamples()) {
                ComPtr<ID3D11Texture2D> texture;
                if (SUCCEEDED(source.As(&texture))) {
                    auto mark = g_post_screen.Begin(c, end, texture.Get(), desc.Format, g_frame, draws);
                    if (mark.source) return mark;
                }
            }
            continue;
        }
        if (bound != scene.color && bound != lit) continue;
        if (lit_write && bound == lit && !g_lit.Peer(x->rt0) && IdOf(g_depth_ref.Get()) == g_lit.depth &&
            g_color_view.format == static_cast<uint32_t>(desc.Format) &&
            x->vp_w == g_scene_vp_w && x->vp_h == g_scene_vp_h && !g_scene_vp_x && !g_scene_vp_y) {
            ComPtr<ID3D11Resource> source;
            view->GetResource(&source);
            ComPtr<ID3D11Texture2D> texture;
            if (FAILED(source.As(&texture))) continue;
            D3D11_TEXTURE2D_DESC td{};
            texture->GetDesc(&td);
            if (td.MipLevels != 1 || td.ArraySize != 1 || td.SampleDesc.Count != 1) continue;
            ScreenCheck::Reader reader{IncarnationOf(destination.Get()), IncarnationOf(shader.Get()), slot, uint32_t(target_view.Format),
                                       IncarnationOf(source.Get()), IncarnationOf(g_depth_ref.Get())};
            if (!g_lit.ObserveView(lit == g_lit.members[1], reader.color, reader.depth,
                    {UINT(x->vp_w), UINT(x->vp_h), UINT(desc.Format), g_depth_view.format, g_depth_view.mip, g_depth_view.slice}))
                continue;
            auto& probe = g_lit.screen;
            if (probe.Select(reader, true)) {
                const auto member = lit == g_lit.members[1];
                static unsigned logged_readers = 0;
                if (g_lit.proofs[member] != probe.Proof() && logged_readers < 32) {
                    ++logged_readers;
                    na::eventlog::Emit("native11_lit_role",
                        "frame=%llu draw_event=%llu proof=%llu source=%03x destination=%03x shader=%llu slot=%u",
                        (unsigned long long)g_frame, (unsigned long long)g_model.FrameEventCount(),
                        (unsigned long long)probe.Proof(), unsigned((lit >> 4) & 0xfff),
                        unsigned((x->rt0 >> 4) & 0xfff), (unsigned long long)reader.shader, reader.slot);
                }
                g_lit.proofs[member] = probe.Proof();
                g_lit.observed_member = lit;
                g_lit.observed_write = lit_write;
                g_lit.observed_proven = true;
                if (g_lit.steer && !g_model.FiredThisFrame()) {
                    g_model.MarkFired();
                    PainterFinish(c); // the Referee's question ends with the scene: its last pass is kept before the picture is taken
                    Fire(c, lock, Boundary::BeforeRead, false, source.Get(), SrvUse(view.Get()), probe.Proof());
                    StopViewportJitterAfterScene();
                    g_lit.observed_proven = g_frame_delivered;
                }
                if (g_lit.steer) return {};
            } else if (!g_screen.AwaitingSamples() && !g_post_screen.AwaitingSamples()) {
                auto mark = probe.Begin(c, reader, texture.Get(), desc.Format, g_frame, draws);
                if (mark.source) {
                    g_lit.observed_member = lit;
                    g_lit.observed_write = lit_write;
                    g_lit.observed_proven = false;
                    return mark;
                }
            }
        }
        if (bound != scene.color || (!inspect && !missed_ordinal) || (lit && g_lit.steer)) continue;
        g_screen.SetScene(scene.color, scene.depth);
        if (missed_ordinal) g_screen.NoteActualPixel(draws);
        if (!inspect) return {};
        ScreenCheck::Reader reader{IncarnationOf(destination.Get()), IncarnationOf(shader.Get()), slot, uint32_t(target_view.Format)};
        reader.scaled = scaled;
        const ScaledReaderFacts scaled_facts = scaled ?
            ScaledReaderFacts{reader.output, reader.shader, slot, output.width, output.height, native_output} : ScaledReaderFacts{};
        if (g_screen.Adaptive()) {
            reader.color = IncarnationOf(g_color_ref.Get());
            if (IdOf(g_depth_ref.Get()) != scene.depth) return {};
            reader.depth = IncarnationOf(g_depth_ref.Get());
            if (!g_screen.Learn(reader, output.width, output.height)) return {};
            if (!g_screen.Select(reader, !g_model.FiredThisFrame())) {
                ComPtr<ID3D11Texture2D> source;
                if (FAILED(g_color_ref.As(&source))) return {};
                if (!g_lit.screen.AwaitingSamples() && !g_post_screen.AwaitingSamples())
                    return g_screen.Begin(c, reader, source.Get(), DXGI_FORMAT(g_color_view.format), g_frame, draws);
                continue;
            }
        } else if (g_screen.Verified(scene.color, scene.depth)) {
            if (!g_screen.Matches(reader)) continue;
        } else {
            ComPtr<ID3D11Texture2D> source;
            if (FAILED(g_color_ref.As(&source))) return {};
            if (!g_lit.screen.AwaitingSamples() && !g_post_screen.AwaitingSamples())
                return g_screen.Begin(c, reader, source.Get(), DXGI_FORMAT(g_color_view.format), g_frame, draws);
            continue;
        }
        if (scaled && same_size_post && x->rt0 != g_backbuffer && g_screen.Proof()) {
            ComPtr<ID3D11Texture2D> intermediate;
            D3D11_TEXTURE2D_DESC image{};
            if (SUCCEEDED(destination.As(&intermediate))) intermediate->GetDesc(&image);
            if ((image.BindFlags & D3D11_BIND_SHADER_RESOURCE) && !(image.BindFlags & D3D11_BIND_UNORDERED_ACCESS) &&
                image.Usage == D3D11_USAGE_DEFAULT && !image.CPUAccessFlags && image.ArraySize == 1 && image.MipLevels == 1) {
                x->post = {};
                x->post.resource = x->rt0;
                x->post.incarnation = reader.output;
                x->post.root_proof = g_screen.Proof();
                x->post.frame = g_frame;
            }
        }
        if (g_model.FiredThisFrame()) return {};
        g_screen.NoteReaderHandsOver(g_model.DrawsThisFrame());
        g_model.MarkFired();
        PainterFinish(c); // the Referee's question ends with the scene: its last pass is kept before the picture is taken
        Fire(c, lock, Boundary::BeforeRead, true, nullptr, {}, 0, scaled_facts);
        StopViewportJitterAfterScene();
        return {};
    }
    return {};
}
} // namespace provider11

} // namespace na::native11
