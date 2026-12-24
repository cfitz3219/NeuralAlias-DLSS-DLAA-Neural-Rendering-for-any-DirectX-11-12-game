// A short message on the screen while the menu is closed (Cort, Dec 23: the pop-ups when NeuralAlias takes over a
// game's own TAA). Any thread posts; the overlay draws it at present, after the game's frame, so nothing NeuralAlias
// or the game reads from that frame ever holds it. One state per module (header only).
#pragma once

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <string>

namespace na::notice {

constexpr uint64_t kMinMs = 1500;     // a message stays at least this long before another replaces it or it goes
constexpr uint64_t kFadeInMs = 150;
constexpr uint64_t kFadeOutMs = 450;
constexpr uint64_t kMaxMs = 30000;    // a message nothing ends goes after this

// What to draw now: no text, nothing. `id` changes with each message (for the log).
struct Shown {
    std::string text;
    float alpha = 0;
    uint64_t id = 0;
};

namespace detail {
struct State {
    std::mutex m;
    std::string text, pending;
    uint64_t shown_ms = 0, hold_ms = 0, pending_hold_ms = 0, end_ms = 0;
    bool has_pending = false;
    uint64_t id = 0;
};
inline State& Get()
{
    static State* s = new State; // never destroyed: the present thread may run during process exit
    return *s;
}
inline void Begin(State& s, const std::string& text, uint64_t hold_ms, uint64_t now)
{
    s.text = text;
    s.shown_ms = now;
    s.hold_ms = (std::min)(hold_ms, kMaxMs);
    s.end_ms = 0;
    s.has_pending = false;
    ++s.id;
}
} // namespace detail

// Shows `text` for `hold_ms`, then it fades. While another message has been up less than kMinMs it waits until then
// (a later Post takes the waiting one's place), so each message can be read.
inline void Post(const char* text, uint64_t hold_ms)
{
    if (!text || !text[0]) return;
    auto& s = detail::Get();
    std::lock_guard<std::mutex> l(s.m);
    const uint64_t now = GetTickCount64();
    if (!s.text.empty() && now < s.shown_ms + kMinMs) {
        s.pending = text;
        s.pending_hold_ms = hold_ms;
        s.has_pending = true;
        return;
    }
    detail::Begin(s, text, hold_ms, now);
}

// The message up now goes (once it has been up kMinMs); one waiting is dropped.
inline void End()
{
    auto& s = detail::Get();
    std::lock_guard<std::mutex> l(s.m);
    s.has_pending = false;
    if (!s.text.empty() && !s.end_ms) s.end_ms = GetTickCount64();
}

// The present thread, once a frame with the menu closed: what to draw.
inline Shown Frame()
{
    auto& s = detail::Get();
    std::lock_guard<std::mutex> l(s.m);
    const uint64_t now = GetTickCount64();
    if (s.has_pending && (s.text.empty() || now >= s.shown_ms + kMinMs)) detail::Begin(s, s.pending, s.pending_hold_ms, now);
    if (s.text.empty()) return {};
    uint64_t fade_at = s.shown_ms + s.hold_ms;
    if (s.end_ms) fade_at = (std::min)(fade_at, (std::max)(s.end_ms, s.shown_ms + kMinMs));
    if (now >= fade_at + kFadeOutMs) {
        s.text.clear();
        return {};
    }
    Shown out;
    out.text = s.text;
    out.id = s.id;
    const float in = static_cast<float>(now - s.shown_ms) / static_cast<float>(kFadeInMs);
    const float gone = now > fade_at ? static_cast<float>(now - fade_at) / static_cast<float>(kFadeOutMs) : 0.0f;
    out.alpha = (std::max)(0.0f, (std::min)(1.0f, (std::min)(in, 1.0f - gone)));
    return out;
}

} // namespace na::notice
