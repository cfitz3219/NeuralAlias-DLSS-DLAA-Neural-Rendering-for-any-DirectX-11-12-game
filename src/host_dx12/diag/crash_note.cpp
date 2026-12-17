#include "host_dx12/diag/crash_note.hpp"

#include "host_dx12/diag/event_log.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

namespace na::diag::crash_note {
namespace {
constexpr unsigned kFaultLines = 32;     // fault lines per note
constexpr unsigned kRecentCopies = 3;    // faults that also get the newest event lines
constexpr ULONGLONG kExitAfterFaultMs = 5000; // a normal exit this soon after a fault keeps the note
constexpr size_t kSeenKept = 5;
constexpr size_t kReadCap = 256 * 1024;

wchar_t g_dir[MAX_PATH] = {};
wchar_t g_path[MAX_PATH] = {};
HANDLE g_file = INVALID_HANDLE_VALUE;
std::atomic<unsigned> g_faults{0};
std::atomic<ULONGLONG> g_last_fault{0};
std::atomic<bool> g_rendering{false}, g_closed{false}, g_started{false};
std::string g_previous; // the previous session's note, for EmitPreviousToLog (init thread only)

void append(const char* text, size_t n)
{
    if (g_file == INVALID_HANDLE_VALUE || !n) return;
    DWORD written = 0;
    WriteFile(g_file, text, static_cast<DWORD>(n), &written, nullptr);
}
void append(const char* text) { append(text, std::strlen(text)); }

uint64_t creation_of(HANDLE process)
{
    FILETIME c{}, e{}, k{}, u{};
    if (!GetProcessTimes(process, &c, &e, &k, &u)) return 0;
    return (uint64_t(c.dwHighDateTime) << 32) | c.dwLowDateTime;
}

// The process that wrote a note is still running (same pid AND same start time: pids are reused).
bool still_running(unsigned long pid, uint64_t created)
{
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return false;
    DWORD code = 0;
    const bool alive = GetExitCodeProcess(p, &code) && code == STILL_ACTIVE && (!created || creation_of(p) == created);
    CloseHandle(p);
    return alive;
}

std::string read_text(const std::wstring& path)
{
    std::string out;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return out;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(f, &size) && size.QuadPart > 0) {
        out.resize(static_cast<size_t>((std::min<LONGLONG>)(size.QuadPart, LONGLONG(kReadCap))));
        DWORD got = 0;
        if (!ReadFile(f, out.data(), static_cast<DWORD>(out.size()), &got, nullptr)) got = 0;
        out.resize(got);
    }
    CloseHandle(f);
    return out;
}

bool fatal_code(DWORD code)
{
    return code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_ILLEGAL_INSTRUCTION || code == EXCEPTION_STACK_OVERFLOW ||
           code == 0xC0000409u /* stack buffer overrun / fail fast */ || code == 0xC0000374u /* heap corruption */ ||
           code == EXCEPTION_INT_DIVIDE_BY_ZERO || code == EXCEPTION_PRIV_INSTRUCTION || code == EXCEPTION_IN_PAGE_ERROR;
}

// Vectored handler, called last among vectored handlers and before the game's own frame handlers. It never
// handles anything: it writes and lets the fault go on to whoever handles it (or ends the process).
LONG CALLBACK on_fault(EXCEPTION_POINTERS* e)
{
    const DWORD code = e && e->ExceptionRecord ? e->ExceptionRecord->ExceptionCode : 0;
    if (!fatal_code(code) || g_closed.load(std::memory_order_relaxed)) return EXCEPTION_CONTINUE_SEARCH;
    const unsigned n = g_faults.fetch_add(1, std::memory_order_relaxed);
    g_last_fault.store(GetTickCount64(), std::memory_order_relaxed);
    if (n >= kFaultLines) return EXCEPTION_CONTINUE_SEARCH;
    void* at = e->ExceptionRecord->ExceptionAddress;
    HMODULE mod = nullptr;
    char name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCSTR>(at), &mod) && mod)
        GetModuleFileNameA(mod, name, MAX_PATH);
    const char* base = std::strrchr(name, '\\');
    char row[512];
    const int len = std::snprintf(row, sizeof row, "fault %u code=0x%08lX at=%s+0x%llX thread=%lu t=%llu frame=%llu info=%llu/%p rendering=%u\r\n", n + 1, code,
                                  base ? base + 1 : name,
                                  static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(at) - reinterpret_cast<uintptr_t>(mod)), GetCurrentThreadId(),
                                  static_cast<unsigned long long>(GetTickCount64()), static_cast<unsigned long long>(na::eventlog::Frame()),
                                  e->ExceptionRecord->NumberParameters ? static_cast<unsigned long long>(e->ExceptionRecord->ExceptionInformation[0]) : 0ull,
                                  e->ExceptionRecord->NumberParameters > 1 ? reinterpret_cast<void*>(e->ExceptionRecord->ExceptionInformation[1]) : nullptr,
                                  g_rendering.load() ? 1u : 0u);
    if (len > 0) append(row, static_cast<size_t>((std::min)(len, int(sizeof row) - 1)));
    // The newest decisions, unless the stack or the heap itself is what failed (no room to work then).
    if (n < kRecentCopies && code != EXCEPTION_STACK_OVERFLOW && code != 0xC0000374u) {
        append("recent events (oldest first):\r\n");
        if (!na::eventlog::WriteRecentTo(g_file)) append("  (the event log was busy on the faulting thread)\r\n");
        append("end of recent events\r\n");
    }
    FlushFileBuffers(g_file);
    return EXCEPTION_CONTINUE_SEARCH;
}

void keep_newest_seen()
{
    struct Seen { std::wstring path; FILETIME written; };
    std::vector<Seen> seen;
    WIN32_FIND_DATAW d{};
    const std::wstring pattern = std::wstring(g_dir) + L"\\NeuralAlias-crash-*-seen.txt";
    HANDLE find = FindFirstFileW(pattern.c_str(), &d);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) seen.push_back({std::wstring(g_dir) + L"\\" + d.cFileName, d.ftLastWriteTime});
    } while (FindNextFileW(find, &d));
    FindClose(find);
    if (seen.size() <= kSeenKept) return;
    std::sort(seen.begin(), seen.end(), [](const Seen& a, const Seen& b) { return CompareFileTime(&a.written, &b.written) > 0; });
    for (size_t i = kSeenKept; i < seen.size(); ++i) DeleteFileW(seen[i].path.c_str());
}
} // namespace

Previous Start(const wchar_t* dir, const wchar_t* build)
{
    Previous prev;
    if (g_started.exchange(true) || !dir || !dir[0]) return prev;
    lstrcpynW(g_dir, dir, MAX_PATH);
    const unsigned long own = GetCurrentProcessId();

    // 1. Notes other processes left in this folder.
    struct Found { std::wstring path; unsigned long pid; FILETIME written; std::string text; };
    std::vector<Found> unclean;
    WIN32_FIND_DATAW d{};
    const std::wstring pattern = std::wstring(g_dir) + L"\\NeuralAlias-crash-*.txt";
    HANDLE find = FindFirstFileW(pattern.c_str(), &d);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            const wchar_t* digits = d.cFileName + std::wcslen(L"NeuralAlias-crash-");
            wchar_t* end = nullptr;
            const unsigned long pid = std::wcstoul(digits, &end, 10);
            if (!pid || !end || std::wcscmp(end, L".txt") != 0 || pid == own) continue; // "-seen" notes and our own are skipped
            const std::wstring path = std::wstring(g_dir) + L"\\" + d.cFileName;
            std::string text = read_text(path);
            unsigned long long created = 0;
            if (const char* c = std::strstr(text.c_str(), "created=")) created = std::strtoull(c + 8, nullptr, 10);
            if (still_running(pid, created)) continue; // another copy of the game is running now
            const bool rendered = text.find("rendering started") != std::string::npos;
            const bool faulted = text.find("\nfault ") != std::string::npos;
            if (!rendered && !faulted) { DeleteFileW(path.c_str()); continue; } // a launcher or helper that never showed a frame
            unclean.push_back({path, pid, d.ftLastWriteTime, std::move(text)});
        } while (FindNextFileW(find, &d));
        FindClose(find);
    }
    if (!unclean.empty()) {
        std::sort(unclean.begin(), unclean.end(), [](const Found& a, const Found& b) { return CompareFileTime(&a.written, &b.written) > 0; });
        const Found& newest = unclean.front();
        prev.unclean = true;
        size_t at = 0;
        while ((at = newest.text.find("\nfault ", at)) != std::string::npos) { ++prev.faults; ++at; }
        std::snprintf(prev.summary, sizeof prev.summary,
                      "previous session (process %lu) did not end normally (%u fault line%s in its note; %zu such session%s found): "
                      "crash breadcrumbs are on for this session; its note is kept for Report a Bug",
                      newest.pid, prev.faults, prev.faults == 1 ? "" : "s", unclean.size(), unclean.size() == 1 ? "" : "s");
        g_previous = newest.text;
        for (const Found& f : unclean) {
            std::wstring seen = f.path.substr(0, f.path.size() - 4) + L"-seen.txt";
            MoveFileExW(f.path.c_str(), seen.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
        keep_newest_seen();
    }

    // 2. This process's own note, and the fault recorder.
    swprintf_s(g_path, L"%s\\NeuralAlias-crash-%lu.txt", g_dir, own);
    g_file = CreateFileW(g_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_file != INVALID_HANDLE_VALUE) {
        SYSTEMTIME now{};
        GetLocalTime(&now);
        char head[256];
        const int n = std::snprintf(head, sizeof head, "NeuralAlias crash note pid=%lu created=%llu build=%ls started=%04u-%02u-%02u %02u:%02u:%02u t=%llu\r\n",
                                    own, static_cast<unsigned long long>(creation_of(GetCurrentProcess())), build && build[0] ? build : L"unknown",
                                    now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond,
                                    static_cast<unsigned long long>(GetTickCount64()));
        if (n > 0) append(head, static_cast<size_t>((std::min)(n, int(sizeof head) - 1)));
        FlushFileBuffers(g_file);
        AddVectoredExceptionHandler(0, &on_fault);
    }
    return prev;
}

void MarkRendering()
{
    if (g_rendering.exchange(true) || g_closed.load()) return;
    char row[96];
    const int n = std::snprintf(row, sizeof row, "rendering started t=%llu\r\n", static_cast<unsigned long long>(GetTickCount64()));
    if (n > 0) append(row, static_cast<size_t>(n));
    if (g_file != INVALID_HANDLE_VALUE) FlushFileBuffers(g_file);
}

void CleanExit()
{
    if (g_file == INVALID_HANDLE_VALUE || g_closed.exchange(true)) return;
    const ULONGLONG last = g_last_fault.load();
    const bool fault_just_before = g_faults.load() && last && GetTickCount64() - last < kExitAfterFaultMs;
    if (fault_just_before) {
        append("normal exit right after a fault: the note is kept (a crash handler may have closed the game)\r\n");
        FlushFileBuffers(g_file);
        CloseHandle(g_file);
        g_file = INVALID_HANDLE_VALUE;
        return;
    }
    CloseHandle(g_file);
    g_file = INVALID_HANDLE_VALUE;
    DeleteFileW(g_path);
}

void EmitPreviousToLog()
{
    if (g_previous.empty()) return;
    size_t start = 0, lines = 0;
    while (start < g_previous.size() && lines < 400) {
        size_t end = g_previous.find('\n', start);
        if (end == std::string::npos) end = g_previous.size();
        std::string line = g_previous.substr(start, end - start);
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (!line.empty()) { na::eventlog::Emit("previous_session", "%s", line.c_str()); ++lines; }
        start = end + 1;
    }
    g_previous.clear();
    g_previous.shrink_to_fit();
}

} // namespace na::diag::crash_note
