#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdio>

namespace {
constexpr char kSource[] =
#include "host_dx12/j2/sharpen_edge_shader.inc"
;
struct Variant {
    const char* name;
    const char* full_color;
    const char* detail;
    const char* strength;
    const char* limit;
};
constexpr Variant kVariants[] = {
    {"Options", "0", "detailGain", "colorStrength", "maxOutput"},
    {"Full", "1", "detailGain", "colorStrength", "maxOutput"},
    {"Packed49", "1", "1.357715964", "(74.0/150.0)", "64512.0"},
    {"Packed50", "1", "1.435395837", ".5", "64512.0"},
    {"Packed100", "1", "25.679275513", "1.0", "64512.0"},
};
void write_bytes(FILE* output, const char* name, const unsigned char* bytes, size_t size)
{
    std::fprintf(output, "alignas(4) constexpr unsigned char k%s[] = {", name);
    for (size_t i = 0; i < size; ++i)
        std::fprintf(output, i % 32 ? "%u," : "\n%u,", static_cast<unsigned>(bytes[i]));
    std::fprintf(output, "\n};\n");
}
}
int main(int argc, char** argv)
{
    if (argc != 2) return 2;
    FILE* output = nullptr;
    if (fopen_s(&output, argv[1], "wb") != 0 || !output) return 2;
    bool ok = true;
    for (const auto& variant : kVariants) {
        const D3D_SHADER_MACRO defines[] = {{"SHARP_FULL_COLOR", variant.full_color},
                                            {"SHARP_DETAIL", variant.detail}, {"SHARP_LIMIT", variant.limit},
                                            {"SHARP_STRENGTH", variant.strength},
                                            {nullptr, nullptr}};
        Microsoft::WRL::ComPtr<ID3DBlob> shader, error;
        const auto hr = D3DCompile(kSource, sizeof kSource - 1, "sharpen_edge_shader.inc", defines, nullptr,
                                    "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &shader, &error);
        if (FAILED(hr) || !shader) {
            std::fprintf(stderr, "Sharpening %s did not compile. %s\n", variant.name,
                         error ? static_cast<const char*>(error->GetBufferPointer()) : "");
            ok = false;
            break;
        }
        write_bytes(output, variant.name, static_cast<const unsigned char*>(shader->GetBufferPointer()), shader->GetBufferSize());
    }
    ok = std::fclose(output) == 0 && ok;
    if (!ok) std::remove(argv[1]);
    return ok ? 0 : 1;
}

