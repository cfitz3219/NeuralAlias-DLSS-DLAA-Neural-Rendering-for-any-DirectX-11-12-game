// Standalone Apps Script web app, executed as its owner. Set REPORT_TO in
// Script Properties. No address, mail key or Google login belongs in the client.
function answer_(ok, id, reason) {
  return ContentService.createTextOutput(JSON.stringify({ok, id, reason}))
    .setMimeType(ContentService.MimeType.JSON);
}

function validReport_(r) {
  const shape = (obj, keys) => obj && typeof obj === 'object' &&
    Object.keys(obj).sort().join('|') === keys;
  if (!shape(r, 'body|files|id|reply|version') || r.version !== 1 ||
      typeof r.id !== 'string' || !/^NA-[A-HJ-NP-Z2-9]{8}$/.test(r.id) ||
      typeof r.body !== 'string' || !r.body.startsWith('Report ' + r.id + '\r\n') ||
      r.body.length > 48000 || r.body.includes('\0') ||
      typeof r.reply !== 'string' || r.reply.length > 254 ||
      (r.reply && !/^[\w.+-]+@[\w-]+(?:\.[\w-]+)+$/.test(r.reply)) ||
      !Array.isArray(r.files) || r.files.length > 256) return false;
  const allowed = /^[A-Za-z0-9_-]{1,96}__(?:(?:status|startup)(?:-\d+)?\.log|manifest\.json|NeuralAliasHost\.ini|install-log\.txt|NeuralAlias-(?:crash-\d+(?:-seen)?|dred-\d+)\.txt)$/i;
  let remaining = 20 * 1024 * 1024;
  for (const f of r.files) {
    if (!shape(f, 'name|text') || typeof f.name !== 'string' ||
        !allowed.test(f.name) || typeof f.text !== 'string' ||
        f.text.length > 8 * 1024 * 1024 || f.text.includes('\0')) return false;
    remaining -= f.text.length;
  }
  return remaining >= 0;
}

function doPost(e) {
  const reject = reason => answer_(false, '', reason);
  let lock;
  try {
    const p = e && e.postData;
    if (!p || !/^application\/json(?:;|$)/i.test(p.type) ||
        e.contentLength <= 0 || e.contentLength > 32 * 1024 * 1024)
      return reject('invalid');
    const r = JSON.parse(p.contents);
    if (!validReport_(r)) return reject('invalid');

    // One sender, one recipient. Serialize quota checks and duplicate suppression.
    lock = LockService.getScriptLock();
    if (!lock.tryLock(3000)) return reject('busy');
    const config = PropertiesService.getScriptProperties();
    const to = config.getProperty('REPORT_TO');
    if (!to || !/^[\w.+-]+@[\w-]+(?:\.[\w-]+)+$/.test(to)) return reject('configuration');
    const now = Date.now();
    const sent = JSON.parse(config.getProperty('SENT') || '[]')
      .filter(item => now - item.time < 86400000);
    if (sent.some(item => item.id === r.id)) return reject('duplicate');
    if (sent.filter(item => now - item.time < 60000).length >= 5) return reject('busy');
    if (sent.length >= 95 || MailApp.getRemainingDailyQuota() < 1) return reject('quota');

    // Construct a new archive from plain text. Never forward an uploaded archive,
    // a sender-selected path, an HTML body, or arbitrary email headers.
    const files = [Utilities.newBlob(r.body, 'text/plain', 'report.txt')];
    r.files.forEach((f, i) => files.push(
      Utilities.newBlob(f.text, 'text/plain', (i + 1) + '-' + f.name)));
    const archive = Utilities.zip(files, r.id + '-logs.zip');
    const message = {
      to, name: 'NeuralAlias Bug Report', subject: '[NA-BUG] ' + r.id,
      body: r.body, attachments: [archive]
    };
    if (r.reply) message.replyTo = r.reply;
    MailApp.sendEmail(message);
    sent.push({time: now, id: r.id});
    config.setProperty('SENT', JSON.stringify(sent));
    return answer_(true, r.id, '');
  } catch (_) {
    return reject('unconfirmed');
  } finally {
    if (lock && lock.hasLock()) lock.releaseLock();
  }
}
