#pragma once
#include "core/referee_recovery.hpp"
#include "core/referee_placement.hpp"
#include "core/referee_memory.hpp"
#include "core/referee_world_check.hpp"
#include "core/referee_kind.hpp"
#include "core/jitter_domain.hpp"
#include "core/anisotropic_auto.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/motion_origin.hpp"
#include "host_dx12/diag/referee_ledger.hpp"
#include "host_dx12/nr/nr_controls.hpp"
#include "host_dx12/settings.hpp"

#include <windows.h>
#include <atomic>
#include <cwctype>
#include <functional>
#include <mutex>
#include <optional>
#include <string>

namespace na::referee {
inline uint64_t EvaluationConfiguration(uint32_t preset, uint32_t cf, uint32_t df, bool hdr, bool reversed,
                                        int camera, bool measured, bool jitter, bool flow, uint32_t debug_jitter)
{
    const auto& set = settings::Get();
    const uint32_t configuration[] = {
        preset, uint32_t(cf), uint32_t(df), uint32_t(hdr), uint32_t(reversed),
        uint32_t(camera), uint32_t(measured), uint32_t(jitter), debug_jitter,
        set.j2_draw_replay.load(), set.j2_replay_movers.load(), set.j2_replay_budget.load(),
        uint32_t(set.j2_viewport_jitter.load()), uint32_t(set.j2_jitter_shift.load()), set.j2_jitter_r2.load(), set.j2_sharpness.load(),
        uint32_t(settings::DlaaMipBiasX100(set)), uint32_t(set.af_mode.load()), af::Global().Current(),
        set.motion_enabled.load(), settings::kObjectFlowLoosen, uint32_t(flow),
        // Twelve fixed numbers where a removed effect's settings were (its defaults), so a
        // configuration remembered by an earlier build still matches.
        0u, 100u, 2u, 500u, 1u, 1457u, 615u, 2000u, 0u, 2200u, 3300u, 850u,
        // Eleven more for the removed glow effect (its defaults), for the same reason.
        0u, 0u, 0u, 100u, 800u, 3000u, 1000u, 500u, 100u, 16000u, 1000u
    };
    uint64_t hash = 14695981039346656037ull;
    for (const auto value : configuration) hash = (hash ^ value) * 1099511628211ull;
    if (nr::Requested(set)) {
        for (uint64_t value : {nr::ReadLook(set).Signature(), uint64_t(set.nr_model.load()), uint64_t(set.nr_hdr_mode.load())})
            hash = (hash ^ value) * 1099511628211ull;
    }
    return hash;
}

// One line per trial transition, identical on both APIs: what the phase that
// just ended established, how many screen receipts it was offered, how many
// it could use and which gate refused the rest. `owner` names the caller.
inline void EmitTrialEvidence(const char* owner, uint64_t frame, const RouteTrial& trial)
{
    const auto& evidence = trial.Evidence();
    char refused[256] = "none";
    size_t at = 0;
    for (unsigned i = 0; i < evidence.refused.size(); ++i) {
        if (!evidence.refused[i] || at >= sizeof(refused) - 1) continue;
        const int wrote = std::snprintf(refused + at, sizeof(refused) - at, "%s%s:%u", at ? "," : "",
                                        TrialGateName(static_cast<TrialGate>(i)), evidence.refused[i]);
        if (wrote <= 0) break;
        at = (std::min)(sizeof(refused) - 1, at + size_t(wrote));
    }
    const auto decisive = evidence.Decisive();
    eventlog::Emit("referee_evidence",
        "owner=%s frame=%llu phase=%s now=%s outcome=%s receipts=%u used=%u decisive=%s retries=%u refused=%s frame_ms=%.2f/%.2f/%.2f",
        owner, (unsigned long long)frame, trial.EvidencePhase(), trial.Name(), TrialOutcomeName(trial.Outcome()),
        evidence.receipts, evidence.Used(),
        !evidence.receipts ? "no_receipt" : decisive == TrialGate::Count ? "none" : TrialGateName(decisive),
        trial.InconclusiveAttempts(), refused, trial.FrameMs(RouteTrial::Phase::Baseline),
        trial.FrameMs(RouteTrial::Phase::Candidate), trial.FrameMs(RouteTrial::Phase::ConfirmBaseline));
}

// VARIANT: referee/launch-memory (core/referee_memory.hpp)
// One small text file per game under the user's NeuralAlias folder. It is
// read once per launch and rewritten when a stage-recovery attempt ends, which
// happens a few times a session. Off until the host asks for it at start-up
// (Enable), so tests and tools never read or write it. Both API adapters go
// through AdvancePlacement below, so they share this one store and behave alike.
namespace memory {
struct Store {
    std::mutex m;
    bool enabled = false, dirty = false, saving = false, save_failed = false;
    bool (*submit)(std::function<void()>) = nullptr;
    Memory record, startup;
    std::wstring path;
    std::string game, runtime, build;
};
inline Store& State()
{
    static Store& store = *new Store; // process lifetime: nothing to destroy at exit
    return store;
}
// Size and last-write time of a file: changes when the game or the runtime is updated.
inline std::string FileIdentity(const wchar_t* path)
{
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!path[0] || !GetFileAttributesExW(path, GetFileExInfoStandard, &data)) return {};
    char text[64];
    std::snprintf(text, sizeof text, "%08lx%08lx-%08lx%08lx", data.nFileSizeHigh, data.nFileSizeLow,
                  data.ftLastWriteTime.dwHighDateTime, data.ftLastWriteTime.dwLowDateTime);
    return text;
}
// A fingerprint of the installed runtime file stays stable when the file is
// copied or reinstalled. It qualifies hints, never a live decision.
inline std::string BuildIdentity(const wchar_t* path)
{
    const HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};
    uint64_t hash = 14695981039346656037ull;
    unsigned char buffer[16384];
    DWORD bytes = 0;
    BOOL ok;
    while ((ok = ReadFile(file, buffer, sizeof buffer, &bytes, nullptr)) && bytes)
        for (DWORD i = 0; i < bytes; ++i) hash = (hash ^ buffer[i]) * 1099511628211ull;
    CloseHandle(file);
    if (!ok) return {};
    char text[40];
    std::snprintf(text, sizeof text, "binary-%016llx", static_cast<unsigned long long>(hash));
    return text;
}
inline void SaveProof(const Coordinator::ProvenRecipe& proof);
inline void LoadLocked(Store& store)
{
    std::string text;
    const HANDLE file = CreateFileW(store.path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        char bytes[Memory::max_encoded_bytes + 1];
        DWORD got = 0;
        if (ReadFile(file, bytes, sizeof bytes, &got, nullptr)) text.assign(bytes, got);
        CloseHandle(file);
    }
    const auto result = store.record.Decode(text, store.game, store.runtime, true);
    store.startup = store.record;
    constexpr const char* names[] = {"loaded", "missing", "invalid", "stale"};
    eventlog::Emit("referee_memory", "action=load result=%s why=%s", names[static_cast<unsigned>(result)],
        result == Memory::Load::Loaded ? "hints from an earlier launch of this game and runtime order the live attempts" :
        result == Memory::Load::Missing ? "first launch for this game: nothing remembered, discovery runs as usual" :
        result == Memory::Load::Stale ? "game or build identity changed; compatible recipe rows are hints only" :
                                        "the record could not be read: ignored, discovery runs as usual");
}
// Called once from host start-up, never from a presentation path: the record
// is read here and only the in-memory copy is used afterwards. `submit` is the
// host's existing background worker; every write to disk happens there.
inline void Enable(bool (*submit)(std::function<void()>))
{
    auto& store = State();
    std::lock_guard<std::mutex> lock(store.m);
    if (store.enabled) return;
    wchar_t game[MAX_PATH]{}, runtime[MAX_PATH]{};
    GetModuleFileNameW(nullptr, game, MAX_PATH);
    HMODULE self = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&FileIdentity), &self))
        GetModuleFileNameW(self, runtime, MAX_PATH);
    store.game = FileIdentity(game);
    store.runtime = FileIdentity(runtime);
    store.build = BuildIdentity(runtime);
    // Bind the installed binary to the build label already in the session
    // log. Reuse the startup fingerprint, never read the DLL on a game frame.
    eventlog::Emit("motion_runtime","v=1 session=%llu pid=%lu binary=%s checks=%u trace=%u repeat=%u",
        na::diag::MotionSession(),GetCurrentProcessId(),
        store.build.empty()?"unknown":store.build.c_str(),
        settings::Get().motion_checks.load(),unsigned(settings::Get().motion_trace.load()),
        unsigned(settings::Get().motion_repeat.load()));
    const wchar_t* user = settings::UserIniPath();
    if (store.game.empty() || store.runtime.empty() || !user || !user[0]) return;
    // The file is named by a hash of the game's full path: no path is stored inside it.
    uint64_t hash = 14695981039346656037ull;
    for (const wchar_t* c = game; *c; ++c) hash = (hash ^ uint64_t(towlower(*c))) * 1099511628211ull;
    std::wstring folder(user);
    const auto slash = folder.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return;
    wchar_t name[64];
    swprintf_s(name, L"referee-memory-%016llx.txt", static_cast<unsigned long long>(hash));
    store.path = folder.substr(0, slash + 1) + name;
    store.submit = submit;
    LoadLocked(store);
    store.enabled = true;
    if (store.build.empty()) return;
    referee_ledger::SetRecipeWriter(&SaveProof);
    jitter::Remembered().enabled.store(true, std::memory_order_release);
    for (const auto stage : {jitter::kStageFlow, jitter::kStageFinal}) {
        const auto id = stage == jitter::kStageFlow ? Control::FlowJitterConvention : Control::FinalJitterConvention;
        if (const auto* recipe = store.startup.Remembered(id, kLaneShared))
            if (recipe->value >= 1 && recipe->value <= 3) jitter::Remembered().Put(stage, 0, uint32_t(recipe->value));
    }
    jitter::OnRemember().store([](uint32_t stage, uint32_t convention) {
        if (stage == jitter::kStageFlow || stage == jitter::kStageFinal)
            referee_ledger::ObserveRecipe(stage == jitter::kStageFlow ? Control::FlowJitterConvention :
                                                                       Control::FinalJitterConvention,
                                          kLaneShared, convention);
    }, std::memory_order_release);
}
// Runs on the background worker. Writes the newest record; notes that arrive
// while it writes are picked up by the same job. A failed write keeps the
// counts in memory and is tried again after a later note.
inline void SaveJob()
{
    auto& store = State();
    for (;;) {
        std::string text;
        std::wstring path;
        {
            std::lock_guard<std::mutex> lock(store.m);
            if (!store.dirty) { store.saving = false; return; }
            text = store.record.Encode(store.game, store.runtime);
            path = store.path;
            store.dirty = false;
        }
        bool ok = text.empty();
        if (!ok) {
            // One temporary file per process: two running copies of a game never share it.
            wchar_t suffix[32];
            swprintf_s(suffix, L".%lu.tmp", static_cast<unsigned long>(GetCurrentProcessId()));
            const std::wstring temporary = path + suffix;
            const HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file != INVALID_HANDLE_VALUE) {
                DWORD wrote = 0;
                ok = WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &wrote, nullptr) && wrote == text.size();
                CloseHandle(file);
                ok = ok && MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
                if (!ok) DeleteFileW(temporary.c_str());
            }
        }
        std::lock_guard<std::mutex> lock(store.m);
        if (ok == store.save_failed)
            eventlog::Emit("referee_memory", "action=save result=%s why=%s", ok ? "saved" : "failed",
                ok ? "the record reached disk again" :
                     "the record could not be written: this launch keeps its counts in memory and tries again after the next result");
        store.save_failed = !ok;
        if (!ok) { store.saving = false; return; }
    }
}
// Presentation paths only ask the worker; they never touch the disk.
inline void ScheduleLocked(Store& store)
{
    if (!store.dirty || store.saving || store.save_failed || !store.submit) return;
    store.saving = true;
    if (!store.submit(&SaveJob)) store.saving = false;
}
inline void SaveProof(const Coordinator::ProvenRecipe& proof)
{
    auto& store = State();
    std::lock_guard<std::mutex> lock(store.m);
    if (!store.enabled || !store.record.Keep(proof.control, proof.lane, proof.value, proof.decision, store.build)) return;
    store.dirty = true;
    store.save_failed = false;
    ScheduleLocked(store);
    eventlog::Emit("referee_memory", "action=keep control=%s lane=%s value=%llu decision=%llu build=%s why=\"the verified recipe held through the calm interval\"",
        ControlName(proof.control), LaneName(proof.lane), static_cast<unsigned long long>(proof.value),
        static_cast<unsigned long long>(proof.decision), store.build.c_str());
}
// Named choices (core/referee_memory.hpp): a part outside the Coordinator's recipes (the flow engine
// verdict) remembers whether its choice held up, and asks at the next launch. Hints only.
inline void NoteChoice(bool dx12, const char* name, bool kept)
{
    auto& store = State();
    std::lock_guard<std::mutex> lock(store.m);
    if (!store.enabled || !store.record.NoteChoice(dx12, name, kept)) return;
    store.dirty = true;
    store.save_failed = false;
    ScheduleLocked(store);
    eventlog::Emit("referee_memory", "action=note api=%s choice=%s outcome=%s", dx12 ? "dx12" : "dx11", name, kept ? "held" : "did_not_hold");
}
constexpr Control RecoveryRecipe(FlickerStage stage)
{
    switch (stage) {
    case FlickerStage::Input: return Control::RecoveryInputRecipe;
    case FlickerStage::Reconstruction: return Control::RecoveryReconstructionRecipe;
    case FlickerStage::Composition: return Control::RecoveryCompositionRecipe;
    default: return Control::Count;
    }
}

// Give this launch's recovery the remembered order for each stage.
inline void Apply(StageRecovery& recovery)
{
    auto& store = State();
    std::lock_guard<std::mutex> lock(store.m);
    if (!store.enabled) return;
    ScheduleLocked(store); // a save the worker could not take earlier
    for (auto stage : {FlickerStage::Input, FlickerStage::Reconstruction, FlickerStage::Composition}) {
        const auto* recipe = store.startup.Remembered(RecoveryRecipe(stage), recovery.Dx12() ? 1u : 0u);
        const uint8_t preferred = recipe ? uint8_t(recipe->value) : store.startup.Preferred(recovery.Dx12(), stage);
        recovery.SetHints(stage, preferred, store.startup.Avoided(recovery.Dx12(), stage));
    }
}
// Record what a finished attempt established on the screen.
inline void Collect(StageRecovery& recovery, uint64_t frame)
{
    StageRecovery::Result result;
    if (!recovery.TakeResult(result)) return;
    const auto control = RecoveryRecipe(result.stage);
    const unsigned lane = recovery.Dx12() ? 1u : 0u;
    if (result.outcome == TrialOutcome::Improved)
        referee_ledger::ObserveRecipe(control, lane, uint64_t(result.tool));
    else
        referee_ledger::CancelRecipe(control, lane, uint64_t(result.tool));
    eventlog::Emit("referee_recovery_result", "frame=%llu api=%s first_stage=%s tool=%s outcome=%s reduction=%.4f tried_first_from_memory=%u",
                   (unsigned long long)frame, recovery.Dx12() ? "dx12" : "dx11", StageName(result.stage), ToolName(result.tool),
                   TrialOutcomeName(result.outcome), result.reduction, unsigned(result.hinted));
}
// Coverage still reads earlier records. The Coordinator writes a new mask
// only after the kept change has held through the quiet interval.
inline void Apply(CoverageTrial& coverage, unsigned lane)
{
    auto& store = State();
    std::lock_guard<std::mutex> lock(store.m);
    if (!store.enabled) return;
    const auto* recipe = store.startup.Remembered(Control::CoverageMove, lane);
    const uint32_t preferred = recipe && recipe->value < (1u << kLeftClasses) ? uint32_t(recipe->value) : 0;
    coverage.SetHints(preferred, store.startup.CoverageAvoided(lane == 1));
}
inline Memory::Hint ChoiceHint(bool dx12, const char* name)
{
    auto& store = State();
    std::lock_guard<std::mutex> lock(store.m);
    return store.enabled ? store.startup.ChoiceHint(dx12, name) : Memory::Hint::Unknown;
}
// The small world's inputs (core/referee_world_check.hpp): which way of giving a draw its full-size picture
// held up in this game before, so that way is looked at first at the next launch. Each API has its own.
inline const char* WorldInputsChoice(WorldInputs way)
{
    return way == WorldInputs::ByShader ? "world.inputs.by-shader" : way == WorldInputs::AsDrawn ? "world.inputs.as-drawn" : "world.inputs.corner";
}
inline std::optional<WorldInputs> PreferredWorldInputs(bool dx12)
{
    {
        auto& store = State();
        std::lock_guard<std::mutex> lock(store.m);
        if (const auto* recipe = store.startup.Remembered(Control::WorldRoute, dx12 ? 1u : 0u))
            if (recipe->value && recipe->value <= unsigned(WorldInputs::kCount)) return WorldInputs(recipe->value - 1);
    }
    for (uint8_t w = 0; w < uint8_t(WorldInputs::kCount); ++w)
        if (ChoiceHint(dx12, WorldInputsChoice(WorldInputs(w))) == Memory::Hint::Preferred) return WorldInputs(w);
    return std::nullopt;
}
// VARIANT: world/speed-trial (core/referee_world_verdict.hpp): what this game install showed at each level
// with the world drawn small, per API: "small" (kept after the timing trial) or "fold" with a short reason
// (mixed, new-input; "slower" from earlier builds is ignored). Read at the next launch: a remembered fold sends the level straight to the
// shaders method (no rehearsal, no comparison frames); a remembered small skips the timing trial. The newest
// verdict replaces the one before it. Delete the game's referee-memory file to have the level tried again.
struct RememberedWorld { bool known = false, kept_small = false; std::string code; }; // ("small" is a macro in the Windows headers)
inline std::string WorldVerdictPrefix(uint32_t level)
{
    char prefix[32];
    std::snprintf(prefix, sizeof prefix, "world.verdict.%u.", level);
    return prefix;
}
inline RememberedWorld RememberedWorldVerdict(bool dx12, uint32_t level)
{
    auto& store = State();
    std::lock_guard<std::mutex> lock(store.m);
    RememberedWorld r;
    if (!store.enabled) return r;
    const auto value = store.startup.ChoiceValue(dx12, WorldVerdictPrefix(level));
    if (value == "small") { r.known = r.kept_small = true; }
    else if (value.compare(0, 4, "fold") == 0) {
        r.known = true;
        r.code = value.size() > 5 ? value.substr(5) : "unknown";
    }
    return r;
}
inline void NoteWorldVerdict(bool dx12, uint32_t level, bool kept_small, const char* code)
{
    auto& store = State();
    std::lock_guard<std::mutex> lock(store.m);
    if (!store.enabled) return;
    const std::string value = kept_small ? std::string("small") : std::string("fold.") + (code && code[0] ? code : "unknown");
    if (!store.record.SetChoiceValue(dx12, WorldVerdictPrefix(level), value)) return;
    store.dirty = true;
    store.save_failed = false;
    ScheduleLocked(store);
    eventlog::Emit("referee_memory", "action=note api=%s choice=%s%s why=\"the world drawn small at this level was decided for this game\"",
                   dx12 ? "dx12" : "dx11", WorldVerdictPrefix(level).c_str(), value.c_str());
}

// The kind of frames this game shows (core/referee_kind.hpp): about the game, so one record for both APIs.
inline uint32_t RememberedKind()
{
    {
        auto& store = State();
        std::lock_guard<std::mutex> lock(store.m);
        if (const auto* recipe = store.startup.Remembered(Control::SceneTraits, kLaneShared))
            if (recipe->value < (1u << kTraits)) return uint32_t(recipe->value);
    }
    uint32_t traits = 0;
    char name[32];
    for (unsigned t = 0; t < kTraits; ++t) {
        std::snprintf(name, sizeof name, "kind.%s", TraitName(t));
        if (ChoiceHint(false, name) == Memory::Hint::Preferred) traits |= 1u << t;
    }
    return traits;
}

} // namespace memory

// Both API adapters poll the same bounded GPU mailbox after closing a frame.
// Each adapter supplies its own scratch sample under its existing render lock.
template<class Reader, class Accept>
void AdvancePlacement(PlacementTrial& placement, PlacementTrial::Scope scope, bool can_nominate, bool screen_proved,
                      bool candidate_submitted, StageRecovery& recovery, uint64_t frame, uint64_t now,
                      Reader read, Accept accept, TrialSample& sample, bool parity_seen = false)
{
    struct ReportPermit {
        StageRecovery& recovery;
        bool active;
        uint64_t value;
        FlickerStage stage;
        ~ReportPermit()
        {
            const bool still_active = recovery.Comparison().Active();
            const auto shown = uint64_t(recovery.ToolInUse());
            if (value && (value != shown || stage != recovery.Origin()))
                na::referee_ledger::CancelRecipe(memory::RecoveryRecipe(stage), recovery.Dx12() ? 1u : 0u, value);
            if (active != still_active || value != shown)
                na::referee_ledger::JudgeShared(Control::StageRecovery, shown, still_active);
        }
    } report{recovery, recovery.Comparison().Active(), uint64_t(recovery.ToolInUse()), recovery.Origin()};
    if (report.active && na::referee_ledger::Expired(Control::StageRecovery, kLaneShared)) {
        recovery.Suspend();
        return;
    }
    bool on_kept_route = false;
    // VARIANT: referee/proved-roles-kept
    // Both adapters offer `screen_proved` only for a rotating scene pair whose
    // two roles each reached the screen. With the parity signature also
    // recognized (referee_parity.hpp) the role-following route is kept at
    // once (core/referee_trial.hpp), upgrading a timed trial on the same
    // scope. Without the signature the timed trial below decides as before.
    if (can_nominate && screen_proved && parity_seen && !placement.KeptByStructure() &&
        (!placement.OwnsComparison() || placement.Matches(scope)) &&
        placement.KeepProvedRoles(scope, parity_seen, frame, now)) {
        recovery.Suspend();
        eventlog::Emit("referee_roles", "frame=%llu kept=1 incumbent_samples=%u why=%s", (unsigned long long)frame,
                       placement.IncumbentSamples(), placement.Comparison().Reason());
        return;
    }
    if (placement.OwnsComparison()) {
        if (!placement.Matches(scope)) {
            placement.Invalidate(now);
            recovery.Suspend();
            return;
        }
        on_kept_route = placement.AllowsStageRecovery();
        placement.Tick(now, candidate_submitted);
        if (!on_kept_route || !placement.AllowsStageRecovery()) {
            recovery.Suspend();
            const auto ticket = placement.Ticket(frame);
            if (ticket && read(ticket, sample)) {
                if (accept(sample, true, placement.UsesCandidate())) {
                    if (!placement.UsesCandidate()) placement.ObserveIncumbent(sample);
                    placement.Add(scope, ticket, sample, frame, now);
                } else placement.Refused(TrialGate::Scope);
            }
            return;
        }
    }
    const auto previous = recovery.Selected();
    const auto phase = recovery.Comparison().Current();
    const auto exhausted = recovery.Exhausted();
    const auto ticket = recovery.Ticket(frame);
    memory::Apply(recovery);
    recovery.Tick(now);
    memory::Collect(recovery, frame);
    if (!on_kept_route && !recovery.Busy() && can_nominate && screen_proved && placement.BeginVerified(scope, frame, now)) {
        recovery.Suspend();
        return;
    }
    const bool got = ticket && read(ticket, sample) && ticket == recovery.Ticket(sample.ordinal);
    if (got && on_kept_route) {
        if (!accept(sample, true, true)) return;
        // Maintain the original placement verdict against untouched frames.
        // If a second tool degrades the picture, its own trial restores this
        // route without taking the earlier improvement away.
        if (recovery.ToolInUse() == RecoveryTool::None) {
            placement.Add(scope, placement.Ticket(sample.ordinal), sample, frame, now);
            if (!placement.UsesCandidate()) { recovery.Suspend(); return; }
        }
    }
    if (got && !on_kept_route && !recovery.Busy() && can_nominate && accept(sample, false, false) &&
        placement.Begin(scope, sample, frame, now)) {
        recovery.Suspend();
        return;
    }
    if (got && !on_kept_route && previous == RecoveryTool::None) placement.ObserveIncumbent(sample);
    const auto permit = na::referee_ledger::Permission(Control::StageRecovery, kLaneShared);
    if (got) recovery.Add(ticket, sample, frame + 1, now, permit);
    memory::Collect(recovery, frame);
    const bool exhausted_now = exhausted != recovery.Exhausted();
    if (exhausted_now || previous != recovery.Selected() ||
        (recovery.Busy() && phase != recovery.Comparison().Current())) {

        const auto& trial = recovery.Comparison();
        const float total = on_kept_route && recovery.Busy() && trial.VerifiedReduction() >= 0.f &&
            recovery.Region() == placement.RecoveryRegion() && placement.RecoveryBaseline() > 0.f
            ? 1.f - trial.CandidateAffectedRegion() / placement.RecoveryBaseline() : -1.f;
        eventlog::Emit("referee_recovery",
            "frame=%llu first_stage=%s region=%u tool=%s phase=%s ruled_out=%u stops=%.3f/%.3f/%.3f reduction=%.4f total=%.4f why=%s",
            (unsigned long long)frame, StageName(recovery.Origin()), recovery.Region(),
            ToolName(recovery.Busy() ? recovery.Selected() : previous),
            exhausted_now ? "no_matching_tool" : recovery.Busy() ? trial.Name() : "restored",
            unsigned(recovery.Excluded()), trial.Baseline(), trial.Candidate(), trial.Confirmation(),
            recovery.Busy() ? trial.VerifiedReduction() : -1.f, total, recovery.Reason());
        if (!exhausted_now) EmitTrialEvidence("recovery", frame, trial);
    }
}
} // namespace na::referee
