#pragma once

#include "host_dx12/capture/j2_capture.hpp"

#include <windows.h>
#include <cstdio>
#include <filesystem>
#include <string>
#include <utility>

namespace test {

// Capture writes run on a worker. Once the fixture has submitted its frames,
// wait for the files before reading them, even on a busy machine.
inline bool WaitForCaptureWrites()
{
    constexpr ULONGLONG kWaitMs = 20000;
    const ULONGLONG until = GetTickCount64() + kWaitMs;
    for (;;) {
        const auto stats = na::capture::j2::GetStats();
        if (stats.written >= stats.submitted) return true;
        if (!stats.capture_busy || GetTickCount64() >= until) {
            std::printf("capture writes did not finish: %u written, %u submitted, %u errors\n",
                        stats.written, stats.submitted, stats.errors);
            return false;
        }
        Sleep(50);
    }
}

class CaptureScratch {
public:
    CaptureScratch() = default;
    CaptureScratch(const CaptureScratch&) = delete;
    CaptureScratch& operator=(const CaptureScratch&) = delete;
    ~CaptureScratch() { Close(); }

    bool Open(const wchar_t* prefix)
    {
        if (!directory_.empty()) return false;
        wchar_t temp[MAX_PATH]{};
        const DWORD length = GetTempPathW(MAX_PATH, temp);
        if (!length || length >= MAX_PATH) return false;

        std::error_code ec;
        const auto base = std::filesystem::canonical(temp, ec);
        if (ec) return false;
        const auto directory = base / (std::wstring(prefix) + std::to_wstring(GetCurrentProcessId()) +
                                       L"-" + std::to_wstring(GetTickCount64()));
        // Leave room for the overlay fixture's "before" and "after" children.
        if (directory.native().size() + 7 >= MAX_PATH || !std::filesystem::create_directory(directory, ec)) {
            std::printf("could not create capture scratch directory: %ls (error %d)\n", directory.c_str(), ec.value());
            return false;
        }
        directory_ = directory;
        writer_stopped_ = false;
        return true;
    }

    const std::filesystem::path& Path() const { return directory_; }

    bool StopWriter()
    {
        if (!writer_stopped_) {
            na::capture::j2::Shutdown();
            writer_stopped_ = !na::capture::j2::GetStats().capture_busy;
        }
        return writer_stopped_;
    }

    bool Close()
    {
        if (directory_.empty()) return true;
        auto directory = std::exchange(directory_, {});
        if (!StopWriter()) {
            std::printf("capture writer still active; scratch left at %ls\n", directory.c_str());
            return false;
        }
        if (GetEnvironmentVariableW(L"NA_TEST_KEEP_CAPTURE", nullptr, 0)) {
            std::printf("capture evidence: %ls\n", directory.c_str());
            return true;
        }

        const DWORD attributes = GetFileAttributesW(directory.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            std::printf("capture scratch directory changed; cleanup skipped: %ls\n", directory.c_str());
            return false;
        }
        std::error_code ec;
        std::filesystem::remove_all(directory, ec);
        if (ec) std::printf("capture scratch cleanup failed: %ls (error %d)\n", directory.c_str(), ec.value());
        return !ec;
    }

private:
    std::filesystem::path directory_;
    bool writer_stopped_ = false;
};

} // namespace test
