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
    CHECK(!gap.WorthSaying(1000000, 2294, 960)); // nothing missing, however long the game runs
    for (unsigned i = 0; i < 12; ++i) gap.Missed(Missing::Scene, 1000 + i * 8);
    for (unsigned i = 0; i < 5; ++i) gap.Missed(Missing::Upscaler, 1096 + i * 8);
    CHECK(gap.WorthSaying(1140, 2294, 960));
    const Gap was = gap.Take(1720, 720);
    CHECK(was.since_ms == 1000 && was.scene == 12 && was.upscaler == 5);
    CHECK(!gap.WorthSaying(1140, 2294, 960)); // said once
    gap.Missed(Missing::Scene, 2000); // one missed picture in play is no gap worth a line
    CHECK(!gap.WorthSaying(2008, 2294, 960));
    CHECK(gap.WorthSaying(2060, 2294, 960)); // unless it stood for long
    CHECK(gap.Take(1720, 720).scene == 1 && gap.since_ms == 0);
    gap.Missed(Missing::Scene, 3000);
    CHECK(!gap.WorthSaying(9000, 1720, 720)); // the same size as before: the game's own pause
    std::printf(failures ? "%d failures\n" : "switch_gap: ok\n", failures);
    return failures ? 1 : 0;
}
