// Which games may be told "no" when they ask for their fullscreen back: only those whose own code can take it.
#include "test_support.hpp"
#include "host_dx12/native_present/refusal_guard.hpp"
#include <initializer_list>
#include <vector>
using namespace na::native_present::refusal;
namespace {
Proof read(std::initializer_list<int> code)
{
    std::vector<uint8_t> b;
    for (int c : code) b.push_back(static_cast<uint8_t>(c));
    return ReadAnswerUse(b.data(), b.size());
}
}
int main()
{
    return test::run({
        {"an answer nobody looks at", [] {
            CHECK(read({0x48, 0x8B, 0x03}) == Proof::Ignored);                         // mov rax,[rbx]: the next call's table
            CHECK(read({0x48, 0x8B, 0x0B, 0x48, 0x8B, 0x01}) == Proof::Ignored);       // mov rcx,[rbx]; mov rax,[rcx]
            CHECK(read({0x33, 0xC0}) == Proof::Ignored);                               // xor eax,eax
            CHECK(read({0xE8, 0, 0, 0, 0}) == Proof::Ignored);                         // another call
            CHECK(read({0xB8, 1, 0, 0, 0}) == Proof::Ignored);                         // mov eax,1
            CHECK(read({0xEB, 0x01, 0xCC, 0x33, 0xC0}) == Proof::Ignored);             // over a jump
        }},
        {"an answer compared with this very error", [] {
            CHECK(read({0x3D, 0x22, 0x00, 0x7A, 0x88}) == Proof::Named);               // cmp eax,887A0022h
            CHECK(read({0x8B, 0xD8, 0x81, 0xFB, 0x22, 0x00, 0x7A, 0x88}) == Proof::Named); // mov ebx,eax; cmp ebx,...
            CHECK(read({0x85, 0xC0, 0x79, 0x05, 0x3D, 0x22, 0x00, 0x7A, 0x88}) == Proof::Named); // done? else: this error?
            CHECK(read({0x85, 0xC0, 0x78, 0x01, 0xC3, 0x3D, 0x22, 0x00, 0x7A, 0x88}) == Proof::Named); // failed? there
            CHECK(read({0x3D, 0x01, 0x00, 0x7A, 0x88, 0x74, 0x05, 0x3D, 0x22, 0x00, 0x7A, 0x88}) == Proof::Named); // another error first
        }},
        {"an answer looked at in any other way is unknown", [] {
            CHECK(read({0x85, 0xC0, 0x75, 0x02, 0x33, 0xC0, 0xCC}) == Proof::Unknown); // test eax,eax; jne
            CHECK(read({0x85, 0xC0, 0x33, 0xC0}) == Proof::Unknown);                   // looked, then overwritten
            CHECK(read({0xC3}) == Proof::Unknown);                                     // handed to the caller
            CHECK(read({0x48, 0x83, 0xC4, 0x28, 0xC3}) == Proof::Unknown);
            CHECK(read({0x89, 0x44, 0x24, 0x20, 0x33, 0xC0}) == Proof::Unknown);       // kept in memory
            CHECK(read({0x8B, 0xC8, 0xE8, 0, 0, 0, 0}) == Proof::Unknown);             // mov ecx,eax; call check
            CHECK(read({0xC1, 0xE8, 0x1F}) == Proof::Unknown);                         // shr eax,31: failed or not
            CHECK(read({0x83, 0xC0, 0x01, 0x33, 0xC0}) == Proof::Unknown);
            CHECK(read({0x8B, 0xD8, 0xE8, 0, 0, 0, 0, 0x85, 0xDB, 0x78, 0x00, 0xC3}) == Proof::Unknown); // kept over a call, then looked at
            CHECK(read({0xB0, 0x01}) == Proof::Unknown);                               // only its lowest byte is overwritten
            CHECK(read({0x74, 0x02, 0x33, 0xC0}) == Proof::Unknown);                   // a branch on something we don't know
            CHECK(read({0xC5, 0xF8, 0x77, 0x33, 0xC0}) == Proof::Unknown);             // an instruction we don't read
            CHECK(read({0x48, 0x8B}) == Proof::Unknown);                               // cut off
            CHECK(read({}) == Proof::Unknown);
            CHECK(read({0xEB, 0xFE}) == Proof::Unknown);                               // round and round
            CHECK(read({0xE9, 0, 0, 0, 0x7F}) == Proof::Unknown);                      // away from what may be read
        }},
        {"only a proven place is told no, and not for ever while the game stays at its size", [] {
            Guard g;
            CHECK(g.Asked(Proof::Ignored, false, 1, 1) == Answer::Fullscreen); // no trial
            g.Begin(0, 1000);
            CHECK(g.Asked(Proof::Unknown, false, 1, 1000) == Answer::Fullscreen);
            for (uint32_t i = 0; i < kAsks; ++i) CHECK(g.Asked(Proof::Named, false, i, 1000) == Answer::No);
            CHECK(g.Asked(Proof::Named, false, 9, 1000) == Answer::Fullscreen);
            CHECK(g.Asked(Proof::Named, true, 9, 1000) == Answer::No); // it follows its window: asking every picture costs nothing
            CHECK(g.Asked(Proof::Unknown, true, 9, 1000) == Answer::Fullscreen);
        }},
        {"a new question right after a no ends the trial, an old one does not", [] {
            Guard g;
            CHECK(!g.Checks(7, 1));
            g.Begin(0, 1000);
            CHECK(!g.Checks(7, 10)); // how it learned of the loss
            CHECK(g.Asked(Proof::Ignored, false, 10, 1000) == Answer::No);
            CHECK(!g.Checks(7, 10));
            CHECK(g.Checks(8, 10));
            CHECK(g.Checks(8, 12));
            CHECK(!g.Checks(8, 13)); // much later it is a question like any other
            CHECK(!g.Checks(8, 13));
        }},
        {"a trial ends by itself, and its note is crossed out once the game has coped", [] {
            Guard g;
            CHECK(!g.Coped(99999));
            g.Begin(0, 1000);
            CHECK(!g.TooLong(false, 1000 + kFollowMs - 1));
            CHECK(g.TooLong(false, 1000 + kFollowMs));
            CHECK(!g.TooLong(true, 1000 + kFollowMs));
            CHECK(g.Asked(Proof::Ignored, false, 1, 2000) == Answer::No);
            g.End();
            CHECK(!g.TooLong(false, 99999));
            CHECK(!g.Coped(1000 + kSureMs));
            CHECK(g.Coped(2000 + kSureMs));
            CHECK(!g.Coped(3000 + kSureMs)); // once
        }},
        {"a player who closes a game that goes on well does not end its trials", [] {
            Guard g;
            CHECK(!g.ClosedByPlayer(99999, 99999)); // no trial
            g.Begin(100, 1000);
            CHECK(g.Asked(Proof::Named, false, 200, 2000) == Answer::No);
            CHECK(!g.ClosedByPlayer(9999, 2000 + kQuietMs - 1));            // it may have closed itself
            CHECK(!g.ClosedByPlayer(200 + kQuietPictures - 1, 2000 + kQuietMs)); // it stood still
            CHECK(g.Pending());
            CHECK(g.ClosedByPlayer(200 + kQuietPictures, 2000 + kQuietMs));
            CHECK(!g.Pending());
            CHECK(!g.Coped(99999)); // crossed out already
        }},
        {"a game that ended during a trial is never told no again", [] {
            Guard g;
            g.Forbid();
            CHECK(!g.Allowed());
            g.Begin(0, 1);
            CHECK(g.Asked(Proof::Named, true, 1, 1) == Answer::Fullscreen);
        }},
    });
}
