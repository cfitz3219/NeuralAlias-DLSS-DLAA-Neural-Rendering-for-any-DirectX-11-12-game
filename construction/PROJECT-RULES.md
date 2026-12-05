# Instructions for the team (and any coding agent) in this repo

**Start here: MASTER-PLAN.md (what to build, who, in what order) and COMMS.md (the team ↔ the team message board).**
Then AGENT-RULES.md, COLLABORATION.md, HANDOFF.md and construction/docs/RECOVERY-NOTES.md.

## Games that already ship DLSS: route stays disabled
- The route for games that already ship their own DLSS (Route A, "native DLSS") must be explicitly disabled. Cort, 2026-12-04.
- Its code stays in the program, but nothing may turn it on by default. It runs only with `[route_a] enabled=1` in the game's NeuralAlias settings file, and no package or installer writes that line. The installer refuses games that bring their own DLSS.

## Never lose work again: commit and push automatically
- GitHub (`cfitz3219/NeuralAliasAbundance`) is the source of truth. Local copies are disposable.
- Work on your own branch: the team -> `dev/<task-id>-<topic>`, the team -> `dev/<task-id>-<topic>`. Never push code to `main` directly.
- Exception: the coordination files MASTER-PLAN.md, COMMS.md, COLLABORATION.md, HANDOFF.md are edited directly on `main` (pull --rebase first, small commits, never force-push).
- Commit after every completed task (each A-/B- numbered entry) and push immediately. Don't wait to be asked.
- Open a pull request into `main` when a task is done. Current mode (Cort): build now; the other agent reviews PRs at each phase's review gate, before testing.
- Never commit NVIDIA SDK headers/libs/runtime DLLs, game files, captures or `local/` (see .gitignore, COLLABORATION.md rule 5).
