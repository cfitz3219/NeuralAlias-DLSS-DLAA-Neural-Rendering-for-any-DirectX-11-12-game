#pragma once
// Which of the game's recordings (command lists) still run, and what they need until they have finished.
//
// A caller that writes into a game's recording hands over what that writing uses. It is kept until the recording is
// reset or destroyed AND the graphics card has completed every submission of it. Nothing here waits.
#include <d3d12.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
namespace na::recordings {
struct SubmissionPosition;
// A snapshot is readable only after its recording has actually been submitted.
// Same-queue order suffices; another queue must already have completed it.
// The owner retains payload resources through discard or every submission.
class RecordingLease {
public:
    bool Ready(ID3D12CommandQueue* consumer) const;
    bool Retired() const;
    bool Completed() const; // GPU finished its latest submission; Reset is not required
    bool Ran() const; // Completed, and it was submitted at least once: a discarded recording made no picture
    // How many times this recording has been handed to a queue so far (0: never, or it has retired).
    // More than one: the game runs the same recorded list again without recording it anew.
    uint32_t Submissions() const;
    bool SameRecording(const RecordingLease& other) const;
    // Comparable only on this queue. Zero means not submitted/forwarding/failed
    // or a different queue. Survives retirement of the resource-owning record.
    uint64_t SubmissionOrder(ID3D12CommandQueue* consumer) const;
    // Game-frame counter for a retired recording submitted exactly once.
    uint64_t SingleSubmissionFrame() const;
    explicit operator bool() const { return !!retired_; }
private:
    std::weak_ptr<void> record_;
    std::shared_ptr<const std::atomic<bool>> retired_,completed_;
    std::shared_ptr<const SubmissionPosition> position_;
    friend RecordingLease RetainRecording(ID3D12GraphicsCommandList*,std::shared_ptr<void>,bool);
};
RecordingLease RetainRecording(ID3D12GraphicsCommandList* list,std::shared_ptr<void> payload, bool tag_game_frame = false);
// A list of our own that has been submitted and is never submitted again without being recorded anew: what it retains is
// let go once the graphics card is done with it, not at the list's next turn (which may never come). Nothing happens to a
// list whose submission was not seen here.
void RunsOnce(ID3D12GraphicsCommandList* list);
void Maintain();
void Reset(ID3D12GraphicsCommandList* list);
void TraceGpuProgress(); // background freeze logger; no waits/readbacks
// Lives around the original Execute forward; publishes completion only AFTER
// that forward. No queue waits, diagnostic readbacks or driver patching.
class Submission {
public:
    Submission(ID3D12CommandQueue* queue,UINT count,ID3D12CommandList* const* lists);
    ~Submission();
private:
    std::unique_lock<std::mutex> locks_[64];
    ID3D12CommandQueue* queue_=nullptr;
    std::shared_ptr<void> records_[64];
    uint32_t ordinals_[64]{}; // original ExecuteCommandLists order, not lock order
    uint32_t count_=0;
    bool entered_=false;
};
}
