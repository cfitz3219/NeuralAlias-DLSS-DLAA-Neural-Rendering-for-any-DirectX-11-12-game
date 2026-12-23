// See pipelines_ahead.hpp.
#include "host_dx12/observe/pipelines_ahead.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cwctype>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <wrl/client.h>

#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/observe/pipeline_archive.hpp"
#include "host_dx12/observe/producers.hpp"

namespace na::pipelines {
namespace {

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

constexpr int kMostWorkers = 8;          // measured: 300 cold shaders 24-29 s alone, 3.5 s with 8 more, 2.3 s with 16
constexpr int kWorkersInPlay = 2;        // once the game draws
constexpr size_t kHeldObjects = 4096;    // built pipelines kept until the game has asked for its own
constexpr uint64_t kQueueBytes = 128ull << 20;
constexpr auto kForgetGameAfter = std::chrono::hours(24 * 90);

enum : uint8_t { kWaiting, kBuilding, kBuilt, kFailed, kGameFirst };
struct Job {
    const Recipe* recipe = nullptr;
    std::atomic<uint8_t> state{kWaiting};
    std::atomic<int64_t> built_at{0};
};
struct Pending { // one pipeline seen for the first time, on its way to the disk
    Store::NewRecipe recipe;
    std::vector<Store::NewBlob> blobs;
};
struct Shared {
    std::atomic<bool> on{false}, exiting{false}, stopped{false}, first_frame{false}, device_sure{false}, building{false};
    std::atomic<int64_t> first_frame_at{0}, last_built_at{0};
    std::atomic<uint32_t> built{0}, failed{0}, game_first{0}, asked{0}, ready{0}, new_recipes{0}, left_out{0};
    std::atomic<int64_t> ready_ticks{0}, other_ticks{0}; // the game's own waiting, pipelines that were ready / that were not
    std::wstring unfinished; // path of the note that a launch is building

    std::mutex m;
    std::condition_variable cv;
    bool loaded = false;
    std::unordered_map<Key, uint32_t, KeyHash> known; // index into jobs, or kNew
    std::unordered_set<Key, KeyHash> asked_for;
    std::deque<Pending> queue;
    uint64_t queue_bytes = 0;
    DeviceChoice choice;
    ComPtr<ID3D12Device> device; // chosen, not yet taken by the keeper
    Create create{};

    // Written by the keeper thread before the workers start.
    Contents contents;
    std::unique_ptr<Job[]> jobs;
    size_t job_count = 0;
    std::atomic<size_t> next{0};
    std::atomic<int> workers{0}, failed_in_a_row{0};
    std::atomic<uint32_t> run{0}; // counts up when the workers are to stop for another device
    std::mutex build_m;
    std::unordered_map<Key, ComPtr<ID3D12RootSignature>, KeyHash> roots;
    std::vector<ComPtr<ID3D12PipelineState>> held;
};
constexpr uint32_t kNew = UINT32_MAX;
Shared& S() { static Shared& s = *new Shared; return s; } // never destroyed: detached threads use it

double Ms(int64_t ticks)
{
    static const double per_ms = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return static_cast<double>(f.QuadPart) / 1000.0; }();
    return static_cast<double>(ticks) / per_ms;
}

fs::path AllGames()
{
    wchar_t base[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    if (!n || n >= MAX_PATH) return {};
    return fs::path(base) / L"NeuralAlias" / L"pipelines";
}
std::wstring GameName() // one folder per installed game: its program's full path
{
    std::wstring exe(32768, L'\0');
    exe.resize(GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size())));
    for (wchar_t& c : exe) c = static_cast<wchar_t>(std::towlower(c));
    const Key k = Fingerprint(exe.data(), exe.size() * sizeof(wchar_t));
    wchar_t name[40];
    swprintf_s(name, L"%016llx%016llx", static_cast<unsigned long long>(k.a), static_cast<unsigned long long>(k.b));
    return name;
}

ComPtr<ID3D12RootSignature> Root(ID3D12Device* device, const Key& key, View blob)
{
    Shared& s = S();
    std::lock_guard<std::mutex> lk(s.build_m); // cheap to make, and the first workers all want the same few
    auto& root = s.roots[key];
    if (!root) s.create.root(device, blob.data, blob.size, &root);
    return root;
}

bool Build(ID3D12Device* device, const Recipe& recipe)
{
    Shared& s = S();
    const auto find = [&s](const Key& k) {
        const auto it = s.contents.blobs.find(k);
        return it == s.contents.blobs.end() ? View{} : it->second;
    };
    Rebuilt r;
    if (!Read(recipe.body, find, r)) return false;
    ComPtr<ID3D12RootSignature> root;
    if (r.root.data) {
        root = Root(device, Fingerprint(r.root.data, r.root.size), r.root);
        if (!root) return false;
    }
    r.SetRoot(root.Get());
    ComPtr<ID3D12PipelineState> made;
    HRESULT hr = E_FAIL;
    switch (r.kind) {
    case Kind::Graphics: hr = s.create.graphics(device, &r.graphics, &made); break;
    case Kind::Compute: hr = s.create.compute(device, &r.compute, &made); break;
    case Kind::Stream: { const auto d = r.StreamDesc(); hr = s.create.stream(device, &d, &made); break; }
    }
    if (FAILED(hr) || !made) return false;
    std::lock_guard<std::mutex> lk(s.build_m);
    if (s.held.size() < kHeldObjects) s.held.push_back(std::move(made));
    return true;
}

void Worker(int index, uint32_t run, ComPtr<ID3D12Device> device)
{
    Shared& s = S();
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); // the game's threads go first
    {
        const observe::HostWorkScope ours;
        for (;;) {
            if (s.exiting.load(std::memory_order_acquire) || s.stopped.load(std::memory_order_acquire)) break;
            if (s.run.load(std::memory_order_acquire) != run) break;
            if (index >= kWorkersInPlay && s.first_frame.load(std::memory_order_acquire)) break;
            if (s.failed_in_a_row.load(std::memory_order_relaxed) >= 32) break; // a lost device, or nothing that still fits
            const size_t i = s.next.fetch_add(1, std::memory_order_relaxed);
            if (i >= s.job_count) break;
            Job& job = s.jobs[i];
            uint8_t waiting = kWaiting;
            if (!job.state.compare_exchange_strong(waiting, kBuilding, std::memory_order_acq_rel)) continue;
            bool ok = false;
            try { ok = Build(device.Get(), *job.recipe); } catch (...) {} // no memory left: this one is not built ahead
            job.built_at.store(Now(), std::memory_order_relaxed);
            job.state.store(ok ? kBuilt : kFailed, std::memory_order_release);
            (ok ? s.built : s.failed).fetch_add(1, std::memory_order_relaxed);
            if (ok) s.failed_in_a_row.store(0, std::memory_order_relaxed);
            else s.failed_in_a_row.fetch_add(1, std::memory_order_relaxed);
        }
        device.Reset();
    }
    s.last_built_at.store(Now(), std::memory_order_relaxed);
    { std::lock_guard<std::mutex> lk(s.m); s.workers.fetch_sub(1, std::memory_order_acq_rel); }
    s.cv.notify_all();
}

// Fewer threads than asked for, or none, is fine: the game then compiles more of its own.
int StartWorkers(int wanted, const ComPtr<ID3D12Device>& device)
{
    Shared& s = S();
    const uint32_t run = s.run.load(std::memory_order_acquire);
    int started = 0;
    for (; started < wanted; ++started) {
        s.workers.fetch_add(1, std::memory_order_acq_rel);
        try { std::thread(Worker, started, run, device).detach(); }
        catch (...) { s.workers.fetch_sub(1, std::memory_order_acq_rel); break; }
    }
    return started;
}
void WaitForWorkers()
{
    Shared& s = S();
    std::unique_lock<std::mutex> lk(s.m);
    s.cv.wait(lk, [&s] { return s.workers.load(std::memory_order_acquire) == 0; });
}
// Root signatures and pipelines made ahead belong to one device.
void LetGoOfBuilt()
{
    Shared& s = S();
    std::vector<ComPtr<ID3D12PipelineState>> held;
    std::unordered_map<Key, ComPtr<ID3D12RootSignature>, KeyHash> roots;
    {
        std::lock_guard<std::mutex> lk(s.build_m);
        held.swap(s.held);
        roots.swap(s.roots);
    }
    const observe::HostWorkScope ours;
    held.clear();
    roots.clear();
}

// A note that lies in the folder while pipelines are being built (core/pipeline_store.hpp Unfinished). It is still
// there at the next launch only if this one ended in the middle.
int ReadUnfinished()
{
    int n = 0;
    std::ifstream f(fs::path(S().unfinished));
    f >> n;
    return n < 0 ? 0 : n;
}
void WriteUnfinished(int n)
{
    std::ofstream f(fs::path(S().unfinished), std::ios::trunc);
    f << n;
}
void BuildingIsOver()
{
    std::error_code ec;
    if (S().building.exchange(false, std::memory_order_acq_rel)) fs::remove(S().unfinished, ec);
}

void ForgetOldGames(const fs::path& all, const fs::path& mine)
{
    std::error_code ec;
    std::vector<fs::path> old;
    for (fs::directory_iterator it(all, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path() == mine) continue;
        std::error_code no_date;
        const auto when = fs::last_write_time(it->path() / L"uses.bin", no_date);
        if (!no_date && fs::file_time_type::clock::now() - when > kForgetGameAfter) old.push_back(it->path());
    }
    for (const auto& p : old) fs::remove_all(p, ec);
}

// The one thread that touches the disk: reads, starts the workers, writes what is new, tidies up.
void Keep()
{
    Shared& s = S();
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    const fs::path all = AllGames();
    const std::wstring game = GameName();
    if (all.empty()) { s.on.store(false); return; }
    // The same game running twice (or its launcher starting it again): only the first one keeps the files.
    HANDLE only = CreateMutexW(nullptr, FALSE, (L"Local\\NeuralAliasPipelines-" + game).c_str());
    if (!only || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (only) CloseHandle(only);
        s.on.store(false);
        return;
    }
    const fs::path folder = all / game;
    s.unfinished = (folder / L"building.txt").wstring();
    const int64_t load_began = Now();
    Store store(folder);
    Contents contents;
    store.Load(contents);
    const uint32_t session = contents.session + 1;
    const int unfinished = ReadUnfinished();
    const bool may_build = Unfinished::MayBuild(unfinished);
    std::unordered_map<Key, uint32_t, KeyHash> last;
    std::unordered_set<Key, KeyHash> stored_blobs;
    for (const auto& b : contents.blobs) stored_blobs.insert(b.first);
    TidyWhen tidy(contents.stale != 0);
    {
        std::lock_guard<std::mutex> lk(s.m);
        s.contents = std::move(contents); // the views stay good: the buffer moves with it
        s.job_count = s.contents.recipes.size();
        s.jobs = std::make_unique<Job[]>(s.job_count);
        for (size_t i = 0; i < s.job_count; ++i) {
            const Recipe& r = s.contents.recipes[i];
            s.jobs[i].recipe = &r;
            last[r.key] = r.last;
            s.known[r.key] = static_cast<uint32_t>(i);
        }
        s.loaded = true;
    }
    const size_t remembered = s.job_count;
    na::eventlog::Emit("pipelines_ahead", "remembered=%zu mb=%.1f dropped_unused=%zu session=%u read_ms=%.0f build=%s", remembered,
                       static_cast<double>(store.Bytes()) / 1048576.0, s.contents.stale, session, Ms(Now() - load_began),
                       !may_build ? "paused_after_an_unfinished_launch" : remembered ? "yes" : "nothing_yet");
    if (!may_build) WriteUnfinished(Unfinished::Next(unfinished));

    bool started = false, finished = false, released = false, told_first_frame = false, full = false;
    int64_t build_began = 0;
    int worker_count = 0;
    LUID card{};
    size_t noted = 0;
    int64_t noted_at = Now();
    for (;;) {
        std::deque<Pending> take;
        ComPtr<ID3D12Device> device;
        {
            std::unique_lock<std::mutex> lk(s.m);
            s.cv.wait_for(lk, std::chrono::milliseconds(released ? 2000 : 500), [&] { return !released && s.device; });
            take.swap(s.queue);
            s.queue_bytes = 0;
            device.Swap(s.device);
        }
        if (s.exiting.load(std::memory_order_acquire)) return;
        if (device && !released && !s.stopped.load(std::memory_order_acquire)) {
            const LUID on = device->GetAdapterLuid();
            if (started) { // the first one was only a look at a card: what is left goes to the device the game uses
                s.run.fetch_add(1, std::memory_order_acq_rel);
                WaitForWorkers();
                LetGoOfBuilt();
                const bool other_card = on.HighPart != card.HighPart || on.LowPart != card.LowPart;
                for (size_t i = 0; i < s.job_count; ++i) { // the driver keeps what it built per card, not per device
                    uint8_t failed = kFailed, built = kBuilt;
                    s.jobs[i].state.compare_exchange_strong(failed, kWaiting, std::memory_order_acq_rel);
                    if (other_card) s.jobs[i].state.compare_exchange_strong(built, kWaiting, std::memory_order_acq_rel);
                }
                s.next.store(0);
                s.failed_in_a_row.store(0);
                na::eventlog::Emit("pipelines_ahead", "the game uses another device (%s card): built=%u so far, the rest goes there",
                                   other_card ? "another" : "the same", s.built.load());
            }
            started = true;
            finished = false;
            card = on;
            const int logical = static_cast<int>(std::thread::hardware_concurrency());
            worker_count = may_build && remembered ? (std::min)(kMostWorkers, (std::max)(1, logical / 2)) : 0;
            if (worker_count) {
                WriteUnfinished(Unfinished::Next(unfinished));
                s.building.store(true, std::memory_order_release);
                if (!build_began) build_began = Now();
                worker_count = StartWorkers(worker_count, device);
            }
        }
        device.Reset();
        if (started && !finished && s.workers.load(std::memory_order_acquire) == 0) {
            finished = true;
            BuildingIsOver();
            if (worker_count) {
                na::eventlog::Emit("pipelines_ahead", "built=%u of=%zu failed=%u game_was_first=%u threads=%d took_ms=%.0f before_first_frame=%d",
                                   s.built.load(), remembered, s.failed.load(), s.game_first.load(), worker_count,
                                   Ms(s.last_built_at.load() - build_began), s.first_frame.load() ? 0 : 1);
            }
        }

        // What the game made that was not known yet.
        if (!take.empty() && !full) {
            std::vector<Store::NewBlob> blobs;
            std::vector<Store::NewRecipe> recipes;
            for (Pending& p : take) {
                if (last.count(p.recipe.key)) continue; // asked for while the file was still being read
                for (auto& b : p.blobs) if (stored_blobs.insert(b.key).second) blobs.push_back(std::move(b));
                last[p.recipe.key] = session;
                recipes.push_back(std::move(p.recipe));
            }
            if (!recipes.empty()) {
                if (store.Append(blobs, recipes)) s.new_recipes.fetch_add(static_cast<uint32_t>(recipes.size()), std::memory_order_relaxed);
                else {
                    full = true;
                    na::eventlog::Emit("pipelines_ahead", "nothing more is saved: mb=%.1f recipes=%zu (full, or the disk refused)",
                                       static_cast<double>(store.Bytes()) / 1048576.0, store.Recipes());
                }
            }
        }
        take.clear();
        if (!s.first_frame.load(std::memory_order_acquire)) continue;

        const double since_first = Ms(Now() - s.first_frame_at.load());
        if (!told_first_frame) {
            told_first_frame = true;
            const uint32_t asked = s.asked.load(), ready = s.ready.load();
            na::eventlog::Emit("pipelines_ahead", "first_frame asked=%u ready=%u waited_ms{ready=%.0f others=%.0f} new=%u left_out=%u", asked, ready,
                               Ms(s.ready_ticks.load()), Ms(s.other_ticks.load()), s.new_recipes.load(), s.left_out.load());
        }
        if (!released && (finished || !started) && since_first > 10000.0) {
            released = started = finished = true;
            LetGoOfBuilt();
            { std::lock_guard<std::mutex> lk(s.m); for (size_t i = 0; i < s.job_count; ++i) s.jobs[i].recipe = nullptr; }
            s.contents = {};
            ForgetOldGames(all, folder);
        }
        // Which ones were used: noted when that changed, twice a minute at most. Only a launch that got as
        // far as drawing counts as a session.
        if (since_first > 5000.0 && Ms(Now() - noted_at) > 30000.0) {
            noted_at = Now();
            std::vector<Key> used;
            {
                std::lock_guard<std::mutex> lk(s.m);
                if (s.asked_for.size() != noted) used.assign(s.asked_for.begin(), s.asked_for.end());
            }
            if (!used.empty()) {
                noted = used.size();
                for (const Key& k : used) if (const auto it = last.find(k); it != last.end()) it->second = session;
                store.SaveUses(session, last);
            }
        }
        const auto now_ms = static_cast<int64_t>(Ms(Now()));
        if (released && noted && tidy.Due(now_ms, store.Bytes(), store.Recipes())) {
            const size_t before = store.Recipes();
            const uint64_t was = store.Bytes();
            const bool ok = store.Tidy(stored_blobs);
            tidy.Tried(now_ms, ok, store.Bytes(), store.Recipes());
            if (store.Bytes() < was) full = false; // there is room again
            na::eventlog::Emit("pipelines_ahead", "%s: recipes=%zu was=%zu mb=%.1f", ok ? "tidied" : "NOT tidied, the disk refused",
                               store.Recipes(), before, static_cast<double>(store.Bytes()) / 1048576.0);
        }
    }
}
void Keeper()
{
    try { Keep(); return; } catch (...) {} // no memory left: the game goes on without this
    Stop();
    WaitForWorkers();
    BuildingIsOver();
}

template <typename Desc>
void AskedFor(const std::vector<uint8_t>& root, const Desc& d, int64_t began)
try {
    Shared& s = S();
    if (!s.on.load(std::memory_order_relaxed) || s.exiting.load(std::memory_order_relaxed)) return;
    const int64_t took = Now() - began;
    Writer w;
    if (!Write(w, root, d)) { s.left_out.fetch_add(1, std::memory_order_relaxed); return; }
    const Key key = Fingerprint(w.bytes.data(), w.bytes.size());
    s.asked.fetch_add(1, std::memory_order_relaxed);
    uint32_t index = kNew;
    bool is_new = false;
    {
        std::lock_guard<std::mutex> lk(s.m);
        s.asked_for.insert(key);
        const auto it = s.known.find(key);
        if (it != s.known.end()) index = it->second;
        else if (s.queue_bytes < kQueueBytes) { s.known.emplace(key, kNew); is_new = true; }
    }
    bool ready = false;
    if (index != kNew) {
        Job& job = s.jobs[index];
        uint8_t waiting = kWaiting;
        if (job.state.compare_exchange_strong(waiting, kGameFirst, std::memory_order_acq_rel)) s.game_first.fetch_add(1, std::memory_order_relaxed);
        else ready = job.state.load(std::memory_order_acquire) == kBuilt && job.built_at.load(std::memory_order_relaxed) <= began;
    }
    if (ready) s.ready.fetch_add(1, std::memory_order_relaxed);
    (ready ? s.ready_ticks : s.other_ticks).fetch_add(took, std::memory_order_relaxed);
    if (!is_new) return;
    Pending p;
    p.recipe.key = key;
    uint64_t bytes = w.bytes.size();
    for (const auto& b : w.blobs) {
        const auto* from = static_cast<const uint8_t*>(b.data);
        p.recipe.uses.push_back(b.key);
        p.blobs.push_back({b.key, std::vector<uint8_t>(from, from + b.size)});
        bytes += b.size;
    }
    p.recipe.body = std::move(w.bytes);
    std::lock_guard<std::mutex> lk(s.m);
    s.queue_bytes += bytes;
    s.queue.push_back(std::move(p));
} catch (...) { // on the game's thread: without memory for it, this pipeline is simply not remembered
    S().left_out.fetch_add(1, std::memory_order_relaxed);
}

} // namespace

int64_t Now()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
void Enable()
{
    if (S().on.exchange(true)) return;
    try { std::thread(Keeper).detach(); } catch (...) { S().on.store(false); }
}
void Stop()
{
    Shared& s = S();
    if (!s.on.exchange(false)) return;
    { std::lock_guard<std::mutex> lk(s.m); s.stopped.store(true, std::memory_order_release); }
    s.cv.notify_all();
    na::eventlog::Emit("pipelines_ahead", "stopped: built=%u", s.built.load());
}
bool Enabled() { return S().on.load(std::memory_order_relaxed); }
void DeviceReady(ID3D12Device* device, const Create& create, bool made_a_pipeline)
{
    Shared& s = S();
    if (!device || !s.on.load(std::memory_order_relaxed) || s.device_sure.load(std::memory_order_relaxed)) return;
    {
        std::lock_guard<std::mutex> lk(s.m);
        const bool build_here = s.choice.Offer(device, made_a_pipeline);
        if (made_a_pipeline) s.device_sure.store(true, std::memory_order_relaxed);
        if (!build_here) return;
        s.device = device;
        if (!s.create.root) s.create = create; // the same calls for every device; workers may be reading them
    }
    s.cv.notify_all();
}
void Asked(const std::vector<uint8_t>& root, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d, int64_t began) { AskedFor(root, d, began); }
void Asked(const std::vector<uint8_t>& root, const D3D12_COMPUTE_PIPELINE_STATE_DESC& d, int64_t began) { AskedFor(root, d, began); }
void Asked(const std::vector<uint8_t>& root, const D3D12_PIPELINE_STATE_STREAM_DESC& d, int64_t began) { AskedFor(root, d, began); }
void FirstFrame()
{
    Shared& s = S();
    if (s.first_frame.load(std::memory_order_relaxed)) return;
    s.first_frame_at.store(Now(), std::memory_order_relaxed);
    s.first_frame.store(true, std::memory_order_release);
}
void ProcessExiting()
{
    Shared& s = S();
    s.exiting.store(true, std::memory_order_release);
    if (s.building.exchange(false, std::memory_order_acq_rel)) DeleteFileW(s.unfinished.c_str()); // the player left, nothing went wrong
}

} // namespace na::pipelines
