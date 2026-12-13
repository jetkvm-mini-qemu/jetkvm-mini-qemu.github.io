// Firmware for the emulated device: official releases, downloaded from
// JetKVM's update server (it sends CORS headers, GitHub's downloads do not),
// or an image of your own, kept in the browser (IndexedDB).
//
// The page's URL says which: ?fw=latest (the default), ?fw=0.5.24, or
// ?fw=upload; ?board=ethernet|wifi says which board.

const RELEASES_API = 'https://api.github.com/repos/jetkvm/mini/releases?per_page=100';
export const RELEASES_PAGE = 'https://github.com/jetkvm/mini/releases';
const FLASH_SIZE = 16 * 1024 * 1024;
const sku = (board) => (board === 'wifi' ? 'jetkvm-mini-wireless' : 'jetkvm-mini-ethernet');
const imageUrl = (version, board) => `https://update.jetkvm.com/mini/${version}/skus/${sku(board)}/jetkvm-mini-full.bin`;

// releases, newest first: [{ version, date }]; dev builds are left out.
// The list is kept for 10 minutes (GitHub allows 60 requests an hour per
// address). If GitHub does not answer: the last copy, or else the release
// that was the latest when this page was written.
const FALLBACK_RELEASES = [{ version: '0.5.25', date: '2026-12-10' }];
export async function releases() {
  const cached = JSON.parse(localStorage.jetkvmReleases || 'null');
  if (cached && Date.now() - cached.at < 10 * 60e3) return cached.list;
  try {
    const r = await fetch(RELEASES_API, { headers: { Accept: 'application/vnd.github+json' } });
    if (!r.ok) throw new Error(`GitHub: HTTP ${r.status}`);
    const list = (await r.json())
      .filter((x) => !x.draft && !x.prerelease && !/-dev/.test(x.tag_name))
      .map((x) => ({ version: x.tag_name.replace(/^release\//, ''), date: (x.published_at || '').slice(0, 10) }));
    localStorage.jetkvmReleases = JSON.stringify({ at: Date.now(), list });
    return list;
  } catch {
    return cached?.list?.length ? cached.list : FALLBACK_RELEASES;
  }
}

// --- your own image ---
function idb() {
  return new Promise((res, rej) => {
    const r = indexedDB.open('jetkvm', 1);
    r.onupgradeneeded = () => r.result.createObjectStore('firmware');
    r.onsuccess = () => res(r.result);
    r.onerror = () => rej(r.error);
  });
}
async function idbDo(mode, f) {
  const db = await idb();
  return new Promise((res, rej) => {
    const t = db.transaction('firmware', mode), req = f(t.objectStore('firmware'));
    t.oncomplete = () => res(req.result);
    t.onerror = () => rej(t.error);
  });
}
export const storedUpload = () => idbDo('readonly', (s) => s.get('upload'));
const has = (data, text) => {
  const t = new TextEncoder().encode(text);
  outer: for (let i = 0; i + t.length <= data.length; i++) {
    if (data[i] !== t[0]) continue;
    for (let j = 1; j < t.length; j++) if (data[i + j] !== t[j]) continue outer;
    return true;
  }
  return false;
};
// check and keep an image file; returns { name, board } (board from the image)
export async function storeUpload(file) {
  const data = new Uint8Array(await file.arrayBuffer());
  if (data.length > FLASH_SIZE) throw new Error(`${file.name} is larger than the 16 MiB flash`);
  if (data[0x2000] !== 0xe9)
    throw new Error(`${file.name} is not a full flash image (no bootloader at 0x2000): use jetkvm-mini-*-full-*.bin`);
  const board = has(data, 'jetkvm-mini-wireless') ? 'wifi' : has(data, 'jetkvm-mini-ethernet') ? 'ethernet' : null;
  const rec = { name: file.name, board, size: data.length, data };
  await idbDo('readwrite', (s) => s.put(rec, 'upload'));
  return rec;
}

// the 16 MiB flash for `fw` ('latest', a version, or 'upload'):
// { label, data }. Downloads are cached (Cache Storage).
export async function loadFirmware(fw, board, progress) {
  if (fw === 'upload') {
    const rec = await storedUpload();
    if (!rec) throw new Error('no firmware of your own is stored in this browser: choose one with the Firmware button');
    return { label: rec.name, data: pad(rec.data) };
  }
  let version = fw;
  if (!fw || fw === 'latest') {
    progress('finding the latest firmware...');
    const list = await releases();
    if (!list.length) throw new Error('no firmware release found on GitHub');
    version = list[0].version;
  }
  if (!/^[0-9][0-9A-Za-z.+-]*$/.test(version)) throw new Error(`bad firmware version: ${version}`);
  const url = imageUrl(version, board);
  const cache = await caches.open('jetkvm-firmware');
  let r = await cache.match(url);
  if (!r) {
    const net = await fetch(url);
    if (!net.ok) throw new Error(`firmware ${version}: HTTP ${net.status} from ${new URL(url).host}`);
    const total = +net.headers.get('content-length') || 0, chunks = [];
    let got = 0;
    for (const reader = net.body.getReader(); ;) {
      const { done, value } = await reader.read();
      if (done) break;
      chunks.push(value); got += value.length;
      progress(`downloading firmware ${version}` + (total ? ` ${Math.round(got / total * 100)}%` : '...'));
    }
    const blob = new Blob(chunks);
    await cache.put(url, new Response(blob, { headers: { 'Content-Type': 'application/octet-stream' } }));
    r = new Response(blob);
  }
  return { label: version, data: pad(new Uint8Array(await r.arrayBuffer())) };
}
function pad(d) {
  const f = new Uint8Array(FLASH_SIZE).fill(0xff);
  f.set(d.subarray(0, FLASH_SIZE));
  return f;
}

// --- the firmware page (a dialog over the emulator) ---
export async function openFirmwarePage(current) {
  const el = document.querySelector('#fwpage');
  const esc = (t) => String(t).replace(/[&<>"]/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c]));
  // the board running, or Ethernet when none is (the start screen)
  let board = current.board === 'wifi' ? 'wifi' : 'ethernet', sel = current.fw || 'latest', list = null, error = null, upload = await storedUpload().catch(() => null);
  const render = () => {
    let h = `<div class="fw-box"><div class="fw-head"><h2>Firmware</h2><button class="fw-x" data-a="close" title="close">&times;</button></div>`;
    h += '<div class="fw-body"><div class="fw-main">';
    h += `<div class="fw-board">Board: <label><input type="radio" name="b" value="ethernet" autocomplete="off"${board === 'ethernet' ? ' checked' : ''}> JetKVM Mini (Ethernet)</label>`;
    h += `<label><input type="radio" name="b" value="wifi" autocomplete="off"${board === 'wifi' ? ' checked' : ''}> JetKVM Mini W (Wi-Fi)</label></div>`;
    h += '<div class="fw-list">';
    // each release links to the image file it is downloaded from
    const link = (version) => `<a class="fw-file" href="${esc(imageUrl(version, board))}" target="_blank" rel="noopener" title="the ${board === 'wifi' ? 'wireless' : 'ethernet'} image file this runs">jetkvm-mini-full.bin &#8599;</a>`;
    const item = (v, title, sub, file) => `<label class="fw-item${sel === v ? ' sel' : ''}"><input type="radio" name="v" value="${esc(v)}" autocomplete="off"${sel === v ? ' checked' : ''}><b>${title}</b><span>${sub}</span>${file ? link(file) : ''}</label>`;
    h += item('latest', 'Latest', list ? (list[0] ? `currently ${esc(list[0].version)}` : '') : 'finding...', list?.[0]?.version);
    for (const r of list || []) h += item(r.version, esc(r.version), esc(r.date), r.version);
    if (upload) h += item('upload', 'Your own: ' + esc(upload.name), `${(upload.size / 1048576).toFixed(1)} MiB` + (upload.board ? `, ${upload.board === 'wifi' ? 'Wi-Fi' : 'Ethernet'} image` : ''));
    h += '</div>';
    if (error) h += `<div class="fw-err">${esc(error)}</div>`;
    h += '<div class="fw-actions"><label class="fw-btn sec">Upload your own...<input type="file" accept=".bin" hidden></label>';
    h += '<button class="fw-btn" data-a="run">Run</button></div></div>';
    h += '<aside class="fw-side"><p>Official releases come from JetKVM\'s update server, unmodified; the emulator runs the full flash image (bootloader, partition table, app).</p>';
    h += `<p>Your own image: a full flash image (<code>jetkvm-mini-ethernet-full-*.bin</code> or <code>-wireless-</code>), as attached to the <a href="${RELEASES_PAGE}" target="_blank" rel="noopener">GitHub releases</a>. It stays in this browser.</p>`;
    h += `<p><a href="${RELEASES_PAGE}" target="_blank" rel="noopener">JetKVM Mini releases on GitHub &#8599;</a></p></aside></div></div>`;
    el.innerHTML = h;
    for (const r of el.querySelectorAll('input[name=b]')) r.onchange = () => { board = r.value; render(); };
    for (const r of el.querySelectorAll('input[name=v]')) r.onchange = () => {
      sel = r.value;
      if (sel === 'upload' && upload?.board) board = upload.board;
      render();
    };
    el.querySelector('input[type=file]').onchange = async (e) => {
      const f = e.target.files[0];
      if (!f) return;
      try { upload = await storeUpload(f); sel = 'upload'; if (upload.board) board = upload.board; error = null; } catch (x) { error = x.message; }
      render();
    };
    el.querySelector('[data-a=close]').onclick = () => { el.hidden = true; };
    el.querySelector('[data-a=run]').onclick = () => {
      const p = new URLSearchParams(location.search);
      p.set('board', board);
      if (sel === 'latest') p.delete('fw'); else p.set('fw', sel);
      location.search = p.toString();
    };
  };
  el.hidden = false;
  el.onclick = (e) => { if (e.target === el) el.hidden = true; };
  render();
  try { list = await releases(); } catch (x) { list = []; error = 'cannot list the releases: ' + x.message; }
  if (!el.hidden) render();
}
