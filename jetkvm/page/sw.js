// Service worker of the JetKVM Mini web page.
//
// 1. Cross-origin isolation: QEMU needs SharedArrayBuffer (threads), which a
//    page only gets with the COOP/COEP headers. Every response it passes on
//    gets them, so the page works from any static server (run.sh's
//    server also sends them).
// 2. The device's web UI: the page shows it in a frame; every request of
//    that frame (and its navigation, under ./dev/) goes to the page, which
//    sends it to the emulated device over its TCP/IP stack (netstack.js).
//    HTML documents get a script that routes WebSocket and WebRTC there too.

self.addEventListener('install', () => self.skipWaiting());
self.addEventListener('activate', (e) => e.waitUntil(self.clients.claim()));

const scope = new URL(self.registration.scope);
const devPrefix = scope.pathname + 'dev/';

function isolate(r, extra = {}) {
  const h = new Headers(r.headers);
  h.set('Cross-Origin-Opener-Policy', 'same-origin');
  h.set('Cross-Origin-Embedder-Policy', 'require-corp');
  h.set('Cross-Origin-Resource-Policy', 'same-origin');
  for (const [k, v] of Object.entries(extra)) h.set(k, v);
  return new Response(r.body, { status: r.status, statusText: r.statusText, headers: h });
}

self.addEventListener('fetch', (e) => {
  const url = new URL(e.request.url);
  if (url.origin !== self.location.origin) return;
  e.respondWith(handle(e, url));
});

async function forDevice(e, url) {
  if (e.request.mode === 'navigate')
    return e.request.destination === 'iframe' || url.pathname.startsWith(devPrefix);
  if (!e.clientId) return false;
  const c = await self.clients.get(e.clientId);
  return !!c && c.frameType === 'nested';
}

async function handle(e, url) {
  if (!(await forDevice(e, url))) {
    const r = await fetch(e.request);
    return r.type === 'opaque' ? r : isolate(r);
  }
  let path = url.pathname;
  if (path.startsWith(devPrefix)) path = '/' + path.slice(devPrefix.length);
  path += url.search;
  const page = (await self.clients.matchAll({ type: 'window' }))
    .find((c) => c.frameType === 'top-level');
  if (!page) return new Response('JetKVM page not open', { status: 503 });
  const req = e.request;
  const body = ['GET', 'HEAD'].includes(req.method) ? null : new Uint8Array(await req.arrayBuffer());
  const ch = new MessageChannel();
  const res = await new Promise((resolve) => {
    ch.port1.onmessage = (m) => resolve(m.data);
    page.postMessage({ type: 'jetkvm-fetch', method: req.method, path,
                       headers: [...req.headers], body }, [ch.port2]);
    setTimeout(() => resolve({ status: 504, statusText: 'device timeout', headers: [], body: null }), 60000);
  });
  const headers = new Headers();
  for (const [k, v] of res.headers || []) {
    if (/^(x-frame-options|content-security-policy|content-encoding)$/i.test(k)) continue;
    try { headers.append(k, v); } catch { /* invalid header from the device */ }
  }
  let b = res.body;
  if (b && /text\/html/i.test(headers.get('content-type') || '')) {
    // the page's shim first, before the UI's own scripts
    const html = new TextDecoder().decode(b);
    const tag = '<script>parent.JetKVM.installShim(window)</script>';
    b = new TextEncoder().encode(/<head[^>]*>/i.test(html) ? html.replace(/<head[^>]*>/i, (m) => m + tag) : tag + html);
  }
  const nullBody = [101, 204, 205, 304].includes(res.status);
  return isolate(new Response(nullBody ? null : b, { status: res.status, statusText: res.statusText || '', headers }));
}
