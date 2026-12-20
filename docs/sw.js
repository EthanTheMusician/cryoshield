// The old CryoShield app installed a service worker at this address.
// This replacement removes it, so visitors always get the current website.
self.addEventListener("install", () => self.skipWaiting());
self.addEventListener("activate", e => e.waitUntil(
  caches.keys().then(keys => Promise.all(keys.map(k => caches.delete(k))))
    .then(() => self.registration.unregister())
    .then(() => self.clients.matchAll())
    .then(list => list.forEach(c => c.navigate(c.url)))
));
