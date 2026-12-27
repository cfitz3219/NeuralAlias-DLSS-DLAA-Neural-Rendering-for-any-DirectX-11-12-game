// Plays every recording in tests/recordings through the camera logic that decides what motion DLSS is told and when its
// history restarts. The file says what should happen (tests/recordings/README.md).
#include "test_support.hpp"
#include "providers/camera/camera_tracker.hpp"
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
using namespace na::camera;
namespace fs = std::filesystem;

namespace {
struct Frame {
    uint64_t number = 0;
    uint32_t w = 0, h = 0;
    double jitter[2]{}, drawn[2]{};
    bool restart = false, has_camera = false, cut = false;
    Matrix camera{}; // unjittered, as the motion pass was given it
};
void Need(bool ok, const std::string& where) { if (!ok) throw std::runtime_error(where); }
std::vector<Frame> Read(const std::string& text) // numbers and these few words only, so nothing personal can slip in
{
    std::vector<Frame> out;
    std::istringstream lines(text);
    std::string line, word;
    for (unsigned n = 1; std::getline(lines, line); ++n) {
        const std::string where = "line " + std::to_string(n) + " is not a recorded frame";
        if (n == 1) { Need(line.rfind("# ", 0) == 0 && line.size() < 200, "the first line must say what the recording shows"); continue; }
        std::istringstream in(line);
        Frame f;
        const auto say = [&](const char* expected) { Need(in >> word && word == expected, where); };
        const auto either = [&](const char* yes, const char* no) { Need(in >> word && (word == yes || word == no), where); return word == yes; };
        say("frame"); Need(bool(in >> f.number), where);
        say("size"); Need(in >> f.w >> f.h && f.w && f.h, where);
        say("jitter"); Need(bool(in >> f.jitter[0] >> f.jitter[1]), where);
        f.restart = either("restart", "keep");
        Need(bool(in >> word) && (word == "nocamera" || word == "cut" || word == "same"), where);
        if (word != "nocamera") {
            f.has_camera = true;
            f.cut = word == "cut";
            say("drawn"); Need(bool(in >> f.drawn[0] >> f.drawn[1]), where);
            say("camera"); for (double& v : f.camera) Need(bool(in >> v), where);
        }
        Need(!(in >> word), where);
        out.push_back(f);
    }
    Need(out.size() >= 2 && out.size() <= 60, "a recording has 2 to 60 frames");
    return out;
}
double Apart(const Matrix& a, const Matrix& b)
{
    double most = 0;
    for (size_t i = 0; i < 16; ++i) most = std::max(most, std::fabs(a[i] - b[i]) / std::max(1.0, std::fabs(b[i])));
    return most;
}
void Replay(const std::vector<Frame>& frames)
{
    CameraTracker tracker;
    const Frame* before = nullptr; // the last frame with a camera
    for (const Frame& f : frames) {
        const std::string where = "frame " + std::to_string(f.number) + ": ";
        Need(std::fabs(f.jitter[0]) <= 0.5001 && std::fabs(f.jitter[1]) <= 0.5001, where + "DLSS is told jitter of more than half a pixel");
        if (!f.has_camera) continue;
        Need(f.restart || !f.cut, where + "the camera cut, and DLSS's history was kept");
        // The matrix as the game drew with it: the recorded one with this frame's jitter put back. The recording already
        // holds back a jump until the next frame confirms it, so it is not asked for a second confirmation here.
        const Matrix drawn = UnjitterViewProjection(TransposeMatrix(f.camera), -f.drawn[0], -f.drawn[1], f.w, f.h);
        const CameraFrame c = tracker.Update(drawn, f.number, f.w, f.h, f.drawn);
        Need(c.valid, where + "the camera is not recognised");
        Need(c.camera_cut == f.cut, where + (f.cut ? "a cut was missed" : "a cut was seen where there is none, reason " + std::to_string(c.cut_reason)));
        Need(Apart(c.view_proj_current_row, f.camera) < 1e-6, where + "the jitter was not taken out of the camera");
        Need(Apart(c.view_proj_previous_row, f.cut ? f.camera : before->camera) < 1e-6, where + "the motion is measured from the wrong frame");
        before = &f;
    }
}
std::string Refused(const std::string& text) { try { Replay(Read(text)); } catch (const std::exception& e) { return e.what(); } return {}; }
std::string Swap(std::string text, size_t line, const std::string& from, const std::string& to)
{
    size_t at = 0;
    while (line--) at = text.find('\n', at) + 1;
    at = text.find(from, at);
    return text.replace(at, from.size(), to);
}
} // namespace

int main()
{
    std::string sample;
    std::vector<std::pair<std::string, std::string>> all;
    for (const auto& e : fs::directory_iterator(NA_RECORDINGS)) {
        if (e.path().extension() != ".txt") continue;
        std::ifstream in(e.path(), std::ios::binary);
        all.push_back({e.path().stem().string(), {std::istreambuf_iterator<char>(in), {}}});
        if (all.back().first == "made_up_walk_and_scene_change") sample = all.back().second;
    }
    return test::run({
        {"every recording plays through as it should", [&] {
            CHECK(!all.empty());
            for (const auto& [name, text] : all) {
                CHECK(text.size() <= 64 * 1024);
                try { Replay(Read(text)); } catch (const std::exception& e) { throw std::runtime_error(name + ", " + e.what()); }
                std::printf("  %s\n", name.c_str());
            }
        }},
        {"the replay notices a wrong recording", [&] {
            CHECK(!sample.empty());
            CHECK(Refused(Swap(sample, 5, "keep same", "restart cut")).find("a cut was missed") != std::string::npos);
            CHECK(Refused(Swap(sample, 12, "restart cut", "keep same")).find("a cut was seen") != std::string::npos);
            CHECK(Refused(Swap(sample, 12, "restart cut", "keep cut")).find("history was kept") != std::string::npos);
            CHECK(Refused(Swap(sample, 3, "jitter 0.25", "jitter 0.75")).find("half a pixel") != std::string::npos);
        }},
        {"a file with anything but numbers in it is refused", [&] {
            CHECK(Refused(Swap(sample, 4, "size", "exe")).find("line 5") != std::string::npos);
            CHECK(Refused(Swap(sample, 4, "\n", " C:\\Users\\Someone\n")).find("line 5") != std::string::npos);
        }},
    });
}
