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
std::atomic<uint64_t> hold_now_us{0}; // the screen's ceiling in use (HoldForRefresh); 0: none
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
    std::atomic<bool> vrr{false}; // an NVIDIA driver reports variable refresh in use; only a head start for ScreenWatch
} display_now;
std::mutex screen_lock;
ScreenWatch screen_watch;
bool ScreenSynced() {
    const int state = na::present::ScreenSyncState();
    return state == na::present::kScreenSyncActive || state == na::present::kScreenSyncGameVsync;
}
thread_local uint64_t local_frame = 0, direct_begin = 0;
thread_local bool queued_to_presenter = false;
struct PacerRecord : CardCompletion {
    uint64_t id = 0, epoch = 0, began = 0, entry = 0;
    unsigned expected = 0, backlog = 0; // generated pictures made with this frame; real frames still queued to be shown
    bool on = false;                    // Low Latency Frame Pacing is On (Off frames are only timed)
    bool generated = false;             // Frame Generation is on
    float producer_ms = 0, game_ms = 0, blocked_ms = 0, applied_ms = 0;
    float held_ms = 0;                  // of applied_ms, what the screen's ceiling took (RefreshHold)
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
    float applied = 0, queue = 0, idle = -1, requested = 0;
    float held = 0;          // of `applied`, the screen's ceiling
    DelayReading reading; // what the menu says; survives Reset, not a change of settings
    bool enabled = false;
    float usual_wait = 0;    // the wait, averaged over about a second
    unsigned pinned = 0; // frames in a row stopped at the reported refresh rate with the card idle
    PacerRule rule; // one rule, with Frame Generation on or off
    WaitTrial trial; // beside it, when no line is seen
    InputPacer input; // the same rule on the thread that reads the input, when that is another one
    InputFinder finder;
    struct Turn { uint64_t began = 0, read = 0; }; // a turn of the reading thread, and when it got its input
    std::array<Turn, 16> turns{};
    uint64_t turn = 0, entered = 0;
    float frame_ms = 0, handed_ms = 0; // usual time between two Presents; the longest since the last turn
    Turn& TurnAt(uint64_t n) { return turns[n % turns.size()]; }
    PacerRecord latest{};
    PacerRecord& At(uint64_t id) { return ring[id % ring.size()]; }
    void Reset() {
        ++cancel_wait;
        requested = 0;
        ring = {};
        start = returned = last = consumed = 0;
        applied = queue = held = 0;
        idle = -1;
        rule.Reset();
        trial.Reset();
        input.Reset();
        turns = {};
        turn = entered = 0;
        pinned = 0;
        display_now.reported_is_real.store(false);
        enabled = false;
    }
} pace;

std::atomic<bool> at_input_allowed{true}, pace_unfocused{false};
// The reading thread and the way it asks, when the wait is there (0: after Present). Written under pace.lock.
std::atomic<uint32_t> reading_thread{0}, pause_us{5000}, reading_pause_us{5000};
std::atomic<InputCall> reading_call{InputCall::Messages};
void HoldForRefresh(bool reading, bool messages = false);

float Elapsed(uint64_t end, uint64_t begin) {
    return begin && end > begin ? float(end - begin) * .001f : 0.f;
}
// Both the card watcher and the game thread call this under pace.lock.
void PublishCompletion(PacerRecord& r) {
    const auto stamp = r.Take();
    if (!stamp) return;
    ++pace.stamps;
    const auto& prev = pace.At(r.id - 1);
    if (r.began && prev.id == r.id - 1)
        pace.reading.Add(r.on, r.expected != 0, Elapsed(stamp, r.began), Elapsed(r.began, prev.began), r.applied_ms, stamp / 1000);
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
        PublishCompletion(r);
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
bool WaitsAtInput() { return reading_thread.load(std::memory_order_acquire) != 0 && CanPace(); }
// The input a picture was made from: the reading thread's last turn that had ended when the picture was handed
// over. A game that keeps more frames between its threads used an older one, so this never says too much.
uint64_t InputOf(uint64_t entry) {
    for (uint64_t n = pace.turn; n > 1 && n + pace.turns.size() > pace.turn + 1; --n)
        if (pace.TurnAt(n).began <= entry) return pace.TurnAt(n - 1).read;
    return 0;
}
// Under pace.lock, once per picture.
void FindReader(bool playing, uint64_t entry) {
    if (pace.entered && playing) {
        const float ms = Elapsed(entry, pace.entered);
        if (ms < PacerRule::kHitchMs) pace.frame_ms += (ms - pace.frame_ms) / (pace.frame_ms > 0 ? 16.f : 1.f);
    }
    pace.entered = entry;
    pause_us.store(InputFinder::PauseUs(pace.frame_ms, 0), std::memory_order_relaxed);
    reading_pause_us.store(InputFinder::PauseUs(pace.frame_ms, pace.input.applied, pace.finder.pause_part), std::memory_order_relaxed);
    const bool useless = pace.input.useless && reading_thread.load() != 0;
    if (useless) pace.finder.LeaveOut();
    if (!pace.finder.Picture(GetCurrentThreadId(), playing) && !useless) return;
    const auto choice = pace.finder.choice;
    cancel_wait.fetch_add(1); // a wait still running at the old place ends
    reading_call.store(choice.call);
    reading_thread.store(choice.thread, std::memory_order_release);
    pace.input.Reset();
    pace.rule.Reset();
    pace.trial.Reset();
    pace.turns = {}; pace.turn = 0;
    pace.reading.Reset(); // its start of a frame is now another moment
    if (useless) na::eventlog::Emit("frame_pacer", "a wait on the thread that read the input did not shorten the line; that thread is left out");
    na::eventlog::Emit("frame_pacer", choice.thread ? "the game reads its input on thread %lu, once per picture (%.2f); the wait is before that read"
                       : "no single thread but the presenting one reads the input once per picture; the wait is after Present (thread %lu, rate %.2f)",
                       static_cast<unsigned long>(choice.thread), pace.finder.rate);
}
void PacerBegin(Submission& shot, HWND window, uint64_t entry) {
    if (!pacer_route.load()) return;
    // Our menu is drawn over the running game: the line in front of the card is the same with it open, so the
    // wait and the reading go on. Off frames get the same records and the same clock, only never a wait.
    const bool gameplay = shot.frame && window && (GetForegroundWindow() == window || pace_unfocused.load());
    const auto& st = settings::Get();
    const bool on = shot.mode == 1;
    const bool play = gameplay && (on ? CanPace() : shot.mode == 0 && UsesFramePacer() && driver_released.load());
    const auto setup = ReadingSettings(shot.mode);
    const unsigned mode = st.fg_mode.load(), target = st.fg_target_fps.load();
    std::lock_guard lock(pace.lock);
    if (!pace.setup.SameSetup(setup) || pace.fg_mode != mode || pace.target != target) pace.reading.Reset();
    const float so_far = Elapsed(entry, pace.start);
    if (pace.enabled && (!play || !(pace.setup == setup) || pace.last + 1 != shot.frame ||
                         pace.fg_mode != mode || pace.target != target || PacerRule::Forgets(so_far))) {
        pace.reading.Disturbed();
        pace.Reset();
    } else if (pace.enabled && so_far > PacerRule::kHitchMs) pace.reading.Disturbed();
    pace.setup = setup;
    pace.fg_mode = mode;
    pace.target = target;
    if (at_input_allowed.load()) FindReader(play && !shot.menu && so_far > 0 && so_far < PacerRule::kHitchMs, entry);
    if (!play) return;
    pace.enabled = true;
    local_frame = pace.last = shot.frame;
    auto& r = pace.At(shot.frame);
    r = {};
    r.id = shot.frame;
    r.epoch = shot.generation;
    r.began = reading_thread.load() ? InputOf(entry) : pace.start; // the wake or input read that started this frame (0 on the first one)
    r.entry = entry;
    r.on = on;
    r.generated = st.fg_enabled.load() != 0;
    r.game_ms = Elapsed(entry, pace.start);
    r.applied_ms = pace.applied;
    r.held_ms = pace.held;
}
void PacerMark(Submission shot, bool end, HRESULT result, bool worker) {
    if (worker || !pacer_route.load() || shot.mode < 0) return; // the presentation thread never holds the game up here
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
// What the card and the screen did with the pictures up to this one. Under pace.lock.
void ReadLine(PacerInput& in, const PacerRecord& r, float interval) {
    in.stuck_ms = r.blocked_ms;
    const float hz = display_now.hz.load(), top = display_now.max_hz.load(), pictures = float(r.expected + 1);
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
        pace.idle = Elapsed(cur.entry, prev.Finished());
        if (pace.queue > 0) in.card_ms = Elapsed(cur.Finished(), prev.Finished());
    }
    in.queue_ms = pace.queue;
}
bool CardAnswers(const PacerRecord& r) { return r.id <= pace.consumed + 12; }
float Decide(PacerRecord& r, uint64_t now) {
    r.producer_ms = Elapsed(now, pace.returned);
    pace.returned = now;
    pace.latest = r;
    PacerInput in;
    in.interval_ms = r.producer_ms;
    // The whole of the frame's own work, ours inside Present included: from its start to the end of its
    // Present, without the time it was held there. Leaving ours out makes every wait too long by it.
    in.work_ms = (std::max)(0.f, Elapsed(now, r.began) - r.blocked_ms);
    ReadLine(in, r, pace.rule.interval);
    in.idle_ms = pace.idle; // not on a reading thread: behind it stands the drawing one, and the frame time says more
    if (!in.interval_ms || !in.work_ms || !CardAnswers(r)) return 0; // no word from the card: no wait
    const float ceiling = float(hold_now_us.load(std::memory_order_relaxed)) * .001f;
    const float wait = NextAfterPresent(pace.rule, pace.trial, in, pace.applied, ceiling > 0 && pace.rule.interval < 1.03f * ceiling);
    const float hz = display_now.hz.load(), top = display_now.max_hz.load();
    const bool at_reported = !r.expected && hz > 1.f && top > hz * 1.05f && pace.rule.since_card > PacerRule::kLineFrames &&
                             pace.rule.interval > 970.f / hz && pace.rule.interval < 1030.f / hz;
    pace.pinned = at_reported ? pace.pinned + 1 : 0;
    if (pace.pinned >= 90) display_now.reported_is_real.store(true); // kept until the next Reset
    return wait;
}

// Until that moment, or until pacing is switched off or measured anew. messages: the thread has windows; another
// thread that sends it a message is not kept waiting.
void WaitUntil(uint64_t until, uint64_t ticket, bool messages) {
    thread_local FineWait fine;
    bool sent = false;
    while (!sent && ticket == cancel_wait.load() && CanPace()) {
        const auto now = NowUs();
        if (now >= until) break;
        if (!fine.Step(until - now, nullptr, messages ? &sent : nullptr)) YieldProcessor();
    }
}
// On the reading thread, before the first input of its turn.
void WaitForInput(uint64_t now, bool messages) {
    const uint64_t ticket = cancel_wait.load();
    float ms = 0;
    bool hold = false;
    {
        std::lock_guard lock(pace.lock);
        if (!pace.enabled || reading_thread.load() != GetCurrentThreadId()) return;
        const float turn_ms = pace.turn ? Elapsed(now, pace.TurnAt(pace.turn).began) : 0.f;
        ++pace.turn;
        pace.TurnAt(pace.turn) = {now, now};
        const auto& r = pace.latest;
        // No picture for a while: the drawing thread may be waiting for this one.
        const bool alive = pace.entered && Elapsed(now, pace.entered) < 2.5f * pace.frame_ms + 5.f;
        PacerInput in;
        in.interval_ms = turn_ms;
        if (CanPace() && r.id && turn_ms > 0 && alive) ReadLine(in, r, pace.input.rule.interval); // first: it is what hears from the card
        if (CanPace() && r.id && turn_ms > 0 && alive && CardAnswers(r)) {
            ms = (std::min)(pace.input.Next(in, pace.handed_ms), (std::max)(pace.frame_ms, 1.f));
            hold = true;
            pace.handed_ms = 0;
        }
        pace.requested = ms;
    }
    if (hold) HoldForRefresh(true, messages); // the screen's ceiling first; ours then only uses what is left, so the two never add up
    const uint64_t screen_done = hold ? NowUs() : now;
    const uint64_t until = now + uint64_t(ms * 1000.f);
    if (until > NowUs() + 50) WaitUntil(until, ticket, messages);
    const uint64_t wake = NowUs();
    std::lock_guard lock(pace.lock);
    if (ticket != cancel_wait.load() || !pace.turn) return;
    pace.TurnAt(pace.turn).read = wake;
    pace.input.applied = hold ? Elapsed(wake, now) : 0.f;
    pace.applied = pace.input.applied > .05f ? pace.input.applied : 0.f;
    pace.held = (std::min)(pace.applied, Elapsed(screen_done, now));
    pace.usual_wait += (pace.applied - pace.usual_wait) / 64.f;
    if (pace.applied > .05f) ++pace.waits;
}
// Time the drawing thread stood in the presenter's own wait after Present returned: a line like any other.
void NoteHeld(uint64_t frame, float ms) {
    std::lock_guard lock(pace.lock);
    auto& r = pace.At(frame);
    if (r.id == frame) r.blocked_ms += ms;
}

void PacerWait(uint64_t frame, uint64_t before) {
    if (!local_frame || local_frame != frame) return;
    local_frame = 0;
    const uint64_t ticket = cancel_wait.load();
    const bool at_input = WaitsAtInput();
    float ms = 0;
    {
        std::lock_guard lock(pace.lock);
        auto& r = pace.At(frame);
        if (r.id != frame || r.epoch != timing_generation.load() || pace.last != frame) return;
        if (r.generated != (settings::Get().fg_enabled.load() != 0)) { pace.Reset(); return; }
        if (r.on != (SelectedMode() == 1)) { pace.Reset(); return; }
        r.sealed = true;
        PublishCompletion(r);
        pace.latest = r;
        if (at_input) {
            pace.handed_ms = (std::max)(pace.handed_ms, Elapsed(before, pace.returned));
            pace.returned = before;
        }
        else pace.requested = ms = r.on && CanPace() ? Decide(r, before) : 0.f;
    }
    // Driver Off and the DX11 proxy can still block. Spend only what remains
    // of the one before-input budget. A reset revokes the ticket.
    const uint64_t start = NowUs();
    const uint64_t until = before + uint64_t(ms * 1000.f);
    if (until > start + 50) WaitUntil(until, ticket, false);
    const auto wake = NowUs();
    std::lock_guard lock(pace.lock);
    if (pace.last == frame) {
        pace.start = wake;
        if (at_input) return;
        pace.applied = ms > 0 ? Elapsed(wake, start) : 0.f;
        pace.held = 0; // the screen's ceiling was waited for before this, and is not in it
        pace.usual_wait += (pace.applied - pace.usual_wait) / 64.f;
        if (pace.applied > .05f) ++pace.waits;
    }
}
} // namespace

void SetPacerAllowed(bool allowed) { pacer_allowed.store(allowed); }
void SetPacerAtInput(bool allowed) { at_input_allowed.store(allowed); }
void SetPaceUnfocused(bool allowed) { pace_unfocused.store(allowed); }
void GameAsksInput(InputCall call) {
    if (t_present_depth || !pacer_route.load(std::memory_order_relaxed) || !at_input_allowed.load(std::memory_order_relaxed)) return;
    thread_local struct { uint64_t last[InputFinder::kCalls]{}; uint32_t id = GetCurrentThreadId(); } mine;
    // Some games ask hundreds of times a frame: only the first after a pause goes further than reading the clock.
    const uint64_t now = NowUs();
    uint64_t& last = mine.last[unsigned(call)];
    const uint64_t silent = now - (std::max)(mine.last[0], mine.last[1]);
    const uint64_t pause = now - last;
    last = now;
    const bool reading = reading_thread.load(std::memory_order_acquire) == mine.id;
    if (pause < (reading ? reading_pause_us : pause_us).load(std::memory_order_relaxed)) return;
    const bool ours = reading && reading_call.load() == call;
    {
        std::lock_guard lock(pace.lock);
        pace.finder.Turn(mine.id, call, float((std::min)(silent, uint64_t(100000))) / 1000.f);
    }
    if (!ours) return;
    WaitForInput(now, call == InputCall::Messages || IsGUIThread(FALSE));
    mine.last[0] = mine.last[1] = NowUs(); // our wait is not the game's pause
}
bool UsesFramePacer() {
    return pacer_route.load() && !external_owner.load();
}
// The pacer's own part of the wait. The screen's ceiling is not in it: it is the real frame interval, and the generated
// pictures are spaced across it (VARIANT: fg/hold-stays-in-the-interval).
float AppliedFrameGenWait() {
    if (!local_frame || !pacer_route.load()) return 0;
    std::lock_guard lock(pace.lock);
    const auto& r = pace.At(local_frame);
    return r.generated && r.id == local_frame ? na::handover::OwnWait(r.applied_ms, r.held_ms) : 0;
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
void PacerReading(char* text, size_t size) {
    const bool on = SelectedMode() > 0;
    char line[192] = "Latency   measuring...";
    {
        std::lock_guard lock(pace.lock);
        // The menu can redraw before the first frame with the new settings.
        if (pace.setup.SameSetup(ReadingSettings(SelectedMode()))) pace.reading.Text(line, on, NowUs() / 1000);
    }
    snprintf(text, size, "%s", line);
}
void PacerCopy(ID3D12Fence* fence, uint64_t value) {
    if (local_frame && t_present_depth == 1) WatchCard(fence, nullptr, value, local_frame, timing_generation.load(), false);
}
void PacerGeneration(Submission shot, ID3D12Fence* fence, uint64_t value, unsigned count) {
    if (!shot.frame || shot.frame != local_frame) return;
    {
        std::lock_guard lock(pace.lock);
        auto& r = pace.At(shot.frame);
        if (!r.Matches(shot)) return;
        r.expected = count;
        r.final_list = true; // also covers upscaling with no generated pictures
    }
    WatchCard(fence, nullptr, value, shot.frame, shot.generation, true);
}
void PacerEnqueued(Submission shot, unsigned backlog, float blocked) {
    if (t_present_depth == 1) queued_to_presenter = true;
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
    ScreenWatch screen;
    { std::lock_guard lock(screen_lock); screen = screen_watch; }
    screen.Expire(NowUs());
    std::lock_guard lock(pace.lock);
    const auto& r = pace.latest;
    const bool at_input = reading_thread.load() != 0;
    const auto& others = pace.finder.passed_over; // turns in 60 pictures: by the message loop / by asking directly
    const auto& p = at_input ? pace.input.rule : pace.rule;
    const auto& tried = at_input ? pace.input.trial : pace.trial;
    const auto& k = pace.reading.kinds[pace.reading.current];
    return snprintf(line, size, "frame_pacer api=%s nvidia_driver=%d driver_serves=%d on=%d driver_released=%d card_stamps=%llu lost=%llu delay_ms=%.3f fg=%d x=%u compared_off_ms=%.3f compared_on_ms=%.3f compared_ms_ago=%lld "
        "reason=\"%s\" wait_ms=%.3f applied_ms=%.3f usual_wait_ms=%.3f waits=%llu work_ms=%.3f card_ms=%.3f frame_ms=%.3f line_ms=%.3f line_wanted_ms=%.2f ran_dry=%llu "
        "place=%s reader_rate=%.2f reader_pause=%.2f kept_extra_ms=%.2f tries=%llu others=%lu:%u/%u,%lu:%u/%u stuck_ms=%.3f game_ms=%.3f backlog=%u screen_hz=%.0f vrr=%d screen=\"%s\" refreshed=%.1f shown=%.1f synced=%d pictures_shown=%llu pictures_replaced=%llu late_groups=%llu\r\n",
        card_kind, int(DriverReady()), int(DriverServes()), SelectedMode() > 0, int(driver_released.load()),
        static_cast<unsigned long long>(pace.stamps), static_cast<unsigned long long>(Clock().lost.load()), k.live.ms,
        int(pace.enabled && settings::Get().fg_enabled.load()), r.expected + 1,
        k.pair[0].ms, k.pair[1].ms, k.paired_at ? static_cast<long long>(NowUs() / 1000 - k.paired_at) : -1ll,
        !pace.enabled ? "paused: the game is not in front" : r.on ? p.why : "switched off; only timed", pace.requested, pace.applied, pace.usual_wait, static_cast<unsigned long long>(pace.waits),
        p.work, p.card, p.interval, pace.queue, p.target, static_cast<unsigned long long>(p.dry),
        at_input ? "before_input" : "after_present", pace.finder.rate, pace.finder.pause_part, tried.extra, static_cast<unsigned long long>(tried.tries),
        static_cast<unsigned long>(others[0].thread), others[0].turns[0], others[0].turns[1], static_cast<unsigned long>(others[1].thread), others[1].turns[0], others[1].turns[1],
        r.blocked_ms, r.game_ms, r.backlog, display_now.Limit(), int(display_now.vrr.load()), screen.Name(), screen.refreshed, screen.shown, int(ScreenSynced()),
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
