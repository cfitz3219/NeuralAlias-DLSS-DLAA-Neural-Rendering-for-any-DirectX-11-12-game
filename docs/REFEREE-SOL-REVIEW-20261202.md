# Independent Referee review, December 2–3

Reviewed Astra's PR 226 changes first and then Fable's changes through `1ae90b1` on PR 225. The branch uses the joined source and the existing readers, receipts, render paths, worlds and trial state. The experiments use standalone fixtures. Cort's attendance was zero.

## Astra's changes

| Area | Finding and change |
|---|---|
| Placement | A structurally proved rotating pair could reenter immediately after invalidation, bypassing the per-reader wait that governs a timed trial. The structural shortcut now respects its own reader's wait while another reader can proceed. |
| Screen evidence | Two relocated probes can straddle the center of a small inset and still be 32 pixels apart. A sparse whole-picture vote now needs a quarter of the frame's spread in both dimensions, with both sides of each axis represented. The local witnesses remain usable. A regression uses a centered inset. |
| Object Replay | The two APIs share the governor, but DX11 counted before the provider knew which chain presented, and before DXGI accepted it. The native count now comes from the accepted presentation of the observed game chain. The handoff fixture explicitly selects manual Replay so it can test the GPU handoff without the automatic governor turning its request off. |
| Neural Rendering | The real-frame preference snapshot omitted the model. If an unsubmitted evaluation was discarded and rerecorded at the same frame ID after a model change, the new preset could enter that frame halfway through. The model is now captured with the other preferences. The native FG fixture discards and rerecords a frame after changing the model, then checks the next frame. |
| Other surfaces | Reviewed signed and nonfinite HDR samples, blank-menu proof expiry, per-level jitter selection, cooldown scope, and the native query prefix. Existing tests exercise these paths. The switch fixture's 90 ordered pairs exercise settings and recovery of the picture. Separate fixtures are responsible for proving the requested backend and Frame Generation actually run. |

## Fable's changes

| Area | Finding and change |
|---|---|
| Fast scenes | An unusable coarse comparison counted toward success. Five unusable looks followed by one good look could confirm the route. DX11 also continued drawing small after six wholly unusable looks. Both APIs now need three consecutive usable coarse passes. When six fast looks fail to provide that proof, the normal sized world and DLAA carry on while the level rests. That reason survives cycling to a different level. A changed draw span discards partial votes from the old one. |
| HUD and letterbox evidence | The previous swap chain's cell mask and interface allowance could influence the replacement chain. Referee now forgets the screen's layout at replacement, explicit presentation invalidation, or after being switched off. It updates the mask before scoring the current frame. Both correlations read the same mask directly in the 3×3 filter, eliminating two thumbnail allocations per comparison. Masked comparisons with too little evidence stay unknown. Invalid cells contribute no interface evidence. |
| Coverage | A new jitter trial could start while inherited draw classes were still on probation. The existing coverage trial now clears probation before starting another change, so the two changes cannot claim the same cause. |
| Restart diagnosis | A partly filled window followed by a long silence could appear as a calm window on resume. The ledger now discards that partial window and preserves the previous verdict until it measures consecutive fresh windows. |
| Frame Generation | Updated the x3 model/menu fixture to use the game's normal background setup. Its watchdog and activation checks still apply. This isolates changes to FG from the previous test-only startup of DLAA and motion shaders on the game's thread. The driver-model request uses the fixture's test store by default. |
| Upscaler handover | A choice could change while the old family was being shut down. Initialization could then use the new choice while the prepared handles still belonged to the earlier target. The commit now pins its backend, serializes against lifecycle calls and checks handle ownership before installing. A newer request is checked again after commit. The RTX family fixture withdraws a switch just after the other family is ready. |
| Other surfaces | Reviewed the learned world-input hints, timing probes, family's handover, own-motion qualification and the three-picture detector. Three-picture detection still reports an observation. It does not nominate a third reader. The flat motion fixture still shows the extrapolation limit in low-contrast areas above independently scrolling layers. DX12's own-motion input and DX11's acquired motion are still different capabilities. |

## Boundaries

Remaining system coverage includes reduced multisample worlds, DX12 dynamic render-extent continuity, the FSR-first cold switch, and unfamiliar layouts and ordering across both APIs. No game was deployed or launched. The x3 model fixture does not establish the cause of the campaign freeze.

## Validation on the RTX 5070 Ti

**Audit complete on the joined `1ae90b1` snapshot. Changes are in PR 227. The x3 timing check remains open.**

- Ten focused CPU suites and ten focused host suites passed. After the final handover change, the 2560×1440 FP16 family-switch fixture passed again. After a last-moment withdrawal, DLSS rebuilt 12 of 12 frames and preserved the test picture.
- Both native DX11 x3 cases cleared the original startup watchdog once the test followed normal background setup. With Home closed and open, the application accepted the model request and displayed 202 further generated pictures after the change. The fixture used its test settings store and the NVIDIA runtime. It could verify feature recreation and delivery. NVIDIA does not report the internal model in use.
- The one-second stall assertion failed in both x3 cases. The longest frame after the change was 1,485 ms with Home closed and 1,421 ms with Home open. The matching presenter recordings spent 1,453 ms and 1,390 ms, respectively, in the Frame Generation recording call on the game thread, after the old feature had been released. Use the existing background preparation and keep presenting real frames during that work. The same tests must pass with the timing assertion intact.
- The pre-audit baseline repeated 16 of the shared branch's 27 broad-suite failures. The remaining 11 failed the capture-directory assertion when available disk space fell below the capture floor. This comparison predates Sol's review changes.

The focused runs qualify the exercised decisions and routes. Total Referee cost in a game, a real driver model-setting change, and the WWII campaign freeze remain unverified. Cort's attendance was zero.
