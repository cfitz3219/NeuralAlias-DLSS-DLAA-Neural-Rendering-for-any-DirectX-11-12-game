#pragma once
// Crash notes: what a session that did not end normally leaves for the next one, and for Report a Bug.
// Same for every game, DirectX 11 and 12 (it lives in the host's start-up, not in a route).
//
// - At start each game process opens its own note beside the status log, NeuralAlias-crash-<pid>.txt, with
//   the build and the time.
// - A fault (access violation, illegal instruction, stack overflow, heap corruption, fail-fast, divide by
//   zero) appends one line: code, module + offset, thread, time; for the first few, also the newest event
//   log lines (what the program was deciding just before). Games sometimes cause and handle such faults on
//   purpose, so a fault alone does not mean a crash.
// - A normal exit deletes the note, unless a fault came within the last few seconds before it (a game's
//   own crash handler often exits normally right after a crash).
// - The next start finds a note whose process is gone: that session did not end normally. Its note is
//   renamed NeuralAlias-crash-<pid>-seen.txt (Report a Bug sends it; the newest five are kept), its text
//   is copied into this session's status log as `previous_session` lines, and crash breadcrumbs are
//   switched on for this session (DRED breadcrumbs and NeuralAlias's own GPU breadcrumbs), so a second
//   crash is recorded in full. Nothing here changes the picture.
#include <cstddef>

namespace na::diag::crash_note {

struct Previous {
    bool unclean = false;       // a session in this folder did not end normally
    unsigned faults = 0;        // fault lines its note held
    char summary[320] = {};     // one line for the start-up log
};

// The host's init thread, before the game's graphics device exists. `dir`: the status log's folder;
// `build`: the build commit (may be empty). Opens this process's note and installs the fault recorder.
Previous Start(const wchar_t* dir, const wchar_t* build);
// The game showed its first frame through us (the session counts from here; earlier exits are launchers).
void MarkRendering();
// Normal process exit (ExitProcess, or the DLL's process-exit notice). Idempotent.
void CleanExit();
// A fault came within the last seconds: an end now is a crash, whatever its exit code says.
bool FaultJustNow();
// The previous session's note text as event log lines (`previous_session`), once, after Start.
void EmitPreviousToLog();

} // namespace na::diag::crash_note
