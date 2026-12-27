// Watching DirectX 11 games: drawing the game's world at a smaller size (off in a normal install).
#include "host_dx12/native11/provider_parts.hpp"

namespace na::native11 {

namespace provider11 {
std::atomic<uint8_t> g_world_inputs{0};     // referee::WorldInputs for this frame
} // namespace provider11

namespace {
uint64_t WorldScope(uint64_t color, uint64_t depth) { return color * 0x9E3779B97F4A7C15ull ^ depth; }

// The level the books are open for is being left (another level, levels off, another world).
void LeaveWorldLevel(WorldRouteState& r, uint64_t frame)
{
    if (r.job_level) g_route_levels.Leave(r.job_level, WorldScope(r.job_color, r.job_depth), r.check, r.rehearsal, frame);
    r.job_level = 0; r.job_color = r.job_depth = r.job_proof = 0;
}

// VARIANT: world/visibility-checks-go-small
// The game is about to open a visibility check. Filling the
// small pictures from the full-size ones is raster work of our own, and inside the check it would be
// counted with the game's draws. So when the world's pictures are bound and the small ones are behind,
// they are filled here, before the count starts. A few times a frame at most: a frame that keeps putting
// the full-size pictures ahead between its checks is held at full size by the count of those returns.
constexpr uint32_t kCheckSeeds = 8;
} // namespace

namespace provider11 {
HRESULT STDMETHODCALLTYPE CreatePixelShader_d(ID3D11Device* dev, const void* code, SIZE_T size, ID3D11ClassLinkage* linkage, ID3D11PixelShader** out)
{
    HRESULT hr = E_FAIL;
    bool made = false;
    if (out && code && size && !linkage && !t_inside && na::dxbc::g_shade_on_surface.load(std::memory_order_relaxed) &&
        !(dev->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED)) {
        std::vector<uint8_t> on_surface;
        const na::dxbc::Centroid how = na::dxbc::CentroidInputs(code, size, &on_surface);
        if (how == na::dxbc::Centroid::Changed || how == na::dxbc::Centroid::ChangedPartly) {
            ComPtr<ID3D11PixelShader> shader;
            hr = g_create_ps(dev, on_surface.data(), on_surface.size(), nullptr, &shader);
            made = SUCCEEDED(hr) && shader && MsaaSource::Remember(shader.Get(), code, size);
            if (made) *out = shader.Detach();
            (made ? g_ps_on_surface : g_ps_on_surface_refused).fetch_add(1, std::memory_order_relaxed);
        } else if (how == na::dxbc::Centroid::Unchanged) g_ps_on_surface_same.fetch_add(1, std::memory_order_relaxed);
    }
    if (!made) hr = g_create_ps(dev, code, size, linkage, out);
    if (FAILED(hr) || !out || !*out || !code || !size || t_inside) return hr;
    // Only the world drawn small reads these facts. While it is switched off (world_small_offered=0) the game's
    // shaders are not read at all, so loading and mid-play shader creation carry none of this work; a shader
    // made while it was off counts every bound view when it is switched on later (ScanWorldInputs).
    if (!settings::Get().world_small_offered.load(std::memory_order_relaxed)) return hr;
    PsFacts facts;
    // The program itself is read first (it works on shaders whose description data was stripped); what the
    // description data says is added to it.
    na::dxbc::PixelInputs read;
    if (na::dxbc::ReadPixelInputs(code, size, read)) {
        facts.known = 1;
        facts.slots[0] = read.slots[0]; facts.slots[1] = read.slots[1];
        facts.position = read.position ? 1 : 0;
        facts.fetched[0] = read.fetched[0]; facts.fetched[1] = read.fetched[1];
        facts.sampled[0] = read.sampled[0]; facts.sampled[1] = read.sampled[1];
        facts.discards = read.discards ? 1 : 0;
    }
    ComPtr<ID3D11ShaderReflection> reflection;
    D3D11_SHADER_DESC d{};
    if (SUCCEEDED(D3DReflect(code, size, IID_PPV_ARGS(&reflection))) && SUCCEEDED(reflection->GetDesc(&d))) {
        for (UINT i = 0; i < d.BoundResources; ++i) {
            D3D11_SHADER_INPUT_BIND_DESC b{};
            if (FAILED(reflection->GetResourceBindingDesc(i, &b)) || b.Type != D3D_SIT_TEXTURE) continue;
            for (UINT k = 0; k < (std::max)(b.BindCount, 1u) && b.BindPoint + k < 128; ++k)
                facts.slots[(b.BindPoint + k) >> 6] |= uint64_t{1} << ((b.BindPoint + k) & 63);
        }
        for (UINT i = 0; i < d.InputParameters; ++i) {
            D3D11_SIGNATURE_PARAMETER_DESC p{};
            if (SUCCEEDED(reflection->GetInputParameterDesc(i, &p)) && p.SystemValueType == D3D_NAME_POSITION && (p.ReadWriteMask & 3))
                facts.position = 1;
        }
    }
    (facts.known ? g_ps_known : g_ps_unknown).fetch_add(1, std::memory_order_relaxed);
    (*out)->SetPrivateData(kPsFactsGuid, sizeof facts, &facts);
    return hr;
}

// The full-size pictures the bound pixel shader reads. Called inside our own work.
void ScanWorldInputs(ID3D11DeviceContext* c, Ctx* x, const Ctx::WorldJob& job)
{
    auto& use = x->world_inputs;
    // Only the first n slots are live. Scanning a new binding overwrites them.
    use.n = 0;
    use.shader = 0;
    use.own_depth = use.own_colour = false;
    use.refused_frame = ~uint64_t{0};
    use.scanned = true;
    ComPtr<ID3D11PixelShader> shader;
    c->PSGetShader(&shader, nullptr, nullptr);
    if (!shader) return;
    PsFacts facts;
    UINT size = sizeof facts;
    if (FAILED(shader->GetPrivateData(kPsFactsGuid, &size, &facts)) || size != sizeof facts) facts = {}; // made before our hook: every bound view counts
    use.shader = IncarnationOf(shader.Get());
    use.by_position = !facts.known || facts.position;
    ID3D11ShaderResourceView* views[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
    c->PSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, views);
    for (UINT i = 0; i < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; ++i) {
        auto* view = views[i];
        if (!view) continue;
        if (!facts.known || ((facts.slots[i >> 6] >> (i & 63)) & 1)) {
            ComPtr<ID3D11Resource> resource;
            view->GetResource(&resource);
            ComPtr<ID3D11Texture2D> texture;
            if (resource && SUCCEEDED(resource.As(&texture))) {
                D3D11_TEXTURE2D_DESC desc{};
                texture->GetDesc(&desc);
                // A picture of the frame has the screen's size, or a half or a quarter of it (shading and fog
                // are often drawn at those), and is drawn or copied into: art loaded once (immutable,
                // CPU-written, or mipped without being a target) only happens to have such a size.
                const UINT nw = job.raster.native_width, nh = job.raster.native_height;
                UINT part = 0;
                for (UINT k : {1u, 2u, 4u})
                    if ((desc.Width == nw / k || desc.Width == (nw + k - 1) / k) && (desc.Height == nh / k || desc.Height == (nh + k - 1) / k)) { part = k; break; }
                const bool target = (desc.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL)) != 0;
                const bool drawn = desc.Usage == D3D11_USAGE_DEFAULT && (target || (part == 1 && desc.MipLevels == 1));
                if (drawn && part) {
                    use.w[use.n] = (std::max)(1u, UINT((uint64_t(desc.Width) * job.width + nw / 2) / nw));
                    use.h[use.n] = (std::max)(1u, UINT((uint64_t(desc.Height) * job.height + nh / 2) / nh));
                    use.slot[use.n++] = uint8_t(i);
                    const Id id = IdOf(texture.Get());
                    if (id == job.color) use.own_colour = true;
                    if (id == job.depth) use.own_depth = true;
                }
            }
        }
        view->Release();
    }
}

Ctx::WorldJob::Attachment* FindWorldAttachment(Ctx::WorldJob& job, ID3D11RenderTargetView* view,
                                                Id resource, UINT slot, bool main_color)
{
    for (const auto& candidate : job.attachments)
        if (candidate->native.Get() == view)
            return candidate->prepared.load(std::memory_order_acquire) && candidate->ready ? candidate.get() : nullptr;
    // The game may stream material targets. Bound the private textures kept per scene/level.
    constexpr size_t kMaxAttachments = 2 * D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT;
    if (job.attachments.size() >= kMaxAttachments) {
        if (!job.reported_attachment_limit) {
            job.reported_attachment_limit = true;
            na::eventlog::Emit("native11_world_attachment", "prepared=0 why=scene attachment cache full");
        }
        return nullptr;
    }
    auto candidate = std::make_shared<Ctx::WorldJob::Attachment>();
    candidate->native = view;
    candidate->resource = resource;
    const UINT w = job.width, h = job.height, nw = job.raster.native_width, nh = job.raster.native_height;
    if (!background::Submit([candidate, w, h, nw, nh, slot, main_color] {
        OwnWorkScope own;
        const char* why = candidate->raster.Prepare(candidate->native.Get(), nw, nh, w, h);
        candidate->ready = !why;
        D3D11_RENDER_TARGET_VIEW_DESC rv{};
        candidate->native->GetDesc(&rv);
        ComPtr<ID3D11Resource> source;
        candidate->native->GetResource(&source);
        ComPtr<ID3D11Texture2D> texture;
        D3D11_TEXTURE2D_DESC td{};
        if (source && SUCCEEDED(source.As(&texture))) texture->GetDesc(&td);
        na::eventlog::Emit("native11_world_attachment",
            "variant=world/raster-multiple-targets slot=%u main_colour_bound=%d prepared=%d format=%u view=%u size=%ux%u mips=%u layers=%u samples=%u bind=0x%x misc=0x%x why=\"%s\"",
            slot, int(main_color), int(!why), unsigned(td.Format), unsigned(rv.Format), td.Width, td.Height,
            td.MipLevels, td.ArraySize, td.SampleDesc.Count, td.BindFlags, td.MiscFlags, why ? why : "");
        candidate->prepared.store(true, std::memory_order_release);
    })) return nullptr;
    job.attachments.push_back(std::move(candidate));
    return nullptr;
}

bool WorldHasUavs(ID3D11DeviceContext* c, Ctx& x)
{
    if (!x.world_uavs.has_value()) {
        ComPtr<ID3D11Device> device;
        c->GetDevice(&device);
        const UINT slots = device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_1
            ? D3D11_1_UAV_SLOT_COUNT : D3D11_PS_CS_UAV_REGISTER_COUNT;
        ID3D11UnorderedAccessView* views[D3D11_1_UAV_SLOT_COUNT]{};
        c->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, slots, views);
        x.world_uavs = false;
        for (UINT i = 0; i < slots; ++i) if (views[i]) {
            x.world_uavs = true;
            views[i]->Release();
        }
    }
    return *x.world_uavs;
}

void SeedWorldBeforeChecks(ID3D11DeviceContext* c, Ctx* x)
{
    if (!x || !x->world || x->deferred) return;
    auto& job = *x->world;
    if (x->rt0 != job.color && x->depth != job.depth) return; // the world's pictures are not the ones bound
    if (x->world_closed_frame == g_frame || x->world_given_up_frame == g_frame) return;
    if (x->world_dirty || x->world_frame == g_frame) return;  // the small pictures hold the frame so far
    if (!g_world_live.load(std::memory_order_relaxed)) return;
    if (job.refused.load(std::memory_order_acquire) || !job.ready.load(std::memory_order_acquire) ||
        job.level != g_world_level.load()) return;
    if (g_frame - job.last_receipt > 1 || !job.proof_current.load(std::memory_order_relaxed) ||
        g_sel_color.load() != job.color || g_sel_depth.load() != job.depth) return;
    if (x->check_seed_frame != g_frame) { x->check_seed_frame = g_frame; x->check_seeds = 0; }
    if (x->check_seeds >= kCheckSeeds) return;
    ++x->check_seeds;
    Inside own;
    const bool has_stencil = job.depth_format == DXGI_FORMAT_D24_UNORM_S8_UINT || job.depth_format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    if (x->pristine_color && x->pristine_depth && (!has_stencil || (x->clear_flags & D3D11_CLEAR_STENCIL))) {
        c->ClearRenderTargetView(job.raster.Target(), x->clear_rgba);
        c->ClearDepthStencilView(job.raster.DepthView(), x->clear_flags, x->clear_z, x->clear_s);
    } else job.raster.Seed(c);
    x->pristine_color = x->pristine_depth = false;
    x->world_frame = g_frame; // current, and nothing small drawn yet: the first small draw finds them filled
}

// The frame that just ended is entered in the books (was the world delivered small, and if not, WHY),
// and the coming frame is planned: counted only, drawn small, or drawn at full size for the Referee's
// comparison. Under g_mu, on the presenting thread.
void WorldRouteFrame(uint64_t ended)
{
    using State = WorldRouteStatus::State;
    auto& r = g_route;
    auto& st = r.status;
    const uint32_t asked = g_world_level.load();
    const auto outside = WorldHold(g_world_frame_hold.exchange(0, std::memory_order_relaxed));
    if (!asked) {
        if (st.state != State::Off) {
            na::eventlog::Emit("native11_world_route", "state=off small_frames=%llu comparison_frames=%llu held_frames=%llu looks=%u",
                (unsigned long long)st.small_frames, (unsigned long long)st.reference_frames, (unsigned long long)st.held_frames, r.check.Looks());
            LeaveWorldLevel(r, ended);
            referee_ledger::Judge(referee::Control::WorldRoute, false, 0, false, false);
            r = {};
        }
        g_world_live.store(false, std::memory_order_relaxed);
        g_world_reference.store(false, std::memory_order_relaxed);
        g_world_private.store(false, std::memory_order_relaxed);
        referee_ledger::Withdraw(referee::Control::WorldRoute, 0);
        return;
    }
    Ctx* owner = nullptr;
    for (auto& entry : g_ctx)
        if (entry.second->world && !entry.second->deferred) owner = entry.second.get();
    auto* job = owner ? owner->world.get() : nullptr;
    {   // The way of giving inputs that held up in an earlier launch of this game is looked at first (a hint).
        static const auto remembered = referee::memory::PreferredWorldInputs(false);
        if (remembered) r.check.Prefer(*remembered, true);
    }
    if (st.level != asked) {
        referee_ledger::Judge(referee::Control::WorldRoute, false, 0, false, false, false);
        referee_ledger::NewUserSetting(referee::Control::WorldRoute, 0);
        r.ledger_usable = r.ledger_looking = false;
    }
    // Another level, another world or another proven reader: counted and looked at afresh. What the level
    // being left learned about waiting is kept for the way back (referee::WorldLevels), so going through the
    // levels and back does not try a world that just failed again at once.
    if (st.level != asked || !r.asked_frame) { LeaveWorldLevel(r, ended); r.check.Reset(); r.rehearsal.Reset(); r.asked_frame = ended; r.last_small_frame = 0; r.live = false; st.level = asked; }
    if (job && (job->color != r.job_color || job->depth != r.job_depth || job->proof != r.job_proof || job->level != r.job_level)) {
        // The prepared resources can arrive a frame or more after the requested level changed.
        // They start their own qualification; a retired layout's cooldown cannot delay it.
        referee_ledger::Judge(referee::Control::WorldRoute, false, 0, false, false, false);
        referee_ledger::NewUserSetting(referee::Control::WorldRoute, 0);
        r.ledger_usable = r.ledger_looking = false;
        // An active route that lost its reader must requalify even if the old targets reappear.
        if (r.live) r.rehearsal.Frame(false);
        LeaveWorldLevel(r, ended);
        r.live = false;
        r.job_color = job->color; r.job_depth = job->depth; r.job_proof = job->proof; r.job_level = job->level;
        if (g_route_levels.Enter(job->level, WorldScope(job->color, job->depth), r.check, r.rehearsal, ended))
            na::eventlog::Emit("native11_world_levels", "level=%u resumed=1 failed=%d rest_frames=%u rested=%u clean_run_needed=%u why=\"this level was used before on the same world: its waiting times are kept, the picture is looked at afresh\"",
                job->level, r.check.Failed() ? 1 : 0, r.check.RestFrames(), r.check.Rested(), r.rehearsal.Needed());
    }
    WorldHold why = WorldHold::None;
    bool clean = false;
    Ctx::WorldTally tally{};
    // No world to draw small yet. With no reason given from outside, the picture has not been handed over at
    // all: after ten seconds that is said, not "preparing" for ever.
    if (!job) why = outside != WorldHold::None ? outside : ended - r.asked_frame < 600 ? WorldHold::Preparing : WorldHold::Reader;
    else {
        if (owner->tally_frame == ended) tally = owner->tally;
        WorldHold most = WorldHold::None;
        for (size_t i = 1; i < size_t(WorldHold::kCount); ++i)
            if (tally.held[i] && (most == WorldHold::None || tally.held[i] > tally.held[size_t(most)])) most = WorldHold(i);
        if (job->refused.load(std::memory_order_acquire)) why = job->missed_evaluations >= 3 ? WorldHold::Evaluator : WorldHold::PictureKind;
        else if (!job->ready.load(std::memory_order_acquire)) why = WorldHold::Preparing;
        else if (!(tally.went_small + tally.would))
            why = most != WorldHold::None ? most : owner->world_list_frame == ended ? WorldHold::RecordedLists : outside != WorldHold::None ? outside : WorldHold::NoWorldDraws;
        else if (tally.breaks > kWorldBreaks || tally.restores > kWorldRestores) why = most != WorldHold::None ? most : WorldHold::Interleaved;
        else if (job->last_receipt != ended) why = WorldHold::Reader;
        else clean = true;
        if (tally.last_query_draw) {
            job->query_free_frames = 0;
            // A shorter frame can put its entire post-query tail below last frame's cutoff.
            // No draws pass in that case, so the break counter alone can never move the cutoff back.
            const bool prefix_hid_tail = job->after_query_draw >= tally.world_draws &&
                                         tally.held[size_t(WorldHold::Interleaved)] && !tally.would && !tally.went_small;
            if ((tally.breaks > kWorldBreaks || tally.restores > kWorldRestores || prefix_hid_tail) &&
                tally.world_draws - tally.last_query_draw >= 8 && job->after_query_draw != tally.last_query_draw &&
                !r.check.Failed() && referee_ledger::BeginWorld(r.check, false)) {
                // VARIANT: world/after-visibility-queries
                job->after_query_draw = tally.last_query_draw;
                // The new span is covered by the comparison we just reserved.
                na::eventlog::Emit("native11_world_span", "frame=%llu native_prefix=%u trailing_draws=%u",
                    (unsigned long long)ended, job->after_query_draw, tally.world_draws - tally.last_query_draw);
            }
        } else if (job->after_query_draw && tally.world_draws && ++job->query_free_frames >= 8 &&
                   !r.check.Failed() && referee_ledger::BeginWorld(r.check, false)) {
            job->after_query_draw = job->query_free_frames = 0;
        }
        owner->world->corners.Trim(ended);
    }
    r.rehearsal.Frame(clean);
    // The frame that ended, for the Referee.
    const bool delivered = r.frame_small || r.frame_reference;
    r.check.Drawn(r.frame_small ? referee::WorldCheck::Frame::Small : referee::WorldCheck::Frame::Reference, delivered ? r.frame_tag : 0, r.frame_inputs);
    if (r.frame_small) {
        ++st.small_frames;
        r.last_small_frame = ended;
        // Inputs first encountered in the sampled candidate are covered by
        // that check. A later draw with a new signature will ask again.
        if (owner && r.frame_tag && r.check.Looking()) owner->world_inputs_new = false;
    }
    else if (r.frame_reference) { ++st.reference_frames; r.last_small_frame = ended; }
    else ++st.held_frames;
    r.frame_small = r.frame_reference = r.frame_inputs = r.unqualified_small = false;
    r.frame_tag = 0;
    if (r.check.Rest())
        na::eventlog::Emit("native11_world_check", "frame=%llu verdict=look-again-after-rest next_rest_frames=%u",
            (unsigned long long)ended, r.check.RestFrames());
    if (r.check.Failed()) why = r.check.Inconclusive() ? WorldHold::Uncompared : WorldHold::PictureCheck;
    if (referee_ledger::Expired(referee::Control::WorldRoute, 0)) {
        r.check.Reset();
        referee_ledger::Judge(referee::Control::WorldRoute, false, 0, false, false);
        na::eventlog::Emit("referee_inquiry", "path=native11 event=\"choice withdrawn\" why=\"the comparison expired; draw at native size\"");
    }
    r.live = job && r.rehearsal.Live() && !r.check.Failed();
    if (r.live) {
        // Nothing drawn small goes unjudged: the first small frame, a shader that reads a full-size picture met
        // for the first time, and a picture once let through because the view was moving.
        if (!r.check.Steady() && !r.check.Looking()) r.live = referee_ledger::BeginWorld(r.check, false);
        else if (r.check.Steady() && (owner->world_inputs_new || (r.check.Unjudged() && ended - r.steady_frame > 600))) {
            if (owner->world_inputs_new) {
                // A newly seen reader changes the recipe's scope, so both
                // its new evidence and the native-size fallback start here.
                r.check.Requalify();
                referee_ledger::Judge(referee::Control::WorldRoute, false, 0, false, false, false);
                referee_ledger::NewUserSetting(referee::Control::WorldRoute, 0);
                r.ledger_usable = r.ledger_looking = false;
                owner->world_inputs_new = false;
                r.live = referee_ledger::BeginWorld(r.check, false);
            } else referee_ledger::BeginWorld(r.check, false);
        }
    } else {
        referee_ledger::Withdraw(referee::Control::WorldRoute, 0);
    }
    g_world_live.store(r.live && r.check.Steady(), std::memory_order_relaxed);
    g_world_reference.store(r.live && r.check.Next() == referee::WorldCheck::Frame::Reference, std::memory_order_relaxed);
    // The comparison consumes GPU work as soon as the first scratch draw is
    // recorded. Reserve it here, even if an observed dependency later invalidates it.
    g_world_private.store(r.live && r.check.PrivateCandidate() && referee_ledger::MayLook(r.check.HasQualified()),
                          std::memory_order_relaxed);
    g_world_inputs.store(uint8_t(r.check.Inputs()), std::memory_order_relaxed);
    // What the menu and the log are told.
    const bool small_now = !r.check.Failed() && (delivered || (st.small_frames + st.reference_frames && ended - r.last_small_frame < 30));
    st.state = small_now ? (r.check.Looking() ? State::Checking : State::Small)
             : (why == WorldHold::Preparing || why == WorldHold::None || ended - r.asked_frame < 240) && !r.check.Failed() ? State::Preparing : State::Held;
    st.why = small_now ? WorldHold::None : why;
    st.small_draws = tally.went_small; st.held_draws = 0; st.breaks = tally.breaks;
    for (size_t i = 1; i < size_t(WorldHold::kCount); ++i) st.held_draws += tally.held[i];
    st.looks = r.check.Looks();
    st.inputs = referee::Name(r.check.Inputs());
    st.corner_fills = job ? job->corners.fills : 0;
    const bool usable = st.state == State::Small || st.state == State::Checking;
    const bool was_usable = r.logged_state == State::Small || r.logged_state == State::Checking;
    // The menu briefly preserves its status across interruptions. It is
    // not proof that the current layout is applying the previous recipe.
    const bool route_live = r.live && r.check.Steady();
    const bool route_trial = r.live && r.check.Looking();
    if (route_live != r.ledger_usable || route_trial != r.ledger_looking) {
        r.ledger_usable = route_live;
        r.ledger_looking = route_trial;
        na::referee_ledger::Judge(na::referee::Control::WorldRoute, false,
            route_live ? 1u + unsigned(r.check.Inputs()) : 0u, route_trial, false, !r.check.Coarse());
    }
    const auto elapsed = ended - r.logged_frame;
    if (usable != was_usable || elapsed >= 600 ||
        ((st.state != r.logged_state || st.why != r.logged_why) && (usable || elapsed >= 60))) {
        r.logged_state = st.state; r.logged_why = st.why; r.logged_frame = ended;
        char holds[160] = "";
        int at = 0;
        for (size_t i = 1; i < size_t(WorldHold::kCount) && at < int(sizeof holds) - 40; ++i)
            if (tally.held[i]) at += std::snprintf(holds + at, sizeof holds - at, " %s=%u", WorldHoldName(WorldHold(i)), unsigned(tally.held[i]));
        const char* input_why = tally.input_refusal;
        na::eventlog::Emit("native11_world_route",
            "state=%s level=%u why=\"%s\" frames{small=%llu comparison=%llu held=%llu} last_frame{small_draws=%u would_be_small=%u held_draws=%u breaks=%u brought_up_to_date=%u reads_full_size=%u corner_copies=%u}"
            " held_by{%s } rehearsal=%u/%u live=%d inputs=%s looks=%u corner_fills=%llu shaders{known=%llu unknown=%llu} target_changes=%u"
            " visibility_checks{opened=%u counted_small=%u small_and_full=%u spoiled_by_our_transfer=%u held_world_full_size=%u answers_scaled=%llu}%s%s",
            st.state == State::Small ? "small" : st.state == State::Checking ? "small(referee-looking)" : st.state == State::Preparing ? "preparing" : "held",
            asked, WorldHoldText(st.why), (unsigned long long)st.small_frames, (unsigned long long)st.reference_frames, (unsigned long long)st.held_frames,
            tally.went_small, tally.would, st.held_draws, tally.breaks, tally.restores, tally.inputs, tally.corners, holds, r.rehearsal.Clean(), r.rehearsal.Needed(), int(r.live),
            st.inputs, st.looks, (unsigned long long)st.corner_fills,
            (unsigned long long)g_ps_known.load(std::memory_order_relaxed), (unsigned long long)g_ps_unknown.load(std::memory_order_relaxed),
            tally.binds, tally.checks, tally.checks_small, tally.checks_mixed, tally.checks_spoiled, tally.checks_native,
            (unsigned long long)g_visibility_scaled.load(std::memory_order_relaxed),
            input_why ? " input_refused=" : "", input_why ? input_why : "");
    }
}

// The lighting/composition pass may read the auxiliary outputs after DLSS's
// normal insertion point. Judge the game's complete output in that case.
void ObserveVisibleWorld(IDXGISwapChain* swap, ID3D11DeviceContext* c, const std::shared_ptr<Ctx::WorldJob>& job)
{
    if (!job || job->attachments.empty()) return;
    Inside own;
    if (!job->visible_active) {
        if (job->visible_prepared.load(std::memory_order_acquire)) {
            if (!job->visible_ready) return;
            job->visible_active = true;
            g_route.check.Reset();
            g_route.rehearsal.Resume(g_route.rehearsal.Needed());
            g_route.frame_tag = 0;
        } else if (!job->visible_requested) {
            ComPtr<ID3D11Texture2D> screen;
            if (FAILED(swap->GetBuffer(0, IID_PPV_ARGS(&screen)))) return;
            D3D11_TEXTURE2D_DESC desc{};
            screen->GetDesc(&desc);
            if (desc.SampleDesc.Count != 1 || desc.ArraySize != 1 || desc.MipLevels != 1) {
                job->visible_prepared.store(true, std::memory_order_release);
                na::eventlog::Emit("native11_world_attachment_check", "visible=0 why=unsupported screen layout");
                return;
            }
            ComPtr<ID3D11Device> device;
            screen->GetDevice(&device);
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            desc.MiscFlags = desc.CPUAccessFlags = 0;
            desc.Usage = D3D11_USAGE_DEFAULT;
            job->visible_requested = background::Submit([job, device, desc] {
                OwnWorkScope worker;
                const bool ready = SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &job->visible_copy)) &&
                    SUCCEEDED(device->CreateRenderTargetView(job->visible_copy.Get(), nullptr, &job->visible_target)) &&
                    job->visible_probe.Prepare(device.Get(), job->visible_copy.Get(), desc.Format);
                job->visible_ready = ready;
                job->visible_prepared.store(true, std::memory_order_release);
                na::eventlog::Emit("native11_world_attachment_check", "visible=%d format=%u size=%ux%u",
                                   int(ready), unsigned(desc.Format), desc.Width, desc.Height);
            });
        }
        return;
    }
    const auto owner = g_ctx.find(c);
    if (g_route.check.PrivateCandidate() && job->private_composed == g_frame && owner != g_ctx.end() &&
        owner->second->world_private_invalid != g_frame) {
        const uint64_t tag = ++g_world_probe_seq;
        if (job->visible_probe.Note(c, tag))
            g_route.check.Drawn(referee::WorldCheck::Frame::Private, tag, g_route.frame_inputs);
    }
    if ((g_route.frame_small || g_route.frame_reference) && g_route.check.WantsSample() &&
        referee_ledger::MayLook(g_route.check.HasQualified())) {
        ComPtr<ID3D11Texture2D> screen;
        if (SUCCEEDED(swap->GetBuffer(0, IID_PPV_ARGS(&screen)))) {
            D3D11_TEXTURE2D_DESC current{}, expected{};
            screen->GetDesc(&current);
            job->visible_copy->GetDesc(&expected);
            if (current.Width == expected.Width && current.Height == expected.Height && current.Format == expected.Format &&
                current.SampleDesc.Count == 1 && current.ArraySize == 1 && current.MipLevels == 1) {
                c->CopyResource(job->visible_copy.Get(), screen.Get());
                const uint64_t tag = ++g_world_probe_seq;
                if (job->visible_probe.Note(c, tag)) g_route.frame_tag = tag;
            }
        }
    }
    ReadWorldProbe(c, job->visible_probe);
}
} // namespace provider11

bool PrepareWorldRaster(void* context, const SceneFrame& f, uint32_t level, uint32_t w, uint32_t h)
{
    if (f.world_level) return false; // already small
    const auto hold = [](WorldHold why) { g_world_frame_hold.store(uint8_t(why), std::memory_order_relaxed); return false; };
    if (!level || !w || !h) return hold(WorldHold::NoRenderSize);
    if (!f.screen_proof || !f.scaled_reader.target) return hold(WorldHold::Reader);
    std::lock_guard<ModelMutex> lock(g_mu);
    auto it = g_ctx.find(static_cast<ID3D11DeviceContext*>(context));
    if (it == g_ctx.end() || !g_swap || level != g_world_level.load()) return hold(WorldHold::Preparing);
    if (f.screen_proof != g_screen.Proof()) return hold(WorldHold::Reader);
    if (f.color.resource == g_backbuffer) return hold(WorldHold::OnScreen);
    if (!g_model.IsDisplayExtent(g_model.Current().color_info)) return hold(WorldHold::OtherSize);
    if (f.color.active_x || f.color.active_y || f.depth.active_x || f.depth.active_y ||
        f.color.width != f.color.active_w || f.color.height != f.color.active_h ||
        f.depth.width != f.color.width || f.depth.height != f.color.height || f.color.mip || f.depth.mip ||
        f.color.array_slice || f.depth.array_slice || w >= f.color.width || h >= f.color.height) return hold(WorldHold::PictureKind);
    auto& x = *it->second;
    auto job = x.world;
    if (job && job->level == level && job->proof == f.screen_proof &&
        job->color == f.color.resource && job->depth == f.depth.resource && job->width == w && job->height == h) {
        return !job->refused.load(std::memory_order_acquire);
    }
    ComPtr<ID3D11Resource> color = static_cast<ID3D11Resource*>(f.color.d3d11_resource);
    ComPtr<ID3D11Resource> depth = static_cast<ID3D11Resource*>(f.depth.d3d11_resource);
    job = std::make_shared<Ctx::WorldJob>();
    D3D11_TEXTURE2D_DESC color_desc{};
    static_cast<ID3D11Texture2D*>(color.Get())->GetDesc(&color_desc);
    // VARIANT: world/raster-uav-colour
    if (color_desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) {
        ComPtr<ID3D11Device> device;
        color->GetDevice(&device);
        job->uav_slots = device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_1 ? D3D11_1_UAV_SLOT_COUNT : D3D11_PS_CS_UAV_REGISTER_COUNT;
    }
    job->color = f.color.resource; job->depth = f.depth.resource;
    job->color_format = DXGI_FORMAT(f.color.view_format); job->depth_format = DXGI_FORMAT(f.depth.view_format);
    job->last_receipt = f.frame;
    job->proof = f.screen_proof; job->level = level; job->width = w; job->height = h;
    if (!background::Submit([job, color, depth] {
        OwnWorkScope own;
        ComPtr<ID3D11Device> device; color->GetDevice(&device);
        D3D11_RENDER_TARGET_VIEW_DESC cv{}; cv.Format = job->color_format; cv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        D3D11_DEPTH_STENCIL_VIEW_DESC dv{}; dv.Format = job->depth_format; dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11RenderTargetView> rtv; ComPtr<ID3D11DepthStencilView> dsv;
        const HRESULT colour_view = device->CreateRenderTargetView(color.Get(), &cv, &rtv);
        const HRESULT depth_view = SUCCEEDED(colour_view) ? device->CreateDepthStencilView(depth.Get(), &dv, &dsv) : E_FAIL;
        const bool pictures = SUCCEEDED(colour_view) && SUCCEEDED(depth_view) && job->raster.Prepare(rtv.Get(), dsv.Get(), job->width, job->height);
        // Without the Referee's eye nothing drawn small could be judged: no eye, no small world.
        const bool ok = pictures && job->probe.Prepare(device.Get(), job->raster.Color(), job->color_format);
        ComPtr<ID3D11Texture2D> native_color;
        if (ok && SUCCEEDED(color.As(&native_color))) {
            job->trial_color.Prepare(rtv.Get(), job->raster.native_width, job->raster.native_height,
                                     job->width, job->height, job->raster.Color());
            D3D11_TEXTURE2D_DESC post{};
            native_color->GetDesc(&post);
            post.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            post.MiscFlags = post.CPUAccessFlags = 0;
            post.Usage = D3D11_USAGE_DEFAULT;
            D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
            sv.Format = cv.Format;
            sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sv.Texture2D.MipLevels = 1;
            if (FAILED(device->CreateTexture2D(&post, nullptr, &job->private_post)) ||
                FAILED(device->CreateRenderTargetView(job->private_post.Get(), &cv, &job->private_post_target)) ||
                FAILED(device->CreateShaderResourceView(job->private_post.Get(), &sv, &job->private_post_view))) {
                job->private_post_target.Reset();
                job->private_post_view.Reset();
                job->private_post.Reset();
            }
        }
        job->ready.store(ok, std::memory_order_release);
        job->refused.store(!ok, std::memory_order_release);
        const char* why = ok ? "" : FAILED(colour_view) ? "a view of the game's colour picture could not be made" :
            FAILED(depth_view) ? "a view of the game's depth picture could not be made" :
            !pictures ? job->raster.Refusal() : "the Referee's reading copy could not be made";
        na::eventlog::Emit("native11_world_raster", "level=%u prepared=%d pictures=%d render=%ux%u why=\"%s\" asked{colour_view_format=%u depth_view_format=%u colour_view_hr=0x%08x depth_view_hr=0x%08x} %s variant=%s",
                           job->level, int(ok), int(pictures), job->width, job->height, why, unsigned(job->color_format), unsigned(job->depth_format),
                           unsigned(colour_view), unsigned(depth_view), job->raster.Description(), job->uav_slots ? "world/raster-uav-colour" : "plain");
    })) return hold(WorldHold::Preparing);
    FinishWorld(it->first, &x);
    x.world_inputs.scanned = false;
    x.world_inputs_seen.clear();
    x.world_inputs_new = false;
    x.world = std::move(job);
    x.pristine_color = x.pristine_depth = false;
    x.world_frame = x.world_small_frame = x.world_color_clear = x.world_depth_clear = ~uint64_t{0};
    return true;
}

void NoteWorldHold(WorldHold why) { g_world_frame_hold.store(uint8_t(why), std::memory_order_relaxed); }

const char* WorldHoldText(WorldHold why)
{
    switch (why) {
    case WorldHold::None: return "";
    case WorldHold::Preparing: return "the smaller pictures are being prepared and the game's draws are being counted";
    case WorldHold::HelperProgram: return "DLSS runs in the separate 64-bit helper program for this 32-bit game, which cannot take a smaller picture yet";
    case WorldHold::NoRenderSize: return "DLSS gave no render size for this level";
    case WorldHold::Reader: return "the draw that puts the game's 3D picture on screen has not been proven yet";
    case WorldHold::OnScreen: return "the game draws its 3D picture straight onto the screen, with no later step to hand the full-size picture to";
    case WorldHold::OtherSize: return "the game's 3D picture is not the size of the screen (the game is already scaling it itself)";
    case WorldHold::PictureKind: return "the game's 3D picture is of a kind that has no small twin (several samples per pixel, part of a larger picture, or an unusual depth format)";
    case WorldHold::NoWorldDraws: return "no draw into the game's 3D picture was seen on its main drawing context";
    case WorldHold::RecordedLists: return "the game records its 3D drawing on other threads and plays it back, which cannot be redirected yet";
    case WorldHold::SeveralTargets: return "the game's 3D draws use a render target or depth attachment without a compatible small picture";
    case WorldHold::Viewports: return "the game's 3D draws use several viewports at once";
    case WorldHold::Uavs: return "the game's 3D draws write through unordered-access views";
    case WorldHold::Predicated: return "the game's 3D draws are predicated on earlier visibility results";
    case WorldHold::FullSizeInput: return "a 3D draw reads a full-size picture that cannot be made small";
    case WorldHold::Interleaved: return "too many draws that must stay full size (visibility queries, other pictures) sit between the game's 3D draws";
    case WorldHold::PictureCheck: return "the Referee saw a wrong picture with every way of drawing this game's 3D picture small";
    case WorldHold::Uncompared: return "waiting for comparable pictures before drawing the 3D world small";
    case WorldHold::Evaluator: return "DLSS refused the smaller picture three times";
    case WorldHold::Shelved: return "drawing the 3D world small is switched off; the levels are shown by the shaders method";
    default: return "?";
    }
}

bool TaaRouteStatus(char* out, size_t n, bool* offered)
{
    na::taa::RouteStatus s;
    {
        std::lock_guard<std::mutex> l(g_taa_status_m);
        s = g_taa_status;
    }
    if (offered) *offered = s.offered;
    // Under the game's TAA, DLAA's picture is sharpened as always; in its place or over it, it is the game's history.
    return na::taa::RouteStatusText(out, n, s) && s.way >= na::taa::Way::Cover;
}

} // namespace na::native11
