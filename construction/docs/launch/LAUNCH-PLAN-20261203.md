# NeuralAlias public launch plan (draft 1, 2026-12-03)

Cort's order 2026-12-03 07:52Z. A plan for AFTER Cort says the program is stable. Nothing here runs before that, and nothing touches Cort's PC.
Visual version: https://claude.ai/artifact/BYJseF89LxShBjtY8d9cQB (also `construction/docs/launch/launch-plan-20261203.html`).

## Goals
TRY (find, trust, install in 2 minutes) · TELL (one-click bug report with logs) · GIVE (one-click support, never nags) · COUNT (see downloads, reports, money).

## Things Cort may not know
1. The repo is public today with no LICENSE file: anyone can read COMMS/worklogs; nobody may legally reuse the code.
2. Moving files into an archive does not hide them: every old commit still shows them. Plan: fresh public repo, old one private.
3. NVIDIA DLSS terms (RTX SDKs License Jan 2023, NGX EULA): ship nvngx_dlss.dll only inside an application with material extra function, never stand-alone, never under an open-source license; attribute NVIDIA in the About screen; no NVIDIA marks without approval; notify NVIDIA before release. Nexus once pulled mods over the "stand-alone" clause; a moderator later said NVIDIA is fine with mods. Get it in writing.
4. Player logs (written on the player's PC while a game runs) are not construction notes: they stay in the program so the Report a Bug button can send them.
5. An unsigned dxgi.dll beside a game trips Defender/SmartScreen: sign releases (SignPath free for OSS, or Microsoft signing ~$10/mo), publish SHA-256 + VirusTotal link.
6. Logs contain `C:\Users\<name>`: the bug button must scrub paths and show what is sent. 40 repo files carry Cort's own user path.

## Stages (in order)
0. **Gate:** Cort says stable.
1. **Clean house.** `Construction History.7z` (AES-256, passcode held only by Cort) with all notes + a `git bundle` of every branch. Old repo goes private and stays. New public repo "NeuralAlias" with only what builds/runs + new docs. Remove Fable/Opus/Astra/Sol/Claude names (now: Astra 193 files, Opus 79, Fable 65, Claude 64, Sol 33; 103 are src/tests, mostly comments) everywhere; credit all in CONTRIBUTORS.md (Terra included; no AMD). Rename the old sharpener's leftover internal names (silent read of the old setting key). Remove the retired contact-shadow effect, its files and credits. Rewrite the stale README (still says "Milestone 1"). Trim repeated text. New files: LICENSE, CONTRIBUTORS, THIRD-PARTY-NOTICES, PRIVACY, .github/FUNDING.yml, issue templates.
2. **Legal & safety.** **MIT license (decided by Cort 2026-12-03).** NVIDIA notice email. Third-party copyright lines (FSR 3.1, optical flow, allocator, Detours) in THIRD-PARTY-NOTICES only, as their licenses require. Cort's approved three install notes word for word everywhere. Name/trademark check and handle grab on one day.
3. **Docs, with a brag rule.** Every writer leads with what NeuralAlias does that nothing else does; one short limits section near the end; every boast has a picture; "first"/"only" where true; no hedging in headlines; never criticise other tools' makers. Pages: README, How it works (illustrated, **with a paragraph on how we built our own NeuralAlias Sharpening**, Cort 2026-12-03 07:58Z; draft in the visual plan, needs a three-way picture: none / typical sharpener / ours), Games & status (community-editable), FAQ, Limits, Changelog. Comparison table vs OptiScaler, DLSS Enabler, Lossless Scaling (each cell verified before publishing).
4. **Two buttons** (glass menu, both APIs, no restart, one package, Cort tests):
   - **Report a Bug**: Home menu + installer + offer after a crash. Auto-attaches every log we write today plus settings, build hash, GPU, driver, Windows. Optional screenshot. Path scrub + "see exactly what is sent". Email field optional, labelled "Only needed if you want a direct reply and a fix." Destination: Sentry free tier or our own small relay (Cloudflare Worker -> private GitHub issue). "Suggest an idea" tab, same window.
   - **Support NeuralAlias**: opens Ko-fi. Never pops up during play.
5. **Donations.** Ko-fi (0% on donations) + GitHub Sponsors (0% personal) recommended over Buy Me a Coffee (5%) and Patreon (8-12%); processing ~3% everywhere. Visible goal with progress bar, say what money buys, thank supporters by name, ask after a win, stay free (2023 paywalled Starfield DLSS mod was cracked in days), early beta access as the perk.
6. **Counting.** GitHub per-file release download counts (since 2026-06-30; zipballs not counted), Nexus stats, a weekly dashboard. No hidden telemetry; opt-in only if ever.
7. **Closed beta** 4 weeks, 30-50 testers across RTX 20-50, AMD, Intel, 1080p-ultrawide; Discord #beta; test card per game; done when every game has two green reports on two GPUs.
8. **Launch.** Nexus (site page + per game), GitHub releases, Reddit per game (r/CrusaderKings, r/hoi4, r/totalwar, r/SniperElite) and per tech (r/FuckTAA, r/nvidia, r/pcgaming: read self-promo rules), YouTube mod/performance creators, tech press that covers DLSS mods, PCGamingWiki, Discord. Launch kit: 60 s trailer, drag sliders per game, logo/banner, pitches, press page.
9. **Grow.** Monthly update, players vote the next game, "Found by" credits.

## Decisions for Cort (my pick first)
Fresh repo vs history rewrite (fresh) · License: MIT (decided) · Ko-fi + Sponsors (yes) · repo private until launch (yes, now).

## Reddit post template
In the visual plan (section "One Reddit post for every game community"): one post, swap game, pictures and numbers per community.
