#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdio>
#include <fstream>
#include <vector>

namespace {
constexpr char kSource[] =
#include "host_dx12/j2/sharpen_edge_shader.inc"
;
struct Variant {
    const char* name;
    const char* full_color;
    const char* detail;
    const char* limit;
};
constexpr Variant kVariants[] = {
    {"Options", "0", "detailGain", "maxOutput"},
    {"Full", "1", "detailGain", "maxOutput"},
    {"Packed49", "1", "1.357715964", "64512.0"},
    {"Packed50", "1", "1.435395837", "64512.0"},
    {"Packed100", "1", "25.679275513", "64512.0"},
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
    if (argc != 3) return 2;
    constexpr size_t bytes = 65u * 65u * 65u * 4u;
    std::vector<unsigned char> table(bytes);
    std::ifstream cube(argv[2], std::ios::binary);
    if (!cube.read(reinterpret_cast<char*>(table.data()), bytes) || cube.peek() != std::char_traits<char>::eof()) {
        std::fprintf(stderr, "Expected a complete 65 x 65 x 65 RG16F sharpening lookup\n");
        return 2;
    }
    FILE* output = nullptr;
    if (fopen_s(&output, argv[1], "wb") != 0 || !output) return 2;
    bool ok = true;
    for (const auto& variant : kVariants) {
        const D3D_SHADER_MACRO defines[] = {{"SHARP_FULL_COLOR", variant.full_color},
                                            {"SHARP_DETAIL", variant.detail}, {"SHARP_LIMIT", variant.limit},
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
    if (ok) write_bytes(output, "Cube", table.data(), table.size());
    ok = std::fclose(output) == 0 && ok;
    if (!ok) std::remove(argv[1]);
    return ok ? 0 : 1;
}

