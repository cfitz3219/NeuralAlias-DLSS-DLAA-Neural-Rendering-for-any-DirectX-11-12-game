#include "host_dx12/capture/j2_capture.hpp"
#include "host_dx12/background/efficiency.hpp"
#include "host_dx12/capture/capture_session.hpp"
#include "host_dx12/capture/referee_gpu.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/settings.hpp"

#include <windows.h>
#include <shlobj.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <mutex>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace na::capture::j2 {
namespace {

std::atomic<bool> flat_map_lighting_test{false};

enum PlaneIndex { kColor = 0, kDepth, kMotion, kOutput, kPresent, kPlaneCount };
const char* const kPlaneNames[kPlaneCount] = {"color", "depth", "motion", "dlssout", "present"};

struct Plane {
    ComPtr<ID3D12Resource> readback;   // owned by the slot; reused only when the slot is free
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    D3D12_RESOURCE_DESC desc{};
    UINT64 bytes = 0;
    bool valid = false;                // recorded for the slot's current use
};

enum class SlotState : uint8_t { Free, Recorded, Submitted, Ready, Writing, Retired };

struct Slot {
    SlotState state = SlotState::Free;
    Plane planes[kPlaneCount];
    Plane extra[kMaxExtra];
    const char* extra_name[kMaxExtra] = {};
    uint64_t present_closed = 0; // J2's last closed frame when the overlay's Present copy was taken
    ComPtr<ID3D12CommandAllocator> alloc; // the presented-image copy: this slot's own
    ComPtr<ID3D12GraphicsCommandList> list;
    Identity id{};
    uint32_t index = 0;          // frame number within the capture session
    uint32_t session = 0;
    UINT64 eval_fence = 0, present_fence = 0;
    uint64_t submit_ordinal = 0; // queue submission counter at submit
    uint64_t late_writes = 0;
    bool closed = false;         // J2 closed its frame at Present
    wchar_t dir[MAX_PATH] = {};
};

struct State {
    std::mutex m;
    std::atomic<bool> armed{false};
    std::atomic<ULONGLONG> start_at{0};
    uint32_t session = 0;
    uint32_t requested = 0;
    Stats stats{};
    ULONGLONG lighting_deadline = 0;
    ULONGLONG last_picture = 0; // when the armed capture last recorded a picture (its start, until the first one)
    wchar_t dir[MAX_PATH] = {};
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Fence> fence;
    UINT64 fence_next = 1;
    Slot slots[kSlots];
    // Detached: a joinable std::thread in a static object would terminate the process at
    // exit, and joining from DLL detach can deadlock on the loader lock.
    std::atomic<bool> writer_running{false};
    std::atomic<bool> stop{false};
    HANDLE wake = nullptr;
    std::vector<std::wstring> views; // shown pictures whose JPEG is still to be made (writer thread only)
    uint64_t last_closed = 0;
    // Per-frame notes (every frame, CPU only) and their flush into the capture directory.
    static constexpr size_t kNotes = 4096;
    FrameNote notes[kNotes];
    uint64_t notes_written = 0;      // total notes ever added
    uint64_t notes_flushed = 0;      // first note not yet in frames.csv
    ULONGLONG flush_until = 0;       // keep appending to frames.csv until then
    wchar_t notes_dir[MAX_PATH] = {};
    // Automatic triggers.
    bool auto_on = false;
    uint32_t auto_max = 0, auto_cooldown = 0, auto_sessions = 0;
    ULONGLONG auto_next = 0;
};
// Never destroyed (as frame_capture.cpp): its Slots' D3D12 copies would be released by the
// CRT at exit, after observe's tables are gone (c0000005, SE5 2026-11-02).
State& g = *new State;

bool ensure_device(ID3D12Device* dev)
{
    if (g.device) return g.device.Get() == dev;
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence)))) return false;
    g.device = dev;
    return true;
}

bool ensure_readback(Plane& p, ID3D12Resource* res)
{
    p.valid = false;
    if (!res) return false;
    const D3D12_RESOURCE_DESC d = res->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1) return false;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 total = 0;
    g.device->GetCopyableFootprints(&d, 0, 1, 0, &fp, nullptr, nullptr, &total);
    if (!total) return false;
    if (!p.readback || p.bytes != total) {
        p.readback.Reset();
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = total;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(g.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                     nullptr, IID_PPV_ARGS(&p.readback))))
            return false;
        p.bytes = total;
    }
    p.desc = d;
    p.footprint = fp;
    return true;
}

// state -> COPY_SOURCE, copy subresource 0 into the slot's readback, back to state.
void record_copy(ID3D12GraphicsCommandList* l, ID3D12Resource* res, D3D12_RESOURCE_STATES state, Plane& p)
{
    D3D12_RESOURCE_BARRIER b[2] = {};
    UINT nb = 0;
    if (state & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        b[nb].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; // finish the writer (DLSS) before copying
        b[nb++].UAV.pResource = res;
    }
    if (state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        b[nb].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[nb].Transition.pResource = res;
        b[nb].Transition.Subresource = 0;
        b[nb].Transition.StateBefore = state;
        b[nb++].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    }
    if (nb) l->ResourceBarrier(nb, b);
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = res;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    dst.pResource = p.readback.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = p.footprint;
    l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    if (state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        D3D12_RESOURCE_BARRIER back{};
        back.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        back.Transition.pResource = res;
        back.Transition.Subresource = 0;
        back.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        back.Transition.StateAfter = state;
        l->ResourceBarrier(1, &back);
    }
    p.valid = true;
}

Slot* slot_of(uint32_t token)
{
    if (!token || token > kSlots) return nullptr;
    return &g.slots[token - 1];
}

// An armed capture costs something in every frame (on DX11 the frame is recorded on the game's own thread meanwhile), so one
// that gets no picture any more ends by itself: DLSS was switched off, or stands where nobody records it.
constexpr ULONGLONG kNoPictureMs = 60000;

// Call under g.m.
void give_up_locked()
{
    if (!g.armed.load() || GetTickCount64() < g.last_picture + kNoPictureMs) return;
    g.armed.store(false, std::memory_order_release);
    na::eventlog::Emit("capture", "j2 capture ended without its pictures: %u of %u came, none for %llu s (no free place %u times, errors %u)",
                       g.stats.recorded, g.requested, static_cast<unsigned long long>(kNoPictureMs / 1000), g.stats.dropped_busy, g.stats.errors);
}

// Call under g.m. A never-submitted evaluation must not lock the test buttons forever.
bool busy_locked()
{
    if (g.lighting_deadline && GetTickCount64() >= g.lighting_deadline) {
        g.armed.store(false, std::memory_order_release);
        return false;
    }
    if (g.armed.load()) return true;
    for (const auto& slot : g.slots)
        if (slot.session == g.session && slot.state != SlotState::Free && slot.state != SlotState::Retired)
            return true;
    return false;
}

// Closed slots that will not get a presented image any more become ready without it.
void release_unpresented(uint64_t newer_than)
{
    for (auto& s : g.slots)
        if (s.state == SlotState::Submitted && s.closed && s.id.present_ordinal < newer_than) {
            s.state = SlotState::Ready;
            if (s.session == g.session) ++g.stats.without_present;
        }
}

bool write_slot(const Slot& s, bool& storage_refused)
{
    bool saved = true;
    uint64_t on_disk[kPlaneCount + kMaxExtra] = {};
    wchar_t path[MAX_PATH + 64];
    for (int i = 0; i < kPlaneCount + static_cast<int>(kMaxExtra); ++i) {
        const Plane& p = i < kPlaneCount ? s.planes[i] : s.extra[i - kPlaneCount];
        const char* name = i < kPlaneCount ? kPlaneNames[i] : s.extra_name[i - kPlaneCount];
        if (!p.valid || !p.readback || !name) continue;
        swprintf_s(path, L"%05u-%S", s.index, name);
        void* mapped = nullptr;
        D3D12_RANGE range{0, static_cast<SIZE_T>(p.bytes)};
        if (FAILED(p.readback->Map(0, &range, &mapped)) || !mapped) {
            saved = false;
            continue;
        }
        const auto& layout = p.footprint.Footprint;
        const codec::Plane plane{static_cast<uint32_t>(p.desc.Format), static_cast<uint32_t>(p.desc.Width), p.desc.Height, layout.RowPitch, p.bytes};
        const SavedPicture picture = SavePicture(s.dir, path, plane, ContentOf(name), mapped,
                                                 (std::max)(std::fabs(s.id.mv_scale_x), std::fabs(s.id.mv_scale_y)));
        D3D12_RANGE none{0, 0};
        p.readback->Unmap(0, &none);
        if (picture.refused) {
            storage_refused = true;
            return false;
        }
        on_disk[i] = picture.bytes;
        if (!picture) saved = false;
        else if (i == kPresent) g.views.push_back(std::wstring(s.dir) + L"\\" + path);
    }
    const CaptureWriteGuard storage(s.dir, 128ull << 10); // the frame's description and its line in the index
    if (!storage) {
        storage_refused = true;
        return false;
    }
    const Identity& id = s.id;
    swprintf_s(path, L"%s\\%05u-meta.json", s.dir, s.index);
    FILE* fp = nullptr;
    if (_wfopen_s(&fp, path, L"wb") == 0 && fp) {
        std::fprintf(fp,
            "{\n  \"format\": \"na-j2-capture-1\",\n  \"storage\": \"nacap-1\",\n  \"exe\": \"%ls\",\n  \"pid\": %u,\n  \"index\": %u,\n  \"present_ordinal\": %llu,\n"
            "  \"submission\": %llu,\n  \"queue_submission\": %llu,\n  \"recording\": %llu,\n"
            "  \"view\": {\"color\": %llu, \"depth\": %llu, \"dlss_view_id\": %u, \"color_sub\": %u},\n"
            "  \"route\": %u,\n  \"route_mode\": %u,\n  \"history_generation\": %u,\n  \"insertion_signature\": %llu,\n"
            "  \"size\": [%u, %u],\n  \"color_format\": %u,\n  \"jitter_px\": [%.6f, %.6f],\n  \"mv_scale\": [%.4f, %.4f],\n"
            "  \"reset\": %u,\n  \"camera_cut\": %u,\n  \"preset\": %u,\n  \"sharpness\": %u,\n  \"debug_view\": %u,\n"
            "  \"late_writes\": %llu,\n  \"frame_closed\": %s,\n",
            ThisProcess().exe, ThisProcess().pid, s.index, (unsigned long long)id.present_ordinal, (unsigned long long)id.submission,
            (unsigned long long)s.submit_ordinal, (unsigned long long)id.recording,
            (unsigned long long)id.view_color, (unsigned long long)id.view_depth, id.view_id, id.color_sub,
            id.route, id.route_mode, id.history_generation, (unsigned long long)id.insertion_signature,
            id.width, id.height, id.color_format, id.jitter_x, id.jitter_y, id.mv_scale_x, id.mv_scale_y,
            id.reset, id.camera_cut, id.preset, id.sharpness, id.debug_view,
            (unsigned long long)s.late_writes, s.closed ? "true" : "false");
        // Pairing and the camera actually passed to the motion shader (2026-11-04).
        std::fprintf(fp, "  \"raster_jitter_px\": [%.6f, %.6f],\n  \"jitter_convention\": %u,\n  \"jitter_epoch\": %llu,\n",
            id.raster_jitter_x, id.raster_jitter_y, id.jitter_convention, (unsigned long long)id.jitter_epoch);
        std::fprintf(fp,"  \"capture_kind\": \"%s\",\n  \"evaluation_succeeded\": %s,\n",id.presentation_only?"hud_presentation":"evaluation",id.evaluation_succeeded?"true":"false");
        std::fprintf(fp, "  \"present_pairing\": \"%s\",\n  \"present_closed_frame\": %llu,\n  \"inputs_frame\": %llu,\n",
            id.owns_present ? "own_output" : (s.planes[kPresent].valid ? "overlay_present" : "none"),
            (unsigned long long)s.present_closed, (unsigned long long)id.inputs_frame);
        std::fprintf(fp, "  \"camera\": {\"valid\": %s, \"source\": %u, \"age\": %llu, \"offset\": %lld, \"param\": %lld, \"eye\": [%.9g, %.9g, %.9g],\n",
            id.camera_valid ? "true" : "false", id.camera_source, (unsigned long long)id.camera_age, (long long)id.camera_offset, (long long)id.camera_param,
            id.eye[0], id.eye[1], id.eye[2]);
        const auto mat = [&](const char* name, const double* m, const char* tail) {
            std::fprintf(fp, "    \"%s\": [", name);
            for (int i = 0; i < 16; ++i) std::fprintf(fp, "%s%.17g", i ? ", " : "", m[i]);
            std::fprintf(fp, "]%s\n", tail);
        };
        mat("vp_current_row", id.vp_cur, ",");
        mat("vp_previous_row", id.vp_prev, ",");
        mat("inv_vp_current_row", id.inv_vp_cur, "");
        std::fprintf(fp, "  },\n  \"referee_boundary\": %llu,\n  \"selection_version\": %llu,\n  \"tracker_restart\": %u,\n  \"cut_reason\": %u,\n  \"depth_reversed\": %u,\n  \"flow\": {\"ran\": %u, \"loosen\": %u, \"colour_jitter\": [%.6f, %.6f], \"convention\": %u, \"epoch\": %llu},\n",
            (unsigned long long)id.referee_boundary, (unsigned long long)id.selection_version, id.tracker_restart, id.cut_reason, id.depth_reversed, id.flow_ran, id.flow_loosen,
            id.flow_jitter_x,id.flow_jitter_y,id.flow_jitter_convention,(unsigned long long)id.flow_jitter_epoch);
        const auto& origin=id.motion_origin;
        std::fprintf(fp, "  \"motion_origin\": {\"v\":1,\"session\":%llu,\"id\":%llu,\"api\":%u,\"source\":%llu,\"previous\":%llu,\"frame\":%llu,"
                         "\"checks\":%u,\"active\":%u,\"no_pair\":%u,\"block\":[%u,%u]},\n",
            na::diag::MotionSession(),(unsigned long long)origin.id,unsigned(origin.api),(unsigned long long)origin.source,
            (unsigned long long)origin.previous,(unsigned long long)origin.frame,origin.checks,origin.active,
            unsigned(origin.no_pair),unsigned(origin.block_x),unsigned(origin.block_y));
        std::fprintf(fp, "  \"dlss\": {\"hdr\": %s, \"depth_inverted\": %s, \"auto_exposure\": %s, \"mv_lowres\": %s, \"mv_jittered\": %s, "
            "\"pre_exposure\": %.6g, \"exposure_scale\": %.6g, \"quality\": %u, \"bias_current_color\": %s, \"jitter_shifted\": %s},\n"
            "  \"game_motion_fed\": %s,\n  \"smear_mode\": %d,\n",
            id.dlss_hdr ? "true" : "false", id.dlss_depth_inverted ? "true" : "false", id.dlss_auto_exposure ? "true" : "false",
            id.dlss_mv_lowres ? "true" : "false", id.dlss_mv_jittered ? "true" : "false", id.dlss_pre_exposure, id.dlss_exposure_scale,
            id.dlss_quality, id.dlss_bias_mask ? "true" : "false", id.jitter_shifted ? "true" : "false",
            id.game_motion_fed ? "true" : "false", id.smear_mode);
        std::fprintf(fp,"  \"hud_probe\": {\"source\": %llu, \"generation\": %llu},\n",(unsigned long long)id.hud_probe_source,(unsigned long long)id.hud_probe_generation);
        std::fprintf(fp,"  \"entry_identity\": {\"pipeline\": %llu, \"root\": %llu, \"destination\": %llu, \"operation\": %llu, \"barrier\": %u, \"kind\": %u}, \"process_id\": %lu,\n  \"planes\": [\n",
            (unsigned long long)id.entry_pipeline,(unsigned long long)id.entry_root,(unsigned long long)id.entry_destination,
            (unsigned long long)id.entry_operation,id.entry_barrier,id.entry_kind,GetCurrentProcessId());
        bool first = true;
        for (int i = 0; i < kPlaneCount + static_cast<int>(kMaxExtra); ++i) {
            const Plane& p = i < kPlaneCount ? s.planes[i] : s.extra[i - kPlaneCount];
            const char* name = i < kPlaneCount ? kPlaneNames[i] : s.extra_name[i - kPlaneCount];
            if (!p.valid || !name) continue;
            std::fprintf(fp, "%s    {\"name\": \"%s\", \"width\": %llu, \"height\": %u, \"dxgi_format\": %u, \"row_pitch\": %u, \"bytes\": %llu, \"bytes_on_disk\": %llu}",
                         first ? "" : ",\n", name, (unsigned long long)p.desc.Width, p.desc.Height,
                         static_cast<unsigned>(p.desc.Format), p.footprint.Footprint.RowPitch, (unsigned long long)p.bytes,
                         (unsigned long long)on_disk[i]);
            first = false;
        }
        std::fprintf(fp, "\n  ]\n}\n");
        if (std::ferror(fp)) saved = false;
        if (std::fclose(fp) != 0) saved = false;
    } else {
        saved = false;
    }
    swprintf_s(path, L"%s\\index.csv", s.dir);
    fp = nullptr;
    if (_wfopen_s(&fp, path, L"ab") == 0 && fp) {
        if (s.index == 0)
            std::fprintf(fp, "index,present_ordinal,submission,route,route_mode,generation,signature,jitter_x,jitter_y,reset,camera_cut,late_writes,present\n");
        std::fprintf(fp, "%u,%llu,%llu,%u,%u,%u,%llu,%.6f,%.6f,%u,%u,%llu,%u\n", s.index, (unsigned long long)id.present_ordinal,
                     (unsigned long long)id.submission, id.route, id.route_mode, id.history_generation,
                     (unsigned long long)id.insertion_signature, id.jitter_x, id.jitter_y, id.reset, id.camera_cut,
                     (unsigned long long)s.late_writes, s.planes[kPresent].valid ? 1u : 0u);
        if (std::ferror(fp)) saved = false;
        if (std::fclose(fp) != 0) saved = false;
    } else {
        saved = false;
    }
    return saved;
}

// Appends notes not yet written to <notes_dir>\\frames.csv (writer thread only).
void flush_notes()
{
    FrameNote copy[256];
    size_t n = 0;
    wchar_t dir[MAX_PATH];
    {
        std::lock_guard<std::mutex> lock(g.m);
        if (!g.notes_dir[0] || GetTickCount64() > g.flush_until) return;
        if (g.notes_written > g.notes_flushed + State::kNotes) g.notes_flushed = g.notes_written - State::kNotes; // overwritten
        while (g.notes_flushed < g.notes_written && n < 256) copy[n++] = g.notes[g.notes_flushed++ % State::kNotes];
        wcsncpy_s(dir, g.notes_dir, _TRUNCATE);
    }
    if (!n) return;
    wchar_t path[MAX_PATH + 32];
    swprintf_s(path, L"%s\\frames.csv", dir);
    const bool header = GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES;
    FILE* fp = nullptr;
    if (_wfopen_s(&fp, path, L"ab") != 0 || !fp) return;
    if (header) std::fprintf(fp, "frame,tick_ms,dlss,reset,jitter_x,jitter_y,sel_depth,sel_color,sel_version,camera_source,camera_age,eye_x,eye_y,eye_z,why\n");
    for (size_t i = 0; i < n; ++i) {
        const FrameNote& f = copy[i];
        std::fprintf(fp, "%llu,%llu,%u,%u,%.6f,%.6f,%llu,%llu,%llu,%u,%llu,%.9g,%.9g,%.9g,\"%s\"\n", (unsigned long long)f.frame,
                     (unsigned long long)f.tick_ms, f.dlss, f.reset, f.jitter_x, f.jitter_y, (unsigned long long)f.selection_depth,
                     (unsigned long long)f.selection_color, (unsigned long long)f.selection_version, f.camera_source,
                     (unsigned long long)f.camera_age, f.eye[0], f.eye[1], f.eye[2], f.why);
    }
    std::fclose(fp);
}

// The copies of a capture lie in the PC's memory, up to 256 MB a slot and 2 GB in all. They are kept while pictures still come, so
// that no frame waits for new ones, and given back shortly after the last: until 2026-12-29 they stayed until the game was closed.
// A free slot has no work on the card (its fences were seen, or its list was never sent).
constexpr ULONGLONG kKeepCopiesMs = 3000;
void give_back_copies()
{
    std::vector<ComPtr<ID3D12Resource>> gone; // let go of outside the lock: every frame of the game takes it
    uint64_t bytes = 0;
    {
        std::lock_guard<std::mutex> lock(g.m);
        if (g.armed.load() || GetTickCount64() < g.last_picture + kKeepCopiesMs) return;
        const auto take = [&](Plane& p) {
            if (!p.readback) return;
            bytes += p.bytes;
            gone.push_back(std::move(p.readback));
            p.bytes = 0;
            p.valid = false;
        };
        for (auto& s : g.slots) {
            if (s.state != SlotState::Free) continue;
            for (auto& p : s.planes) take(p);
            for (auto& p : s.extra) take(p);
        }
    }
    if (gone.empty()) return;
    const size_t count = gone.size();
    gone.clear();
    na::eventlog::Emit("capture", "given back: %llu MB of the PC's memory, %zu picture copies", static_cast<unsigned long long>(bytes >> 20), count);
}

void writer_main()
{
    na::background::PreferEfficiencyCores(); // our own background thread: efficiency cores preferred (background/efficiency.hpp)
    while (!g.stop.load()) {
        WaitForSingleObject(g.wake, 100);
        {
            std::lock_guard<std::mutex> lock(g.m);
            if (g.lighting_deadline && GetTickCount64() >= g.lighting_deadline)
                g.armed.store(false, std::memory_order_release);
            give_up_locked();
        }
        flush_notes();
        for (;;) {
            Slot* next = nullptr;
            {
                std::lock_guard<std::mutex> lock(g.m);
                if (!g.fence) break;
                const UINT64 done = g.fence->GetCompletedValue(); // non-blocking; never on the render thread
                if (done == UINT64_MAX) break; // device removed: nothing will complete
                for (auto& s : g.slots) {
                    if (s.state != SlotState::Ready) continue;
                    if (done < s.eval_fence || done < s.present_fence) continue;
                    if (!next || s.index < next->index) next = &s;
                }
                if (next) next->state = SlotState::Writing;
            }
            if (!next) {
                give_back_copies();
                // Nothing waits for its slot: make one shown picture viewable, then look again.
                if (g.views.empty() || g.armed.load() || g.stop.load()) break;
                SavePictureView(g.views.front());
                g.views.erase(g.views.begin());
                continue;
            }
            bool storage_refused = false;
            const bool saved = write_slot(*next, storage_refused); // only the writer touches a Writing slot
            std::lock_guard<std::mutex> lock(g.m);
            next->state = SlotState::Free;
            if (next->session == g.session) {
                if (saved) ++g.stats.written;
                else ++g.stats.errors;
                if (storage_refused && g.armed.exchange(false))
                    na::eventlog::Emit("capture", "j2 stopped requesting frames: capture storage reserve reached");
                // The tester, build fb0d69cd: "the captures no longer show if the capture was successful", and
                // the log said nothing either. The log now says when a capture's last frame is on disk.
                if (g.stats.requested && g.stats.written + g.stats.errors == g.stats.requested)
                    na::eventlog::Emit("capture", "j2 capture finished: %u of %u frames saved, %u errors", g.stats.written, g.stats.requested, g.stats.errors);
            }
        }
    }
    g.writer_running.store(false);
}

} // namespace

static void start_locked(uint32_t frames, const wchar_t* dir, uint32_t delay_ms, LightingTrial trial)
{
    wcsncpy_s(g.dir, dir, _TRUNCATE);
    CreateDirectoryW(g.dir, nullptr);
    TagDir(g.dir, "j2");
    ++g.session;
    g.requested = (std::min)(frames, kMaxFrames);
    const Stats keep = g.stats;
    g.stats = Stats{};
    g.stats.requested = g.requested;
    g.stats.retired = keep.retired; // retired slots stay retired for the process
    g.last_picture = g.start_at = GetTickCount64() + delay_ms;
    g.stats.lighting_trial = trial;
    g.lighting_deadline = trial == LightingTrial::None ? 0 : g.start_at.load() + kLightingWindowMs;
    // Per-frame notes: the 512 frames before the request too, then everything until 30 s after.
    wcsncpy_s(g.notes_dir, g.dir, _TRUNCATE);
    g.notes_flushed = g.notes_written > 512 ? g.notes_written - 512 : 0;
    g.flush_until = g.start_at + 30000;
    if (!g.wake) g.wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g.writer_running.load()) {
        g.stop.store(false);
        g.writer_running.store(true);
        std::thread(&writer_main).detach();
    }
    g.armed.store(true, std::memory_order_release);
}

void Request(uint32_t frames, const wchar_t* dir, uint32_t delay_ms)
{
    if (!dir || !frames) return;
    std::lock_guard<std::mutex> lock(g.m);
    if (g.stats.lighting_trial != LightingTrial::None && busy_locked()) return;
    start_locked(frames, dir, delay_ms, LightingTrial::None);
}

void SetFlatMapLightingTest(bool enabled) { flat_map_lighting_test.store(enabled); }
bool FlatMapLightingTest() { return flat_map_lighting_test.load(); }

TrialStart StartLightingTrial(LightingTrial trial)
{
    wchar_t dir[MAX_PATH];
    std::lock_guard<std::mutex> lock(g.m);
    if (busy_locked()) return TrialStart::Busy;
    const wchar_t* kind;
    switch (trial) {
    case LightingTrial::Still: kind = L"j2-lighting-still"; break;
    case LightingTrial::Turn1: kind = L"j2-lighting-turn1"; break;
    case LightingTrial::Turn2: kind = L"j2-lighting-turn2"; break;
    case LightingTrial::Slide:
        if (!FlatMapLightingTest()) return TrialStart::NotApplicable;
        kind = L"j2-lighting-slide";
        break;
    default: return TrialStart::NotApplicable;
    }
    if (!MakeDir(kind, dir, MAX_PATH, true, EstimateCaptureBytes(kLightingFrames)))
        return TrialStart::FolderUnavailable;
    start_locked(kLightingFrames, dir, kLightingDelayMs, trial);
    return TrialStart::Started;
}

bool RequestTimestamped(uint32_t frames, uint32_t delay_ms)
{
    wchar_t dir[MAX_PATH];
    if (!frames) return false;
    std::lock_guard<std::mutex> lock(g.m);
    if (g.stats.lighting_trial != LightingTrial::None && busy_locked()) return false;
    if (!MakeDir(L"j2", dir, MAX_PATH, false, EstimateCaptureBytes(frames))) return false;
    start_locked(frames, dir, delay_ms, LightingTrial::None);
    na::eventlog::Emit("capture", "j2 capture started: %u frames to %ls", frames, dir);
    return true;
}

bool Armed()
{
    return g.armed.load(std::memory_order_acquire) && GetTickCount64() >= g.start_at.load(std::memory_order_relaxed);
}

// The capture's token is 1..kSlots in the low byte; the referee uses the high 24 bits.
constexpr uint32_t kOwnMask = 0xff, kRefereeShift = 8;

uint32_t RecordReferee(ID3D12GraphicsCommandList* list, const Planes& p, const Identity& id,
                       uint32_t render_w, uint32_t render_h, uint32_t output_w, uint32_t output_h,
                       na::referee::shadow::Context context)
{
    if (id.presentation_only || id.owns_present) return 0;
    na::referee::gpu::Evaluation e;
    e.color = p.color; e.color_state = p.color_state;
    e.motion = p.motion; e.motion_state = p.motion_state;
    e.output = p.output; e.output_state = p.output_state;
    e.present_ordinal = id.present_ordinal;
    e.render_w = render_w; e.render_h = render_h;
    e.output_w = output_w; e.output_h = output_h;
    e.mv_jittered = id.dlss_mv_jittered;
    e.mv_display_res = !id.dlss_mv_lowres;
    e.jitter_x = id.jitter_x; e.jitter_y = id.jitter_y;
    e.scene_jitter_amount = id.referee_jitter_amount;
    e.mv_scale_x = id.mv_scale_x; e.mv_scale_y = id.mv_scale_y;
    e.reset = id.reset != 0;
    context.width = render_w;
    context.height = render_h;
    e.context = context;
    return na::referee::gpu::Record(list, e) << kRefereeShift;
}

bool RefereeWanted() { return na::referee::gpu::Wanted(); }

uint32_t RecordEvaluation(ID3D12GraphicsCommandList* list, const Planes& p, const Identity& id)
{
    if (!Armed() || !list) return 0;
    if(!p.color||!p.output||(!id.presentation_only&&(!p.depth||!p.motion)))return 0;
    std::lock_guard<std::mutex> lock(g.m);
    if (!Armed()) return 0; // another request may have replaced a session before the lock
    if (g.stats.lighting_trial != LightingTrial::None) {
        if (GetTickCount64() >= g.lighting_deadline) { g.armed.store(false); return 0; }
        if (id.presentation_only || !id.evaluation_succeeded) return 0;
    }
    if (g.stats.recorded >= g.requested) { g.armed.store(false); return 0; }
    ComPtr<ID3D12Device> dev;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(&dev))) || !ensure_device(dev.Get())) { ++g.stats.errors; return 0; }
    Slot* s = nullptr;
    for (auto& c : g.slots) if (c.state == SlotState::Free) { s = &c; break; }
    if (!s) { ++g.stats.dropped_busy; return 0; } // never wait: the frame is skipped, counted
    ID3D12Resource* res[4] = {p.color, p.depth, p.motion, p.output};
    const D3D12_RESOURCE_STATES st[4] = {p.color_state, p.depth_state, p.motion_state, p.output_state};
    for (int i = 0; i < 4; ++i){
        if(!res[i]){s->planes[i].valid=false;continue;}
        if (!ensure_readback(s->planes[i], res[i])) { ++g.stats.errors; return 0; }
    }
    for (int i = 0; i < 4; ++i)if(res[i])record_copy(list, res[i], st[i], s->planes[i]);
    s->planes[kPresent].valid = false;
    // Extra planes within a per-slot byte budget (the team 20cddb8: bounded, never GB of GPU copies).
    constexpr UINT64 kSlotBudget = 256ull << 20;
    UINT64 used = 0;
    for (int i = 0; i < 4; ++i) if(s->planes[i].valid) used += s->planes[i].bytes;
    for (uint32_t i = 0; i < kMaxExtra; ++i) { s->extra[i].valid = false; s->extra_name[i] = nullptr; }
    for (uint32_t i = 0; g.stats.lighting_trial == LightingTrial::None && i < p.extra_count && i < kMaxExtra; ++i) {
        const ExtraPlane& x = p.extra[i];
        if (!x.res || !x.name) continue;
        if (!ensure_readback(s->extra[i], x.res)) { ++g.stats.extra_skipped; continue; }
        if (used + s->extra[i].bytes > kSlotBudget) { s->extra[i].valid = false; ++g.stats.extra_skipped; continue; }
        used += s->extra[i].bytes;
        record_copy(list, x.res, x.state, s->extra[i]);
        s->extra_name[i] = x.name;
    }
    s->state = SlotState::Recorded;
    s->id = id;
    na::diag::RequestMotionTrace(id.motion_origin.id);
    s->index = g.stats.recorded++;
    g.last_picture = GetTickCount64();
    s->session = g.session;
    s->eval_fence = s->present_fence = 0;
    s->submit_ordinal = 0;
    s->late_writes = 0;
    s->closed = false;
    s->present_closed = 0;
    wcsncpy_s(s->dir, g.dir, _TRUNCATE);
    if (g.stats.recorded >= g.requested) g.armed.store(false, std::memory_order_release);
    return static_cast<uint32_t>(s - g.slots) + 1;
}

void Submitted(uint32_t token, ID3D12CommandQueue* queue, uint64_t submission, uint8_t tools, uint8_t applied)
{
    na::referee::gpu::Submitted(token >> kRefereeShift, queue, tools, applied);
    token &= kOwnMask;
    if (!token) return;
    std::lock_guard<std::mutex> lock(g.m);
    Slot* s = slot_of(token);
    if (!s || s->state != SlotState::Recorded || !queue || !g.fence) return;
    s->eval_fence = g.fence_next++;
    queue->Signal(g.fence.Get(), s->eval_fence);
    s->submit_ordinal = submission;
    s->state = s->id.owns_present ? SlotState::Ready : SlotState::Submitted; // its output IS the presented picture
    if (s->session == g.session) ++g.stats.submitted;
    if (s->id.owns_present && g.wake) SetEvent(g.wake);
}

void Discard(uint32_t token, bool may_still_run)
{
    na::referee::gpu::Discard(token >> kRefereeShift, may_still_run);
    token &= kOwnMask;
    if (!token) return;
    std::lock_guard<std::mutex> lock(g.m);
    Slot* s = slot_of(token);
    if (!s || s->state != SlotState::Recorded) return;
    if (may_still_run) {
        // Its copies may still execute at an unknown time: never hand these readbacks out again.
        s->state = SlotState::Retired;
        ++g.stats.retired;
    } else {
        s->state = SlotState::Free; // the list is reset before any GPU use
        if (s->session == g.session) ++g.stats.discarded;
    }
}

void OnFrameClosed(uint64_t present_ordinal, uint64_t late_writes)
{
    std::lock_guard<std::mutex> lock(g.m);
    g.last_closed = present_ordinal;
    release_unpresented(present_ordinal);
    for (auto& s : g.slots)
        if (s.state == SlotState::Submitted && !s.closed && s.id.present_ordinal == present_ordinal) {
            s.closed = true;
            s.late_writes = late_writes;
        }
    if (g.wake) SetEvent(g.wake);
}

bool NeedsPresentCapture(uint32_t token) { return (token & kOwnMask) != 0; }

void OnPresent(ID3D12CommandQueue* queue, ID3D12Resource* presented, ExecuteFn exec, na::referee::gpu::Presentation frame)
{
    if (!frame.presenter_owned) na::referee::gpu::OnPresent(frame, queue, presented, exec);
    std::lock_guard<std::mutex> lock(g.m);
    Slot* s = nullptr;
    for (auto& c : g.slots)
        if (c.state == SlotState::Submitted && c.closed && (!s || c.id.present_ordinal > s->id.present_ordinal)) s = &c;
    if (!s) return;
    if (queue && presented && exec && g.device) {
        // The slot's own allocator: free slots have no GPU work pending (writer freed them
        // only after their fences completed), so resetting it here never stalls.
        const D3D12_COMMAND_LIST_TYPE type = queue->GetDesc().Type;
        bool ok = true;
        if (!s->alloc) {
            ok = SUCCEEDED(g.device->CreateCommandAllocator(type, IID_PPV_ARGS(&s->alloc))) &&
                 SUCCEEDED(g.device->CreateCommandList(0, type, s->alloc.Get(), nullptr, IID_PPV_ARGS(&s->list)));
            if (ok) s->list->Close();
        }
        ok = ok && SUCCEEDED(s->alloc->Reset()) && SUCCEEDED(s->list->Reset(s->alloc.Get(), nullptr)) &&
             ensure_readback(s->planes[kPresent], presented);
        if (ok) {
            record_copy(s->list.Get(), presented, D3D12_RESOURCE_STATE_PRESENT, s->planes[kPresent]);
            ok = SUCCEEDED(s->list->Close());
        }
        if (ok) {
            ID3D12CommandList* one[] = {s->list.Get()};
            exec(queue, 1, one);
            s->present_fence = g.fence_next++;
            queue->Signal(g.fence.Get(), s->present_fence);
        } else {
            s->planes[kPresent].valid = false;
            if (s->session == g.session) ++g.stats.errors;
        }
    }
    if (s->session == g.session && !s->planes[kPresent].valid) ++g.stats.without_present;
    s->present_closed = g.last_closed;
    s->state = SlotState::Ready;
    release_unpresented(s->id.present_ordinal + 1);
    if (g.wake) SetEvent(g.wake);
}

void NoteFrame(const FrameNote& n)
{
    std::lock_guard<std::mutex> lock(g.m);
    FrameNote& d = g.notes[g.notes_written++ % State::kNotes];
    d = n;
    d.tick_ms = GetTickCount64();
}

void SetAutoTrigger(bool on, uint32_t max_sessions, uint32_t cooldown_ms)
{
    std::lock_guard<std::mutex> lock(g.m);
    g.auto_on = on; g.auto_max = max_sessions; g.auto_cooldown = cooldown_ms;
}

void ArmFromSettings()
{
    static std::atomic<bool> done{false};
    if (done.load(std::memory_order_relaxed) || done.exchange(true)) return;
    const auto& s = na::settings::Get();
    const uint32_t sessions = s.j2_capture_auto.load(std::memory_order_relaxed);
    SetAutoTrigger(sessions != 0, sessions, s.j2_capture_cooldown_s.load(std::memory_order_relaxed) * 1000u);
    if (const uint32_t after = s.j2_capture_after_s.load(std::memory_order_relaxed)) RequestTimestamped(s.j2_capture_frames.load(), after * 1000u);
}

void Trigger(const char* why, uint32_t frames)
{
    {
        std::lock_guard<std::mutex> lock(g.m);
        const ULONGLONG now = GetTickCount64();
        if (!g.auto_on || g.auto_sessions >= g.auto_max || now < g.auto_next || g.armed.load()) return;
        ++g.auto_sessions;
        g.auto_next = now + g.auto_cooldown;
        ++g.stats.triggers;
    }
    wchar_t dir[MAX_PATH];
    if (!MakeDir(L"j2", dir, MAX_PATH, false, EstimateCaptureBytes(frames))) return;
    Request(frames, dir, 0);
    wchar_t path[MAX_PATH + 32];
    swprintf_s(path, L"%s\\trigger.txt", dir);
    FILE* fp = nullptr;
    if (_wfopen_s(&fp, path, L"wb") == 0 && fp) { std::fprintf(fp, "%s\n", why ? why : ""); std::fclose(fp); }
}

Stats GetStats()
{
    std::lock_guard<std::mutex> lock(g.m);
    Stats snapshot = g.stats;
    snapshot.capture_busy = busy_locked();
    return snapshot;
}

const wchar_t* Directory() { return g.dir; }

void Shutdown()
{
    g.armed.store(false);
    if (g.writer_running.load()) {
        for (int i = 0; i < 40; ++i) { // let the writer drain completed slots
            bool busy = false;
            {
                std::lock_guard<std::mutex> lock(g.m);
                for (auto& s : g.slots) busy |= s.state == SlotState::Ready || s.state == SlotState::Writing;
            }
            if (!busy) break;
            SetEvent(g.wake);
            Sleep(50);
        }
        g.stop.store(true);
        SetEvent(g.wake);
        for (int i = 0; i < 40 && g.writer_running.load(); ++i) Sleep(25);
        if (g.writer_running.load()) return; // still writing: keep its objects alive
    }
    std::lock_guard<std::mutex> lock(g.m);
    for (auto& s : g.slots) s = Slot{};
    g.fence.Reset();
    g.device.Reset();
    g.fence_next = 1;
    if (g.wake) CloseHandle(g.wake);
    g.wake = nullptr;
}

} // namespace na::capture::j2
