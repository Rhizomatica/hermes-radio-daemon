// Run from TestALEDemo only. The test daemon has null audio and Hamlib dummy.
const {chromium} = require('playwright');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const {pathToFileURL} = require('node:url');

async function run(browser) {
  const origin = process.argv[2];
  assert.match(origin, /^http:\/\/127\.0\.0\.1:\d+$/);
  const file = path.resolve(__dirname, '../../gui_interface/web/ale-demo.html');
  const page = await browser.newPage({viewport: {width: 390, height: 820}});
  const errors = [], frames = [];
  page.setDefaultTimeout(10000);
  page.on('pageerror', err => errors.push(err));
  const confirmations = [];
  page.on('dialog', dialog => {
    confirmations.push(dialog.message());
    return dialog.accept();
  });
  page.on('websocket', socket => socket.on('framesent', e => {
    const frame = JSON.parse(e.payload);
    if (frame.cmd) frames.push(frame);
  }));
  const click = id => page.click('#' + id);
  const wait = (id, value) => page.waitForFunction(([key, text]) =>
    document.getElementById(key).textContent.includes(text), [id, value]);

  await page.goto(pathToFileURL(file).href);
  assert(await page.evaluate(() => document.body.scrollWidth <= 390));
  assert.match(await page.innerText('tbody tr:nth-child(2)'), /Unknown/i);
  await click('metrics button[value=survey]');
  assert.match(await page.innerText('tbody tr:last-child'), /-58.*dBFS.*88%.*Noisy/is);
  await click('metrics button[value=snr]');
  await page.selectOption('#wave', 'auto');
  assert.match(await page.innerText('tbody tr:first-child'), /FAST/);
  assert.match(await page.innerText('tbody tr:last-child'), /DEEP/);
  await page.selectOption('#scope', 'all');
  await click('exchange');
  await wait('summary', 'Attempt 2 / 4');
  await click('terminate');
  await wait('rx', 'SCANNING');
  await page.selectOption('#wave', 'deep');
  assert.match(await page.innerText('tbody tr:nth-child(2)'), /Good/i);
  await page.selectOption('#service', 'voice/rade');
  await page.fill('#amd', 'test');
  await click('retry');
  await click('call');
  await wait('summary', 'Attempt 2 / 4');
  await wait('summary', 'RADEv2 sync');
  await click('terminate');
  assert.match(await page.innerText('tbody tr:first-child'), /10\.145000/);
  await click('incoming');
  await wait('message', 'READY FOR VOICE');
  await click('accept');
  await wait('summary', 'Voice ready');
  await click('terminate');
  await click('incoming');
  await click('reject');
  await page.selectOption('#wave', 'auto');
  await page.selectOption('#scope', '14109000');
  await click('exchange');
  await wait('summary', 'Attempt 1 / 1');
  await wait('rx', 'SCANNING');
  await wait('events', 'RX +14 / peer +12');
  assert.match(await page.innerText('tbody'), /14\.109000.*FAST/s);
  assert.equal(confirmations.length, 0);
  await click('modes button[value=monitor]');
  assert(await page.isDisabled('#call'));
  await click('modes button[value=listen]');
  assert.equal(await page.locator('#rows tr').count(), 1);
  await click('gen button[value="2g"]');
  await click('call');
  await click('terminate');
  await click('twas');
  await wait('rx', 'SOUNDING');
  assert.equal(frames.length, 0);

  // Establish the loopback origin, then use the working copy of the page
  // even when nothing has been installed in /etc/hermes/web.
  await page.setViewportSize({width: 1280, height: 900});
  await page.goto(origin + '/__ale_demo_test__.html');
  await page.setContent(fs.readFileSync(file, 'utf8'));
  await click('incoming');
  await click('connect');
  await page.fill('#user', 'admin');
  await page.fill('#password', 'password1');
  await click('loginButton');
  await wait('rx', 'SCANNING');
  assert.equal(await page.inputValue('#peer'), '');
  await page.fill('#peer', 'xy2za');
  await page.waitForSelector('#rows tr:nth-child(2)');
  assert.deepEqual(frames.map(f => f.cmd), ['ale.rank']);
  await click('call');
  await wait('headline', 'CALLING');
  await click('terminate');
  await wait('rx', 'SCANNING');
  assert(frames.find(f => f.cmd === 'ale.terminate').args.call_id);
  await page.selectOption('#wave', 'auto');
  await wait('rankInfo', 'AUTO');
  await page.selectOption('#scope', '7060000');
  await click('exchange');
  await wait('callInfo', 'lqa');
  assert.match(confirmations.at(-1), /7\.060000/);
  assert.deepEqual(frames.find(f => f.cmd === 'ale.lqa_exchange').args,
    {to:'XY2ZA',waveform:'auto',channels:[7060000]});
  await click('terminate');
  await wait('rx', 'SCANNING');
  await click('modes button[value=listen]');
  await wait('rankInfo', 'Current dial');
  await click('modes button[value=monitor]');
  await wait('detail', 'Passive monitor');
  assert.deepEqual(errors, []);
}

(async () => {
  const browser = await chromium.launch({executablePath: process.env.CHROMIUM || undefined});
  try { await run(browser); } finally { await browser.close(); }
})().catch(err => { console.error(err); process.exitCode = 1; });
