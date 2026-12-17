#pragma once
// Shader cache. Every GPU program the host builds from HLSL text goes through Compile(), which has
// the same arguments as D3DCompile. The first time a program is needed on a PC it is compiled as
// before and the bytes are kept in %LOCALAPPDATA%\NeuralAlias\shader-cache; every later start loads
// those bytes instead (well under a millisecond, against 20 to 600 ms of compiling while the game
// draws, which is the hitch felt on the first click of a menu setting).
//
// The file name is a 128-bit fingerprint of everything that shapes the bytes: the HLSL text, the
// defines, entry point, target, flags and the compiler DLL itself. So a changed program, a changed
// define or a new compiler can never pick up old bytes: it simply misses and compiles. A file that
// is cut short or damaged fails its own check and is compiled again. Any failure to read or write the
// folder falls back to compiling, exactly as before. Header-only: every library that compiles HLSL
// (host, native DX11, core GPU passes) can use it without a new link dependency.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>
#include <d3dcompiler.h>
#include "host_dx12/diag/event_log.hpp"

namespace na::shader_cache {

namespace detail {

constexpr uint32_t kMagic = 0x4353414Eu;  // "NASC"
constexpr uint32_t kVersion = 1;
constexpr size_t kKeepFiles = 300;        // trimmed to this many (oldest first) once it passes kTrimAbove
constexpr size_t kTrimAbove = 400;        // ~400 x 2-30 KB: a few MB at most

struct Hash128 {
    uint64_t a = 0xcbf29ce484222325ull;   // FNV-1a 64
    uint64_t b = 0x84222325cbf29ce4ull;   // second lane, different start and mixing
    void Add(const void* data, size_t size)
    {
        const auto* p = static_cast<const unsigned char*>(data);
        for (size_t i = 0; i < size; ++i) {
            a = (a ^ p[i]) * 0x100000001b3ull;
            b = (b ^ (p[i] + 0x9Eu)) * 0x00000100000001B3ull;
            b ^= b >> 29;
        }
    }
    void AddText(const char* s)
    {
        const uint32_t n = s ? static_cast<uint32_t>(std::strlen(s)) : 0xFFFFFFFFu;  // null differs from ""
        Add(&n, sizeof n);
        if (s) Add(s, n);
    }
    void AddU64(uint64_t v) { Add(&v, sizeof v); }
};

inline uint64_t Checksum(const void* data, size_t size)
{
    Hash128 h;
    h.Add(data, size);
    return h.a ^ (h.b * 31);
}

// The compiler DLL in use (path, size, file time): a different d3dcompiler never reuses old bytes.
inline uint64_t CompilerIdentity()
{
    static const uint64_t id = [] {
        Hash128 h;
        HMODULE m = GetModuleHandleW(L"d3dcompiler_47.dll");
        wchar_t path[MAX_PATH] = {};
        if (m && GetModuleFileNameW(m, path, MAX_PATH)) {
            h.Add(path, std::wcslen(path) * sizeof(wchar_t));
            WIN32_FILE_ATTRIBUTE_DATA fa{};
            if (GetFileAttributesExW(path, GetFileExInfoStandard, &fa)) {
                h.Add(&fa.nFileSizeLow, sizeof fa.nFileSizeLow);
                h.Add(&fa.ftLastWriteTime, sizeof fa.ftLastWriteTime);
            }
        }
        return h.a ^ h.b;
    }();
    return id;
}

// %LOCALAPPDATA%\NeuralAlias\shader-cache\ (created on first use). Empty: no cache, compile as before.
inline const std::wstring& Folder()
{
    static const std::wstring folder = [] {
        wchar_t base[MAX_PATH] = {};
        const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) return std::wstring();
        std::wstring dir = std::wstring(base) + L"\\NeuralAlias";
        CreateDirectoryW(dir.c_str(), nullptr);
        dir += L"\\shader-cache";
        CreateDirectoryW(dir.c_str(), nullptr);
        const DWORD attr = GetFileAttributesW(dir.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) return std::wstring();
        return dir + L"\\";
    }();
    return folder;
}

struct Header {
    uint32_t magic, version;
    uint64_t key_a, key_b;
    uint64_t size, checksum;
};

inline std::wstring FileFor(uint64_t a, uint64_t b)
{
    wchar_t name[48];
    swprintf_s(name, L"%016llx%016llx.cso", static_cast<unsigned long long>(a), static_cast<unsigned long long>(b));
    return Folder() + name;
}

inline bool Load(uint64_t a, uint64_t b, ID3DBlob** out)
{
    const std::wstring path = FileFor(a, b);
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    bool ok = false;
    Header h{};
    DWORD got = 0;
    if (ReadFile(f, &h, sizeof h, &got, nullptr) && got == sizeof h && h.magic == kMagic && h.version == kVersion &&
        h.key_a == a && h.key_b == b && h.size > 0 && h.size < (64ull << 20)) {
        ID3DBlob* blob = nullptr;
        if (SUCCEEDED(D3DCreateBlob(static_cast<SIZE_T>(h.size), &blob)) && blob) {
            got = 0;
            if (ReadFile(f, blob->GetBufferPointer(), static_cast<DWORD>(h.size), &got, nullptr) && got == h.size &&
                Checksum(blob->GetBufferPointer(), static_cast<size_t>(h.size)) == h.checksum) {
                *out = blob;
                ok = true;
            } else {
                blob->Release();
            }
        }
    }
    CloseHandle(f);
    if (!ok) DeleteFileW(path.c_str());  // damaged or from another format: compiled again and rewritten
    return ok;
}

inline void Store(uint64_t a, uint64_t b, ID3DBlob* blob)
{
    const size_t size = blob->GetBufferSize();
    if (size == 0) return;
    static std::atomic<uint32_t> counter{0};
    const std::wstring path = FileFor(a, b);
    wchar_t suffix[64];
    swprintf_s(suffix, L".%lu.%lu.%u.tmp", GetCurrentProcessId(), GetCurrentThreadId(), counter.fetch_add(1));
    const std::wstring temp = path + suffix;
    HANDLE f = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    const Header h{kMagic, kVersion, a, b, size, Checksum(blob->GetBufferPointer(), size)};
    DWORD put = 0, put2 = 0;
    const bool ok = WriteFile(f, &h, sizeof h, &put, nullptr) && put == sizeof h &&
                    WriteFile(f, blob->GetBufferPointer(), static_cast<DWORD>(size), &put2, nullptr) && put2 == size;
    CloseHandle(f);
    // Written whole under a private name, then moved into place: a reader never sees half a file,
    // and two games writing the same program at once both leave a complete one.
    if (!ok || !MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) DeleteFileW(temp.c_str());
}

// Once per process, in the background: programs from older builds pile up only when their text
// changed, so the folder stays small; past kTrimAbove files the oldest are removed (and stray .tmp).
inline void TrimOnce()
{
    static std::atomic<bool> started{false};
    if (started.exchange(true)) return;
    const std::wstring dir = Folder();
    if (dir.empty()) return;
    std::thread([dir] {
        struct Entry { std::wstring name; FILETIME written; };
        std::vector<Entry> files;
        WIN32_FIND_DATAW fd{};
        HANDLE find = FindFirstFileW((dir + L"*").c_str(), &fd);
        if (find == INVALID_HANDLE_VALUE) return;
        FILETIME day_ago{};
        {
            SYSTEMTIME st{};
            GetSystemTime(&st);
            SystemTimeToFileTime(&st, &day_ago);
            ULARGE_INTEGER t{};
            t.LowPart = day_ago.dwLowDateTime;
            t.HighPart = day_ago.dwHighDateTime;
            t.QuadPart -= 864000000000ull;  // 1 day in 100 ns units
            day_ago.dwLowDateTime = t.LowPart;
            day_ago.dwHighDateTime = t.HighPart;
        }
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            const std::wstring name = fd.cFileName;
            if (name.size() > 4 && name.compare(name.size() - 4, 4, L".tmp") == 0) {
                if (CompareFileTime(&fd.ftLastWriteTime, &day_ago) < 0) DeleteFileW((dir + name).c_str());
                continue;
            }
            if (name.size() > 4 && name.compare(name.size() - 4, 4, L".cso") == 0) files.push_back({name, fd.ftLastWriteTime});
        } while (FindNextFileW(find, &fd));
        FindClose(find);
        if (files.size() <= kTrimAbove) return;
        std::sort(files.begin(), files.end(), [](const Entry& x, const Entry& y) {
            return CompareFileTime(&x.written, &y.written) < 0;
        });
        const size_t remove = files.size() - kKeepFiles;
        for (size_t i = 0; i < remove; ++i) DeleteFileW((dir + files[i].name).c_str());
        na::eventlog::Emit("shader_cache", "trimmed: %zu old programs removed, %zu kept", remove, kKeepFiles);
    }).detach();
}

}  // namespace detail

// Same arguments and results as D3DCompile. A program with an include handler is compiled as before
// (its text is not all in hand), and so is everything when the cache folder can't be used.
inline HRESULT Compile(LPCVOID source, SIZE_T source_size, LPCSTR source_name, const D3D_SHADER_MACRO* defines,
                       ID3DInclude* include, LPCSTR entry, LPCSTR target, UINT flags1, UINT flags2,
                       ID3DBlob** code, ID3DBlob** errors)
{
    if (errors) *errors = nullptr;
    const bool usable = code && source && source_size && !include && !detail::Folder().empty();
    detail::Hash128 key;
    if (usable) {
        key.AddU64(detail::kVersion);
        key.AddU64(detail::CompilerIdentity());
        key.AddU64(source_size);
        key.Add(source, source_size);
        key.AddText(source_name);
        key.AddText(entry);
        key.AddText(target);
        key.AddU64((static_cast<uint64_t>(flags1) << 32) | flags2);
        for (const D3D_SHADER_MACRO* d = defines; d && d->Name; ++d) {
            key.AddText(d->Name);
            key.AddText(d->Definition);
        }
        key.AddU64(0xD3F1u);  // end of defines (no defines differs from an empty list only by this)
        detail::TrimOnce();
        if (detail::Load(key.a, key.b, code)) return S_OK;
    }
    const auto start = std::chrono::steady_clock::now();
    const HRESULT hr = D3DCompile(source, source_size, source_name, defines, include, entry, target, flags1, flags2, code,
                                  errors);
    if (!usable) return hr;
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (SUCCEEDED(hr) && *code) {
        detail::Store(key.a, key.b, *code);
        na::eventlog::Emit("shader_cache", "compiled %s:%s (%s) in %.0f ms; kept, so later starts load it instead",
                           source_name ? source_name : "unnamed", entry ? entry : "?", target ? target : "?", ms);
    }
    return hr;
}

}  // namespace na::shader_cache
