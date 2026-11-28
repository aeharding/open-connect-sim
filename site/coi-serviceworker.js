// SPDX-License-Identifier: AGPL-3.0-or-later
// Subpath-scoped COOP/COEP Service Worker enabling SharedArrayBuffer on static
// hosts (such as GitHub Pages) that cannot emit custom response headers.
self.addEventListener('install', () => self.skipWaiting());
self.addEventListener('activate', (event) => event.waitUntil(self.clients.claim()));

self.addEventListener('fetch', (event) => {
  const req = event.request;
  if (req.cache === 'only-if-cached' && req.mode !== 'same-origin') {
    return;
  }
  event.respondWith(
    fetch(req)
      .then((res) => {
        if (!res || res.status === 0 || res.type === 'opaque') {
          return res;
        }
        const headers = new Headers(res.headers);
        headers.set('Cross-Origin-Embedder-Policy', 'require-corp');
        headers.set('Cross-Origin-Opener-Policy', 'same-origin');
        headers.set('Cross-Origin-Resource-Policy', 'same-origin');
        return new Response(res.body, {
          status: res.status,
          statusText: res.statusText,
          headers,
        });
      })
      .catch(() => fetch(req))
  );
});
