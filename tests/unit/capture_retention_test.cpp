#include "test_support.hpp"
#include "core/capture_retention.hpp"

using namespace na::capture::retention;

int main()
{
    constexpr uint64_t GiB = 1ull << 30;
    int failures = 0;
    const auto check = [&](bool ok, const char* explanation) {
        if (!ok) {
            std::printf("FAIL: %s\n", explanation);
            ++failures;
        }
    };

    check(HasRoom(27 * GiB, 25 * GiB, 2 * GiB), "admit a capture that leaves exactly the reserve");
    check(!HasRoom(26 * GiB, 25 * GiB, 2 * GiB), "count the upcoming capture, not just the free floor");
    check(!HasRoom(3 * GiB, 25 * GiB, 0), "never mistake unsigned underflow for available space");
    check(HasRoom(UINT64_MAX, UINT64_MAX - 1, 1), "large valid capture budget works");
    check(!HasRoom(UINT64_MAX, UINT64_MAX - 1, 2), "capture plus reserve never wraps");
    check(!HasRoom(GiB, 0, 2 * GiB), "disabling the floor still requires space for the capture");

    std::vector<Candidate> folders{{5, 4 * GiB}, {2, 1 * GiB}, {3, 2 * GiB}};
    std::stable_sort(folders.begin(), folders.end(), Older);
    check(folders[0].created == 2 && folders[1].created == 3 && folders[2].created == 5,
          "reclaim eligible sessions oldest first regardless of the bytes they occupy");
    check(CanReclaim(23 * GiB, 25 * GiB, 3 * GiB, folders), "candidate space can fund the new request");
    check(!CanReclaim(17 * GiB, 25 * GiB, 1 * GiB, folders), "if all eligible sessions cannot make room, keep them");
    check(CanReclaim(UINT64_MAX - 2, UINT64_MAX - 1, 1, {{0, 5}}), "saturate the total rather than overflow");

    std::printf("capture_retention: %s (%d failures)\n", failures ? "FAILED" : "ok", failures);
    return failures ? 1 : 0;
}
