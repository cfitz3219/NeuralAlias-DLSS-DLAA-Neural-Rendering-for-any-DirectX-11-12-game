// Run with Node. No Google account or network calls. An optional argument
// supplies the actual UTF-8 POST captured by the offline PowerShell test.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const values = new Map();
const sent = [];
let remaining = 100, locked = false;
const api = {
  ContentService: {
    MimeType: {JSON: 'json'},
    createTextOutput: text => ({setMimeType: () => JSON.parse(text)})
  },
  LockService: {getScriptLock: () => ({
    tryLock: () => locked = true, hasLock: () => locked, releaseLock: () => locked = false
  })},
  PropertiesService: {getScriptProperties: () => ({
    getProperty: key => values.get(key), setProperty: (key, value) => values.set(key, value)
  })},
  MailApp: {getRemainingDailyQuota: () => remaining, sendEmail: msg => sent.push(msg)},
  Utilities: {newBlob: (text, type, name) => ({text, type, name}), zip: (files, name) => ({files, name})}
};
vm.runInNewContext(fs.readFileSync(__dirname + '/Code.gs', 'utf8'), api);
function send(report) {
  const contents = JSON.stringify(report);
  const result = api.doPost({postData: {contents, type: 'application/json; charset=utf-8'},
    contentLength: Buffer.byteLength(contents)});
  assert.equal(locked, false);
  return result;
}
const r = process.argv[2] ? JSON.parse(fs.readFileSync(process.argv[2], 'utf8')) : {
  version: 1, id: 'NA-TEST2345', body: 'Report NA-TEST2345\r\nTest', reply: '',
  files: [{name: 'fixture__status-42.log', text: 'Synthetic log'}]
};
assert.equal(send(r).reason, 'configuration');
values.set('REPORT_TO', 'fixture@example.invalid');
for (const edit of [
  {to: 'other@example.invalid'}, {bcc: 'other@example.invalid'},
  {reply: 'a@b.org\nBcc: other@example.invalid'}, {body: '<b>bad</b>'},
  {files: [{name: '../status.log', text: 'test'}]}, {files: [{name: 'x__run.exe', text: 'text'}]},
  {files: [{name: 'test__status.log', text: '\0'}]}, {files: Array(257).fill(r.files[0])},
  {files: [{name: 'test__status.log', text: 'x'.repeat(8 * 1024 * 1024 + 1)}]}
]) assert.equal(send({...r, ...edit}).reason, 'invalid');
assert.equal(sent.length, 0);
remaining = 0;
assert.equal(send(r).reason, 'quota');
remaining = 100;
assert.deepEqual(send(r), {ok: true, id: r.id, reason: ''});
assert.equal(send(r).reason, 'duplicate');
assert.equal(sent.length, 1);
assert.equal(sent[0].to, 'fixture@example.invalid');
assert.equal(sent[0].replyTo || '', r.reply);
assert.equal(sent[0].attachments[0].name, r.id + '-logs.zip');
assert.equal(sent[0].attachments[0].files.length, r.files.length + 1);
assert.equal(sent[0].attachments[0].files[0].text, r.body);
values.set('SENT', JSON.stringify(Array(5).fill({time: Date.now(), id:'other'})));
assert.equal(send(r).reason, 'busy');
assert.equal(sent.length, 1);
console.log('Passed fixed inbox, input limits, logs, reply, duplicate, throttle and quota checks.');
