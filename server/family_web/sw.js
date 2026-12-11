// The family page's service worker: notifications only (no fetch handler: nothing is cached or intercepted).
"use strict";
self.addEventListener("push", (e) => {
  let m = {};
  try { m = e.data ? e.data.json() : {}; } catch (err) { m = {}; }
  // always a notification (a push that shows nothing loses the subscription on iOS)
  e.waitUntil(self.registration.showNotification(m.title || "🦄 Unicorn",
    { body: m.body || "", tag: m.tag || "unicorn", renotify: true, icon: "/icon.svg", badge: "/icon.svg" }));
});
self.addEventListener("notificationclick", (e) => {
  e.notification.close();
  e.waitUntil(clients.matchAll({ type: "window", includeUncontrolled: true }).then((ws) => {
    for (const w of ws) if ("focus" in w) return w.focus();
    return clients.openWindow("/");
  }));
});
