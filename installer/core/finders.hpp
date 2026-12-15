// The game search's many hands: each one finds games by a different trace they leave on a PC (a launcher's own
// records, Windows' records of programs, shortcuts, the folders games are kept in). This file holds the parts that
// need no Windows calls, so they are the same everywhere and can be tried on made-up folders. Nothing names a game.
#pragma once
#include "library.hpp"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace na::installer {

namespace fs = std::filesystem;

// A path as one comparable text: lower case, backslashes, no trailing separator.
std::string path_key(const fs::path& p);
// True when `inner` is `outer` or sits somewhere inside it (both from path_key).
bool path_inside(std::string_view inner, std::string_view outer);

// Folders that are part of Windows or of a program's own settings, never a game's home.
bool system_path(const fs::path& p);
// Folder names that usually hold many games ("Games", "SteamLibrary", "Epic Games", ...).
bool container_name(std::string_view lower_name);

// The game's own top folder for one of its programs: climbs out of folders such as bin, Binaries\Win64 or x64, and
// out of an engine project folder that sits beside the engine's own folder.
fs::path game_root_for_exe(const fs::path& exe);
// A readable name for a game found only by its folder.
std::string name_for_root(const fs::path& root);

// How much a folder looks like a game, from the files games carry and other programs rarely do (engine libraries,
// store libraries, sound and video middleware, packed data archives). Reads names only, and only near the top.
struct Evidence {
    int score = 0;
    std::vector<std::string> signs; // what was seen, for the scan log
};
Evidence game_evidence(const fs::path& root, const fs::path& exe = {});
constexpr int kGameEvidence = 3; // enough to count as a game when the hand that found it also sees other programs

// Every folder on one drive that could be a game's top folder, deepest first so a folder that holds games is only
// considered after the games inside it. `system_drive` limits the search to folders made for programs and games.
std::vector<fs::path> sweep_drive(const fs::path& drive_root, bool system_drive, size_t limit = 4000);

// Launcher records kept as text files.
// Epic's own list of installed items (ProgramData\Epic\UnrealEngineLauncher\LauncherInstalled.dat).
std::vector<LauncherGame> epic_installed_list(std::string_view json_text);
// Legendary and Heroic (Epic and GOG libraries through another launcher): installed.json files.
std::vector<LauncherGame> legendary_installed(std::string_view json_text);
std::vector<LauncherGame> heroic_gog_installed(std::string_view json_text);
// The Xbox app's .GamingRoot file at a drive's top: the folders on that drive it installs games into.
std::vector<std::string> gaming_root_folders(std::string_view bytes);

} // namespace na::installer
