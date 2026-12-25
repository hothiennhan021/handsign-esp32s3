'use strict';

const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const {inflateSync} = require('node:zlib');

const root = path.join(__dirname, '..');
const source = fs.readFileSync(path.join(root, 'app/web/eval.js'), 'utf8');
const page = fs.readFileSync(path.join(root, 'app/src/app_io.c'), 'utf8');
const metadata = {
  boot: 'cafe12ab', labels: ['A', 'B', 'NONE'], raw_scale: 0.00390625, fw: 'host', built: 'today',
  model_bytes: 42, model_crc32: '00000000',
  filter: {enter_pct: 55, stay_pct: 45, margin_pct: 10, hold_ms: 600, cmd_enter_pct: 70, cmd_hold_ms: 800, alpha_pct: 50},
};
const gray = Buffer.from(Uint8Array.from({length: 96 * 96}, (_, i) => i & 255));
const jpg = Buffer.from([255, 216, 255, 217]);

function frame(sq, gen, overrides = {}) {
  return {
    sq, gen, mi: 1, t: sq, mass: 10000, c1: 0, p1: 56, c2: 1, p2: 6, c: -1,
    held: 0, miss: 0, ev: '', lat: -1, e1: 55, e2: 6, cap: 31, inf: 43, jl: jpg.length,
    raw: '902000', ema: [[0, 5460, 55], [1, 625, 6]], ...overrides,
  };
}

async function browser(blockStorage = true, ignoreSyntheticDownload = false) {
  const elements = Object.fromEntries(['ew', 'ex', 'em', 'nd', 'ns', 'ed', 'es', 'eu', 'ez', 'edl', 'en', 'ep'].map(
    id => [id, {value: '', options: [], add(o) { this.options.push(o); }}]));
  elements.ex.options.push({value: ''});
  elements.ew.value = 'nguyen';
  const storage = new Map(blockStorage ? [] : [['handsign.eval.tester', 'Linh']]);
  const view = {elements, storage, metadata, ring: [], requests: [], downloads: [], missing: new Set(), corrupt: new Set(),
                blobs: new Map(), revoked: [], syntheticClicks: 0};
  const listeners = new Map();
  let nextUrl = 0;
  const link = elements.edl;
  const download = () => view.downloads.push({file: link.download, blob: view.blobs.get(link.href)});
  Object.assign(link, {
    hidden: true,
    removeAttribute(name) { assert.equal(name, 'href'); delete this.href; },
    click() {
      view.syntheticClicks++;
      this.onclick({isTrusted: false});
      if (!ignoreSyntheticDownload) download();
    },
    tap() { this.onclick({isTrusted: true}); download(); },
  });
  const context = vm.createContext({
    $: id => elements[id], S: null, evalState() {}, Blob, AbortController, TextEncoder, TextDecoder,
    Option: class { constructor(text, value) { this.text = text; this.value = value; } },
    prompt: () => { assert.fail('export opened a modal'); },
    setInterval(fn) { view.tick = async () => { fn(); await new Promise(setImmediate); }; },
    setTimeout() {}, clearTimeout() {}, addEventListener(type, fn) { listeners.set(type, fn); },
    get localStorage() {
      if (blockStorage) throw new Error('storage is blocked');
      return {getItem: k => storage.get(k), setItem: (k, v) => storage.set(k, v)};
    },
    URL: {
      createObjectURL(blob) {
        const url = 'blob:host-test-' + nextUrl++;
        view.blobs.set(url, blob);
        return url;
      },
      revokeObjectURL(url) {
        assert(view.blobs.delete(url));
        view.revoked.push(url);
      },
    },
    async fetch(request) {
      assert(request.startsWith('/'), 'offline requests use same-origin paths');
      view.requests.push(request);
      const url = new URL(request, 'http://192.168.4.1'), q = url.searchParams;
      const reply = (data, status = 200) => ({
        ok: status === 200, status, async arrayBuffer() { return Uint8Array.from(data).buffer; },
      });
      const json = obj => reply(Buffer.from(JSON.stringify(obj)));
      if (request === '/eval') return json(view.metadata);
      const boot = q.get('boot');
      assert.match(boot, /^[0-9a-f]{8}$/);
      if (boot !== view.metadata.boot) return reply([], 409);
      if (url.pathname === '/eval') {
        const n = Number(q.get('n')), upto = Number(q.get('upto'));
        assert.equal(n, 24);
        assert(upto > 0);
        const frames = view.ring.slice(-48).filter(f => f.sq <= upto).slice(-n);
        if (view.nextState) view.state(view.nextState);
        if (view.rebootAfterFrames) {
          Object.assign(view, view.rebootAfterFrames);
          view.rebootAfterFrames = null;
        }
        return json({boot, frames});
      }
      assert.equal(url.pathname, '/eval_img');
      const sq = Number(q.get('sq'));
      if (view.missing.has(sq) || !view.ring.slice(-48).some(f => f.sq === sq)) return reply([], 404);
      if (view.corrupt.has(sq)) return reply(gray);
      return reply(Buffer.concat([gray, jpg]));
    },
  });
  vm.runInContext(source.replace('  load();', '  globalThis.zipForTest = zip; globalThis.logForTest = log;\n  load();'), context);
  await new Promise(setImmediate);
  view.state = s => { context.S = s; context.evalState(); };
  view.warnsOnExit = () => {
    let prevented = false;
    listeners.get('beforeunload')({preventDefault() { prevented = true; }});
    return prevented;
  };
  view.keydown = (key, extra = {}) => {
    let prevented = false;
    const fn = listeners.get('keydown');
    if (fn) fn({key, ctrlKey: false, metaKey: false, altKey: false, target: {tagName: 'BODY'}, preventDefault() { prevented = true; }, ...extra});
    return prevented;
  };
  view.zip = context.zipForTest;
  view.log = context.logForTest;
  assert.equal(elements.ex.options.length, metadata.labels.length + 1);
  return view;
}

function crc32(bytes) {
  let crc = -1;
  for (const value of bytes) {
    crc ^= value;
    for (let bit = 0; bit < 8; bit++) crc = (crc >>> 1) ^ ((crc & 1) ? 0xedb88320 : 0);
  }
  return (crc ^ -1) >>> 0;
}

function unzipStored(zip) {
  const end = zip.length - 22, files = new Map();
  assert.equal(zip.readUInt32LE(end), 0x06054b50);
  const count = zip.readUInt16LE(end + 10);
  assert.equal(zip.readUInt16LE(end + 8), count);
  const dirStart = zip.readUInt32LE(end + 16);
  assert.equal(dirStart + zip.readUInt32LE(end + 12), end);
  let dir = dirStart, nextOffset = 0;
  for (let i = 0; i < count; i++) {
    assert.equal(zip.readUInt32LE(dir), 0x02014b50);
    assert.equal(zip.readUInt16LE(dir + 8) & 0x0800, 0x0800, 'Central Directory UTF-8 EFS bit must be set');
    assert.equal(zip.readUInt16LE(dir + 10), 0);
    const len = zip.readUInt32LE(dir + 24), nameLen = zip.readUInt16LE(dir + 28);
    const off = zip.readUInt32LE(dir + 42);
    const name = zip.toString('utf8', dir + 46, dir + 46 + nameLen);
    assert.equal(off, nextOffset);
    assert.equal(zip.readUInt32LE(off), 0x04034b50);
    assert.equal(zip.readUInt16LE(off + 6) & 0x0800, 0x0800, 'Local Header UTF-8 EFS bit must be set');
    assert.equal(zip.readUInt16LE(off + 8), 0);
    assert.equal(zip.readUInt16LE(off + 26), nameLen);
    assert.equal(zip.toString('utf8', off + 30, off + 30 + nameLen), name);
    const data = zip.subarray(off + 30 + nameLen, off + 30 + nameLen + len);
    const crc = crc32(data);
    assert.equal(zip.readUInt32LE(dir + 16), crc);
    assert.equal(zip.readUInt32LE(off + 14), crc);
    assert.equal(zip.readUInt32LE(off + 18), len);
    assert.equal(zip.readUInt32LE(off + 22), len);
    files.set(name, data);
    nextOffset = off + 30 + nameLen + len;
    dir += 46 + nameLen;
  }
  assert.equal(dir, end);
  assert.equal(nextOffset, dirStart);
  assert.equal(files.size, count);
  return files;
}

function verifyPng(png) {
  assert.deepEqual(png.subarray(0, 8), Buffer.from([137, 80, 78, 71, 13, 10, 26, 10]));
  const chunks = [];
  for (let off = 8; off < png.length;) {
    const size = png.readUInt32BE(off);
    const chunk = png.subarray(off + 4, off + 8 + size);
    assert.equal(png.readUInt32BE(off + 8 + size), crc32(chunk));
    chunks.push([chunk.toString('ascii', 0, 4), chunk.subarray(4)]);
    off += size + 12;
  }
  assert.deepEqual(chunks.map(([type]) => type), ['IHDR', 'IDAT', 'IEND']);
  assert.deepEqual(chunks[0][1], Buffer.from([0, 0, 0, 96, 0, 0, 0, 96, 8, 0, 0, 0, 0]));
  const rows = inflateSync(chunks[1][1]); // also checks the zlib Adler-32
  assert.equal(rows.length, 96 * 97);
  for (let y = 0; y < 96; y++) {
    assert.equal(rows[y * 97], 0);
    assert.deepEqual(rows.subarray(y * 97 + 1, y * 97 + 97), gray.subarray(y * 96, y * 96 + 96));
  }
}

async function verifyRebootAndWebView() {
  const b = await browser(true, true), ui = b.elements;
  const state = (boot, sq, mi = 1) => ({boot, sq, gen: 1, mi, st: 'ready', last: 'A', pct: 56, vf: 0, hm: 0});
  b.ring = [frame(1200, 1), frame(1201, 1)];
  b.state(state(metadata.boot, 1200));
  ui.ex.value = 'A';
  await ui.es.onclick();
  assert.equal(ui.ns.textContent, 1);
  assert.deepEqual(b.requests.filter(url => url.startsWith('/eval_img')),
    ['/eval_img?sq=1200&boot=' + metadata.boot]);

  const next = {...metadata, boot: 'deadbeef', fw: 'rebooted', raw_scale: 0.002,
                labels: ['A', 'B', 'NONE', '4', '5', 'XOA']};
  b.state(state(metadata.boot, 1201));
  b.rebootAfterFrames = {metadata: next, ring: [frame(1201, 1)]};
  await ui.ed.onclick();
  assert(b.requests.includes('/eval_img?sq=1201&boot=' + metadata.boot));
  assert.match(ui.em.textContent, /board vừa khởi động lại/);
  assert.equal(b.log.length, 1);
  const beforeMetadataConflict = b.requests.length;
  await ui.ed.onclick();
  assert.deepEqual(b.requests.slice(beforeMetadataConflict), ['/eval?n=24&upto=1201&boot=' + metadata.boot]);
  assert.match(ui.em.textContent, /board vừa khởi động lại/);
  assert.equal(b.log.length, 1);

  b.ring = [frame(1, 1, {mi: 0, c1: 4, c2: 3, raw: '102000109000'})];
  b.state(state(next.boot, 1));
  assert(ui.ed.disabled && ui.es.disabled);
  await b.tick();
  assert.equal(b.requests.filter(url => url === '/eval').length, 2);
  assert.equal(ui.ex.options.length, next.labels.length + 1);
  const option = value => ui.ex.options.find(o => o.value === value);
  assert(option('4').disabled);
  assert.equal(option('5').disabled, false);
  assert(!ui.ed.disabled && !ui.es.disabled);

  ui.ex.value = 'A';
  b.state(state(next.boot, 1, 0)); // /state updated before the selector's 300 ms timer
  assert.equal(option('A').disabled, false);
  const beforeModeChange = b.requests.length;
  await ui.ed.onclick();
  await ui.es.onclick();
  assert.match(ui.em.textContent, /phù hợp với chế độ hiện tại/);
  assert.equal(b.requests.length, beforeModeChange);
  await b.tick();
  assert(option('A').disabled);
  assert.equal(option('4').disabled, false);
  assert.equal(option('5').disabled, false);
  assert.equal(ui.ex.value, '');
  ui.ex.value = '5';
  await ui.ed.onclick();
  assert.equal(ui.nd.textContent, 1);
  assert.equal(ui.ns.textContent, 1);
  assert(b.requests.includes('/eval?n=24&upto=1&boot=' + next.boot));
  assert(b.requests.includes('/eval_img?sq=1&boot=' + next.boot));

  ui.ez.onclick();
  assert.equal(b.syntheticClicks, 1);
  assert.equal(b.downloads.length, 0);
  assert.equal(ui.edl.hidden, false);
  assert.match(ui.em.textContent, /ZIP đã sẵn sàng.*Tải ZIP/);
  assert(b.warnsOnExit());
  const oldLink = ui.edl.href;
  ui.ez.onclick();
  assert.equal(b.syntheticClicks, 2);
  assert.deepEqual(b.revoked, [oldLink]);
  assert(!b.blobs.has(oldLink));
  assert(b.warnsOnExit());
  ui.edl.tap();
  assert.equal(b.downloads.length, 1);
  assert.equal(b.warnsOnExit(), false);
  assert.match(ui.em.textContent, /Đã chọn tải/);

  const files = unzipStored(Buffer.from(await b.downloads[0].blob.arrayBuffer()));
  const [first, second] = files.get('events.jsonl').toString().trim().split('\n').map(JSON.parse);
  assert.deepEqual([first.boot, first.shown.seq, second.boot, second.shown.seq], [metadata.boot, 1200, next.boot, 1]);
  assert.equal(first.images.length, 1);
  assert.deepEqual(first.images[0].roles, ['click', 'best', 'wrong']);
  assert.equal(first.images[0].role, 'click');
  assert.equal(second.images[0].boot, next.boot);
  assert.match(first.images[0].model_png, /_bcafe12ab_sq1200\.png$/);
  assert.match(second.images[0].model_png, /_bdeadbeef_sq1\.png$/);
  assert.equal(files.size, 8); // report.html + three documents + one image pair per rating
  assert(files.has('report.html'));
  const htmlDoc = files.get('report.html').toString('utf8');
  assert.match(htmlDoc, /<!doctype html>/i);
  assert(htmlDoc.includes(first.images[0].model_png));
  const session = JSON.parse(files.get('session.json'));
  assert.equal(session.boots[metadata.boot].raw_scale, metadata.raw_scale);
  assert.equal(session.boots[next.boot].raw_scale, next.raw_scale);

  const activeLink = ui.edl.href;
  ui.eu.onclick();
  assert.equal(ui.edl.hidden, true);
  assert.deepEqual(b.revoked, [oldLink, activeLink]);
  assert(b.warnsOnExit());
}

function extractPageHtml() {
  const m = page.match(/static\s+const\s+char\s+PAGE\[\]\s*=\s*([\s\S]*?);\s*\r?\n\s*static\s+esp_err_t/);
  assert(m, 'PAGE[] literal must exist in app_io.c');
  const map = {n: '\n', r: '\r', t: '\t', '"': '"', "'": "'", '\\': '\\', '0': '\0'};
  let html = '';
  for (const lit of m[1].matchAll(/"((?:[^"\\]|\\.)*)"/g)) {
    html += lit[1].replace(/\\([nrt"'\\0])/g, (_, ch) => map[ch]);
  }
  return html;
}

async function verifyPageAutoFixAndTts() {
  const html = extractPageHtml();
  const scripts = Array.from(html.matchAll(/<script>([\s\S]*?)<\/script>/g), x => x[1]);
  assert(scripts.length >= 2, 'main inline script must exist in PAGE[]');
  const mainJs = scripts[scripts.length - 1];
  const idSet = new Set(Array.from(html.matchAll(/\bid="([^"]+)"/g), x => x[1]));
  for (const ref of mainJs.matchAll(/\$\('([^']+)'\)/g)) {
    assert(idSet.has(ref[1]), `missing DOM element #${ref[1]} in PAGE[]`);
  }

  const mkEl = (id = '') => {
    const classes = new Set();
    return {
      id, textContent: '', value: '', hidden: id === 'testWrap' || id === 'rateBody' || id === 'mdl' || id === 'cfgModal' || id === 'fixBar' || id === 'lg',
      disabled: false, style: {}, dataset: {}, children: [],
      className: '',
      classList: {
        toggle(k, v) { if (v === undefined ? !classes.has(k) : v) classes.add(k); else classes.delete(k); },
        add(k) { classes.add(k); },
        remove(k) { classes.delete(k); },
        contains(k) { return classes.has(k); },
      },
      setAttribute(k, v) { this['attr_' + k] = v; },
      append(...nodes) {
        for (const n of nodes) {
          this.children.push(n);
          this.textContent += typeof n === 'string' ? n : (n.textContent || '');
        }
      },
      appendChild(n) { this.append(n); return n; },
      addEventListener() {},
      focus() {}, select() {}, blur() {},
      getContext() { return {drawImage() {}}; },
      querySelector() { return null; },
    };
  };
  const els = Object.fromEntries([...idSet].map(id => [id, mkEl(id)]));
  const spoken = [];
  let cancelCount = 0;
  let stateQueue = [
    {st: 'ready', text: 'XIN ', word: 'CHAOB', mode: 'Tiếng Việt (Telex)', mi: 1, lang: 'vi', last: 'B', pct: 62, n: 8, fps: 14.2, vf: 0, vf0: 0, hm: 1, hm0: 1, cam: 1, sq: 1, gen: 1, boot: 'c340de01', wi: 'off', ws: '', wip: ''},
    {st: 'ready', text: 'XIN CHAOB ', word: '', mode: 'Tiếng Việt (Telex)', mi: 1, lang: 'vi', last: 'XAC_NHAN', pct: 80, n: 9, fps: 14.2, vf: 0, vf0: 0, hm: 1, hm0: 1, cam: 1, sq: 2, gen: 1, boot: 'c340de01', wi: 'off', ws: '', wip: ''},
  ];
  let pollFn = null;
  const ctx = {
    document: {
      documentElement: {dataset: {theme: 'dark', fs: 'md'}, lang: 'vi'},
      title: '',
      activeElement: null,
      getElementById: id => els[id] || null,
      querySelectorAll: () => [],
      querySelector: () => null,
      addEventListener() {},
      createElement: tag => mkEl(tag),
      createTextNode: txt => ({textContent: String(txt)}),
    },
    location: {protocol: 'http:', hostname: '192.168.4.1', search: ''},
    URLSearchParams,
    localStorage: {getItem: () => null, setItem() {}},
    performance: {now: () => 1000},
    SpeechSynthesisUtterance: class {
      constructor(text) { this.text = text; this.lang = ''; this.rate = 1; }
    },
    speechSynthesis: {
      getVoices: () => [{lang: 'vi-VN', name: 'VN'}, {lang: 'en-US', name: 'EN'}],
      cancel() { cancelCount++; },
      speak(u) { spoken.push({text: u.text, lang: u.lang, domTextAtSpeak: els.t.textContent}); },
    },
    fetch: async url => {
      if (url === '/state') {
        const cur = stateQueue.length > 1 ? stateQueue.shift() : stateQueue[0];
        return {ok: true, async json() { return cur; }};
      }
      return {ok: true, async json() { return {ok: true, aps: [], scanning: false}; }};
    },
    setTimeout(fn, ms) { if (ms === 300) pollFn = fn; return 1; },
    clearTimeout() {},
    setInterval() { return 1; },
  };
  ctx.window = ctx;
  ctx.globalThis = ctx;
  vm.createContext(ctx);
  vm.runInContext(mainJs, ctx);
  await new Promise(setImmediate);

  const {fixWord} = ctx._hsr;
  assert.equal(fixWord('XIM', 1, '', []), 'XIN');
  assert.equal(fixWord('CHAOB', 1, 'XIN', []), 'CHÀO');
  assert.equal(fixWord('CAMV', 1, '', []), 'CẢM');
  assert.equal(fixWord('FẠN', 1, '', []), 'BẠN');
  assert.equal(fixWord('ĐẸQ', 1, '', []), 'ĐẸP');
  assert.equal(fixWord('TỐS', 1, '', []), 'TỐT');
  assert.equal(fixWord('DXI', 1, '', []), 'ĐI');
  assert.equal(fixWord('CHÀM', 1, 'XIN', []), 'CHÀO');
  assert.equal(fixWord('ƠM', 1, 'CẢM', []), 'ƠN');
  assert.equal(fixWord('HANX', 3, '', []), 'HAND');
  assert.equal(fixWord('HELIO', 3, '', []), 'HELLO');
  assert.equal(fixWord('CHAOB', 2, '', []), 'CHAO');
  assert.equal(fixWord('CHÀOB', 1, '', []), 'CHÀO');
  assert.equal(fixWord('XINB', 1, '', []), 'XIN');
  assert.equal(fixWord('HELLOB', 3, '', []), 'HELLO');
  for (const keep of ['NHÂN', 'AN', 'NGUYÊN', 'TRANG', 'TRƯỜNG']) assert.equal(fixWord(keep, 1, '', []), keep);
  for (const keepEn of ['HELLO', 'SIGN']) assert.equal(fixWord(keepEn, 3, '', []), keepEn);
  assert.equal(fixWord('2026', 0, '', []), '2026');

  // Initial load seeds "XIN " without speaking.
  assert.equal(els.t.textContent, 'XIN ');
  assert.equal(spoken.length, 0);
  assert.equal(els.fixBar.hidden, true);

  // Confirming "CHAOB" even while #testWrap is open (before picking a tester) STILL fixes to "CHÀO" BEFORE speak.
  els.testWrap.hidden = false;
  els.rateBody.hidden = true;
  assert(pollFn, 'polling timer must be scheduled');
  pollFn();
  await new Promise(setImmediate);
  assert.equal(els.t.textContent, 'XIN CHÀO ');
  assert.equal(els.fixBar.hidden, false);
  assert.match(els.fixMsg.textContent, /CHAOB → CHÀO/);
  assert.equal(spoken.length, 1);
  assert.equal(spoken[0].text, 'CHÀO');
  assert.equal(spoken[0].lang, 'vi-VN');
  assert.equal(spoken[0].domTextAtSpeak, 'XIN CHÀO ');
  assert(cancelCount >= 1);

  // Undo restores "XIN CHAOB " and hides #fixBar.
  els.btnUndoFix.onclick();
  assert.equal(els.t.textContent, 'XIN CHAOB ');
  assert.equal(els.fixBar.hidden, true);
  assert.equal(spoken.length, 2);
  assert.equal(spoken[1].text, 'CHAOB');

  // Page reload / boot seed with already-committed "XIN CHAOB " renders "XIN CHÀO " silently (no speech on F5).
  stateQueue = [{st: 'ready', text: 'XIN CHAOB ', word: '', mode: 'Tiếng Việt (Telex)', mi: 1, lang: 'vi', last: 'A', pct: 80, n: 9, fps: 14.2, vf: 0, vf0: 0, hm: 1, hm0: 1, cam: 1, sq: 3, gen: 1, boot: 'deadbeef', wi: 'off', ws: '', wip: ''}];
  pollFn();
  await new Promise(setImmediate);
  assert.equal(els.t.textContent, 'XIN CHÀO ');
  assert.equal(els.fixBar.hidden, false);
  assert.equal(spoken.length, 2);
}

async function main() {
  assert.match(page, /src=\\"\/logo\.png\\"/);
  assert.match(page, /id=\\"camStrip\\"><div class=\\"strip-left\\" id=\\"inpBlock\\"><div class=\\"inpw\\">/);
  assert.match(page, /id=\\"zb\\"/);
  assert.match(page, /id=\\"mdl\\" hidden/);
  assert.match(page, /id=\\"mx\\"/);
  assert.match(page, /id=\\"btnCfg\\"/);
  assert.match(page, /id=\\"tabDisp\\"/);
  assert.match(page, /id=\\"tabWifi\\"/);
  assert.match(page, /id=\\"tabCam\\"/);
  assert.match(page, /id=\\"testWrap\\" hidden/);
  assert.match(page, /id=\\"whoPicker\\"/);
  assert.match(page, /id=\\"rateBody\\" hidden/);
  assert.match(page, /id=\\"ew\\" type=\\"text\\" value=\\"nguyen\\"/);
  assert.match(page, /id=\\"edl\\" hidden>Tải ZIP<\/a>/);
  assert.match(page, /fetch\('\/cmd\?c='\+x,\{method:'POST'\}\)/);
  assert.match(page, /fetch\('\/wifi',\{method:'POST'/);
  assert.match(page, /fetch\('\/wifi_scan'/);
  assert.match(page, /id=\\"cfgModal\\" hidden/);
  assert.match(page, /data-fs=/);
  assert.match(page, /id=\\"en\\"/);
  assert.match(page, /id=\\"ep\\"/);
  assert.match(page, /id=\\"fxOn\\"/);
  assert.match(page, /id=\\"fxOff\\"/);
  assert.match(page, /id=\\"spOn\\"/);
  assert.match(page, /id=\\"spOff\\"/);
  assert.match(page, /id=\\"btnSay\\"/);
  assert.match(page, /id=\\"fixBar\\" hidden/);
  assert.match(page, /id=\\"btnUndoFix\\"/);
  assert.doesNotMatch(page, /Win 11|Ảnh xám cắt từ khung camera|Bấm ⤢ góc phải ảnh/i);
  assert.doesNotMatch(source, /\bprompt\s*\(/);

  await verifyPageAutoFixAndTts();

  const b = await browser(), ui = b.elements;
  const sq = 2 ** 32, gen = 4;
  const state = (seq, generation = gen) => ({sq: seq, gen: generation, boot: metadata.boot, st: 'ready',
                                               mi: 1, last: 'B', pct: 65, vf: 1, hm: 0});
  b.ring = Array.from({length: 48}, (_, i) => frame(sq + i - 23, gen - 2, {ev: 'ACC', c: 0}));
  b.ring[21] = frame(sq - 2, gen - 1, {mi: 2, ev: 'ACC', c: 0});
  b.ring[22] = frame(sq - 1, gen, {raw: '901000'});
  b.ring[23] = frame(sq, gen, {ev: 'ACC', c: 1, c1: 1, c2: 0, raw: '10bd00', lat: 1});
  b.state(state(sq));
  ui.ex.value = 'A';
  await ui.ed.onclick();
  assert.equal(b.log.length, 0);
  assert.match(ui.em.textContent, /board nhận ra B/);

  // When the expected class was also accepted earlier in the window, Đúng stays allowed.
  b.ring[22] = frame(sq - 1, gen, {ev: 'ACC', c: 0, raw: '901000'});
  b.nextState = state(sq + 24, gen + 1); // a newer /state arrives while the rating awaits /eval
  await ui.ed.onclick();
  b.nextState = null;
  assert.equal(ui.nd.textContent, 1);
  assert(b.requests.includes('/eval?n=24&upto=' + sq + '&boot=' + metadata.boot));
  assert(b.requests.includes('/eval_img?sq=' + (sq - 1) + '&boot=' + metadata.boot));

  b.state(state(sq));
  await ui.ed.onclick();
  assert.equal(ui.nd.textContent, 1);
  assert.match(ui.em.textContent, /đợi khung hình mới/);

  b.ring[24] = frame(sq + 1, gen, {ev: 'HOLD', c: 0, raw: '901000', lat: 1});
  b.ring[25] = frame(sq + 2, gen, {ev: 'REL', c: 0, raw: '101000', lat: 1, e1: 48});
  b.state(state(sq + 2));
  b.missing.add(sq + 1);
  await ui.es.onclick();
  assert.match(ui.em.textContent, new RegExp('ảnh khung ' + (sq + 1) + ' đã bị ghi đè'));
  assert.equal(ui.ns.textContent, 0);
  b.missing.clear();
  b.corrupt.add(sq + 1);
  await ui.es.onclick();
  assert.match(ui.em.textContent, /sai kích thước/);
  assert.equal(ui.ns.textContent, 0);
  b.corrupt.clear();
  await ui.es.onclick();
  assert.equal(ui.ns.textContent, 1);
  ui.eu.onclick();
  assert.equal(ui.ns.textContent, 0);
  await ui.es.onclick(); // restores the dropped attempt from the last retained cutoff
  assert.equal(ui.ns.textContent, 1);

  b.state(state(0, gen + 1));
  assert(ui.ed.disabled && ui.es.disabled);
  await ui.ed.onclick();
  assert.match(ui.em.textContent, /chưa có trong log/);
  b.state({...state(sq + 3, gen + 1), st: 'camera'});
  assert(ui.ed.disabled && ui.es.disabled);
  const beforeInvalid = b.requests.length;
  await ui.es.onclick();
  b.state(null);
  assert(ui.ed.disabled && ui.es.disabled);
  await ui.ed.onclick();
  assert.equal(b.requests.length, beforeInvalid);
  b.state(state(sq + 3, gen + 1));
  assert(!ui.ed.disabled && !ui.es.disabled);
  await ui.ed.onclick();
  assert.match(ui.em.textContent, /khác cấu hình/);
  b.ring = Array.from({length: 48}, (_, i) => frame(sq + 4 + i, gen + 1));
  await ui.ed.onclick();
  assert.match(ui.em.textContent, /đã bị ghi đè/);

  ui.ew.value = '  ';
  ui.ew.oninput(); // storage disabled
  ui.ez.onclick();
  assert.equal(b.downloads.length, 1); // synchronous in the click, with prompt unavailable
  assert(b.warnsOnExit());
  assert.match(b.downloads[0].file, /^danhgia_nguyen_.*\.zip$/);
  const files = unzipStored(Buffer.from(await b.downloads[0].blob.arrayBuffer()));
  const [first, second] = files.get('events.jsonl').toString().trim().split('\n').map(JSON.parse);
  assert.deepEqual([first.verdict, first.expected, first.recognized, first.accepted, first.latched, first.gen],
    ['dung', 'A', 'B', 'B', 'B', gen]);
  assert.deepEqual(first.frames.map(f => f.seq), [sq - 1, sq]);
  assert(first.frames.every(f => f.gen === gen));
  assert.deepEqual(first.frames[0].raw_top5_pct, [['A', 56.3], ['B', 6.3], ['NONE', 0]]);
  assert.deepEqual([second.verdict, second.recognized, second.accepted, second.latched], ['sai', 'A', null, 'B']);
  assert.deepEqual(second.frames.map(f => f.seq), [sq + 1, sq + 2]);
  assert.deepEqual(second.images.map(p => [p.seq, p.role, p.roles]),
    [[sq + 2, 'click', ['click', 'wrong']], [sq + 1, 'best', ['best']]]);
  assert.equal(JSON.parse(files.get('session.json')).raw_scale, 0.00390625);
  assert.match(files.get('summary_report.txt').toString(), /đã ngừng giữ trước khi chấp nhận \(REL\).*55%/);
  for (const entry of [first, second]) for (const {model_png, camera_jpg} of entry.images) {
    verifyPng(files.get(model_png));
    assert.deepEqual(files.get(camera_jpg), jpg);
  }

  const date = new Date();
  assert.throws(() => b.zip(Array(65535), date), /65534/);
  const member = length => ({length});
  assert.throws(() => b.zip([['a', member(2 ** 32)]], date), /Một tệp vượt/);
  assert.throws(() => b.zip([['a', member(0xffffffff - 99)]], date), /Phiên đánh giá vượt/);
  const saved = b.log.slice();
  b.log.push(...Array(32767).fill(saved[0]));
  ui.ez.onclick();
  assert.match(ui.em.textContent, /65534.*đánh giá vẫn được giữ/);
  assert.equal(b.log.length, 32769);
  assert.equal(b.downloads.length, 1);

  const utf8Zip = unzipStored(Buffer.from(await b.zip([['báo_cáo_đánh_giá.txt', Buffer.from('ok')]], date).arrayBuffer()));
  assert.equal(utf8Zip.get('báo_cáo_đánh_giá.txt').toString('utf8'), 'ok');

  const stored = await browser(false);
  assert.equal(stored.elements.ew.value, 'Linh');
  stored.elements.ew.value = 'Phương';
  stored.elements.ew.oninput();
  assert.equal(stored.storage.get('handsign.eval.tester'), 'Phương');

  // Changing #ew between ratings keeps each event's own tester and folds Đ/đ -> D/d in the ZIP name.
  const multi = await browser();
  const mui = multi.elements;
  multi.ring = [frame(10, 1), frame(11, 1)];
  mui.ex.value = 'A';
  mui.ew.value = 'Đạt';
  multi.state({boot: metadata.boot, sq: 10, gen: 1, mi: 1, st: 'ready', last: 'A', pct: 56, vf: 1, hm: 0});
  await mui.ed.onclick();
  mui.ew.value = 'đức';
  multi.state({boot: metadata.boot, sq: 11, gen: 1, mi: 1, st: 'ready', last: 'A', pct: 56, vf: 1, hm: 0});
  await mui.es.onclick();
  mui.ew.value = 'khac'; // edited right before export: must not retroactively alter prior ratings
  mui.ez.onclick();
  assert.match(multi.downloads[0].file, /^danhgia_Dat_duc_\d{8}_\d{4}\.zip$/);
  const mfiles = unzipStored(Buffer.from(await multi.downloads[0].blob.arrayBuffer()));
  const [m1, m2] = mfiles.get('events.jsonl').toString().trim().split('\n').map(JSON.parse);
  assert.deepEqual([m1.tester, m2.tester], ['Đạt', 'đức']);
  assert.equal(JSON.parse(mfiles.get('session.json')).tester, 'Đạt, đức');
  assert.match(mfiles.get('summary_report.txt').toString(), /Người thử: Đạt, đức \|/);

  // Clicking Sai when expected=NONE and board also saw NONE must be rejected without logging.
  multi.ring.push(frame(12, 1, {c1: 2, p1: 0, c2: 0, p2: 0, raw: '0000ff', ema: [[2, 9900, 99]]}));
  mui.ex.value = 'NONE';
  multi.state({boot: metadata.boot, sq: 12, gen: 1, mi: 1, st: 'ready', last: '', pct: 0, vf: 1, hm: 0});
  await mui.es.onclick();
  assert.equal(multi.log.length, 2);
  assert.match(mui.em.textContent, /board cũng không thấy ký hiệu nào/);

  // Clicking Đúng with stale #ex='A' and no ACC when frames show NONE or B must be rejected without fetching images.
  const reqBeforeF08 = multi.requests.filter(u => u.startsWith('/eval_img')).length;
  multi.ring.push(frame(13, 1, {c1: 2, p1: 0, c2: 0, p2: 0, raw: '0000ff', ema: [[2, 9900, 99]]}));
  mui.ex.value = 'A';
  multi.state({boot: metadata.boot, sq: 13, gen: 1, mi: 1, st: 'ready', last: '', pct: 0, vf: 1, hm: 0});
  await mui.ed.onclick();
  assert.equal(multi.log.length, 2);
  assert.match(mui.em.textContent, /board nhận ra Không có tay/);

  multi.ring.push(frame(14, 1, {c1: 1, p1: 60, c2: 0, p2: 5, raw: '109900', ema: [[1, 6000, 60]]}));
  multi.state({boot: metadata.boot, sq: 14, gen: 1, mi: 1, st: 'ready', last: 'B', pct: 60, vf: 1, hm: 0});
  await mui.ed.onclick();
  assert.equal(multi.log.length, 2);
  assert.match(mui.em.textContent, /board nhận ra B/);
  assert.equal(multi.requests.filter(u => u.startsWith('/eval_img')).length, reqBeforeF08);

  await verifyRebootAndWebView();

  // Verify Tiếp (#en), progress (#ep), keyboard shortcuts (D/S/N/Z), and XSS-safe report.html inside ZIP.
  const ux = await browser(), uui = ux.elements;
  ux.ring = [
    frame(100, 1, {raw: 'a01000', c1: 0, p1: 70}),
    frame(101, 1, {raw: 'b01000', c1: 0, p1: 70}),
    frame(102, 1, {raw: 'a01000', c1: 0, p1: 70, ev: 'HOLD', c: 0}),
  ];
  ux.state({boot: metadata.boot, sq: 100, gen: 1, mi: 1, st: 'ready', last: 'A', pct: 70, vf: 1, hm: 0});
  await ux.tick();
  assert.equal(uui.ep.textContent, '0/3');
  uui.en.onclick();
  assert.equal(uui.ex.value, 'A');
  // Typing inside INPUT must NOT trigger shortcuts.
  assert.equal(ux.keydown('d', {target: {tagName: 'INPUT'}}), false);
  assert.equal(ux.log.length, 0);
  // Closed Test drawer, unpicked tester (rateBody hidden), or open Wi-Fi modal must block shortcuts.
  uui.testWrap = {hidden: true};
  assert.equal(ux.keydown('d'), false);
  uui.testWrap.hidden = false;
  uui.rateBody = {hidden: true};
  assert.equal(ux.keydown('d'), false);
  uui.rateBody.hidden = false;
  uui.wifiModal = {hidden: false};
  assert.equal(ux.keydown('d'), false);
  uui.wifiModal.hidden = true;
  uui.mdl = {hidden: false};
  assert.equal(ux.keydown('d'), false);
  uui.mdl.hidden = true;
  assert.equal(ux.log.length, 0);
  // Shortcut 'd' rates Đúng for A once Test mode is open and tester is chosen.
  assert.equal(ux.keydown('d'), true);
  await new Promise(setImmediate);
  assert.equal(ux.log.length, 1);
  assert.equal(uui.ep.textContent, '1/3');
  // Shortcut 'n' skips tested A and picks B.
  assert.equal(ux.keydown('n'), true);
  assert.equal(uui.ex.value, 'B');
  // Test XSS escaping + MODEL SAI classification in report.html inside ZIP.
  uui.ew.value = 'An<script>';
  ux.state({boot: metadata.boot, sq: 102, gen: 1, mi: 1, st: 'ready', last: 'A', pct: 70, vf: 1, hm: 0});
  assert.equal(ux.keydown('s'), true);
  await new Promise(setImmediate);
  assert.equal(ux.log.length, 2);
  uui.ez.onclick();
  const uxFiles = unzipStored(Buffer.from(await ux.downloads[0].blob.arrayBuffer()));
  const uxHtml = uxFiles.get('report.html').toString('utf8');
  assert(!uxHtml.includes('<script>'), 'report.html must escape HTML in tester name');
  assert(uxHtml.includes('An&lt;script&gt;'));
  assert(uxHtml.includes('MODEL SAI'));
  // Shortcut 'z' undoes last rating.
  assert.equal(ux.keydown('z'), true);
  assert.equal(ux.log.length, 1);

  const fixtureIdx = process.argv.indexOf('--c-fixture');
  if (fixtureIdx >= 0 && process.argv[fixtureIdx + 1]) {
    const fix = JSON.parse(fs.readFileSync(process.argv[fixtureIdx + 1], 'utf8'));
    const cMeta = JSON.parse(fix.meta_raw), cReply = JSON.parse(fix.frames_raw);
    const cb = await browser();
    cb.metadata = cMeta;
    cb.ring = cReply.frames;
    cb.state({boot: cMeta.boot, sq: 2, gen: 3, st: 'ready', mi: 1, last: 'A', pct: 48, vf: 1, hm: 0});
    await cb.tick();
    cb.elements.ex.value = 'A';
    await cb.elements.es.onclick();
    assert.equal(cb.elements.ns.textContent, 1);
    cb.elements.ez.onclick();
    const cZip = unzipStored(Buffer.from(await cb.downloads[0].blob.arrayBuffer()));
    const cEv = JSON.parse(cZip.get('events.jsonl').toString().trim());
    assert.equal(cEv.boot, '13572468');
    assert.equal(cEv.frames.length, 2);
    assert.equal(cEv.frames[0].event, 'HOLD');
    assert.equal(cEv.frames[1].latched, null);
    assert.equal(cEv.frames[1].event_class, null);
    assert.deepEqual(cEv.frames[0].ema_rounded_pct, {A: 55, B: 12});
  }
  console.log('eval.js offline rating, evidence, PNG and ZIP tests passed');
}

main().catch(error => {
  console.error(error);
  process.exitCode = 1;
});
