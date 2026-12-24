#pragma once
// Every failed Windows, Direct3D or DXGI call this program checks is noted with its place and its real code.
// Included before every source file (CMakeLists.txt, /FI): FAILED and SUCCEEDED answer exactly as Windows' own do and
// cost the same one comparison; only a failure goes further, to diag/failure_trace.cpp, which logs a place and code once
// and then at 10, 100, 1000... times. NVIDIA's and AMD's results and file loads have the macros below.
// An "error" here can be an ordinary answer (a question whether an interface exists): the log says what was answered.
#if defined(_WIN32) && defined(__cplusplus)
#include <winerror.h>
#include <atomic>

namespace na::trace {
struct Failure { const char* kind; const char* file; int line; long code; };
using Sink = void (*)(const Failure&);
inline std::atomic<Sink> g_sink{nullptr};
constexpr unsigned kEarly = 64; // before the log exists
inline Failure g_early[kEarly];
inline std::atomic<unsigned> g_early_count{0};

inline void Note(const char* kind, long code, const char* file, int line)
{
    const Failure f{kind, file, line, code};
    if (const Sink sink = g_sink.load(std::memory_order_acquire)) { sink(f); return; }
    const unsigned at = g_early_count.fetch_add(1, std::memory_order_acq_rel);
    if (at < kEarly) g_early[at] = f;
}
inline bool Failed(long hr, const char* file, int line)
{
    if (hr >= 0) return false;
    Note("windows", hr, file, line);
    return true;
}
inline bool NgxFailed(unsigned r, const char* file, int line)
{
    if ((r & 0xFFF00000u) != 0xBAD00000u) return false;
    Note("nvidia_ngx", static_cast<long>(r), file, line);
    return true;
}
inline bool Zero(const char* kind, long r, const char* file, int line)
{
    if (r == 0) return true;
    Note(kind, r, file, line);
    return false;
}
extern "C" __declspec(dllimport) unsigned long __stdcall GetLastError();
template <class Module> inline Module Loaded(Module m, const char* file, int line)
{
    if (!m) Note("file_load", static_cast<long>(GetLastError()), file, line);
    return m;
}
void Start(); // the event log takes over (host start)
} // namespace na::trace

#undef FAILED
#undef SUCCEEDED
#define FAILED(hr) (::na::trace::Failed((long)(hr), __FILE__, __LINE__))
#define SUCCEEDED(hr) (!::na::trace::Failed((long)(hr), __FILE__, __LINE__))
#define NA_NGX_FAILED(r) (::na::trace::NgxFailed((unsigned)(r), __FILE__, __LINE__))
#define NA_NGX_OK(r) (!::na::trace::NgxFailed((unsigned)(r), __FILE__, __LINE__))
#define NA_CALL_OK(kind, r) (::na::trace::Zero(kind, (long)(r), __FILE__, __LINE__)) // NVAPI, optical flow and FSR: 0 is success
#define NA_LOADED(module) (::na::trace::Loaded((module), __FILE__, __LINE__))
#endif