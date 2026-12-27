#include "host_dx12/diag/failure_trace.hpp"
#include "host_dx12/diag/event_log.hpp"

#include <windows.h>

#include <cstring>

namespace na::trace {
namespace {
struct Seen { std::atomic<uint64_t> key{0}; std::atomic<uint32_t> times{0}; };
constexpr size_t kSeen = 1024;
Seen g_seen[kSeen];

const char* Name(const Failure& f)
{
    if (std::strcmp(f.kind, "windows")) return "";
    switch (static_cast<unsigned long>(f.code)) {
    case 0x80004002: return " (interface not offered)";
    case 0x80004005: return " (E_FAIL)";
    case 0x80070005: return " (access denied)";
    case 0x8007000E: return " (out of memory)";
    case 0x80070057: return " (invalid argument)";
    case 0x8000FFFF: return " (unexpected)";
    case 0x887A0001: return " (DXGI invalid call)";
    case 0x887A0002: return " (DXGI not found)";
    case 0x887A0004: return " (DXGI unsupported)";
    case 0x887A0005: return " (graphics device removed)";
    case 0x887A0006: return " (graphics device hung)";
    case 0x887A0007: return " (graphics device reset)";
    case 0x887A000A: return " (still drawing)";
    case 0x887A0020: return " (driver internal error)";
    default: return "";
    }
}

bool Tell(uint32_t n) { while (n >= 10 && n % 10 == 0) n /= 10; return n == 1; }

void Log(const Failure& f)
{
    const DWORD last = ::GetLastError(); // the caller may still ask for it
    uint64_t key = reinterpret_cast<uintptr_t>(f.file) * 0x9E3779B97F4A7C15ull;
    key = (key ^ (uint64_t(uint32_t(f.line)) << 32 | uint32_t(f.code))) * 0xBF58476D1CE4E5B9ull;
    key ^= key >> 29;
    if (!key) key = 1;
    for (size_t i = 0; i < 16; ++i) {
        Seen& s = g_seen[(key + i) % kSeen];
        uint64_t held = s.key.load(std::memory_order_acquire);
        if (!held && s.key.compare_exchange_strong(held, key)) held = key;
        if (held != key) continue;
        const uint32_t n = s.times.fetch_add(1, std::memory_order_relaxed) + 1;
        if (Tell(n)) {
            const char* file = f.file;
            for (const char* p = f.file; *p; ++p)
                if (!_strnicmp(p, "src\\", 4) || !_strnicmp(p, "src/", 4)) file = p + 4;
            na::eventlog::Emit("call_failed", "at=%s:%d kind=%s code=0x%08lX%s times=%u", file, f.line, f.kind,
                               static_cast<unsigned long>(f.code), Name(f), n);
        }
        break;
    }
    ::SetLastError(last);
}
} // namespace

void Start()
{
    if (g_sink.exchange(&Log, std::memory_order_acq_rel)) return;
    const unsigned n = g_early_count.load(std::memory_order_acquire);
    for (unsigned i = 0; i < n && i < kEarly; ++i)
        if (g_early[i].file && g_early[i].kind) Log(g_early[i]); // one another thread is still writing has neither or one
}
} // namespace na::trace