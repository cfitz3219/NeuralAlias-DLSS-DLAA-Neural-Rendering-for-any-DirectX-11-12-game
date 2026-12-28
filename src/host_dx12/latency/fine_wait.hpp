#pragma once
// The one way our threads wait for a moment less than a picture away: the presentation thread, the refresh
// hold and the DX11 pacer.
//
// Sleep and wait timeouts end on the system's timer tick. timeBeginPeriod(1) makes that tick 1 ms, but since
// Windows 11 not for a program whose window is fully covered or minimized: there a wait of 4 ms ends on the
// next 15.6 ms tick. At a frame cap of 80 the presentation thread then came back after the next group was
// ready, dropped the late one and showed about 55 pictures a second instead of 160. The high resolution timer
// (Windows 10, version 1803) keeps its own time, covered or not.
#include <windows.h>
#include <cstdint>

namespace na::latency {

class FineWait {
    HANDLE timer_ = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* high resolution */, TIMER_ALL_ACCESS);
public:
    FineWait() = default;
    ~FineWait() { if (timer_) CloseHandle(timer_); }
    FineWait(const FineWait&) = delete;
    FineWait& operator=(const FineWait&) = delete;

    // One step toward a moment left_us away, ending a little before it or when the event is set. The caller
    // reads its clock and asks again. False: too close to sleep, the rest is the caller's to spin.
    // sent: for a thread with windows. Set when another thread's message stands waiting for this one, and that
    // thread with it.
    bool Step(uint64_t left_us, HANDLE event = nullptr, bool* sent = nullptr)
    {
        if (timer_ && left_us > 550) {
            LARGE_INTEGER due{};
            due.QuadPart = -static_cast<LONGLONG>((left_us - 300) * 10);
            if (SetWaitableTimerEx(timer_, &due, 0, nullptr, nullptr, nullptr, 0)) {
                const HANDLE both[] = {timer_, event};
                if (sent) {
                    const DWORD count = event ? 2u : 1u;
                    *sent = MsgWaitForMultipleObjectsEx(count, both, static_cast<DWORD>(left_us / 1000 + 2), QS_SENDMESSAGE,
                                                        MWMO_INPUTAVAILABLE) == WAIT_OBJECT_0 + count;
                    return true;
                }
                WaitForMultipleObjects(event ? 2u : 1u, both, FALSE, static_cast<DWORD>(left_us / 1000 + 2));
                return true;
            }
        }
        if (timer_ || left_us <= 2500) return false;
        if (event) WaitForSingleObject(event, 1);
        else Sleep(1);
        return true;
    }
};

} // namespace na::latency
