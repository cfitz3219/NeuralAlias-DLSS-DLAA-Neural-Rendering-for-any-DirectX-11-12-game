#include "host_dx12/capture/capture_session.hpp"
#include "core/capture_retention.hpp"
#include <windows.h>
#include <shlobj.h>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <memory>
#include <new>
#include <cwchar>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

namespace na::capture {
namespace {
void json_escape(const wchar_t* in, char* out, size_t n)
{
    size_t o = 0;
    for (; in && *in && o + 7 < n; ++in) {
        const wchar_t c = *in;
        if (c == L'\\' || c == L'"') { out[o++] = '\\'; out[o++] = static_cast<char>(c); }
        else if (c < 0x20 || c > 0x7e) o += static_cast<size_t>(std::snprintf(out + o, n - o, "\\u%04x", static_cast<unsigned>(c)));
        else out[o++] = static_cast<char>(c);
    }
    out[o < n ? o : n - 1] = 0;
}

// ---- the captures folder's budget ----
struct Retention {
    std::mutex m;                 // ini, log
    wchar_t ini[MAX_PATH] = {};
    RetentionLog log = nullptr;
    std::atomic<bool> preparing{false};
    std::atomic<uint64_t> last_unsatisfied_at{0}, last_unsatisfied_bytes{0};
    std::atomic<uint64_t> passes{0}, removed_folders{0}, removed_bytes{0}, remove_errors{0}, refused{0};
    std::atomic<uint64_t> last_total{0}, last_free{0};
};
Retention& R() { static Retention r; return r; }

void retention_log(const char* fmt, ...)
{
    RetentionLog log;
    { std::lock_guard<std::mutex> lock(R().m); log = R().log; }
    if (!log) return;
    char line[700];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    log(line);
}

struct Limits {
    uint64_t reserve = 25ull << 30;
    bool recycle = true;
};
Limits retention_limits()
{
    wchar_t ini[MAX_PATH];
    { std::lock_guard<std::mutex> lock(R().m); wcscpy_s(ini, R().ini); }
    Limits limits;
    if (ini[0]) {
        limits.reserve = static_cast<uint64_t>(GetPrivateProfileIntW(L"capture", L"min_free_gb", 25, ini)) << 30;
        const int legacy_enabled = GetPrivateProfileIntW(L"capture", L"builds_trigger", 10, ini) != 0;
        limits.recycle = GetPrivateProfileIntW(L"capture", L"recycle_oldest", legacy_enabled, ini) != 0;
    }
    return limits;
}

// This build's commit ([host] build_commit, written by the installer); "" when the INI does not say.
void this_build(char* out, size_t n)
{
    out[0] = 0;
    wchar_t ini[MAX_PATH], build[64] = {};
    { std::lock_guard<std::mutex> lock(R().m); wcscpy_s(ini, R().ini); }
    if (ini[0]) GetPrivateProfileStringW(L"host", L"build_commit", L"", build, 64, ini);
    size_t o = 0;
    for (const wchar_t* c = build; *c && o + 1 < n; ++c)
        if ((*c >= L'0' && *c <= L'9') || (*c >= L'a' && *c <= L'f') || (*c >= L'A' && *c <= L'F')) out[o++] = static_cast<char>(*c);
    out[o] = 0;
}

struct Roots {
    std::wstring primary, overflow;
};

const Roots& roots()
{
    static const Roots paths = [] {
        wchar_t* local = nullptr;
        if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)) || !local) return Roots{};
        const std::wstring parent = std::wstring(local) + L"\\NeuralAlias";
        CoTaskMemFree(local);
        const std::wstring primary = parent + L"\\captures";
        if (primary.size() + 10 >= MAX_PATH) return Roots{};
        return Roots{primary, parent + L"\\captures-overflow"};
    }();
    return paths;
}

bool directory_exists(const std::wstring& root, bool allow_redirect)
{
    if (root.empty()) return false;
    const DWORD attr = GetFileAttributesW(root.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) &&
           (allow_redirect || !(attr & FILE_ATTRIBUTE_REPARSE_POINT));
}

const std::wstring* capture_root(const wchar_t* path)
{
    if (!path) return nullptr;
    const Roots& paths = roots();
    for (const auto* root : {&paths.primary, &paths.overflow}) {
        if (!root->empty() && _wcsnicmp(path, root->c_str(), root->size()) == 0 &&
            path[root->size()] == L'\\') return root;
    }
    return nullptr;
}

// The capture writers and admission share this lock across processes. A writer holds it from
// the free-space check through its disk write so two captures cannot spend the same free bytes.
HANDLE lock_storage(DWORD timeout = 3000)
{
    const HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\NeuralAliasCaptureStorage");
    if (!mutex) return nullptr;
    const DWORD wait = WaitForSingleObject(mutex, timeout);
    if (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED) return mutex;
    CloseHandle(mutex);
    retention_log("capture_refused why=storage_busy");
    return nullptr;
}
void unlock_storage(HANDLE mutex)
{
    if (mutex) {
        ReleaseMutex(mutex);
        CloseHandle(mutex);
    }
}

uint64_t filetime(const FILETIME& t) { return (static_cast<uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime; }

bool get_free(const std::wstring& root, uint64_t& bytes)
{
    ULARGE_INTEGER free{};
    if (!GetDiskFreeSpaceExW(root.c_str(), &free, nullptr, nullptr)) return false;
    R().last_free.store(free.QuadPart);
    bytes = free.QuadPart;
    return true;
}

bool has_marker(const std::wstring& path)
{
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return true;
    const DWORD error = GetLastError();
    return error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND;
}

bool session_producer_stopped(const char* text, const std::wstring& name)
{
    const char* pid_field = std::strstr(text, "\"pid\":");
    const char* start_field = std::strstr(text, "\"process_started_filetime\":");
    if (!pid_field || !start_field) return false;
    const unsigned long pid = std::strtoul(pid_field + std::strlen("\"pid\":"), nullptr, 10);
    const uint64_t started = std::strtoull(start_field + std::strlen("\"process_started_filetime\":"), nullptr, 10);
    const std::wstring ending = L"-p" + std::to_wstring(pid);
    if (!pid || !started || name.size() <= ending.size() ||
        name.compare(name.size() - ending.size(), ending.size(), ending) != 0) return false;
    const HANDLE producer = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    if (!producer) return GetLastError() == ERROR_INVALID_PARAMETER;
    FILETIME created{}, exited{}, kernel{}, user{};
    const bool safe = WaitForSingleObject(producer, 0) == WAIT_OBJECT_0 ||
                      (GetProcessTimes(producer, &created, &exited, &kernel, &user) && filetime(created) != started);
    CloseHandle(producer);
    return safe;
}

bool routine_session(const std::wstring& dir, const std::wstring& name)
{
    if (has_marker(dir + L"\\keep.txt") || has_marker(dir + L"\\.keep")) return false;
    const std::wstring tag = dir + L"\\session.json";
    const DWORD attr = GetFileAttributesW(tag.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) return false;
    FILE* fp = nullptr;
    if (_wfopen_s(&fp, tag.c_str(), L"rb") != 0 || !fp) return false;
    char text[4096]{};
    std::fread(text, 1, sizeof text - 1, fp);
    std::fclose(fp);
    if (!std::strstr(text, "\"format\": \"na-capture-session-1\"")) return false;
    struct RoutineKind { const wchar_t* prefix; const char* receipt; };
    constexpr RoutineKind kinds[] = {
        {L"j2-", "\"kind\": \"j2\""},
        {L"fgout-", "\"kind\": \"fgout\""},
        {L"frames-", "\"kind\": \"frames\""},
        {L"presents-", "\"kind\": \"presents\""}
    };
    for (const auto& kind : kinds) {
        const std::wstring prefix = kind.prefix;
        if (name.compare(0, prefix.size(), prefix) != 0 || name.size() <= prefix.size() + 15) continue;
        // Require a recorder name and receipt. Hand-kept copies in these roots need a keep marker.
        const std::wstring stamp = name.substr(prefix.size(), 16);
        if (stamp[8] != L'-' || stamp[15] != L'-' ||
            stamp.substr(0, 8).find_first_not_of(L"0123456789") != std::wstring::npos ||
            stamp.substr(9, 6).find_first_not_of(L"0123456789") != std::wstring::npos) continue;
        if (std::strstr(text, kind.receipt) && session_producer_stopped(text, name)) return true;
    }
    return false;
}

struct Folder {
    std::wstring name;
    retention::Candidate data{};
};

struct OpenCaptureFiles {
    std::vector<HANDLE> data;
    HANDLE receipt = INVALID_HANDLE_VALUE;
    ~OpenCaptureFiles()
    {
        for (const HANDLE file : data) CloseHandle(file);
        if (receipt != INVALID_HANDLE_VALUE) CloseHandle(receipt);
    }
};

bool empty_folder(const std::wstring& dir)
{
    WIN32_FIND_DATAW f{};
    const HANDLE find = FindFirstFileW((dir + L"\\*").c_str(), &f);
    if (find == INVALID_HANDLE_VALUE) return false;
    bool empty = true;
    do {
        if (wcscmp(f.cFileName, L".") && wcscmp(f.cFileName, L"..")) { empty = false; break; }
    } while (FindNextFileW(find, &f));
    const bool finished = empty && GetLastError() == ERROR_NO_MORE_FILES;
    FindClose(find);
    return finished;
}

// Ordinary recorder sessions are flat. Files shared with other evidence through hard links,
// nested content, and links to other folders are deliberately left alone. The one folder
// the recorder itself left behind is accepted only while it is empty, and is removed
// through its own handle, which fails safely if anything appears in it.
bool inspect_folder(const std::wstring& dir, uint64_t& bytes, OpenCaptureFiles* opened = nullptr)
{
    bytes = 0;
    const std::wstring_view folder = std::wstring_view(dir).substr(dir.find_last_of(L"\\/") + 1);
    const auto kind = folder.substr(0, folder.find(L'-'));
    WIN32_FIND_DATAW f{};
    const HANDLE find = FindFirstFileW((dir + L"\\*").c_str(), &f);
    if (find == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    do {
        if (!wcscmp(f.cFileName, L".") || !wcscmp(f.cFileName, L"..")) continue;
        const std::wstring name = f.cFileName;
        if (f.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_READONLY) ||
            _wcsicmp(name.c_str(), L"keep.txt") == 0 || name == L".keep") { ok = false; break; }
        const bool nested = (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        const std::wstring path = dir + L"\\" + name;
        if (nested ? !retention::RecorderEmptyFolder(kind, name) || !empty_folder(path)
                   : !retention::RecorderFile(kind, name)) {
            ok = false;
            break;
        }
        const DWORD sharing = opened ? FILE_SHARE_READ : FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
        const HANDLE handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | (opened ? DELETE : 0), sharing,
                                          nullptr, OPEN_EXISTING,
                                          FILE_FLAG_OPEN_REPARSE_POINT | (nested ? FILE_FLAG_BACKUP_SEMANTICS : 0), nullptr);
        if (handle == INVALID_HANDLE_VALUE) { ok = false; break; }
        FILE_STANDARD_INFO info{};
        FILE_BASIC_INFO basic{};
        if (!GetFileInformationByHandleEx(handle, FileStandardInfo, &info, sizeof info) ||
            !GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof basic) ||
            (basic.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_READONLY)) ||
            (!nested && info.NumberOfLinks != 1) || info.DeletePending || (info.Directory != 0) != nested) {
            CloseHandle(handle);
            ok = false;
            break;
        }
        if (!nested) bytes += static_cast<uint64_t>(info.AllocationSize.QuadPart);
        if (!opened) CloseHandle(handle);
        else if (_wcsicmp(name.c_str(), L"session.json") == 0) opened->receipt = handle;
        else opened->data.push_back(handle);
    } while (FindNextFileW(find, &f));
    const bool finished = GetLastError() == ERROR_NO_MORE_FILES;
    FindClose(find);
    return ok && finished;
}

uint64_t recent_cutoff()
{
    constexpr uint64_t recent = 2ull * 3600ull * 10000000ull;
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    return filetime(now) - recent;
}

std::vector<Folder> candidates_in(const std::wstring& root)
{
    const uint64_t cutoff = recent_cutoff();
    std::vector<Folder> folders;
    WIN32_FIND_DATAW f{};
    const HANDLE find = FindFirstFileW((root + L"\\*").c_str(), &f);
    if (find == INVALID_HANDLE_VALUE) return folders;
    do {
        if (!(f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
            (f.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_READONLY))) continue;
        const uint64_t created = filetime(f.ftCreationTime);
        if (!created || created >= cutoff || filetime(f.ftLastWriteTime) >= cutoff) continue;
        const std::wstring dir = root + L"\\" + f.cFileName;
        if (!routine_session(dir, f.cFileName)) continue;
        uint64_t bytes = 0;
        if (inspect_folder(dir, bytes) && bytes) folders.push_back({f.cFileName, {created, bytes}});
    } while (FindNextFileW(find, &f));
    FindClose(find);
    std::stable_sort(folders.begin(), folders.end(), [](const Folder& a, const Folder& b) {
        return retention::Older(a.data, b.data);
    });
    return folders;
}

bool mark_for_deletion(HANDLE file, bool remove)
{
    FILE_DISPOSITION_INFO info{static_cast<BOOLEAN>(remove)};
    return SetFileInformationByHandle(file, FileDispositionInfo, &info, sizeof info) != 0;
}

bool remove_capture(const std::wstring& root, const Folder& folder)
{
    const std::wstring dir = root + L"\\" + folder.name;
    {
        // Deny renames of the verified directory and hold each exact file through disposition.
        struct DirectoryHandle {
            HANDLE value;
            ~DirectoryHandle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
        } attached{CreateFileW(dir.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
        BY_HANDLE_FILE_INFORMATION attributes{};
        if (attached.value == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(attached.value, &attributes) ||
            !(attributes.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
            (attributes.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
            filetime(attributes.ftCreationTime) != folder.data.created ||
            filetime(attributes.ftLastWriteTime) >= recent_cutoff() || !routine_session(dir, folder.name)) return false;

        uint64_t checked_bytes = 0;
        OpenCaptureFiles files;
        if (!inspect_folder(dir, checked_bytes, &files) || checked_bytes != folder.data.bytes ||
            files.receipt == INVALID_HANDLE_VALUE || has_marker(dir + L"\\keep.txt") || has_marker(dir + L"\\.keep")) return false;

        // Don't lose the receipt if any file could not be marked. Roll back marks on the
        // already-open handles before they are closed.
        size_t marked = 0;
        while (marked < files.data.size() && mark_for_deletion(files.data[marked], true)) ++marked;
        if (marked != files.data.size() || !mark_for_deletion(files.receipt, true)) {
            while (marked) mark_for_deletion(files.data[--marked], false);
            return false;
        }
    }
    return RemoveDirectoryW(dir.c_str()) != 0;
}

bool room_on(const std::wstring& root, Limits limits, uint64_t bytes, bool recycle)
{
    uint64_t free = 0;
    if (!get_free(root, free)) return false;
    if (retention::HasRoom(free, limits.reserve, bytes)) return true;
    if (!recycle || !limits.recycle) return false;
    const auto folders = candidates_in(root);
    std::vector<retention::Candidate> candidates;
    uint64_t total = 0;
    for (const auto& folder : folders) {
        candidates.push_back(folder.data);
        total += folder.data.bytes;
    }
    R().last_total.store(total);
    R().passes.fetch_add(1);
    if (!retention::CanReclaim(free, limits.reserve, bytes, candidates)) {
        retention_log("capture_reclaim_deferred root=%ls free_mb=%llu reclaimable_mb=%llu reserve_mb=%llu requested_mb=%llu",
                      root.c_str(), free >> 20, total >> 20, limits.reserve >> 20, bytes >> 20);
        return false;
    }
    for (const auto& folder : folders) {
        if (remove_capture(root, folder)) {
            R().removed_folders.fetch_add(1);
            R().removed_bytes.fetch_add(folder.data.bytes);
            total -= folder.data.bytes;
            R().last_total.store(total);
            retention_log("capture_recycled root=%ls folder=%ls mb=%llu", root.c_str(), folder.name.c_str(), folder.data.bytes >> 20);
        } else {
            R().remove_errors.fetch_add(1);
            retention_log("capture_recycle_failed root=%ls folder=%ls", root.c_str(), folder.name.c_str());
            return false;
        }
        if (!get_free(root, free)) return false;
        if (retention::HasRoom(free, limits.reserve, bytes)) return true;
    }
    return false;
}

struct StorageRequest {
    Limits limits;
    uint64_t bytes;
    bool prefer_overflow;
    HMODULE module;
};

DWORD WINAPI prepare_storage_thread(void* pointer)
{
    const auto* request = static_cast<StorageRequest*>(pointer);
    const HMODULE module = request->module;
    {
        std::unique_ptr<const StorageRequest> owner(request);
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
        const HANDLE lock = lock_storage();
        if (lock) {
            const Roots& paths = roots();
            const auto& first = request->prefer_overflow ? paths.overflow : paths.primary;
            const auto& second = request->prefer_overflow ? paths.primary : paths.overflow;
            const auto try_root = [&](const std::wstring& root, bool recycle) {
                return directory_exists(root, true) && room_on(root, request->limits, request->bytes, recycle);
            };
            if (try_root(first, false) || try_root(second, false) || try_root(first, true) || try_root(second, true)) {
                retention_log("capture_storage_ready");
            } else {
                R().refused.fetch_add(1);
                R().last_unsatisfied_bytes.store(request->bytes);
                R().last_unsatisfied_at.store(GetTickCount64());
                retention_log("capture_storage_insufficient reserve_mb=%llu requested_mb=%llu",
                              request->limits.reserve >> 20, request->bytes >> 20);
            }
            unlock_storage(lock);
        }
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
    }
    R().preparing.store(false);
    FreeLibraryAndExitThread(module, 0);
}

bool prepare_storage(Limits limits, uint64_t bytes, bool prefer_overflow)
{
    const auto last_failure = R().last_unsatisfied_at.load();
    if (last_failure && R().last_unsatisfied_bytes.load() == bytes && GetTickCount64() - last_failure < 5000) return false;
    if (R().preparing.exchange(true)) return true;
    HMODULE module = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                           reinterpret_cast<LPCWSTR>(&prepare_storage_thread), &module)) {
        auto* request = new (std::nothrow) StorageRequest{limits, bytes, prefer_overflow, module};
        const HANDLE thread = request ? CreateThread(nullptr, 0, prepare_storage_thread, request, 0, nullptr) : nullptr;
        if (thread) {
            CloseHandle(thread);
            return true;
        }
        delete request;
        FreeLibrary(module);
    }
    R().preparing.store(false);
    return false;
}
}

bool CaptureStoragePreparing() { return R().preparing.load(); }

void SetRetention(const wchar_t* ini, RetentionLog log)
{
    std::lock_guard<std::mutex> lock(R().m);
    if (ini) wcsncpy_s(R().ini, ini, _TRUNCATE);
    R().log = log;
}

RetentionStats GetRetentionStats()
{
    Retention& r = R();
    RetentionStats s;
    s.passes = r.passes.load();
    s.removed_folders = r.removed_folders.load();
    s.removed_bytes = r.removed_bytes.load();
    s.remove_errors = r.remove_errors.load();
    s.refused_disk_full = r.refused.load();
    s.last_total_bytes = r.last_total.load();
    s.last_free_bytes = r.last_free.load();
    return s;
}

const Session& ThisProcess()
{
    static Session s;
    static std::once_flag once;
    std::call_once(once, [] {
        s.pid = GetCurrentProcessId();
        GetModuleFileNameW(nullptr, s.path, static_cast<DWORD>(sizeof s.path / sizeof s.path[0]));
        const wchar_t* name = std::wcsrchr(s.path, L'\\');
        name = name ? name + 1 : s.path;
        size_t i = 0;
        for (; name[i] && name[i] != L'.' && i + 1 < sizeof s.exe / sizeof s.exe[0]; ++i) {
            const wchar_t c = name[i];
            s.exe[i] = (c == L' ' || c == L'-' || c == L'\\' || c == L'/' || c == L':') ? L'_' : c; // folder-name safe
        }
        s.exe[i] = 0;
        if (!s.exe[0]) wcscpy_s(s.exe, L"game");
        FILETIME created{}, exited{}, kernel{}, user{};
        if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) {
            s.started_utc = (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
            SYSTEMTIME t{};
            FileTimeToSystemTime(&created, &t);
            std::snprintf(s.started_iso, sizeof s.started_iso, "%04u-%02u-%02uT%02u:%02u:%02uZ", t.wYear, t.wMonth, t.wDay,
                          t.wHour, t.wMinute, t.wSecond);
        }
    });
    return s;
}

bool MakeDir(const wchar_t* kind, wchar_t* out, size_t out_chars, bool require_new,
             uint64_t expected_bytes, CaptureWriteMode mode)
{
    if (!out || !out_chars) return false;
    out[0] = 0;
    const Roots& paths = roots();
    if (paths.primary.empty()) return false;
    const std::wstring parent = paths.primary.substr(0, paths.primary.find_last_of(L'\\'));
    CreateDirectoryW(parent.c_str(), nullptr);
    CreateDirectoryW(paths.primary.c_str(), nullptr);
    struct Lock {
        HANDLE mutex;
        ~Lock() { unlock_storage(mutex); }
    } lock{lock_storage(mode == CaptureWriteMode::Recycle ? 3000 : 0)};
    if (!lock.mutex) return false;

    const Limits limits = retention_limits();
    uint64_t primary_free = 0, overflow_free = 0;
    const bool primary = directory_exists(paths.primary, true) && get_free(paths.primary, primary_free);
    const bool overflow = directory_exists(paths.overflow, true) && get_free(paths.overflow, overflow_free);
    const std::wstring* target = nullptr;
    if (primary && retention::HasRoom(primary_free, limits.reserve, expected_bytes)) target = &paths.primary;
    else if (overflow && retention::HasRoom(overflow_free, limits.reserve, expected_bytes)) target = &paths.overflow;
    else if (limits.recycle && mode == CaptureWriteMode::Recycle) {
        // Prefer the drive with the smaller shortfall to retain more old recordings.
        const auto* first = overflow && (!primary || overflow_free > primary_free) ? &paths.overflow : &paths.primary;
        const auto* second = first == &paths.primary ? &paths.overflow : &paths.primary;
        const bool first_available = first == &paths.primary ? primary : overflow;
        const bool second_available = second == &paths.primary ? primary : overflow;
        if (first_available && room_on(*first, limits, expected_bytes, true)) target = first;
        else if (second_available && room_on(*second, limits, expected_bytes, true)) target = second;
    }
    if (!target && limits.recycle && mode == CaptureWriteMode::TryOnly && (primary || overflow)) {
        const bool prefer_overflow = overflow && (!primary || overflow_free > primary_free);
        if (prepare_storage(limits, expected_bytes, prefer_overflow)) return false;
    }
    if (!target) {
        R().refused.fetch_add(1);
        retention_log("capture_refused kind=%ls why=insufficient_space reserve_mb=%llu requested_mb=%llu",
                      kind ? kind : L"capture", limits.reserve >> 20, expected_bytes >> 20);
        return false;
    }
    if (target == &paths.overflow) retention_log("capture_overflow root=%ls", target->c_str());

    const Session& s = ThisProcess();
    SYSTEMTIME t{};
    GetLocalTime(&t);
    if (swprintf_s(out, out_chars, L"%s\\%s-%04u%02u%02u-%02u%02u%02u-%s-p%u", target->c_str(), kind ? kind : L"capture",
                   t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, s.exe, s.pid) < 0 ||
        (!CreateDirectoryW(out, nullptr) && (GetLastError() != ERROR_ALREADY_EXISTS || require_new))) {
        out[0] = 0;
        return false;
    }
    char name[64];
    json_escape(kind ? kind : L"capture", name, sizeof name);
    TagDir(out, name);
    return true;
}

CaptureWriteGuard::CaptureWriteGuard(const wchar_t* dir, uint64_t bytes, CaptureWriteMode mode)
{
    const std::wstring* root = capture_root(dir);
    if (!root) {
        allowed_ = true;
        return;
    }
    const bool recycle = mode == CaptureWriteMode::Recycle;
    mutex_ = lock_storage(recycle ? 3000 : 0);
    if (!mutex_) return;
    const Limits limits = retention_limits();
    allowed_ = directory_exists(*root, true) && room_on(*root, limits, bytes, recycle);
    if (!allowed_) {
        R().refused.fetch_add(1);
        retention_log("capture_write_refused dir=%ls reserve_mb=%llu requested_mb=%llu", dir, limits.reserve >> 20, bytes >> 20);
    }
}

CaptureWriteGuard::~CaptureWriteGuard()
{
    unlock_storage(mutex_);
}

SavedPicture SavePicture(const std::wstring& dir, const std::wstring& name, const codec::Plane& plane, codec::Content content,
                         const void* data, double pixels_per_unit, CaptureWriteMode mode)
{
    std::vector<uint8_t> packed;
    if (!PackPicture(plane, content, data, packed, pixels_per_unit)) return {};
    const CaptureWriteGuard room(dir.c_str(), packed.size() + 4096, mode);
    if (!room) return {0, true};
    return {WritePacked(std::filesystem::path(dir) / name, packed), false};
}

bool SavePictureView(const std::wstring& path)
{
    const std::filesystem::path stem(path);
    {   // Asked first, not held while the JPEG is made: a recording in progress must not find the storage busy.
        const CaptureWriteGuard room(stem.parent_path().c_str(), 16ull << 20, CaptureWriteMode::TryOnly);
        if (!room) return false;
    }
    return SaveView(stem);
}

void TagDir(const wchar_t* dir, const char* kind)
{
    if (!dir || !dir[0]) return;
    wchar_t path[MAX_PATH];
    swprintf_s(path, L"%s\\session.json", dir);
    if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) return;
    const Session& s = ThisProcess();
    char exe[200], full[700], build[48];
    this_build(build, sizeof build);
    json_escape(s.exe, exe, sizeof exe);
    json_escape(s.path, full, sizeof full);
    FILE* fp = nullptr;
    if (_wfopen_s(&fp, path, L"wb") != 0 || !fp) return;
    std::fprintf(fp, "{\n  \"format\": \"na-capture-session-1\",\n  \"kind\": \"%s\",\n  \"exe\": \"%s\",\n  \"path\": \"%s\",\n"
                     "  \"pid\": %u,\n  \"process_started_utc\": \"%s\",\n  \"process_started_filetime\": %llu,\n  \"build_commit\": \"%s\"\n}\n",
                 kind ? kind : "capture", exe, full, s.pid, s.started_iso, static_cast<unsigned long long>(s.started_utc), build);
    std::fclose(fp);
}
}
