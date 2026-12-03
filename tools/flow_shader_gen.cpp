// Build step: compiles the programs of flow_shaders.hpp with the target and flags compute_flow used
// while a game ran, and writes them as bytes for compute_flow to use (flow_shader_entries.hpp says why).
// Usage: na_flow_shader_gen <output file>. A program that does not compile fails the build with the
// compiler's own message.
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstring>

#include "host_dx12/j2/flow_shader_entries.hpp"
#include "host_dx12/j2/flow_shaders.hpp"

int main(int argc, char** argv)
{
    if (argc < 2) {
        std::fprintf(stderr, "na_flow_shader_gen: no output file given\n");
        return 2;
    }
    FILE* out = nullptr;
    if (fopen_s(&out, argv[1], "wb") != 0 || !out) {
        std::fprintf(stderr, "na_flow_shader_gen: cannot write %s\n", argv[1]);
        return 2;
    }
    std::fprintf(out, "// Made by na_flow_shader_gen from flow_shaders.hpp when the program is built. Not kept in the repository.\n");
    int failures = 0;
    for (const na::j2::FlowEntry& e : na::j2::kFlowEntries) {
        const char* source = e.source ? na::j2::kCandidateShader : na::j2::kFlowShader;
        const size_t size = e.source ? sizeof na::j2::kCandidateShader - 1 : sizeof na::j2::kFlowShader - 1;
        Microsoft::WRL::ComPtr<ID3DBlob> code, messages;
        const HRESULT hr = D3DCompile(source, size, e.source ? "j2_candidates" : "j2_flow", nullptr, nullptr, e.name, "cs_5_0",
                                      D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &messages);
        if (FAILED(hr) || !code || !code->GetBufferSize()) {
            const char* text = messages ? static_cast<const char*>(messages->GetBufferPointer()) : "";
            const size_t n = messages ? strnlen(text, messages->GetBufferSize()) : 0;
            std::fprintf(stderr, "na_flow_shader_gen: %s DOES NOT COMPILE (hr=0x%08lx)\n%.*s\n", e.name, static_cast<unsigned long>(hr),
                         static_cast<int>(n < 4000 ? n : 4000), text);
            ++failures;
            continue;
        }
        const auto* bytes = static_cast<const unsigned char*>(code->GetBufferPointer());
        const size_t count = code->GetBufferSize();
        std::fprintf(out, "static const unsigned char kBuilt_%s[%zu] = {", e.name, count);
        for (size_t i = 0; i < count; ++i) std::fprintf(out, i % 32 ? "%u," : "\n%u,", static_cast<unsigned>(bytes[i]));
        std::fprintf(out, "\n};\n");
    }
    std::fprintf(out, "struct BuiltProgram { int source; const char* name; const unsigned char* bytes; size_t size; };\n"
                      "static const BuiltProgram kBuiltPrograms[] = {\n");
    for (const na::j2::FlowEntry& e : na::j2::kFlowEntries)
        std::fprintf(out, "    {%d, \"%s\", kBuilt_%s, sizeof kBuilt_%s},\n", e.source, e.name, e.name, e.name);
    std::fprintf(out, "};\n");
    const bool written = std::fclose(out) == 0;
    if (failures || !written) {
        std::remove(argv[1]); // never leave half a file for the next build to pick up
        return 1;
    }
    return 0;
}
