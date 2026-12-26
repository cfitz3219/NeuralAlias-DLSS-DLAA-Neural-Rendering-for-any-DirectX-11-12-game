#pragma once
// Which game and process produced a capture folder (the team 2026-11-03: Anno captures kept
// landing in Sniper results because every game shares LocalAppData\NeuralAlias\captures).
// If the original volume is below its free-space reserve, an existing sibling captures-overflow
// folder (for example a junction to a dedicated directory on another disk) can receive the capture
// under the same reserve. Retention recognizes only recorder-generated sessions in these two folders.
// Each folder gets <kind>-YYYYMMDD-HHMMSS-<exe>-p<pid> as its name and a session.json with the
// exe, its full path, the pid and the process start time; results scripts select by those.
#include <cstddef>
#include <cstdint>
#include <string>

#include "host_dx12/capture/picture_file.hpp"

namespace na::capture {
struct Session {
    wchar_t exe[64] = {};        // file name without extension, e.g. "Anno1800"
    wchar_t path[260] = {};      // full path of the game executable
    uint32_t pid = 0;
    uint64_t started_utc = 0;    // process creation time, FILETIME (100 ns since 1601, UTC)
    char started_iso[32] = {};   // the same, "YYYY-MM-DDTHH:MM:SSZ"
};
const Session& ThisProcess();
// Ordinary captures keep this much free beyond the new recording. Estimate the burst at admission
// and check the actual bytes at write time. A custom directory outside the two recorder roots
// (for example a fixture's explicitly supplied scratch directory) is managed by its caller.
inline constexpr uint64_t kDefaultCaptureBytes = 2ull << 30;
// Admission uses an estimate for GPU planes whose size is known only when a frame is ready.
inline constexpr uint64_t EstimateCaptureBytes(uint32_t frames) { return frames * (64ull << 20); } // compressed (picture_file.hpp)
enum class CaptureWriteMode { Recycle, TryOnly };
bool MakeDir(const wchar_t* kind, wchar_t* out, size_t out_chars, bool require_new = false,
             uint64_t expected_bytes = kDefaultCaptureBytes, CaptureWriteMode mode = CaptureWriteMode::TryOnly);
// Interactive callers retry once background reclamation has checked/cleared the space.
bool CaptureStoragePreparing();
class CaptureWriteGuard {
public:
    CaptureWriteGuard(const wchar_t* dir, uint64_t bytes, CaptureWriteMode mode = CaptureWriteMode::Recycle);
    ~CaptureWriteGuard();
    CaptureWriteGuard(const CaptureWriteGuard&) = delete;
    CaptureWriteGuard& operator=(const CaptureWriteGuard&) = delete;
    explicit operator bool() const { return allowed_; }
private:
    void* mutex_ = nullptr;
    bool allowed_ = false;
};

// One picture of a recording: compressed first, then written if the storage rule still has room for the
// bytes it really takes. `bytes` 0: nothing on disk. `refused`: it was the storage rule that said no.
struct SavedPicture { uint64_t bytes = 0; bool refused = false; explicit operator bool() const { return bytes != 0; } };
SavedPicture SavePicture(const std::wstring& dir, const std::wstring& name, const codec::Plane& plane, codec::Content content,
                         const void* data, double pixels_per_unit = 1.0, CaptureWriteMode mode = CaptureWriteMode::Recycle);

// The JPEG of a picture already saved, `path` without its ending. Made from the file, so call it when nothing waits.
bool SavePictureView(const std::wstring& path);

// Re-read [capture] min_free_gb (default 25) and recycle_oldest (default 1) on each request.
// Oldest eligible recordings go only when more space is required. Place keep.txt in a capture
// folder to protect it. Existing builds_trigger=0 still opts out unless recycle_oldest is set.
using RetentionLog = void (*)(const char* line);
void SetRetention(const wchar_t* ini, RetentionLog log);
struct RetentionStats {
    uint64_t passes = 0, removed_folders = 0, removed_bytes = 0, remove_errors = 0, refused_disk_full = 0;
    uint64_t last_total_bytes = 0, last_free_bytes = 0;
};
RetentionStats GetRetentionStats();
// Writes <dir>\session.json once (kind, exe, path, pid, process start). Safe to call repeatedly.
void TagDir(const wchar_t* dir, const char* kind);
}
