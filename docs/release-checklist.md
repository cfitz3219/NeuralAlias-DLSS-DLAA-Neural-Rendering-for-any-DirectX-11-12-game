# Release checklist

Copy this list into the draft release and tick it off there. A release goes out when every line is ticked. A line that
cannot be ticked is written under "Known issues" in the release notes, with the reason; it is never skipped quietly.

## 1. Freeze

- [ ] New features have stopped. From here on only repairs of something that used to work go in.
- [ ] Every repair brings a test that was seen failing without it and passes with it ([how](../tests/README.md)). Where no
      automatic test is possible (it needs a graphics card, a real window or a driver), the pull request says so and names
      the game check that stands in for it.
- [ ] No failing test was removed, weakened or rewritten to get here.

## 2. The exact commit

- [ ] One commit is chosen, and everything below is done on that commit. One more change means starting again at this line.
- [ ] `./build.ps1` finishes: it builds everything and runs the whole unit suite.
- [ ] All three GitHub jobs are green on that commit: Windows, Windows with the NVIDIA headers, and Linux.

## 3. The download

- [ ] It is built from the chosen commit with the NVIDIA SDK files present. GitHub's own build has no DLSS in it and is not
      a release.
- [ ] It carries both programs in `store`: `dx11\NeuralAliasDXGI.dll` and `dx12\NeuralAliasDXGI.dll`. The DirectX 12 one is configured
      with `-DNA_GAME_ADAPTER_LIB=na_discovery_diagnostics`; without that it starts, but DLAA never comes on.
- [ ] `package.json` names the commit (`source_commit`) and the SHA-256 of every file in the store.
- [ ] The licence texts are gathered into a `licences` folder beside the installer:
      `python tools/release/check_package.py --gather <package folder>/licences --build build --sdks <NVIDIA SDK folder>`
- [ ] The finished zip passes `python tools/release/check_package.py <zip> --commit <full commit>`. It checks this whole section
      (files, hashes, commit, licence texts, forbidden files, keys) and prints the commit and SHA-256 lines for the notes.
- [ ] `LICENSE`, `THIRD-PARTY-NOTICES.txt` and AMD's `fsr316\LICENSE.md` are inside.
- [ ] No keys, mail settings, logs, captures or personal files are inside. Report a Bug needs none of them
      ([details](../tools/bug-report/README.md)).
- [ ] The file is called `NeuralAlias-Beta-<first 7 characters of the commit>.zip`. The update check recognises a build by
      those characters, so without them people are offered the version they already have.

## 4. Try the download itself

Unpack the finished zip in a new folder and use that copy, not the build folder.

- [ ] Install into a DirectX 11 game and a DirectX 12 game: the menu opens and DLAA comes on in both.
- [ ] Update a game that has the previous release: it starts, and the player's sharpening and texture detail are still as they left them.
- [ ] Uninstall from both: every file NeuralAlias added is gone, and every file of the game is unchanged.
- [ ] Settings saved by the previous release still load.
- [ ] End a game in Task Manager while NeuralAlias is on, then start it again: it runs, NeuralAlias is off, the menu says why, and
      switching it on brings the old settings back. Once in a DirectX 11 game and once in a DirectX 12 game.
- [ ] `enabled=0` in `NeuralAliasHost.ini` gives the plain game, and no NeuralAlias menu opens.
- [ ] Restart the graphics driver while playing (Win+Ctrl+Shift+B): the game goes on, or closes with a message. It never stays black.

## 5. Tell the truth about it

- [ ] The list of tested games is up to date. A game is on it only if somebody played it on this build or a named earlier
      one. Everything else is "untested".
- [ ] Known issues are listed in the release notes, including open bug reports that this release does not solve.
- [ ] `CHANGELOG.md`: "Next beta" now carries this release's name and date, everything a player notices is in it, and nothing
      that was left out. The notes say the same.

## 6. Publish

- [ ] The tag sits on the chosen commit, not on whatever `main` is that day. The update check compares builds by that tag.
- [ ] GitHub calls the previous release's build "behind" the new tag:
      `https://api.github.com/repos/<owner>/<repo>/compare/<new tag>...<previous build>` answers `"status": "behind"`.
      Any other answer means people on the old build are never told about this release.
- [ ] The notes give the full commit, the SHA-256 of the zip, and a link to the README section about the Windows warning.
- [ ] The release is marked as a pre-release for as long as this is a beta.
- [ ] After uploading, the zip is downloaded again and its SHA-256 matches the notes:
      `Get-FileHash .\NeuralAlias-Beta-<commit>.zip`
- [ ] The previous release stays up, and the notes name it by its tag as the version to go back to. Do not write its
      build characters in the new notes: the update check would take the new release for the old build, and nobody on the
      old build would be told about the new one.
