/* Minimal service worker: network-first, offline shell cache.
 * The camera stream itself is never cached (live only). */
const CACHE = "vtech-shell-v1";
const SHELL = ["./", "./index.html", "./manifest.webmanifest",
               "./icons/icon-192.png", "./icons/icon-512.png"];

self.addEventListener("install", (e) => {
  e.waitUntil(caches.open(CACHE).then((c) => c.addAll(SHELL)));
  self.skipWaiting();
});

self.addEventListener("activate", (e) => {
  e.waitUntil(
    caches.keys().then((keys) =>
      Promise.all(keys.filter((k) => k !== CACHE).map((k) => caches.delete(k)))
    ).then(() => self.clients.claim())
  );
});

self.addEventListener("fetch", (e) => {
  const url = new URL(e.request.url);
  // Never touch live streams, relays or APIs.
  if (url.port === "8081" || url.port === "1984" || url.port === "8091" ||
      url.pathname.endsWith(".m3u8") || e.request.method !== "GET") {
    return;
  }
  e.respondWith(
    fetch(e.request).then(
      (resp) => {
        if (resp.ok && url.origin === self.location.origin) {
          const copy = resp.clone();
          caches.open(CACHE).then((c) => c.put(e.request, copy));
        }
        return resp;
      },
      () => caches.match(e.request, { ignoreSearch: true })
    )
  );
});