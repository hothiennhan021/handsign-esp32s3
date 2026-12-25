// Đúng / Sai ratings and the ZIP export (see app/inc/eval_log.h).
// Runs after the page script in app_io.c and uses its $ (getElementById) and S (last /state).
// The ratings live in the memory of this page: reloading it loses them.
(() => {
  const HISTORY = 24;        // frames kept per rating, ~5 s
  const IMG = 96, GRAY = IMG * IMG;
  const TIMEOUT_MS = 6000;
  const ZIP_MAX_ENTRIES = 0xfffe, ZIP_MAX_BYTES = 0xffffffff;
  const TESTER_KEY = 'handsign.eval.tester', DEFAULT_TESTER = 'nguyen';
  const NONE = 'NONE';
  const MODES = ['Số', 'Tiếng Việt (Telex)', 'Tiếng Việt', 'Tiếng Anh'];
  const NAMES = {XAC_NHAN: 'Xác nhận', XOA: 'Xoá', KHOANG_TRANG: 'Khoảng trắng', NONE: 'Không có tay'};
  const COMMANDS = ['XAC_NHAN', 'XOA', 'KHOANG_TRANG'];

  const log = [];
  let info = null, loading = false, busy = false, saved = true, mode = -1, unsavedCount = 0;

  const name = l => NAMES[l] || l;
  const say = text => { $('em').textContent = text; };

  async function get(url) {
    const ctl = new AbortController();
    const timer = setTimeout(() => ctl.abort(), TIMEOUT_MS);
    try {
      const r = await fetch(url, {signal: ctl.signal});
      if (!r.ok) throw Object.assign(new Error(url + ': HTTP ' + r.status), {status: r.status});
      return new Uint8Array(await r.arrayBuffer());
    } finally {
      clearTimeout(timer);
    }
  }
  const getJson = async url => JSON.parse(new TextDecoder().decode(await get(url)));

  /* ---------- ratings ---------- */

  // The frame as it is logged: raw[] are the 38 model scores 0..255 in the order of session.json labels
  function decode(f, meta) {
    const L = meta.labels, lab = c => (c >= 0 ? L[c] : null);
    const raw = L.map((_, k) => parseInt(f.raw.substr(k * 2, 2), 16));
    const top = raw.map((v, k) => [L[k], v]).sort((a, b) => b[1] - a[1]).slice(0, 5);
    const ema = {}, rounded = {};
    for (const [k, v, p] of f.ema) {
      ema[L[k]] = v / 100;
      rounded[L[k]] = p;
    }
    return {
      seq: f.sq, gen: f.gen, t_ms: f.t, mode: f.mi, event: f.ev, event_class: lab(f.c), held_ms: f.held, miss: f.miss,
      latched: lab(f.lat), mode_top: [[lab(f.c1), f.p1], [lab(f.c2), f.p2]], ema_top_pct: [f.e1, f.e2],
      mode_mass_pct: f.mass / 100, ema_pct: ema, ema_rounded_pct: rounded,
      raw_top5_pct: top.map(([l, v]) => [l, pct(v, meta.raw_scale)]),
      capture_ms: f.cap, infer_ms: f.inf, jpeg_bytes: f.jl, raw,
    };
  }
  const pct = (v, scale) => Math.round(v * scale * 1000) / 10;
  const seen = f => (f.mode_top[0][1] > 0 ? f.mode_top[0][0] : NONE);
  const maxBy = (list, score) => list.reduce((a, b) => (score(b) >= score(a) ? b : a));

  function mostSeen(frames) {
    const n = {};
    for (const f of frames) if (seen(f) !== NONE) n[seen(f)] = (n[seen(f)] || 0) + 1;
    return Object.keys(n).sort((a, b) => n[b] - n[a])[0] || NONE;
  }

  // The board copies both images for this sequence under the ring mutex.
  async function images(boot, f, roles) {
    try {
      const b = await get('/eval_img?sq=' + f.seq + '&boot=' + boot);
      if (b.length !== GRAY + f.jpeg_bytes) return {issue: 'ảnh khung ' + f.seq + ' sai kích thước'};
      return {role: roles[0], roles, seq: f.seq, png: png(b.subarray(0, GRAY)), jpg: b.length > GRAY ? b.slice(GRAY) : null};
    } catch (e) {
      if (e.status === 409) throw e;
      const why = e.status === 404 ? ' đã bị ghi đè' : ' không tải được';
      return {issue: 'ảnh khung ' + f.seq + why};
    }
  }

  async function rate(ok) {
    if (busy || !info || !S) return;
    const at = new Date(), s = S, meta = info, tester = $('ew').value.trim() || DEFAULT_TESTER;   // what the tester is looking at right now
    if (s.boot !== meta.boot) return;
    const targetSeq = s.sq, targetGen = s.gen;
    if (s.st !== 'ready' || !Number.isSafeInteger(targetSeq) || targetSeq <= 0 || !Number.isSafeInteger(targetGen))
      return say('Chưa ghi: khung hình trên màn hình chưa có trong log.');
    let cutoff = 0;
    for (let i = log.length - 1; i >= 0; i--) {
      if (log[i].boot === s.boot) {
        cutoff = log[i].shown.seq;
        break;
      }
    }
    if (targetSeq <= cutoff) return say('Chưa ghi: hãy đợi khung hình mới rồi bấm lại.');
    let expected = $('ex').value;
    if (expected && (!meta.labels.includes(expected) || !canRateLabel(expected, s.mi)))
      return say('Chưa ghi: hãy chọn ký hiệu phù hợp với chế độ hiện tại.');
    if (!ok && !expected) return say('Chưa ghi: hãy chọn ký hiệu đang làm trong ô "Đang thử" rồi bấm Sai.');
    busy = true;
    buttons();
    try {
      // The frames up to the one on screen, since the last rating (the previous sign does not count)
      const reply = await getJson('/eval?n=' + HISTORY + '&upto=' + targetSeq + '&boot=' + s.boot);
      if (reply.boot !== s.boot) return say('Chưa ghi: board vừa khởi động lại. Hãy đợi khung mới.');
      const all = reply.frames;
      const target = all.find(f => f.sq === targetSeq);
      if (!target) return say('Chưa ghi: khung ' + targetSeq + ' đã bị ghi đè. Hãy đợi khung mới.');
      if (target.gen !== targetGen || target.mi !== s.mi)
        return say('Chưa ghi: khung ' + targetSeq + ' khác cấu hình đang hiển thị.');
      const win = all.filter(f => Number.isSafeInteger(f.sq) && f.sq > cutoff && f.sq <= targetSeq &&
                                  f.gen === targetGen && f.mi === s.mi).map(f => decode(f, meta));
      const now = win[win.length - 1];
      const acc = win.filter(f => f.event === 'ACC').pop();
      const accepted = acc ? acc.event_class : null;
      const recognized = accepted || mostSeen(win);

      if (ok && !expected) {
        if (recognized === NONE) return say('Chưa ghi: board chưa thấy ký hiệu nào. Hãy chọn ký hiệu đang làm.');
        expected = recognized;
      }
      if (!ok && expected === NONE && recognized === NONE)
        return say('Chưa ghi: board cũng không thấy ký hiệu nào. Hãy kiểm tra lại ô "Đang thử".');
      if (ok && expected !== recognized && (accepted || (expected !== NONE && seen(now) !== expected)) &&
          !win.some(f => f.event === 'ACC' && f.event_class === expected))
        return say('Chưa ghi: board nhận ra ' + name(recognized) + '. Hãy kiểm tra lại ô "Đang thử".');

      const expectedIndex = meta.labels.indexOf(expected);
      const best = maxBy(win, f => f.raw[expectedIndex]);
      const wrong = win.filter(f => seen(f) === recognized);
      const want = ok ? [[best, 'best']]
        : [[now, 'click'], [best, 'best'], [wrong.length ? maxBy(wrong, f => f.mode_top[0][1]) : now, 'wrong']];
      const unique = new Map();
      for (const [f, role] of want) {
        if (!unique.has(f.seq)) unique.set(f.seq, {frame: f, roles: []});
        unique.get(f.seq).roles.push(role);
      }
      const imgs = await Promise.all(Array.from(unique.values(), ({frame, roles}) => images(s.boot, frame, roles)));
      const issues = imgs.filter(i => i.issue).map(i => i.issue);
      if (issues.length) return say('Chưa ghi: ' + issues.join(', ') + '. Hãy đợi khung mới rồi bấm lại.');

      log.push({
        time: stamp(at), tester, ok, expected, recognized, accepted, latched: now.latched,
        shown: {label: s.last || NONE, pct: s.pct, seq: targetSeq}, mode: MODES[s.mi],
        vflip: s.vf, hmirror: s.hm, boot: s.boot, gen: targetGen, first_seq: win[0].seq, frames: win, imgs, meta,
      });
      clearDownload();
      saved = false;
      unsavedCount++;
      show();
    } catch (e) {
      say(e.status === 409 ? 'Chưa ghi: board vừa khởi động lại. Hãy đợi khung mới.'
                          : 'Chưa ghi: mất kết nối với board, bấm lại.');
    } finally {
      busy = false;
      buttons();
    }
  }

  function line(e, i) {
    return '#' + (i + 1) + ' ' + (e.ok ? 'Đúng: ' : 'Sai: ') + name(e.expected) +
           (e.ok ? '' : ' → ' + outcome(e));
  }
  function outcome(e) {
    if (e.recognized !== e.expected) return name(e.recognized);
    return e.accepted === e.expected ? name(e.recognized) : name(e.recognized) + ' (chưa chấp nhận)';
  }
  function modeLabels(m) {
    if (!info || m < 0) return [];
    return info.labels.filter(l => canRateLabel(l, m));
  }
  function updateProgress() {
    const ep = $('ep');
    if (!ep) return;
    const valid = modeLabels(mode >= 0 ? mode : (S ? S.mi : -1));
    if (!valid.length) { ep.textContent = '0/0'; return; }
    const tested = new Set(log.map(e => e.expected));
    const done = valid.filter(l => tested.has(l)).length;
    ep.textContent = done + '/' + valid.length;
  }
  function nextLabel() {
    if (busy || !info) return;
    const m = mode >= 0 ? mode : (S ? S.mi : 1);
    const valid = modeLabels(m);
    if (!valid.length) return;
    const ex = $('ex'), tested = new Set(log.map(e => e.expected));
    const cur = valid.indexOf(ex.value);
    let pick = null;
    for (let step = 1; step <= valid.length; step++) {
      const cand = valid[(cur + step) % valid.length];
      if (!tested.has(cand)) { pick = cand; break; }
    }
    if (pick) {
      ex.value = pick;
      say('Đang thử tiếp: ' + name(pick) + ' (chưa thử còn ' + valid.filter(l => !tested.has(l)).length + '/' + valid.length + ').');
    } else {
      pick = valid[(cur + 1) % valid.length];
      ex.value = pick;
      say('Đã thử đủ ' + valid.length + '/' + valid.length + ' ký hiệu trong chế độ này. Chuyển sang ' + name(pick) + '.');
    }
  }
  function show() {
    const right = log.filter(e => e.ok).length;
    $('nd').textContent = right;
    $('ns').textContent = log.length - right;
    updateProgress();
    const lines = log.map(line).slice(-5).reverse();
    if (!saved && unsavedCount >= 20 && unsavedCount % 20 === 0)
      lines.unshift('⚠ Đã có ' + unsavedCount + ' lần chưa xuất ZIP — nên bấm Xuất ZIP để lưu.');
    say(lines.join('\n') || 'Chưa có đánh giá nào.');
  }
  function buttons() {
    $('ed').disabled = $('es').disabled = busy || !info || !S || !S.sq || S.st !== 'ready' || S.boot !== info.boot;
    $('eu').disabled = $('ez').disabled = busy || !log.length;
    if ($('en')) $('en').disabled = busy || !info;
  }
  function undo() {
    if (busy || !log.length) return;
    log.pop();
    clearDownload();
    saved = !log.length;
    unsavedCount = Math.max(0, unsavedCount - 1);
    show();
    buttons();
  }

  /* ---------- report ---------- */

  const pad = (n, w) => String(n).padStart(w || 2, '0');
  const cell = (s, w) => String(s).padEnd(w);
  function stamp(d) {
    const z = -d.getTimezoneOffset(), a = Math.abs(z);
    return d.getFullYear() + '-' + pad(d.getMonth() + 1) + '-' + pad(d.getDate()) + 'T' + pad(d.getHours()) + ':' +
           pad(d.getMinutes()) + ':' + pad(d.getSeconds()) + (z < 0 ? '-' : '+') + pad(a / 60 | 0) + ':' + pad(a % 60);
  }

  // Explain the recorded filter decision for a rating marked Sai.
  function diagnose(e) {
    const {filter: F, labels, raw_scale} = e.meta, win = e.frames;
    const target = win.filter(f => f.event_class === e.expected);
    const decision = target.filter(f => f.event === 'HOLD' || f.event === 'REL').pop();
    const ema = Math.max(...win.map(f => f.ema_rounded_pct[e.expected] || 0));
    const need = COMMANDS.includes(e.expected) ? F.cmd_enter_pct : F.enter_pct;
    const mean = labels.map((l, k) => [l, win.reduce((a, f) => a + f.raw[k], 0) / win.length])
      .sort((a, b) => b[1] - a[1]).slice(0, 3).map(([l, v]) => l + ' ' + pct(v, raw_scale) + '%').join(', ');
    let why;
    if (e.accepted && e.accepted !== e.expected) why = 'chấp nhận nhầm thành ' + e.accepted;
    else if (e.accepted) why = 'board đã chấp nhận đúng ký hiệu nhưng người thử chấm Sai';
    else if (e.expected === NONE) why = 'không có tay nhưng board thấy ' + e.recognized;
    else if (decision && decision.event === 'REL') why = 'đã ngừng giữ trước khi chấp nhận (REL)';
    else if (decision || target.length) why = 'đã bắt đầu giữ, chưa có chấp nhận';
    else if (ema < need) why = 'không đủ ngưỡng';
    else why = 'đạt ngưỡng EMA, chưa có sự kiện bắt đầu giữ';
    return why + ' | EMA ' + e.expected + ' cao nhất ' + ema + '% (cần ' + need + '%) | raw trung bình: ' + mean;
  }

  function report(tester, when, boots) {
    const L = [...new Set(Object.values(boots).flatMap(meta => meta.labels))];
    const out = [], put = s => out.push(s === undefined ? '' : s);
    const right = log.filter(e => e.ok).length;
    const rate = (a, b) => (b ? (a * 100 / b).toFixed(1) + '%' : '-');
    put('BÁO CÁO ĐÁNH GIÁ NHẬN DIỆN KÝ HIỆU TAY');
    put('Người thử: ' + tester + ' | Xuất lúc: ' + when);
    for (const meta of Object.values(boots)) {
      const F = meta.filter;
      put('Boot ' + meta.boot + ' | Firmware: ' + meta.fw + ' (' + meta.built + ') | Model: ' + meta.model_bytes + ' byte, CRC32 ' + meta.model_crc32);
      put('Ngưỡng: vào ' + F.enter_pct + '%, giữ ' + F.stay_pct + '%, cách hạng 2 ' + F.margin_pct + '%, giữ ' + F.hold_ms +
          ' ms; ký hiệu lệnh: vào ' + F.cmd_enter_pct + '%, giữ ' + F.cmd_hold_ms + ' ms; EMA alpha ' + F.alpha_pct / 100);
    }
    put();
    put('TỔNG: ' + log.length + ' lần, Đúng ' + right + ', Sai ' + (log.length - right) + ', tỉ lệ đúng ' + rate(right, log.length));
    put();
    put('THEO KÝ HIỆU');
    put(cell('Ký hiệu', 14) + cell('Đúng', 6) + cell('Sai', 6) + cell('Tỉ lệ', 8) + 'Nhầm thành');
    for (const l of L) {
      const es = log.filter(e => e.expected === l);
      if (!es.length) continue;
      const good = es.filter(e => e.ok).length, n = {};
      for (const e of es) if (!e.ok) {
        const k = e.recognized === l && e.accepted !== l ? l + ' chưa chấp nhận' : e.recognized;
        n[k] = (n[k] || 0) + 1;
      }
      put(cell(l, 14) + cell(good, 6) + cell(es.length - good, 6) + cell(rate(good, es.length), 8) +
          Object.keys(n).sort((a, b) => n[b] - n[a]).map(k => k + ' x' + n[k]).join(', '));
    }
    const left = L.filter(l => !log.some(e => e.expected === l));
    put();
    put('CHƯA THỬ: ' + (left.join(' ') || 'không còn'));
    put();
    put('CÁC LẦN SAI');
    log.forEach((e, i) => {
      if (!e.ok) put('#' + pad(i + 1, 3) + ' ' + e.mode + ' | ' + e.expected + ' -> ' + e.recognized + ' | ' + diagnose(e));
    });
    if (right === log.length) put('không có');
    put();
    put('CÁCH ĐỌC');
    put('events.jsonl: mỗi dòng một lần đánh giá. expected = ký hiệu người thử làm, recognized = board hiểu là gì,');
    put('  accepted = ký hiệu được chấp nhận trong lần này, latched = ký hiệu còn giữ lúc bấm, shown = nhãn trên màn hình.');
    put('  frames = tới ' + HISTORY + ' khung mới kể từ lần chấm trước trong cùng boot và cấu hình đầu vào (gen).');
    put('  raw = 38 điểm gốc của model trước khi lọc theo chế độ (x raw_scale, thứ tự labels theo boot trong session.json).');
    put('  mode_top = hạng 1, 2 sau lọc chế độ. ema_rounded_pct = điểm EMA nguyên mà bộ lọc dùng (từ 0.5% trở lên).');
    put('images/*.png: đúng ảnh xám 96x96 đã đưa vào model. images/*.jpg: ảnh camera của cùng khung hình.');
    put('  best = khung model cho ký hiệu đúng điểm cao nhất, click = lúc bấm, wrong = khung thấy nhầm rõ nhất.');
    put('  Tay có thể đã rời đi ở ảnh click: khi phân tích, ưu tiên best và wrong.');
    return out.join('\r\n') + '\r\n';
  }

  /* ---------- PNG and ZIP (stored, no compression) ---------- */

  const CRC = Uint32Array.from({length: 256}, (_, v) => {
    for (let b = 0; b < 8; b++) v = (v >>> 1) ^ (v & 1 ? 0xedb88320 : 0);
    return v;
  });
  function crc32(bytes) {
    let c = 0xffffffff;
    for (let i = 0; i < bytes.length; i++) c = (c >>> 8) ^ CRC[(c ^ bytes[i]) & 255];
    return (c ^ 0xffffffff) >>> 0;
  }

  // 8-bit grayscale PNG, pixel for pixel the model input
  function png(gray) {
    const parts = [Uint8Array.of(0x89, 0x50, 0x4e, 0x47, 13, 10, 26, 10)];
    const chunk = (type, data) => {
      const b = new Uint8Array(12 + data.length), v = new DataView(b.buffer);
      v.setUint32(0, data.length);
      for (let i = 0; i < 4; i++) b[4 + i] = type.charCodeAt(i);
      b.set(data, 8);
      v.setUint32(8 + data.length, crc32(b.subarray(4, 8 + data.length)));
      parts.push(b);
    };
    const head = new Uint8Array(13), hv = new DataView(head.buffer);
    hv.setUint32(0, IMG);
    hv.setUint32(4, IMG);
    head[8] = 8;   // bits per pixel, grayscale

    const n = IMG * (IMG + 1), z = new Uint8Array(n + 11), zv = new DataView(z.buffer);
    z.set([0x78, 0x01, 0x01]);   // zlib header, one stored block
    zv.setUint16(3, n, true);
    zv.setUint16(5, ~n & 0xffff, true);
    for (let y = 0; y < IMG; y++) z.set(gray.subarray(y * IMG, (y + 1) * IMG), 7 + y * (IMG + 1) + 1);
    let a = 1, b = 0;
    for (let i = 7; i < 7 + n; i++) { a = (a + z[i]) % 65521; b = (b + a) % 65521; }
    zv.setUint32(7 + n, b * 65536 + a);

    chunk('IHDR', head);
    chunk('IDAT', z);
    chunk('IEND', new Uint8Array(0));
    return join(parts);
  }
  function join(parts) {
    const out = new Uint8Array(parts.reduce((n, p) => n + p.length, 0));
    let o = 0;
    for (const p of parts) { out.set(p, o); o += p.length; }
    return out;
  }

  function zip(files, when) {
    if (files.length > ZIP_MAX_ENTRIES)
      throw new Error('ZIP chỉ chứa tối đa ' + ZIP_MAX_ENTRIES + ' mục.');
    const body = [], dir = [], enc = new TextEncoder();
    let archiveSize = 22;
    const entries = files.map(([path, data]) => {
      const bytes = enc.encode(path);
      if (bytes.length > 0xffff) throw new Error('Tên tệp trong ZIP quá dài.');
      if (data.length > ZIP_MAX_BYTES) throw new Error('Một tệp vượt giới hạn 4 GiB của ZIP.');
      archiveSize += 76 + 2 * bytes.length + data.length;
      if (archiveSize > ZIP_MAX_BYTES) throw new Error('Phiên đánh giá vượt giới hạn 4 GiB của ZIP.');
      return [bytes, data];
    });
    const time = when.getHours() << 11 | when.getMinutes() << 5 | when.getSeconds() >> 1;
    const date = when.getFullYear() - 1980 << 9 | when.getMonth() + 1 << 5 | when.getDate();
    let off = 0, dirSize = 0;
    for (const [p, data] of entries) {
      const h = new DataView(new ArrayBuffer(46));
      h.setUint32(0, 0x02014b50, true);
      h.setUint16(4, 20, true);
      h.setUint16(6, 20, true);
      h.setUint16(8, 0x0800, true);   // EFS: filenames are UTF-8
      h.setUint16(12, time, true);
      h.setUint16(14, date, true);
      h.setUint32(16, crc32(data), true);
      h.setUint32(20, data.length, true);
      h.setUint32(24, data.length, true);
      h.setUint16(28, p.length, true);
      h.setUint32(42, off, true);
      const l = new Uint8Array(30);   // the local header repeats bytes 6..31 of the central one
      l.set([0x50, 0x4b, 3, 4]);
      l.set(new Uint8Array(h.buffer, 6, 26), 4);
      body.push(l, p, data);
      dir.push(new Uint8Array(h.buffer), p);
      off += 30 + p.length + data.length;
      dirSize += 46 + p.length;
    }
    const end = new DataView(new ArrayBuffer(22));
    end.setUint32(0, 0x06054b50, true);
    end.setUint16(8, files.length, true);
    end.setUint16(10, files.length, true);
    end.setUint32(12, dirSize, true);
    end.setUint32(16, off, true);
    return new Blob([...body, ...dir, end.buffer], {type: 'application/zip'});
  }

  function exportZip() {
    if (busy || !log.length) return;
    try {
      downloadZip();
    } catch (e) {
      say('Chưa xuất: ' + e.message + ' Các đánh giá vẫn được giữ.');
    }
  }

  function clearDownload() {
    const a = $('edl');
    if (a.hidden) return;
    URL.revokeObjectURL(a.href);
    a.removeAttribute('href');
    a.hidden = true;
  }

  function meanRawTop1(e) {
    const {labels} = e.meta, win = e.frames;
    let best = labels[0], bestSum = -1;
    for (let k = 0; k < labels.length; k++) {
      let sum = 0;
      for (const f of win) sum += f.raw[k];
      if (sum > bestSum) { bestSum = sum; best = labels[k]; }
    }
    return best;
  }

  function classifyFail(e) {
    if (e.expected === NONE) return {code: 'NONE_FP', tag: 'NHẬN NHẦM NỀN', css: 'b-none'};
    const rawTop1 = meanRawTop1(e);
    if (e.recognized === e.expected && e.accepted !== e.expected)
      return {code: 'GATE', tag: 'KẸT BỘ LỌC', css: 'b-gate'};
    if (rawTop1 === e.expected && e.recognized !== e.expected)
      return {code: 'MODE', tag: 'LỌC CHẾ ĐỘ', css: 'b-mode'};
    if (rawTop1 === e.expected)
      return {code: 'GATE', tag: 'KẸT BỘ LỌC', css: 'b-gate'};
    return {code: 'MODEL', tag: 'MODEL SAI', css: 'b-model'};
  }

  const esc = s => String(s).replace(/[&<>"']/g, c => ({'&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;'}[c]));

  function htmlReport(tester, when, boots, records) {
    const L = [...new Set(Object.values(boots).flatMap(meta => meta.labels))];
    const total = log.length, right = log.filter(e => e.ok).length, failCount = total - right;
    const pctStr = (a, b) => (b ? (a * 100 / b).toFixed(1) + '%' : '-');
    const buckets = {MODEL: 0, GATE: 0, MODE: 0, NONE_FP: 0};
    const fails = [];
    records.forEach((rec, i) => {
      const e = log[i];
      if (!e.ok) {
        const cls = classifyFail(e);
        buckets[cls.code]++;
        fails.push({id: i + 1, e, rec, cls});
      }
    });
    let advice = 'Tất cả lần thử đều đạt!';
    if (failCount > 0) {
      const topBucket = Object.entries(buckets).sort((a, b) => b[1] - a[1])[0][0];
      if (topBucket === 'MODEL') advice = 'Đa số lỗi là MODEL SAI (nhầm ngay từ điểm raw) → ưu tiên lọc ảnh sai sang bo_sung_*.zip để train bù.';
      else if (topBucket === 'GATE') advice = 'Đa số lỗi là KẸT BỘ LỌC (raw đã đúng nhưng không qua ngưỡng 55%/12%/800ms) → kiểm tra tư thế giữ ổn định hoặc nới nhẹ ngưỡng sign_filter.';
      else if (topBucket === 'MODE') advice = 'Đa số lỗi do LỌC CHẾ ĐỘ (raw đúng nhưng bị gộp/loại theo chế độ) → kiểm tra chế độ đang bật và cặp D/1, W/6, O/0, F/9, 2/V/U/R/K.';
      else advice = 'Đa số lỗi là NHẬN NHẦM NỀN (không có tay nhưng model vẫn đoán) → kiểm tra nền sau khung vàng và tăng mẫu NONE.';
    }
    const perLabel = [];
    for (const l of L) {
      const es = log.filter(e => e.expected === l);
      if (!es.length) continue;
      const good = es.filter(e => e.ok).length, conf = {};
      for (const e of es) if (!e.ok) {
        const k = e.recognized === l && e.accepted !== l ? l + ' (chưa chấp nhận)' : e.recognized;
        conf[k] = (conf[k] || 0) + 1;
      }
      perLabel.push({
        l, good, bad: es.length - good, rate: good / es.length,
        conf: Object.keys(conf).sort((a, b) => conf[b] - conf[a]).map(k => k + ' ×' + conf[k]).join(', '),
      });
    }
    perLabel.sort((a, b) => a.rate - b.rate || b.bad - a.bad);
    const rows = perLabel.map(r =>
      '<tr><td><b>' + esc(name(r.l)) + '</b></td><td>' + r.good + '</td><td>' + r.bad + '</td><td>' +
      pctStr(r.good, r.good + r.bad) + '</td><td>' + esc(r.conf || '-') + '</td></tr>'
    ).join('');
    const cards = fails.map(({id, e, rec, cls}) => {
      const imgs = rec.images.map(im =>
        '<figure><img class="m" src="' + esc(im.model_png) + '" alt="model 96x96">' +
        (im.camera_jpg ? '<img class="c" src="' + esc(im.camera_jpg) + '" alt="camera">' : '') +
        '<figcaption>' + esc(im.roles.join('+') + ' (sq ' + im.seq + ')') + '</figcaption></figure>'
      ).join('');
      return '<div class="card"><div class="ch"><span class="badge ' + cls.css + '">' + esc(cls.tag) + '</span>' +
        '<b>#' + id + ' ' + esc(name(e.expected)) + ' → ' + esc(outcome(e)) + '</b>' +
        '<span class="meta">' + esc(e.mode + ' · ' + e.tester) + '</span></div>' +
        '<div class="diag">' + esc(diagnose(e)) + '</div><div class="figs">' + imgs + '</div></div>';
    }).join('') || '<p class="ok">Không có ca sai nào.</p>';
    const bootLines = Object.values(boots).map(m =>
      'Boot ' + esc(m.boot) + ' | FW ' + esc(m.fw) + ' (' + esc(m.built) + ') | Model ' +
      m.model_bytes + ' B, CRC32 ' + esc(m.model_crc32)
    ).join('<br>');
    return '<!doctype html><html lang="vi"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">' +
      '<title>Báo cáo đánh giá — ' + esc(tester) + '</title><style>' +
      'body{font-family:Arial,sans-serif;background:#0f1412;color:#e8efe9;margin:0;padding:18px;line-height:1.4}' +
      'h1,h2{color:#7fd1b0;margin:14px 0 8px}h1{font-size:22px;margin-top:0}h2{font-size:17px}' +
      '.kpis{display:flex;flex-wrap:wrap;gap:10px;margin:12px 0}.kpi{background:#1a2320;padding:10px 14px;border-radius:8px;min-width:110px}' +
      '.kpi b{font-size:20px;display:block}.tip{background:#1d2b24;border-left:4px solid #ffd166;padding:10px 12px;border-radius:6px;margin:10px 0}' +
      'table{border-collapse:collapse;width:100%;max-width:860px;background:#1a2320;border-radius:8px;overflow:hidden}' +
      'th,td{padding:7px 10px;border-bottom:1px solid #26352f;text-align:left;font-size:14px}th{background:#24312c}' +
      '.card{background:#1a2320;border-radius:10px;padding:12px;margin:12px 0}.ch{display:flex;flex-wrap:wrap;gap:8px;align-items:center}' +
      '.meta{color:#9fb3a8;font-size:13px;margin-left:auto}.diag{color:#cbd8d1;font-size:13px;margin:6px 0 8px}' +
      '.badge{font-size:12px;font-weight:bold;padding:3px 8px;border-radius:6px;color:#0f1412}' +
      '.b-model{background:#ff7b72}.b-gate{background:#ffd166}.b-mode{background:#79c0ff}.b-none{background:#d2a8ff}' +
      '.figs{display:flex;flex-wrap:wrap;gap:12px}figure{margin:0;background:#121916;padding:8px;border-radius:8px;text-align:center}' +
      'img.m{width:96px;height:96px;image-rendering:pixelated;border-radius:4px;vertical-align:top;margin-right:6px}' +
      'img.c{height:96px;border-radius:4px;vertical-align:top}figcaption{font-size:12px;color:#9fb3a8;margin-top:4px}' +
      '.sub{color:#9fb3a8;font-size:13px}.ok{color:#7fd1b0}</style></head><body>' +
      '<h1>Báo cáo đánh giá nhận diện ký hiệu tay</h1>' +
      '<div class="sub">Người thử: <b>' + esc(tester) + '</b> · Xuất lúc: ' + esc(when) + '<br>' + bootLines + '</div>' +
      '<div class="kpis">' +
      '<div class="kpi"><span>Tổng thử</span><b>' + total + '</b></div>' +
      '<div class="kpi"><span>Đúng</span><b class="ok">' + right + '</b></div>' +
      '<div class="kpi"><span>Sai</span><b style="color:#ff7b72">' + failCount + '</b></div>' +
      '<div class="kpi"><span>Tỉ lệ đúng</span><b>' + pctStr(right, total) + '</b></div>' +
      '<div class="kpi"><span>Model sai</span><b>' + buckets.MODEL + '</b></div>' +
      '<div class="kpi"><span>Kẹt bộ lọc</span><b>' + buckets.GATE + '</b></div>' +
      '<div class="kpi"><span>Lọc chế độ</span><b>' + buckets.MODE + '</b></div>' +
      '<div class="kpi"><span>Nhầm nền</span><b>' + buckets.NONE_FP + '</b></div></div>' +
      '<div class="tip">' + esc(advice) + '</div>' +
      '<h2>Theo ký hiệu (yếu nhất lên đầu)</h2>' +
      '<table><thead><tr><th>Ký hiệu</th><th>Đúng</th><th>Sai</th><th>Tỉ lệ</th><th>Nhầm thành</th></tr></thead><tbody>' + rows + '</tbody></table>' +
      '<h2>Chi tiết các lần Sai (' + failCount + ')</h2>' + cards + '</body></html>\n';
  }

  function downloadZip() {
    const count = log.reduce((n, e) => n + e.imgs.reduce((m, p) => m + (p.jpg ? 2 : 1), 0), 4);
    if (count > ZIP_MAX_ENTRIES) throw new Error('ZIP chỉ chứa tối đa ' + ZIP_MAX_ENTRIES + ' mục.');
    const now = new Date(), when = stamp(now), enc = new TextEncoder(), pics = [];
    const testers = [...new Set(log.map(e => e.tester))];
    const summaryTester = testers.join(', ');
    const boots = Object.fromEntries(log.map(e => [e.boot, e.meta]));
    const records = log.map((e, i) => {
      const {ok, imgs, meta, ...rest} = e;
      const list = imgs.map(p => {
        const base = 'images/' + pad(i + 1, 3) + '_' + (ok ? 'dung_' : 'sai_') + e.expected +
                     (ok ? '' : '_thanh_' + e.recognized) + '_' + p.role + '_b' + e.boot + '_sq' + p.seq;
        pics.push([base + '.png', p.png]);
        if (p.jpg) pics.push([base + '.jpg', p.jpg]);
        return {role: p.role, roles: p.roles, boot: e.boot, seq: p.seq,
                model_png: base + '.png', camera_jpg: p.jpg ? base + '.jpg' : null};
      });
      return {id: i + 1, verdict: ok ? 'dung' : 'sai', ...rest, images: list};
    });
    const events = records.map(r => JSON.stringify(r));
    const fold = t => t.replace(/Đ/g, 'D').replace(/đ/g, 'd').normalize('NFD').replace(/[^A-Za-z0-9_-]/g, '');
    const who = testers.map(fold).filter(Boolean).join('_') || 'test';
    const file = 'danhgia_' + who + '_' + when.slice(0, 16).replace(/[-:]/g, '').replace('T', '_') + '.zip';
    const blob = zip([
      ['report.html', enc.encode(htmlReport(summaryTester, when, boots, records))],
      ['summary_report.txt', enc.encode('\ufeff' + report(summaryTester, when, boots))],
      ['events.jsonl', enc.encode(events.join('\n') + '\n')],
      ['session.json', enc.encode(JSON.stringify({tester: summaryTester, exported: when, ratings: log.length, modes: MODES, ...info, boots}, null, 1))],
      ...pics,
    ], now);
    const url = URL.createObjectURL(blob);
    clearDownload();
    const a = $('edl');
    a.href = url;
    a.download = file;
    a.hidden = false;
    say('ZIP đã sẵn sàng (' + log.length + ' lần đánh giá, kèm report.html). Chạm Tải ZIP nếu chưa tải được.');
    try { a.click(); } catch (e) { /* the visible link is still available */ }
  }

  /* ---------- start ---------- */

  async function load() {
    if (loading || busy) return;
    loading = true;
    try {
      info = await getJson('/eval');
      const ex = $('ex'), expected = ex.value;
      ex.options.length = 1;
      for (const l of info.labels) ex.add(new Option(name(l), l));
      ex.value = info.labels.includes(expected) ? expected : '';
      mode = -1;
      updateExpectedOptions();
    } catch (e) { /* retry when /state reports a boot with missing metadata */ }
    finally {
      loading = false;
      buttons();
    }
  }

  function canRateLabel(label, modeId) {
    if (label.length !== 1) return true;
    if (/^[0-9]$/.test(label)) return modeId === 0 || (modeId === 1 && label === '5');
    return modeId !== 0;
  }

  // Only the signs that the current mode can recognize can be chosen
  function updateExpectedOptions() {
    if (!S || !info || S.boot !== info.boot || S.mi === mode) return;
    mode = S.mi;
    for (const o of $('ex').options) {
      o.disabled = !canRateLabel(o.value, mode);
      if (o.disabled && $('ex').value === o.value) $('ex').value = '';
    }
    updateProgress();
  }

  evalState = buttons;
  setInterval(() => {
    if (S && S.boot && S.boot !== '00000000' && (!info || S.boot !== info.boot)) load();
    updateExpectedOptions();
  }, 300);

  $('ed').onclick = () => rate(true);
  $('es').onclick = () => rate(false);
  $('eu').onclick = undo;
  $('ez').onclick = exportZip;
  if ($('en')) $('en').onclick = nextLabel;
  $('edl').onclick = e => {
    if (!e.isTrusted || $('edl').hidden) return;
    saved = true;
    unsavedCount = 0;
    say('Đã chọn tải ' + $('edl').download + '.');
  };
  addEventListener('keydown', e => {
    if (!e || e.ctrlKey || e.metaKey || e.altKey) return;
    if (($('mdl') && !$('mdl').hidden) || ($('wifiModal') && !$('wifiModal').hidden) || ($('cfgModal') && !$('cfgModal').hidden)) return;
    if (($('testWrap') && $('testWrap').hidden) || ($('rateBody') && $('rateBody').hidden)) return;
    const t = e.target;
    if (t && (t.isContentEditable || ['INPUT', 'SELECT', 'TEXTAREA'].includes(t.tagName))) return;
    const k = (e.key || '').toLowerCase();
    if (k === 'd' && !$('ed').disabled) { e.preventDefault(); rate(true); }
    else if (k === 's' && !$('es').disabled) { e.preventDefault(); rate(false); }
    else if (k === 'n' && $('en') && !$('en').disabled) { e.preventDefault(); nextLabel(); }
    else if (k === 'z' && !$('eu').disabled) { e.preventDefault(); undo(); }
  });
  try {
    $('ew').value = localStorage.getItem(TESTER_KEY) || DEFAULT_TESTER;
  } catch (e) { /* storage can be blocked */ }
  $('ew').oninput = () => {
    try {
      localStorage.setItem(TESTER_KEY, $('ew').value.trim() || DEFAULT_TESTER);
    } catch (e) { /* the inline value still works */ }
  };
  addEventListener('beforeunload', e => { if (!saved) { e.preventDefault(); e.returnValue = ''; } });
  load();
})();
