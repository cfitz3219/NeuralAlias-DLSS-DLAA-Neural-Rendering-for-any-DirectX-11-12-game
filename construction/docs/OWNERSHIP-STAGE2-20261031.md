# Ownership repair stage 2: renderer preferences and recovery

Cort directed completion of the remaining approved work. This is O3 after the separately committed first-stage review corrections24daf95. It follows the light per-process journal design; it does not replace NeuralAlias's core or implement the conditional O2 NR router.

## Result

Non-rendering helpers can read defaults and attach observation hooks, but cannot create recovery journals, persist settings, delete a renderer's journal or activate saved effects. Renderer evidence is a real non-TEST presentation excluding the host dummy, or an external NGX evaluate on a known real D3D12 device. Callbacks publish an atomic flag and signal an event; they do not perform journal or preference I/O.

The existing initialization thread becomes the settings/session control worker. Once rendering is observed it reloads untouched preferences, elects one shared writer and handles recovery before saved effects are allowed. Other qualified renderer processes use their own settings/journal and can run effects, but cannot overwrite shared preferences. Election and clean close/delete use a short mutex keyed to the settings path; per-process journal handles distinguish a live renderer from an abandoned file. No executable-name helper heuristic, owner UUID, new service or complex lease/migration framework was introduced.

Each qualified renderer owns only `<user ini>.session.<pid>`. Windows closes the journal handle on death. A live renderer's journal is not a previous crash. Only the elected renderer consumes abandoned recovery records, and a helper cannot consume a legacy `.session` marker. PID reuse is distinguished by the held journal handle rather than PID existence. Clean close/delete is serialized with the next election, preventing a healthy exit from briefly appearing as a crash.

If journal creation or the clean-exit hook is unavailable, the renderer remains process-local and cannot save shared preferences. It does not manufacture an unerasable crash marker. Known abandoned recovery is still applied locally. The original renderer and menu continue; status reports writer/clean-exit readiness. No relative journal is created in a game directory if the user settings path cannot be resolved.

## Preferences and feature activation

Settings Save requests are coalesced onto the existing worker; the menu distinguishes queued, saved and failed/read-only results. Unchanged fields are refreshed from the current user file at renderer election; locally edited fields are retained. This prevents an old bootstrap snapshot from replacing newer settings. The existing recovery overrides still turn effects off temporarily without saving the forced Off as the user's choice. Explicit NR Off is now also recognized as user intent, including when recovery already forced its current value to zero.

Saved SR/model/native-FG, NR, J2, motion, Reflex and FSR/XeSS replacement remain provisional until renderer recovery is known. Observations/forwarding continue. Driver-profile writes require shared writer permission. Native FG requests and the game's own calls pass through before activation. Saved model/quality requests use the existing reapply/mode-control paths; the overlay's native alignment and observed Unreal ratios were moved to shared helpers, avoiding a second sizing calculation. These requests retain the existing rendered-size confirmation; merely queuing one is not a successful game quality change. Unknown output size is not invented.

The activation does not promise completion in one frame: the worker performs bounded control work while the original game continues rendering. O2's NR ownership decisions, image processing and real/generated-frame associations remain the existing implementation.

## Remaining first-stage findings addressed here

The reviewed input-hook correction24daf95 is retained. A further inspection found that failed hook cleanup could leave a valid trampoline, then overwrite it with the patched export. The input path now preserves the published original; a real failed-commit/removal injection verifies retained trampoline identity while Home still draws. Optional factory-batch failure also no longer marks the independent proxy-Present group terminal. Present-group dead-hook policy is preserved.

The stage1 review was closed in COMMS c422a03; no additional review cycle was requested. Both the first-stage source/runtime snapshot and b71ba0b remain preserved independently.

## Evidence

Full Release build PASS. Final CTest:140 selected,135 PASS,5 SKIP,0 FAIL in80.95s. Skips are the optional real-NR runtime probe, three unsupported16xMSAA fixtures and the optional upscaler-jitter integration. WARP/RTX, SL, NGX, NR, settings/session, overlay and quality-control regressions pass.

`session_ownership_test` uses actual same-executable child processes with isolated settings and named synchronization events. It covers helper-first/renderer-first, helper Save/failure/exit, simultaneous renderers, a second renderer's local choices, stale bootstrap reload plus local edit preservation, forced death, failure followed by clean ExitProcess, temporary NR Off preservation, explicit NR Off, PID-reuse files, legacy recovery, read-only preferences, journal creation failure, unavailable clean-exit observation, overlapping clean exit/election, and recovery while another local renderer remains active. Public-SDK builds also prove the real NGX create-override function leaves parameters unchanged before renderer qualification. No game, GPU model or NVIDIA profile is invoked by this child-process test.

Bootstrap fixtures exercise the production host init worker and actual WARP menu. Cursor cleanup fixture verifies the published original after failed removal. Existing stand-in-model GPU fixtures qualify orchestration/lifetimes, not game image quality.

Windows PowerShell5.1 additive install/rollback and Ghost upgrade-wrapper fixtures PASS. Evidence: local/ownership-stage2-20261031 (not committed). Initial compile/link adjustments and earlier intermediate tests are retained there; the final build/test result above applies to the delivered runtime. No game was launched, controlled, installed into, or had a native DLSS/FG/Streamline DLL changed.

## Scope and delivery

The corrected first-stage snapshot and this O3 candidate are separate packages; the current updater points to the newer tested O3 build. Actual installed baseline receipts are verified rather than inferred from launcher filenames. The NVIDIA NR payload and Poise fonts are reused unchanged. Existing additive repair can reset NeuralAlias preferences during an upgrade; installer preference migration is outside this reviewed runtime/session stage. The new runtime prevents helper/recovery writes from erasing wishes after installation.

O2 remains conditional as directed by the review: Ghost's existing receipt has aggregate tag shapes/counters and ambiguous associations, not original per-evaluate resource/frame/recording-generation identity. It cannot replay-prove the binder. Keep the working NR route; no speculative global-claim deletion, F/F-1 pointer guess or new routing path was implemented. The proposed narrow observation remains a later qualification task, requiring actual evidence. No game success or universal-installer completion is inferred from these automated results.

User attendance: none for engineering or automated tests. Cort retains the live Ghost/PBZ checks. Known-working Ghostb71ba0b and the pre-O3 stage remain available as comparisons; no automatic deployment occurs.

### Delivery receipt

Runtime/source971a7b3874bd81198ef1e3d2cea733879ff44ad4 is pushed on PR59. Separate first-stage reference packages24daf95 and current O3 packages971a7b3 prepared for both Ghost and PBZ; all four passed Windows PowerShell5.1 Validate and payload hashes. Current ordinary update/status/rollback aliases and ownership-update aliases now point to971a7b3, with visible cmd labels updated too. Prior launchers backed up in Documents/NA-ownership-launchers-before-971a7b3-20261031-062323. Ghost's actual b71ba0b and PBZ's actual63395c7 installations remain unchanged; immutable receipt hashes were checked before preparation. NVIDIA NR signature remains Valid. Runtime DLL SHA256:9F68715F237311020F170408CE3D31FCDD31E9CF6D56636171153C320AC5D41F.

This remains the reviewed ownership milestone. Native FG's existing request path forwards on the game's next options call; a game that never calls again still needs the separately deferred live-request dispatcher. No new FG dispatcher, RR mode family, composition algorithm or NR association proof is claimed here. Saved request publication and actual game acceptance are separate facts. Cort owns all live confirmation.

## 2026-10-31 - Review follow-up: first-query ordering and Apply-only quality changes

This supersedes the startup activation description above for the next candidate. The team found that Present/evaluate evidence comes after initial DLSS size queries/feature creation, and Cort chose "Only when I press Apply" for engine quality setters.

Successful external NGX Init_Ext or Init_ProjectID with a non-null D3D12 device is now an additional startup boundary. It completes the existing settings refresh/election/recovery before Init returns, serialized with worker qualification. Merely signalling the worker would still race an immediate optimal-settings query. Initialization may perform the existing bounded settings/journal I/O; Present/evaluate remain notification-only with no disk work, CPU GPU waits or diagnostic readbacks. Failed/null-device and marked injector Init do not qualify. This criterion is initialization with a real graphics device, not a promise that all possible helper processes can never initialize a device.

The init worker still performs saved-feature/profile activation once, even when initialization qualified the session before the worker loop starts. Recovery precedes all saved overrides; startup crashes after successful device initialization now leave a recovery record when journaling is available. init_complete means menu/adapters/logger setup has completed, while that thread continues serving settings/session work.

Removed startup mode::RequestApply entirely. Saved preferences remain available to the game's own NGX optimal-settings/create calls, with the existing actual-size checks; preset reapply remains. Engine render-size setters run only after explicit Apply. This does not add a universal Streamline saved-mode dispatcher or promise that a game using its own size table will adopt an overlay mode without Apply.

New session_init_test exercises both hooked Init exports against a stand-in NGX core and a real WARP device. The session worker is deliberately absent until after the immediate query/create assertions. It checks failed/null-device/injector initialization, saved size/preset at the first call, recovery before the first call, no automatic engine Apply with mismatching observed size, and one worker activation after early qualification. These are startup/ownership tests, not real-game model or image-quality evidence. Existing session/helper/concurrency regressions remain.

### Startup review correction delivery receipt - 2026-10-31

Runtime8b0ea8f76d3916c4944c25408e95c4ec775dd72d closes the team stage2 F1/F2 and documents F3. Full Release PASS;143 tests selected,138 PASS,5 SKIP,0 FAIL in182.65s. Same optional NR probe/16xMSAA/upscaler-jitter skips as prior receipt. WinPS5.1 additive/rollback and Ghost upgrade fixtures PASS. Both8b0ea8f packages passed actual-payload WinPS5.1 Validate, hashes and NVIDIA signature checks. Evidence local/ownership-stage2-20261031/followup-*.

Current Ghost/PBZ ordinary update and ownership aliases now select8b0ea8f. Prior commands backed up in Documents/NA-startup-launchers-before-8b0ea8f-20261031-155842 with before/after hashes. New Ghost package repair-from points to the ACTUALLY installed971a7b3 (Cort installed it since the earlier receipt); PBZ still63395c7. Installed immutable payload hashes and baseline receipt hashes verified unchanged by preparation. Prior packages/backups preserved. No game, native DLL or driver-profile action by the team. Installer preference migration remains outside this correction. Runtime DLL SHA256:33F14F6C24704343B094191D02A7423FE05A808F699D3E9E6CD231D5954D2132.

GitHub source8b0ea8f checks at packaging: Linux success; Windows publicSDK/noSDK still running, not claimed passed yet. Local tests above use the pinned public SDK and real WARP/RTX where applicable. They do not establish new live visual quality, optical flow or broad compatibility.
