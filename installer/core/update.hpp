// The update check's decisions, kept apart from the network so they can be tested anywhere.
// The installer asks GitHub (once a day, see app/main.cpp) for this project's newest published release, then
// asks how this installer's own build compares with that release. It offers the release only when this build
// is strictly older (GitHub says "behind") AND the release does not name this build: a release's tag can sit a
// few commits after the build it ships (the 0.9.0 beta's tag does), so a release whose name, notes or files
// carry this build's hash (the download is named NeuralAlias-Beta-<hash>.zip) is this build. A newer test
// build, a build from another line of work, or any answer it cannot read offers nothing. Nothing is
// downloaded or replaced: the offer is a link to the release page.
#pragma once
#include <string>
#include <string_view>

namespace na::update {

inline constexpr std::string_view kRepository = "cfitz3219/NeuralAlias-DLSS-DLAA-Neural-Rendering-for-any-DirectX-11-12-game";

struct Release {
    std::string tag;   // e.g. "v0.9.1-beta"; letters, digits, '.', '-', '_' only
    std::string page;  // https://github.com/<kRepository>/releases/... only
    bool names_build = false; // its tag, name, notes or a file name carry the build hash given
};

// From GET /repos/<kRepository>/releases (newest first): the first published release, pre-releases included
// (the beta is one). False when there is none or the answer is not what was expected.
// `build_hash`: this installer's build (7 characters), looked for in the release's words and file names.
bool NewestRelease(std::string_view releases_json, std::string_view build_hash, Release& out);
// From GET /repos/<kRepository>/compare/<release tag>...<build hash>: true only when the build is behind.
bool BuildIsBehind(std::string_view compare_json);
// A 7-character (or longer) hexadecimal build hash; anything else is never sent anywhere.
bool PlausibleHash(std::string_view hash);

} // namespace na::update
