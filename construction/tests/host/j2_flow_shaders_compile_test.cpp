// The J2 flow programs compile with the real HLSL compiler: every entry point of both sources, with the target and
// flags compute_flow uses (compute_flow_programs.inc). No device needed, so this runs in CI.
// Why it exists: the camera-free programs (`measure`, `cut_state`, `cut_show`, and the screen fit's
// `fit_sample`, `fit_accum`, `fit_solve`) are compiled when the
// game starts, and a failure there is quiet by design (the residual path keeps working and measured
// motion reports itself unavailable). Here a program that does not compile is a failed test, with
// the compiler's own message.
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <chrono>
#include <thread>
#include <vector>

#include "host_dx12/j2/flow_shader_entries.hpp"
#include "host_dx12/j2/flow_shaders.hpp"
#include "host_dx12/j2/replay_motion_shader.hpp"

int main()
{
    // The list the build step compiles and compute_flow uses (flow_shader_entries.hpp): one list, so a program
    // cannot be compiled here and forgotten there.
    struct Entry { const char* name; const char* source; size_t size; };
    Entry kEntries[sizeof na::j2::kFlowEntries / sizeof na::j2::kFlowEntries[0]]{};
    for (size_t i = 0; i < sizeof kEntries / sizeof kEntries[0]; ++i) {
        const na::j2::FlowEntry& f = na::j2::kFlowEntries[i];
        kEntries[i] = {f.name, f.source ? na::j2::kCandidateShader : na::j2::kFlowShader,
                       f.source ? sizeof na::j2::kCandidateShader - 1 : sizeof na::j2::kFlowShader - 1};
    }
    // Every entry compiles on its own thread (D3DCompile is thread-safe): since the neighbour-motion programs
    // (2026-12-10) the whole list takes about a minute in one line on a CI runner; the report keeps the list's order.
    constexpr size_t kCount = sizeof kEntries / sizeof kEntries[0];
    struct Outcome { bool ok = false; std::string line, messages; };
    std::vector<Outcome> outcomes(kCount);
    std::vector<std::thread> workers;
    for (size_t i = 0; i < kCount; ++i)
        workers.emplace_back([&, i] {
            const Entry& e = kEntries[i];
            Microsoft::WRL::ComPtr<ID3DBlob> code, messages;
            const auto began = std::chrono::steady_clock::now();
            const HRESULT hr = D3DCompile(e.source, e.size, "j2_flow", nullptr, nullptr, e.name,
                                          "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &messages);
            Outcome& o = outcomes[i];
            o.ok = SUCCEEDED(hr) && code && code->GetBufferSize() > 0;
            char line[256];
            const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
            std::snprintf(line, sizeof line, "j2_flow_shaders_compile_test: %s %s (%zu bytes, hr=0x%08lx, %.1f s)\n", e.name, o.ok ? "compiles" : "DOES NOT COMPILE",
                          code ? static_cast<size_t>(code->GetBufferSize()) : size_t(0), static_cast<unsigned long>(hr), seconds);
            o.line = line;
            if (messages && messages->GetBufferSize()) { // warnings are shown too: they name the line
                const char* text = static_cast<const char*>(messages->GetBufferPointer());
                const size_t n = strnlen(text, messages->GetBufferSize());
                o.messages.assign(text, n < 1800 ? n : 1800);
            }
        });
    for (std::thread& w : workers) w.join();
    int failures = 0;
    for (const Outcome& o : outcomes) {
        std::fputs(o.line.c_str(), stdout);
        if (!o.messages.empty()) std::printf("%s\n", o.messages.c_str());
        if (!o.ok) ++failures;
    }
    // The draw-replay motion pass (replay_motion.cpp), with its own targets and flags: its pixel
    // program also counts, per draw, the pixels apart from the screen's own motion (core/replay_movers.hpp).
    static const char* const kReplay[][2] = {{"vs", "vs_5_0"}, {"ps", "ps_5_0"}};
    for (const auto& e : kReplay) {
        Microsoft::WRL::ComPtr<ID3DBlob> code, messages;
        const HRESULT hr = D3DCompile(na::j2::replay_motion::kShader, sizeof na::j2::replay_motion::kShader - 1, "replay_motion.hlsl", nullptr, nullptr,
                                      e[0], e[1], D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_IEEE_STRICTNESS, 0, &code, &messages);
        const bool ok = SUCCEEDED(hr) && code && code->GetBufferSize() > 0;
        std::printf("j2_flow_shaders_compile_test: replay_motion %s %s (%zu bytes, hr=0x%08lx)\n", e[0], ok ? "compiles" : "DOES NOT COMPILE",
                    code ? static_cast<size_t>(code->GetBufferSize()) : size_t(0), static_cast<unsigned long>(hr));
        if (messages && messages->GetBufferSize()) {
            const char* text = static_cast<const char*>(messages->GetBufferPointer());
            const size_t n = strnlen(text, messages->GetBufferSize());
            std::printf("%.*s\n", static_cast<int>(n < 1800 ? n : 1800), text);
        }
        if (!ok) ++failures;
    }
    std::printf("j2_flow_shaders_compile_test: %s (%d of %zu programs failed)\n", failures ? "FAIL" : "PASS", failures,
                sizeof kEntries / sizeof kEntries[0] + sizeof kReplay / sizeof kReplay[0]);
    return failures ? 1 : 0;
}
