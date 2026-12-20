// CryoShield service worker.
// Two jobs: (1) lets Android Chrome show alert notifications, (2) keeps a copy of the
// app so it still opens with no internet (Bluetooth doesn't need internet).
const CACHE = "cryoshield-v1";
const FILES = ["./", "index.html", "manifest.json", "icon.svg"];

self.addEventListener("install", e => {
  e.waitUntil(caches.open(CACHE).then(c => c.addAll(FILES)));
  self.skipWaiting();
});
self.addEventListener("activate", e => e.waitUntil(self.clients.claim()));

// Try the network first (so updates show up), fall back to the saved copy offline.
self.addEventListener("fetch", e => {
  if (e.request.method !== "GET") return;
  e.respondWith(
    fetch(e.request)
      .then(r => { const copy = r.clone(); caches.open(CACHE).then(c => c.put(e.request, copy)); return r; })
      .catch(() => caches.match(e.request))
  );
});

// Tapping an alert opens the app.
self.addEventListener("notificationclick", e => {
  e.notification.close();
  e.waitUntil(self.clients.matchAll({type: "window"}).then(list =>
    list.length ? list[0].focus() : self.clients.openWindow("./")));
});
