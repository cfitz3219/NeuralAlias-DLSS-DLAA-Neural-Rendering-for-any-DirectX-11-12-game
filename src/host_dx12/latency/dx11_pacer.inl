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
    uint64_t id = 0, epoch = 0, began = 0, entry = 0, copy = 0, done = 0;
    unsigned expected = 0, backlog = 0; // generated pictures made with this frame; real frames still queued to be shown
    bool generated = false;             // Frame Generation is on
    bool with_pictures = false;         // its card work ends with the generation list, not with the game's picture
    float producer_ms = 0, game_ms = 0, blocked_ms = 0, applied_ms = 0;
    uint64_t Finished() const { return with_pictures ? done : copy; } // when the card finished this frame (0: not yet known)
    bool Matches(Submission shot) const {
        return id && id == shot.frame && epoch == shot.generation;
    }
};
struct Pacing {
    std::mutex lock;
    std::array<PacerRecord, 16> ring{};
    RecentDelay::Settings setup;
    unsigned fg_mode = 0, target = 0;
    uint64_t start = 0, returned = 0, consumed = 0, last = 0;
    uint64_t accepted = 0, missed = 0, replaced = 0, waits = 0, stamps = 0; // the first three count generated pictures and their groups
    float applied = 0, queue = 0, requested = 0;
    float delay_ms = 0; // frame start to the card finishing it, recent average (any card, our own clock)
    bool enabled = false;
    bool menu = false;       // our menu was open at the last Present
    float usual_wait = 0;    // the wait, averaged over about a second
    unsigned pinned = 0; // frames in a row stopped at the reported refresh rate with the card idle
    PacerRule rule; // one rule, with Frame Generation on or off
    PacerRecord latest{};
    PacerRecord& At(uint64_t id) { return ring[id % ring.size()]; }
    void Reset() {
        ++cancel_wait;
        requested = 0;
        ring = {};
        start = returned = last = consumed = 0;
        applied = queue = 0;
        rule.Reset();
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
        if (p.generation == r.with_pictures) {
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
    // Our menu is drawn over the running game: the line in front of the card is the same with it open, so the
    // wait stays on. Menu frames never enter the comparison.
    const bool gameplay = shot.frame && window && GetForegroundWindow() == window;
    const auto& st = settings::Get();
    if (gameplay && !shot.menu && shot.mode == 0 && driver_released.load()) shot.pacer = PacerSample::ManualOff;
    const bool play = gameplay && shot.mode == 1 && CanPace();
    const auto setup = ReadingSettings(shot.mode);
    const unsigned mode = st.fg_mode.load(), target = st.fg_target_fps.load();
    std::lock_guard lock(pace.lock);
    const bool menu_closed = pace.menu && !shot.menu; // the settings may have changed: measure Off and On afresh
    pace.menu = shot.menu;
    if (pace.enabled && (!play || menu_closed || !(pace.setup == setup) || pace.last + 1 != shot.frame ||
                         pace.fg_mode != mode || pace.target != target || Elapsed(entry, pace.start) > 100.f))
        pace.Reset();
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
    r.game_ms = Elapsed(entry, pace.start);
    r.applied_ms = pace.applied;
    // The preceding decision ran before this frame started. Label the
    // frame here so a later poll, Home or worker handoff cannot relabel it.
    // If safety checks continue to withhold a wait, report an On
    // interval with no wait applied rather than an endless warm-up.
    if (shot.menu) return;
    if (r.applied_ms > .05f) shot.pacer = PacerSample::Running;
    else if (!pace.rule.Measuring()) shot.pacer = PacerSample::NoWait;
    else if (r.applied_ms == 0 && pace.rule.n >= PacerRule::kSettleFrames) shot.pacer = PacerSample::Probe;
}
void PacerMark(Submission shot, bool end, HRESULT result, bool worker) {
    if (worker || !pacer_route.load() || shot.mode != 1) return; // the presentation thread never holds the game up here
    const auto now = NowUs();
    if (!end) { direct_begin = now; return; }
    std::lock_guard lock(pace.lock);
    auto& r = pace.At(shot.frame);
    if (!r.Matches(shot)) return;
    if (result == S_OK) r.blocked_ms += Elapsed(now, direct_begin);
    else pace.Reset();
}
// The wait before the next frame, from what the card and the screen did with the last ones. With Frame
// Generation the same line stands in front of the card; a frame then ends when its generated pictures are
// finished, and the screen needs one refresh for every picture of the group.
float Decide(PacerRecord& r, uint64_t now) {
    r.producer_ms = Elapsed(now, pace.returned);
    pace.returned = now;
    pace.latest = r;
    PacerInput in;
    in.interval_ms = r.producer_ms;
    // The whole of the frame's own work, ours inside Present included: from its start to the end of its
    // Present, without the time it was held there. Leaving ours out makes every wait too long by it.
    in.work_ms = (std::max)(0.f, Elapsed(now, r.began) - r.blocked_ms);
    in.stuck_ms = r.blocked_ms;
    const float hz = display_now.hz.load(), top = display_now.max_hz.load(), pictures = float(r.expected + 1);
    const float interval = pace.rule.interval;
    if (hz > 1.f && ScreenSynced()) {
        // Windows may report a lowered desktop rate while the game runs at the display's own.
        in.screen_ms = pictures * 1000.f / hz;
        if (top > hz && interval > 0 && interval < in.screen_ms * .97f) in.screen_ms = pictures * 1000.f / top;
    }
    for (auto id = (std::max)(pace.consumed + 1, r.id > 12 ? r.id - 12 : 1ull); id <= r.id; ++id) {
        const auto& cur = pace.At(id);
        const auto& prev = pace.At(id - 1);
        if (cur.id != id || !cur.Finished()) continue;
        pace.consumed = id;
        if (prev.id != id - 1 || !prev.Finished()) continue;
        pace.queue = Elapsed(prev.Finished(), cur.entry);
        if (pace.queue > 0) in.card_ms = Elapsed(cur.Finished(), prev.Finished());
    }
    if (!in.interval_ms || !in.work_ms || r.id > pace.consumed + 12) return 0; // no word from the card: no wait
    in.queue_ms = pace.queue;
    const float wait = pace.rule.Next(in);
    const bool at_reported = !r.expected && hz > 1.f && top > hz * 1.05f && pace.rule.since_card > PacerRule::kLineFrames &&
                             pace.rule.interval > 970.f / hz && pace.rule.interval < 1030.f / hz;
    pace.pinned = at_reported ? pace.pinned + 1 : 0;
    if (pace.pinned >= 90) display_now.reported_is_real.store(true); // kept until the next Reset
    return wait;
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
        if (r.generated != (settings::Get().fg_enabled.load() != 0)) { pace.Reset(); return; }
        pace.requested = ms = Decide(r, before);
    }
    // Driver Off and the DX11 proxy can still block. Spend only what remains
    // of the one before-input budget. A reset revokes the ticket.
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
    return r.generated && r.id == local_frame ? r.applied_ms : 0;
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
    else snprintf(text, size, "Latency   %.2f ms. Already as low as frame pacing can make it.", ms);
}
void PacerCopy(ID3D12Fence* fence, uint64_t value) {
    if (local_frame && t_present_depth == 1) WatchCard(fence, nullptr, value, local_frame, timing_generation.load(), false);
}
void PacerGeneration(Submission shot, ID3D12Fence* fence, uint64_t value, unsigned count) {
    if (!shot.frame || shot.frame != local_frame || !CanPace()) return;
    {
        std::lock_guard lock(pace.lock);
        auto& r = pace.At(shot.frame);
        if (!r.Matches(shot) || !r.generated) return;
        r.expected = count;
        r.with_pictures = true;
    }
    WatchCard(fence, nullptr, value, shot.frame, shot.generation, true);
}
void PacerEnqueued(Submission shot, unsigned backlog, float blocked) {
    if (!local_frame || shot.frame != local_frame) return;
    std::lock_guard lock(pace.lock);
    auto& r = pace.At(shot.frame);
    if (!r.Matches(shot)) return;
    r.backlog = backlog;
    r.blocked_ms = blocked;
}
// What became of one frame's pictures. For the log: the wait follows the card, never one late picture, because
// dropping the wait for a single frame lets the whole line build up again.
void PacerPresented(Submission shot, unsigned accepted, bool late, unsigned replaced) {
    if (!shot.frame || !pacer_route.load()) return;
    std::lock_guard lock(pace.lock);
    if (!pace.At(shot.frame).Matches(shot)) return;
    pace.accepted += accepted;
    pace.replaced += replaced;
    if (late) ++pace.missed;
}
int PacerStatusLine(char* line, size_t size) {
    if (!UsesFramePacer()) return 0;
    const char* card_kind = card_kind_now.load();
    std::lock_guard lock(pace.lock);
    const auto& r = pace.latest;
    const auto& p = pace.rule;
    return snprintf(line, size, "frame_pacer api=%s nvidia_driver=%d driver_serves=%d on=%d driver_released=%d card_stamps=%llu lost=%llu delay_ms=%.3f fg=%d x=%u "
        "reason=\"%s\" wait_ms=%.3f applied_ms=%.3f usual_wait_ms=%.3f waits=%llu work_ms=%.3f card_ms=%.3f frame_ms=%.3f line_ms=%.3f line_wanted_ms=%.2f ran_dry=%llu "
        "stuck_ms=%.3f game_ms=%.3f backlog=%u screen_hz=%.0f vrr=%d synced=%d pictures_shown=%llu pictures_replaced=%llu late_groups=%llu\r\n",
        card_kind, int(DriverReady()), int(DriverServes()), SelectedMode() > 0, int(driver_released.load()),
        static_cast<unsigned long long>(pace.stamps), static_cast<unsigned long long>(Clock().lost.load()), pace.delay_ms,
        int(pace.enabled && settings::Get().fg_enabled.load()), r.expected + 1,
        pace.enabled ? p.why : "paused", pace.requested, pace.applied, pace.usual_wait, static_cast<unsigned long long>(pace.waits),
        p.work, p.card, p.interval, pace.queue, p.target, static_cast<unsigned long long>(p.dry),
        r.blocked_ms, r.game_ms, r.backlog, display_now.Limit(), int(display_now.vrr.load()), int(ScreenSynced()),
        static_cast<unsigned long long>(pace.accepted), static_cast<unsigned long long>(pace.replaced), static_cast<unsigned long long>(pace.missed));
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
