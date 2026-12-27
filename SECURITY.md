# Security

## Reporting a weakness

Please do not open a public issue for something that could harm players, such as a way to make NeuralAlias or its installer
run somebody else's code.

- If this page shows a **Report a vulnerability** button under the repository's **Security** tab, use that. It is private.
- Otherwise use **Report a Bug** in the installer and start your message with the word SECURITY. It is not public either. Leave
  a mail address if you want an answer.

Say which build you used, what an attacker needs, and how to see it happen. This is a small free project: there is no reward,
and no promised answering time.

## Which versions are looked after

Only the newest release. Repairs come out in the next one; older ones are not repaired.

## What NeuralAlias does on a PC

So that you can judge what is a fault and what is meant:

- It places its own `dxgi.dll` in the folder of each game you choose, and that file runs inside the game.
- The installer runs PowerShell scripts that lie beside it (`engine`). It starts without administrator rights, and Windows asks you
  for them only when a game's folder cannot be changed otherwise.
- It goes online for two things only: the daily question whether there is a newer version, and a bug report you send yourself.
  [The README](README.md#what-goes-over-the-internet) lists what each one sends.
- It never downloads or replaces a program by itself.
- It is not signed. Compare the download's SHA-256 with the one on the Releases page.
