#pragma once
#include <cstdint>
namespace na::vk {
// L and M used two uninitialized private images on the RTX validation fixture.
// 255 is the user's Automatic choice. K and J passed at every input size.
constexpr bool ModelOffered(int model) { return model == 255 || model == 11 || model == 10; }
constexpr uint32_t SavedModel(int model) { return ModelOffered(model) ? static_cast<uint32_t>(model) : 255u; }
constexpr uint32_t EffectiveModel(uint32_t model) { return model == 10u ? 10u : 11u; }
}
