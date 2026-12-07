#include "vk_menu_input.hpp"

namespace na::vkmenu::input {

void SetWindow(void*, void (*)(const char*)) {}
void Poll(bool, Frame& out) { out = Frame{}; }
void SetOpen(bool) {}
uint32_t Guards() { return 0; }

} // namespace na::vkmenu::input
