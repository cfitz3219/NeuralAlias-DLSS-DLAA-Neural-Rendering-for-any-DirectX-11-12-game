// How long a picture was shown enlarged after a change of size, and what it waited for (src/core/switch_gap.hpp).
#include "core/switch_gap.hpp"
#include <cstdio>

using na::switch_gap::Gap;
using na::switch_gap::Missing;
static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAILED line %d: %s\n", __LINE__, #x); ++failures; } } while (0)

int main()
{
    Gap gap;
    CHECK(!gap.WorthSaying(1000000)); // nothing missing, however long the game runs
    for (unsigned i = 0; i < 12; ++i) gap.Missed(Missing::Scene, 1000 + i * 8);
    for (unsigned i = 0; i < 5; ++i) gap.Missed(Missing::Upscaler, 1096 + i * 8);
    CHECK(gap.WorthSaying(1140));
    const Gap was = gap.Take();
    CHECK(was.since_ms == 1000 && was.scene == 12 && was.upscaler == 5);
    CHECK(!gap.WorthSaying(1140)); // said once
    gap.Missed(Missing::Scene, 2000); // one missed picture in play is no gap worth a line
    CHECK(!gap.WorthSaying(2008));
    CHECK(gap.WorthSaying(2060)); // unless it stood for long
    CHECK(gap.Take().scene == 1 && gap.since_ms == 0);
    std::printf(failures ? "%d failures\n" : "switch_gap: ok\n", failures);
    return failures ? 1 : 0;
}
