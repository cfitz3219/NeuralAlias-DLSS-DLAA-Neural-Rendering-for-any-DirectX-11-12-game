# Installer bug reports

The installer posts to a Google Apps Script web app when a player presses Send report. The deployment ID in the Windows sender is a public address. Anyone can submit a request. It grants no access to the mailbox, project or recipient setting.

## Service setup

1. Create a standalone Apps Script project under the reporting account. Copy `Code.gs` into the editor. Keep project editing private.
2. In Project Settings, add the script property `REPORT_TO` with a single receiving address. Keep that address out of the installer and repository.
3. Deploy as a web app, execute as the owner and allow access by anyone. Authorize sending mail. Use the deployment ID from the production URL ending in `/exec` in `installer/engine/na-bug-report.ps1`. Update the existing deployment to a new version for later server changes to preserve that URL.
4. Check a synthetic submission from a clean data folder. Match the report ID in the response, inbox subject and attached ZIP. A positive response means MailApp accepted the message. Inbox delivery is a separate check.
5. Package the installer with its built `engine` and `ui` folders. Start with an empty staging directory. Remove any legacy copy step for mail configuration. Never ship `mail.dat`, a mail key, a recipient setting or these service sources.

## Operation

- Sending closes the form and returns control to the library. The footer shows the pending state and then a confirmed report number or a retry prompt. A failed draft stays available while the installer is open. Closing the window during a send hides it until the worker finishes and cleans up the temporary message.
- The service creates a ZIP from named text logs and the report. It rejects unexpected fields, arbitrary attachment names and invalid reply addresses. Treat everything in a report as untrusted player input.
- The client limits log text to 20 MiB, 8 MiB per file and 256 files, with crash records first. The request limit is 32 MiB including JSON. The client waits three minutes after a confirmed send.
- The web app checks the account's mail quota and limits the entire service to five sends per minute and 95 per rolling 24 hours. The `SENT` script property tracks recent IDs and times. A public caller can still exhaust these limits. Remove `REPORT_TO` to pause sending, or archive the deployment to stop requests. Changing the recipient requires no new build.
- The public web app returns a status and report ID only. It never accepts a recipient or forwards a supplied ZIP. A valid optional player address becomes the reply address. Only the configured inbox receives the submission.

## Offline checks

Run `powershell.exe -NoProfile -File tools/bug-report/test.ps1` from the checkout with Node.js available. The test uses an isolated data folder and replaces the network call with a local function. It feeds the resulting request to the service with simulated Google APIs. No email is sent. Run `node tools/bug-report/test.cjs` for the service checks alone.
