// Included inside na::latency. Low Latency Frame Pacing for every DX11 and DX12 game on any
// graphics card: the game's next frame starts just in time for the card. The card-done time of each
// real frame comes from a fence: the DX11 proxy's copy, or our own fence signalled on the game's
// DX12 queue or DX11 context right before its Present. The final generation list has a fence of
// its own. Neither the game thread nor the presenter waits here.
namespace {
std::atomic<bool> pacer_allowed{true}, pacer_route{false}, driver_released{false};
std::atomic<const char*> card_kind_now{"none"}; // literal: which card-done clock the pacer reads
enum class CardSource : int { None, ProxyCopy, Queue12, Context11 };
std::atomic<CardSource> card_source{CardSource::None};
std::atomic<uint64_t> cancel_wait{0};
// The display the game is on, read by the card watcher's own thread (Windows can take milliseconds to
// answer) and used for the screen's limit with Frame Generation off.
struct DisplayNow {
    std::atomic<HWND> window{nullptr};
    std::atomic<float> hz{0.f}, max_hz{0.f};
    // Windows can report a lowered desktop rate while a game runs at the display's own (dynamic refresh), so
    // the hold starts from the display's highest rate. A game that keeps being stopped at the reported
    // rate with the card idle shows that the reported rate is the real one.
    std::atomic<bool> reported_is_real{false};
    float Limit() const { return reported_is_real.load() ? hz.load() : max_hz.load(); }
    std::atomic<bool> vrr{false}; // the driver reports variable refresh in use (NVIDIA only; false: treated as fixed)
} display_now;
bool ScreenSynced() {
    const int state = na::present::ScreenSyncState();
    return state == na::present::kScreenSyncActive || state == na::present::kScreenSyncGameVsync;
}
thread_local uint64_t local_frame = 0, direct_begin = 0;
struct PacerRecord {
    uint64_t id = 0, epoch = 0, began = 0, entry = 0, copy = 0, done = 0, first = 0, shown_at = 0;
    uint64_t admission = 0, last_call = 0;
    float shortest = 0, longest = 0;
    unsigned last_index = 0;
    unsigned width = 0, height = 0;
    bool generated = false, returned = false;
    referee::PacerFeedback f;
    bool Matches(Submission shot) const {
        return id && id == shot.frame && epoch == shot.generation;
    }
};
struct Pacing {
    std::mutex lock;
    std::array<PacerRecord, 16> ring{};
    RecentDelay::Settings setup;
    unsigned fg_mode = 0, target = 0, observed_groups = 0;
    uint64_t start = 0, returned = 0, consumed = 0, last = 0;
    uint64_t accepted = 0, missed = 0, decisions = 0, waits = 0, stamps = 0;
    float applied = 0, queue = 0, requested = 0;
    float delay_ms = 0; // frame start to the card finishing it, recent average (any card, our own clock)
    bool enabled = false;
    bool menu = false;       // our menu was open at the last Present
    float usual_wait = 0;    // the wait, averaged over about a second
    unsigned pinned = 0; // frames in a row stopped at the reported refresh rate with the card idle
    PacerRule ordinary;
    referee::FramePacer fg;
    referee::PacerFeedback latest{};
    PacerRecord& At(uint64_t id) { return ring[id % ring.size()]; }
    void Release(const char* why) {
        ++cancel_wait;
        consumed = last;
        fg.Release(why);
        observed_groups = 0;
        requested = 0;
    }
    void Reset(const char* why) {
        Release(why);
        ring = {};
        start = returned = last = consumed = 0;
        applied = queue = 0;
        ordinary.Reset();
        pinned = 0;
        display_now.reported_is_real.store(false);
        enabled = false;
    }
} pace;

float Elapsed(uint64_t end, uint64_t begin) {
    return begin && end > begin ? float(end - begin) * .001f : 0.f;
}
struct PendingCard {
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    Microsoft::WRL::ComPtr<ID3D11Fence> fence11; // a native DX11 game without the proxy
    uint64_t value = 0, id = 0, epoch = 0;
    bool generation = false;
    uint64_t Completed() const { return fence ? fence->GetCompletedValue() : fence11 ? fence11->GetCompletedValue() : UINT64_MAX; }
    HRESULT Notify(HANDLE event) const {
        return fence ? fence->SetEventOnCompletion(value, event) : fence11 ? fence11->SetEventOnCompletion(value, event) : E_FAIL;
    }
};
struct CardClock {
    std::mutex lock;
    std::condition_variable cv;
    HANDLE thread = nullptr;
    bool stop = false;
    std::deque<PendingCard> jobs;
    std::atomic<uint64_t> lost{0};
};
// No thread destructor under the loader lock. Shutdown joins before unloading.
CardClock& Clock() { static CardClock* clock = new CardClock; return *clock; }
void ReadDisplay() {
    const HWND window = display_now.window.load();
    if (!window) return;
    const na::native_present::NativeScope native; // our own question, never the size told to the game
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof mi;
    const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
    DEVMODEW now{};
    now.dmSize = sizeof now;
    if (!monitor || !GetMonitorInfoW(monitor, &mi) || !EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &now)) return;
    static HMONITOR known = nullptr;
    static DWORD width = 0, height = 0;
    if (known != monitor || width != now.dmPelsWidth || height != now.dmPelsHeight || !display_now.max_hz.load()) {
        DWORD best = now.dmDisplayFrequency;
        DEVMODEW m{};
        m.dmSize = sizeof m;
        for (DWORD i = 0; EnumDisplaySettingsW(mi.szDevice, i, &m); ++i)
            if (m.dmPelsWidth == now.dmPelsWidth && m.dmPelsHeight == now.dmPelsHeight &&
                m.dmDisplayFrequency > best && m.dmDisplayFrequency < 1000) best = m.dmDisplayFrequency;
        known = monitor; width = now.dmPelsWidth; height = now.dmPelsHeight;
        display_now.max_hz.store(float(best));
    }
    display_now.hz.store(float(now.dmDisplayFrequency));
}
DWORD WINAPI CardWatcher(void*) {
    auto& w = Clock();
    HANDLE event = nullptr;
    // A busy game must not delay the moment a finished frame is noted: that would read as a longer line.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    ULONGLONG display_read = 0;
    for (;;) {
        PendingCard p;
        {
            std::unique_lock lock(w.lock);
            w.cv.wait(lock, [&] { return w.stop || !w.jobs.empty(); });
            if (w.stop) break;
            p = std::move(w.jobs.front());
            w.jobs.pop_front();
        }
        struct Display { ULONGLONG& at; ~Display() { // after the stamp, never before it
            const auto now = GetTickCount64();
            if (!at || now - at >= 5000) { at = now; ReadDisplay(); }
        } } display{display_read};
        if (p.Completed() < p.value) {
            if (!event) event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!event || FAILED(p.Notify(event)) ||
                WaitForSingleObject(event, 500) != WAIT_OBJECT_0) {
                ++w.lost;
                if (event) CloseHandle(event);
                event = nullptr; // do not reuse a late signal
                continue;
            }
        }
        const uint64_t stamp = NowUs();
        const auto value = p.Completed();
        if (value == UINT64_MAX || value < p.value) { ++w.lost; continue; }
        std::lock_guard lock(pace.lock);
        auto& r = pace.At(p.id);
        if (r.id != p.id || r.epoch != p.epoch) continue;
        (p.generation ? r.done : r.copy) = stamp;
        if (!p.generation) {
            ++pace.stamps;
            const float ms = Elapsed(stamp, r.began);
            if (ms > 0 && ms < 1000.f) pace.delay_ms = pace.delay_ms > 0 ? pace.delay_ms + (ms - pace.delay_ms) * .05f : ms;
        }
    }
    if (event) CloseHandle(event);
    return 0;
}
void WatchCard(ID3D12Fence* fence, ID3D11Fence* fence11, uint64_t value, uint64_t id, uint64_t epoch, bool generation) {
    if ((!fence && !fence11) || !value || value == UINT64_MAX || !id) return;
    auto& w = Clock();
    std::lock_guard lock(w.lock);
    if (w.stop) return;
    if (!w.thread) w.thread = CreateThread(nullptr, 0, CardWatcher, nullptr, 0, nullptr);
    if (!w.thread || w.jobs.size() >= 32) { ++w.lost; return; }
    w.jobs.push_back({fence, fence11, value, id, epoch, generation});
    w.cv.notify_one();
}
// One switch on every card: Off (0) or On (1). A Boost (2) saved by an older build reads as On.
int SelectedMode() {
    const int mode = settings::Get().reflex_mode.load();
    return mode > 0 ? 1 : mode;
}
bool CanPace() {
    return UsesFramePacer() && driver_released.load() && SelectedMode() == 1;
}
void PacerBegin(Submission& shot, HWND window, uint64_t entry) {
    if (!pacer_route.load()) return;
    const bool focused = shot.frame && window && GetForegroundWindow() == window;
    const auto& st = settings::Get();
    // Our menu is drawn over the running game: the line in front of the card is the same with it open, so the
    // wait stays on. Only Frame Generation's own pacer rests there. Menu frames never enter the comparison.
    const bool gameplay = focused && (!shot.menu || !st.fg_enabled.load());
    if (gameplay && !shot.menu && shot.mode == 0 && driver_released.load()) shot.pacer = PacerSample::ManualOff;
    const bool play = gameplay && shot.mode == 1 && CanPace();
    const auto setup = ReadingSettings(shot.mode);
    const unsigned mode = st.fg_mode.load(), target = st.fg_target_fps.load();
    std::lock_guard lock(pace.lock);
    const bool menu_closed = pace.menu && !shot.menu; // the settings may have changed: measure Off and On afresh
    pace.menu = shot.menu;
    if (pace.enabled && (!play || menu_closed || !(pace.setup == setup) || pace.last + 1 != shot.frame ||
                         pace.fg_mode != mode || pace.target != target || Elapsed(entry, pace.start) > 100.f))
        pace.Reset(play ? "workload_changed" : "paused");
    if (!play) return;
    pace.enabled = true;
    pace.setup = setup;
    pace.fg_mode = mode;
    pace.target = target;
    local_frame = pace.last = shot.frame;
    auto& r = pace.At(shot.frame);
    r = {};
    r.id = shot.frame;
    r.epoch = shot.generation;
    r.began = pace.start; // the wake that started this frame (0 on the first one)
    r.entry = entry;
    r.generated = st.fg_enabled.load() != 0;
    r.f.game_ms = Elapsed(entry, pace.start);
    r.f.applied_ms = pace.applied;
    // The preceding decision ran before this frame started. Label the
    // frame here so a later poll, Home or worker handoff cannot relabel it.
    // If safety checks continue to withhold a wait, report an On
    // interval with no wait applied rather than an endless warm-up.
    if (shot.menu) return;
    const bool probing = r.generated ? pace.fg.samples <= 8 && pace.observed_groups < 24 :
                                       pace.ordinary.Measuring();
    if (r.f.applied_ms > .05f) shot.pacer = PacerSample::Running;
    else if (!probing) shot.pacer = PacerSample::NoWait;
    else if (r.f.applied_ms == 0 && (r.generated || pace.ordinary.n >= PacerRule::kSettleFrames))
        shot.pacer = PacerSample::Probe;
}
void PacerMark(Submission shot, unsigned index, bool end, HRESULT result, bool worker) {
    if (!pacer_route.load() || shot.mode != 1) return;
    const auto now = NowUs();
    if (!worker && !end) { direct_begin = now; return; }
    if (worker && end) return;
    std::lock_guard lock(pace.lock);
    auto& r = pace.At(shot.frame);
    if (!r.Matches(shot)) return;
    if (worker) {
        if (index && !r.first) r.first = now;
        const unsigned position = index ? index : r.f.expected + 1;
        // Compare actual hand-off times, including real -> generated across groups.
        const auto& prev = pace.At(r.id - 1);
        const uint64_t last = r.last_call ? r.last_call :
            (prev.id == r.id - 1 && prev.admission == r.admission && prev.f.expected == r.f.expected ? prev.last_call : 0);
        if (last) {
            // Only judge the spacing of actual handoffs. A deliberately
            // replaced intermediate occupies a logical slot, not a late one.
            const unsigned slots = position > r.last_index ? position - r.last_index : 1;
            const auto gap = Elapsed(now, last) / float(slots);
            if (!r.shortest || gap < r.shortest) r.shortest = gap;
            if (gap > r.longest) r.longest = gap;
        }
        r.last_call = now;
        r.last_index = position;
    }
    else if (result == S_OK) r.f.blocked_ms += Elapsed(now, direct_begin);
    else pace.Reset("present_failed");
}
// Consume each receipt at most once. A late worker cannot authorize a wait
// across a HUD hold, a cut, a size change or a different actual multiplier.
float Decide(PacerRecord& r, uint64_t now) {
    r.f.producer_ms = Elapsed(now, pace.returned);
    pace.returned = now;
    if (!r.generated) {
        PacerInput in;
        in.interval_ms = r.f.producer_ms;
        // The whole of the frame's own work, ours inside Present included: from its start to the end of its
        // Present, without the time it was held there. Leaving ours out makes every wait too long by it.
        in.work_ms = (std::max)(0.f, Elapsed(now, r.began) - r.f.blocked_ms);
        in.stuck_ms = r.f.blocked_ms;
        const float hz = display_now.hz.load(), top = display_now.max_hz.load();
        if (hz > 1.f && ScreenSynced()) {
            // Windows may report a lowered desktop rate while the game runs at the display's own.
            in.screen_ms = 1000.f / hz;
            if (top > hz && pace.ordinary.interval > 0 && pace.ordinary.interval < in.screen_ms * .97f) in.screen_ms = 1000.f / top;
        }
        for (auto id = (std::max)(pace.consumed + 1, r.id > 12 ? r.id - 12 : 1ull); id <= r.id; ++id) {
            const auto& cur = pace.At(id);
            const auto& prev = pace.At(id - 1);
            if (cur.id != id || !cur.copy) continue;
            pace.consumed = id;
            if (prev.id != id - 1 || !prev.copy) continue;
            pace.queue = Elapsed(prev.copy, cur.entry);
            if (pace.queue > 0) in.card_ms = Elapsed(cur.copy, prev.copy);
        }
        if (!in.interval_ms || !in.work_ms || r.id > pace.consumed + 12) return 0; // no word from the card: no wait
        in.queue_ms = pace.queue;
        const float wait = pace.ordinary.Next(in);
        const bool at_reported = hz > 1.f && top > hz * 1.05f && pace.ordinary.since_card > PacerRule::kLineFrames &&
                                 pace.ordinary.interval > 970.f / hz && pace.ordinary.interval < 1030.f / hz;
        pace.pinned = at_reported ? pace.pinned + 1 : 0;
        if (pace.pinned >= 90) display_now.reported_is_real.store(true); // kept until the next Reset
        return wait;
    }
    if (r.f.missed) return 0; // worker already withdrew this ticket
    if (!r.f.expected || !r.returned) {
        pace.Release("generation_paused");
        return 0;
    }
    if (r.id > pace.consumed + 4) {
        pace.Release("stale_feedback");
        return 0;
    }
    for (uint64_t id = pace.consumed + 1; id <= r.id; ++id) {
        const auto& cur = pace.At(id);
        if (cur.id != id || !cur.done || !cur.copy || !cur.shown_at) break;
        pace.consumed = id;
        const auto& prev = pace.At(id - 1);
        if (!prev.id || prev.id != id - 1 || !prev.done || !prev.shown_at ||
            cur.admission != prev.admission || cur.f.expected != prev.f.expected ||
            cur.width != prev.width || cur.height != prev.height) {
            pace.fg.Release("new_group");
            continue;
        }
        // An interval straddling a miss cannot establish cadence. Keep
        // earlier measurements and wait for a clean pair of receipts.
        if (prev.f.missed) {
            pace.fg.Skip("waiting_for_clean_pair");
            continue;
        }
        auto f = cur.f;
        f.output_ms = Elapsed(cur.shown_at, prev.shown_at);
        f.queue_ms = Elapsed(prev.done, cur.entry);
        f.generation_ms = Elapsed(cur.done, cur.copy);
        f.card_ms = Elapsed(cur.done, prev.done);
        f.ready_lead_ms = Elapsed(cur.first, cur.done);
        pace.latest = f;
        ++pace.decisions;
        pace.fg.Next(f);
    }
    // If the game slowed down before matching feedback arrived, do not spend
    // any part of this frame's remaining slot on a previously earned wait.
    if (pace.fg.wait > 0 && (r.f.producer_ms > pace.fg.baseline + .5f * pace.latest.slot_ms ||
                            r.f.game_ms + pace.fg.wait > pace.fg.baseline)) {
        return pace.fg.Skip("current_frame_slow");
    }
    return pace.fg.wait;
}

void PacerWait(uint64_t frame, uint64_t before) {
    if (!local_frame || local_frame != frame || !CanPace()) return;
    local_frame = 0;
    const uint64_t ticket = cancel_wait.load();
    float ms = 0;
    {
        std::lock_guard lock(pace.lock);
        auto& r = pace.At(frame);
        if (r.id != frame || r.epoch != timing_generation.load() || pace.last != frame) return;
        if (r.generated != (settings::Get().fg_enabled.load() != 0)) { pace.Reset("fg_changed"); return; }
        pace.requested = ms = Decide(r, before);
    }
    // Driver Off and the DX11 proxy can still block. Spend only what remains
    // of the one before-input budget. A worker veto revokes the ticket.
    const uint64_t start = NowUs();
    const uint64_t until = before + uint64_t(ms * 1000.f);
    if (until > start + 50) {
        struct Timer {
            HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            ~Timer() { if (h) CloseHandle(h); }
        };
        thread_local Timer timer;
        while (ticket == cancel_wait.load() && CanPace()) {
            const auto now = NowUs();
            if (now >= until) break;
            const auto left = until - now;
            if (timer.h && left > 550) {
                LARGE_INTEGER due{};
                due.QuadPart = -LONGLONG((left - 300) * 10);
                if (SetWaitableTimerEx(timer.h, &due, 0, nullptr, nullptr, nullptr, 0)) {
                    WaitForSingleObject(timer.h, DWORD(left / 1000 + 2));
                    continue;
                }
            }
            if (!timer.h && left > 2000) Sleep(1);
            else YieldProcessor();
        }
    }
    const auto wake = NowUs();
    std::lock_guard lock(pace.lock);
    if (pace.last == frame) {
        pace.start = wake;
        pace.applied = ms > 0 ? Elapsed(wake, start) : 0.f;
        pace.usual_wait += (pace.applied - pace.usual_wait) / 64.f;
        if (pace.applied > .05f) ++pace.waits;
    }
}
} // namespace

void SetPacerAllowed(bool allowed) { pacer_allowed.store(allowed); }
bool UsesFramePacer() {
    return pacer_route.load() && !external_owner.load() && !tlou1::TimingAttached();
}
float AppliedFrameGenWait() {
    if (!local_frame || !pacer_route.load()) return 0;
    std::lock_guard lock(pace.lock);
    const auto& r = pace.At(local_frame);
    return r.generated && r.id == local_frame ? r.f.applied_ms : 0;
}
namespace {
// Our own card-done clock where no proxy copy exists. One fence per device, signalled once per real
// frame on the game's own queue (DX12) or immediate context (DX11) right before its Present, so it
// completes when the card has finished the game's frame. Works on any vendor's card.
struct OwnFence12 {
    std::mutex lock;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    uint64_t value = 0;
} own12;
struct OwnFence11 {
    std::mutex lock;
    Microsoft::WRL::ComPtr<ID3D11Device5> device;
    Microsoft::WRL::ComPtr<ID3D11Fence> fence;
    uint64_t value = 0;
} own11;
thread_local uint64_t t_stamped_frame = 0;
bool CanStamp11(IUnknown* device) {
    Microsoft::WRL::ComPtr<ID3D11Device5> d5;
    return device && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&d5))) && d5;
}
void StampQueue12(ID3D12CommandQueue* queue) {
    if (!queue || !local_frame || t_present_depth != 1 || t_stamped_frame == local_frame) return;
    t_stamped_frame = local_frame;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || !device) return;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    uint64_t value = 0;
    {
        std::lock_guard lock(own12.lock);
        if (own12.device != device) {
            own12.fence.Reset(); own12.value = 0; own12.device = device;
            if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&own12.fence)))) own12.fence.Reset();
        }
        if (!own12.fence || FAILED(queue->Signal(own12.fence.Get(), own12.value + 1))) return;
        fence = own12.fence; value = ++own12.value;
    }
    WatchCard(fence.Get(), nullptr, value, local_frame, timing_generation.load(), false);
}
void StampContext11(ID3D11DeviceContext* context) {
    if (!context || !local_frame || t_present_depth != 1 || t_stamped_frame == local_frame) return;
    t_stamped_frame = local_frame;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> c4;
    Microsoft::WRL::ComPtr<ID3D11Device> base;
    Microsoft::WRL::ComPtr<ID3D11Device5> device;
    if (FAILED(context->QueryInterface(IID_PPV_ARGS(&c4))) || !c4) return;
    context->GetDevice(&base);
    if (!base || FAILED(base.As(&device)) || !device) return;
    Microsoft::WRL::ComPtr<ID3D11Fence> fence;
    uint64_t value = 0;
    {
        std::lock_guard lock(own11.lock);
        if (own11.device != device) {
            own11.fence.Reset(); own11.value = 0; own11.device = device;
            if (FAILED(device->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&own11.fence)))) own11.fence.Reset();
        }
        if (!own11.fence || FAILED(c4->Signal(own11.fence.Get(), own11.value + 1))) return;
        fence = own11.fence; value = ++own11.value;
    }
    WatchCard(nullptr, fence.Get(), value, local_frame, timing_generation.load(), false);
}
} // namespace
float PacerDelayMs() {
    if (!UsesFramePacer()) return 0;
    std::lock_guard lock(pace.lock);
    return pace.enabled ? pace.delay_ms : 0.f;
}
void PacerReading(const Stats& s, char* text, size_t size) {
    const bool on = SelectedMode() > 0, serves = DriverServes();
    // With no wait in either half, Off against On only shows how the scene moved between the two.
    if (!on || (serves && !(s.pacer_comparison.NothingWaited() && s.native_samples))) {
        char pair[192] = "";
        if (serves) s.pacer_comparison.Format(pair);
        snprintf(text, size, "%s", pair);
        return;
    }
    const float ms = serves ? s.native_render_ms : PacerDelayMs();
    float wait = 0;
    { std::lock_guard lock(pace.lock); wait = pace.usual_wait; }
    if (ms <= 0) snprintf(text, size, "Waiting for the first game frame.");
    else if (wait > .2f) snprintf(text, size, "Latency   On %.2f ms", ms);
    else snprintf(text, size, "Latency   %.2f ms. Nothing is waiting, so there is nothing to cut.", ms);
}
void PacerCopy(ID3D12Fence* fence, uint64_t value) {
    if (local_frame && t_present_depth == 1) WatchCard(fence, nullptr, value, local_frame, timing_generation.load(), false);
}
void PacerGeneration(Submission shot, ID3D12Fence* fence, uint64_t value, unsigned count,
                     uint64_t admission, unsigned width, unsigned height, bool cut) {
    if (!shot.frame || shot.frame != local_frame || !CanPace()) return;
    {
        std::lock_guard lock(pace.lock);
        auto& r = pace.At(shot.frame);
        if (!r.Matches(shot) || !r.generated) return;
        const auto& prev = pace.At(r.id - 1);
        if (!count || cut) { pace.Release(cut ? "scene_cut" : "generation_paused"); return; }
        if (prev.admission != admission || prev.f.expected != count || prev.width != width || prev.height != height) {
            pace.Release("group_changed");
            pace.consumed = r.id - 1;
        }
        r.admission = admission;
        r.width = width;
        r.height = height;
        r.f.expected = count;
    }
    WatchCard(fence, nullptr, value, shot.frame, shot.generation, true);
}
void PacerEnqueued(Submission shot, unsigned backlog, float blocked) {
    if (!local_frame || shot.frame != local_frame) return;
    std::lock_guard lock(pace.lock);
    auto& r = pace.At(shot.frame);
    if (!r.Matches(shot)) return;
    r.f.backlog = backlog;
    r.f.blocked_ms = blocked;
    r.returned = true;
}
void PacerPresented(Submission shot, unsigned accepted, bool real, bool missed, float slot_ms,
                    unsigned replaced, bool newer_real, float producer_period_ms) {
    if (!shot.frame || !pacer_route.load()) return;
    const auto now = NowUs();
    std::lock_guard lock(pace.lock);
    auto& r = pace.At(shot.frame);
    if (!r.Matches(shot) || !r.f.expected || r.id <= pace.consumed) return;
    r.shown_at = now;
    r.f.real = real;
    r.f.accepted = accepted;
    r.f.replaced = replaced;
    r.f.slot_ms = slot_ms;
    r.f.producer_period_ms = producer_period_ms;
    if (r.longest > 0)
        r.f.slot_error_ms = (std::max)(r.longest - slot_ms, slot_ms - r.shortest);
    r.f.missed = missed || !real || accepted + replaced != r.f.expected || (accepted && !r.first);
    if (newer_real) {
        ++cancel_wait;
        pace.consumed = r.id;
        pace.requested = pace.fg.Skip("newer_real_ready");
        return;
    }
    if (r.f.missed) {
        ++pace.missed;
        if (!real) { pace.Release("real_present_failed"); return; }
        // Retire through the reported frame only. The producer may be two
        // frames ahead and those newer frames still have valid receipts due.
        ++cancel_wait;
        pace.consumed = r.id;
        pace.requested = pace.fg.Skip("missed_or_vetoed");
    } else {
        ++pace.accepted;
        if (accepted && pace.observed_groups < 24) ++pace.observed_groups;
    }
}
int PacerStatusLine(char* line, size_t size) {
    if (!UsesFramePacer()) return 0;
    const char* card_kind = card_kind_now.load();
    std::lock_guard lock(pace.lock);
    const auto& f = pace.latest;
    return snprintf(line, size, "frame_pacer api=%s nvidia_driver=%d on=%d driver_released=%d card_stamps=%llu delay_ms=%.3f referee_fg=%d reason=%s work_ms=%.3f card_ms=%.3f frame_ms=%.3f line_ms=%.3f line_wanted_ms=%.2f ran_dry=%llu screen_hz=%.0f vrr=%d synced=%d driver_serves=%d x=%u accepted_groups=%llu missed=%llu decisions=%llu cuts=%llu releases=%llu skipped=%llu waits=%llu requested_ms=%.3f applied_ms=%.3f slot_ms=%.3f slot_error_ms=%.3f game_ms=%.3f producer_ms=%.3f output_ms=%.3f queue_ms=%.3f blocked_ms=%.3f gen_ms=%.3f lead_ms=%.3f backlog=%u lost=%llu\r\n",
        card_kind, int(DriverReady()), SelectedMode() > 0, int(driver_released.load()),
        static_cast<unsigned long long>(pace.stamps), pace.delay_ms, int(pace.enabled && settings::Get().fg_enabled.load()),
        !pace.enabled ? "paused" : settings::Get().fg_enabled.load() ? pace.fg.why : pace.ordinary.why,
        pace.ordinary.work, pace.ordinary.card, pace.ordinary.interval, pace.queue, pace.ordinary.target,
        static_cast<unsigned long long>(pace.ordinary.dry), display_now.Limit(), int(display_now.vrr.load()), int(ScreenSynced()), int(DriverServes()),
        f.expected + 1, pace.accepted, pace.missed, pace.decisions, pace.fg.cuts, pace.fg.releases, pace.fg.skipped, pace.waits,
        pace.requested, pace.applied, f.slot_ms, f.slot_error_ms, f.game_ms, f.producer_ms, f.output_ms,
        f.queue_ms, f.blocked_ms, f.generation_ms, f.ready_lead_ms, f.backlog, Clock().lost.load());
}
bool StopPacer() {
    if (!pacer_route.load() && !pacer_allowed.load()) return true;
    pacer_route.store(false);
    ++cancel_wait;
    auto& w = Clock();
    {
        std::lock_guard lock(w.lock);
        w.stop = true;
        w.jobs.clear();
        w.cv.notify_one();
    }
    if (w.thread && WaitForSingleObject(w.thread, 1500) != WAIT_OBJECT_0) return false;
    if (w.thread) CloseHandle(w.thread);
    w.thread = nullptr;
    return true;
}
