// The family page: pair once, then voice / hearts / photo for the toy. No libraries, no inline script (CSP).
"use strict";
const $ = (id) => document.getElementById(id);
const el = (tag, props) => Object.assign(document.createElement(tag), props);
const W = 368, H = 448, REC_MAX_MS = 30000;

function flash(text) {
  const f = $("flash");
  f.textContent = text;
  f.classList.add("show");
  clearTimeout(flash.t);
  flash.t = setTimeout(() => f.classList.remove("show"), 2600);
}

async function call(method, path, body, type) {
  let r;
  try {
    r = await fetch(path, { method, body, credentials: "same-origin",
                            headers: type ? { "Content-Type": type } : {} });
  } catch (e) {
    throw new Error("Bağlantı yok. Biraz sonra tekrar deneyin.");
  }
  if (r.status === 401 && path !== "/api/pair") { show(false); throw new Error("Önce eşleştirin."); }
  if (r.status === 429) throw new Error("Çok hızlı! Biraz bekleyin.");
  if (r.status === 502 || r.status === 503 || r.status === 530) throw new Error("Ev bilgisayarı şu an kapalı.");
  const j = await r.json().catch(() => ({}));
  if (!r.ok) throw new Error(j.error === "code" ? "Kod yanlış ya da süresi geçmiş."
                           : r.status === 400 && j.error ? "Geçersiz: " + j.error : "Olmadı (" + r.status + ").");
  return j;
}
const post = (path, obj) => call("POST", path, JSON.stringify(obj), "application/json");

function show(paired) {
  $("pair").hidden = paired;
  $("app").hidden = !paired;
  $("gear").hidden = !paired;
  $("settings").hidden = true;
  if (!paired) { drawVoices([]); drawPhotos([]); }   // nothing of the family's stays on a phone taken off
}

function ago(t) {
  if (!t) return "hiç";
  const m = Math.round((Date.now() / 1000 - t) / 60);
  return m < 1 ? "az önce" : m < 60 ? m + " dk önce" : m < 1440 ? Math.round(m / 60) + " saat önce"
                                                              : Math.round(m / 1440) + " gün önce";
}

async function refresh() {
  let s;
  try { s = await call("GET", "/api/state"); } catch (e) { return; }
  show(true);
  $("me").textContent = s.label;
  $("msg").textContent = s.message === "dinlendi" ? "Son mesaj dinlendi ✓"
                       : s.message === "bekliyor" ? "Son mesaj dinlenmeyi bekliyor…" : "";
  $("hearts").textContent = s.hearts ? s.hearts + " kalp açılmayı bekliyor"
                          : s.hearts_opened ? "Kalpler açıldı ✓ (" + ago(s.hearts_opened) + ")" : "";
  $("photostate").textContent = (s.photo === "görüldü" ? "Son fotoğraf görüldü ✓"
                              : s.photo === "bekliyor" ? "Son fotoğraf görülmeyi bekliyor…" : "") +
                              (s.photo_hearts ? " · " + s.photo_hearts + " kalp ❤️" : "");
  drawVoices(s.messages || []);
  drawPhotos(s.photos || []);
  pushKey = s.push_key;
  notifyState();
  const t = s.toy || {};
  $("toy").textContent = "Oyuncak en son " + ago(t.last_seen) + " göründü" +
    (t.plugged === false ? " · pilde: ekranı açılınca alır" : t.plugged ? " · şarjda" : "");
}

// -- what the toy keeps: the last voices and photos, everyone's. A file is fetched once (as a blob: the page is
// no-store, and iOS only plays what is already there when the button is tapped); a poll changes the texts only.
const files = {};                            // "voice/12" -> its blob URL ("" while on its way)
function keepFiles(kind, ids) {
  for (const k of Object.keys(files)) if (k.startsWith(kind + "/") && !ids.includes(Number(k.split("/")[1]))) {
    if (files[k]) URL.revokeObjectURL(files[k]);
    delete files[k];
  }
}
async function load(kind, id, node, ready) {
  const k = kind + "/" + id;
  if (k in files) return;
  files[k] = "";
  try {
    const r = await fetch("/api/" + kind + "?id=" + id, { credentials: "same-origin" });
    if (!r.ok) throw new Error();
    const url = URL.createObjectURL(await r.blob());
    if (!(k in files) || !node.isConnected) { URL.revokeObjectURL(url); return; }
    files[k] = url;
    ready(url);
  } catch (e) { delete files[k]; }           // the Mac asleep: the next poll tries again
}
function nodesFor(box, items, make) {        // the same ids: the same nodes, so a playing voice plays on
  const ids = items.map((x) => x.id).join();
  if (box.dataset.ids !== ids) {
    const old = Object.fromEntries([...box.children].map((n) => [n.dataset.id, n]));
    box.replaceChildren(...items.map((x) => {
      const n = old[x.id] || make(x);
      n.dataset.id = x.id;
      return n;
    }));
    box.dataset.ids = ids;
  }
  return [...box.children];
}
const player = new Audio();
let playing = null;
function stopVoice() {
  player.pause();
  if (playing) playing.textContent = "▶";
  playing = null;
}
player.addEventListener("ended", stopVoice);
function drawVoices(list) {
  keepFiles("voice", list.map((m) => m.id));
  const rows = nodesFor($("voices"), list, (m) => {
    const row = el("div", { className: "row" });
    const b = el("button", { type: "button", className: "soft play", textContent: "▶", disabled: true });
    b.setAttribute("aria-label", "Dinle");
    b.addEventListener("click", () => {
      const mine = playing === b;
      stopVoice();
      if (mine) return;
      player.src = files["voice/" + m.id];
      playing = b;
      b.textContent = "■";
      player.play().catch(() => { if (playing === b) { stopVoice(); flash("Ses çalınamadı."); } });
    });
    row.append(b, el("span", { className: "grow" }));
    return row;
  });
  if (playing && !playing.isConnected) stopVoice();
  list.forEach((m, i) => {
    rows[i].lastChild.textContent = [m.by || "Sesli mesaj", ago(m.at), m.heard ? "dinlendi ✓" : "bekliyor"].join(" · ");
    load("voice", m.id, rows[i], () => { rows[i].firstChild.disabled = false; });
  });
}
let photos = [], open = 0;
const caption = (p) => [p.by, ago(p.at), p.seen ? "görüldü ✓" : "bekliyor", p.hearts && p.hearts + " kalp ❤️"].filter(Boolean).join(" · ");
function drawPhotos(list) {
  photos = list;
  keepFiles("photo", list.map((p) => p.id));
  const boxes = nodesFor($("gallery"), list, (p) => {
    const b = el("button", { type: "button", className: "photo", disabled: true });
    b.append(el("img", { alt: "", hidden: true }));
    b.addEventListener("click", () => {
      open = p.id;
      $("big").src = files["photo/" + p.id];
      $("bigtext").textContent = caption(photos.find((x) => x.id === p.id));
      $("viewer").showModal();
    });
    return b;
  });
  list.forEach((p, i) => {
    boxes[i].classList.toggle("new", !p.seen);
    boxes[i].setAttribute("aria-label", "Fotoğraf: " + caption(p));
    load("photo", p.id, boxes[i], (url) => {
      boxes[i].firstChild.src = url;
      boxes[i].firstChild.hidden = boxes[i].disabled = false;
    });
  });
  const now = list.find((p) => p.id === open);
  if (now) $("bigtext").textContent = caption(now);
  else if ($("viewer").open) $("viewer").close();
}
$("viewer").addEventListener("close", () => { open = 0; $("big").removeAttribute("src"); });
$("viewer").addEventListener("click", (e) => { if (e.target === $("viewer")) $("viewer").close(); });
$("closeviewer").addEventListener("click", () => $("viewer").close());

// -- notifications: the toy's hearts on your photo (Web Push; the Mac sends, sw.js shows)
let pushKey = null;
const pushable = () => "serviceWorker" in navigator && "PushManager" in window && "Notification" in window;
const ios = /iPhone|iPad|iPod/.test(navigator.userAgent);
function key(b64) {
  const s = atob((b64 + "===".slice((b64.length + 3) % 4)).replace(/-/g, "+").replace(/_/g, "/"));
  return Uint8Array.from(s, (c) => c.charCodeAt(0));
}
async function subscribe() {   // also on every visit once allowed: a rotated subscription reaches the Mac again
  const reg = await navigator.serviceWorker.register("/sw.js");
  await navigator.serviceWorker.ready;
  const sub = await reg.pushManager.subscribe({ userVisibleOnly: true, applicationServerKey: key(pushKey) });
  await post("/api/push", { subscription: sub.toJSON() });
}
function notifyState() {
  const hint = $("notifyhint"), b = $("notify");
  if (!pushKey) { b.hidden = hint.hidden = true; return; }
  if (!pushable()) {
    b.hidden = true;
    hint.hidden = !ios;
    hint.textContent = "Bildirim için: Safari'de Paylaş › Ana Ekrana Ekle, sonra oradan açıp yeniden eşleştirin.";
    return;
  }
  const p = Notification.permission;
  b.hidden = p !== "default";
  hint.hidden = p === "default";
  hint.textContent = p === "granted" ? "Kalp gelince bildirim gelir ✓" : "Bildirimler bu tarayıcıda kapalı (ayarlardan açılabilir).";
  if (p === "granted" && !subscribe.done) { subscribe.done = true; subscribe().catch(() => { subscribe.done = false; }); }
}
$("notify").addEventListener("click", async () => {
  try {
    if (await Notification.requestPermission() !== "granted") return notifyState();
    subscribe.done = true;
    await subscribe();
    flash("Bildirimler açıldı ✓");
  } catch (err) { subscribe.done = false; flash(err.message || "Bildirim açılamadı."); }
  notifyState();
});

// -- pairing
$("pairform").addEventListener("submit", async (e) => {
  e.preventDefault();
  try {
    await post("/api/pair", { code: $("code").value.trim(), label: $("label").value.trim() });
    flash("Eşleşti 🦄");
    refresh();
  } catch (err) { flash(err.message); }
});
$("forget").addEventListener("click", async (e) => {
  e.preventDefault();
  if (!confirm("Bu telefon çıkarılsın mı? Yeniden kod gerekir.")) return;
  try { await post("/api/forget", {}); show(false); } catch (err) { flash(err.message); }
});

// -- voice: tap to start, tap to stop (iOS asks for the microphone on the first tap)
const TYPES = ["audio/webm;codecs=opus", "audio/webm", "audio/mp4", "audio/ogg;codecs=opus", "audio/ogg"];
let rec = null, stopT = 0;
$("rec").textContent = "Kaydetmek için dokun";
$("rec").addEventListener("click", async () => {
  if (rec) return rec.stop();
  stopVoice();
  let stream;
  try { stream = await navigator.mediaDevices.getUserMedia({ audio: true }); }
  catch (e) { return flash("Mikrofon izni gerekiyor."); }
  const type = TYPES.find((t) => window.MediaRecorder && MediaRecorder.isTypeSupported(t));
  if (!type) { stream.getTracks().forEach((t) => t.stop()); return flash("Bu tarayıcı ses kaydedemiyor."); }
  const parts = [];
  rec = new MediaRecorder(stream, { mimeType: type });
  rec.ondataavailable = (e) => e.data.size && parts.push(e.data);
  rec.onstop = async () => {
    clearTimeout(stopT);
    stream.getTracks().forEach((t) => t.stop());
    rec = null;
    $("rec").classList.remove("on");
    $("rec").textContent = "Gönderiliyor…";
    $("rec").disabled = true;
    try {
      await call("POST", "/api/voice", new Blob(parts, { type }), type.split(";")[0]);
      flash("Mesaj gönderildi 💌");
      refresh();
    } catch (err) { flash(err.message); }
    $("rec").disabled = false;
    $("rec").textContent = "Kaydetmek için dokun";
  };
  rec.start();
  $("rec").classList.add("on");
  $("rec").textContent = "Kaydediyor… bitirmek için dokun";
  stopT = setTimeout(() => rec && rec.stop(), REC_MAX_MS);
});

// -- hearts: taps add up, sent together a moment after the last one
let pending = 0, heartT = 0;
$("heart").addEventListener("click", () => {
  pending++;
  $("hearts").textContent = "+" + pending + " ❤️";
  clearTimeout(heartT);
  heartT = setTimeout(sendHearts, 900);
});
async function sendHearts() {
  while (pending > 0) {
    const n = Math.min(pending, 50);
    pending -= n;
    try { await post("/api/heart", { n }); } catch (err) { pending = 0; return flash(err.message); }
  }
  flash("Kalpler gönderildi ❤️");
  refresh();
}

// -- photo: cropped to the toy's screen here, so a few hundred KB go up, not the camera's 5 MB
$("photo").addEventListener("change", async () => {
  const file = $("photo").files[0];
  if (!file) return;
  let img;
  try { img = await createImageBitmap(file, { imageOrientation: "from-image" }); }
  catch (e) { return flash("Bu fotoğraf açılamadı."); }
  const c = $("preview"), g = c.getContext("2d");
  const k = Math.max(W / img.width, H / img.height);
  const w = img.width * k, h = img.height * k;
  g.fillStyle = "#000";
  g.fillRect(0, 0, W, H);
  g.drawImage(img, (W - w) / 2, (H - h) / 2, w, h);
  c.hidden = false;
  $("sendphoto").hidden = false;
});
$("sendphoto").addEventListener("click", async () => {
  const blob = await new Promise((ok) => $("preview").toBlob(ok, "image/jpeg", 0.88));
  $("sendphoto").disabled = true;
  try {
    await call("POST", "/api/photo", blob, "image/jpeg");
    flash("Fotoğraf gönderildi 🖼️");
    $("preview").hidden = $("sendphoto").hidden = true;
    $("photo").value = "";
    refresh();
  } catch (err) { flash(err.message); }
  $("sendphoto").disabled = false;
});

// -- settings: the parent page's Oyuncak and Rutinler (its Günlük and phones stay at home)
const FIELDS = ["lang", "zone", "volume", "brightness", "play_min", "break_min", "kid_bday", "wake_weekday", "wake_weekend", "bedtime"];
const CHECKS = ["calm", "shake", "routines", "holiday"];
function drawWeek(w) {
  const days = w.days, tr = (cells) => { const r = el("tr", {}); r.append(...cells); return r; };
  const th = (text) => el("th", { textContent: text });
  $("week").replaceChildren(tr([th(""), ...days.map((d) => th(d.date.slice(8) + "." + d.date.slice(5, 7)))]),
    ...w.rows.map(([k, label]) => tr([th(label), ...days.map((d) => {
      const a = d.answers[k], td = el("td", { textContent: a ? a[0] : "" });
      if (a) td.append(el("small", { textContent: a[1] }));
      return td;
    })])),
    tr([th("Yıldız"), ...days.map((d) => el("td", { textContent: d.stars === null ? "" : "★" + d.stars }))]));
}
function closeSettings() { $("settings").hidden = true; $("app").hidden = false; $("gear").hidden = false; }
$("back").addEventListener("click", (e) => { e.preventDefault(); closeSettings(); });
$("gear").addEventListener("click", async () => {
  let d;
  try { d = await call("GET", "/api/settings"); } catch (err) { return flash(err.message); }
  const f = $("setform").elements, s = d.settings;
  f.lang.replaceChildren(...d.langs.map((l) => new Option(l.toUpperCase(), l)));
  f.zone.replaceChildren(new Option("Otomatik (internetten)", ""), ...d.zones.map(([z, name]) => new Option(name, z)));
  f.lamp_min.replaceChildren(...d.lamp.map(([m, name]) => new Option(name, m)));
  for (const k of ["bedtime_on", "lamp_min", "her_bday"]) {   // only once the toy has told them (an egg has no birthday)
    f[k].disabled = s[k] === undefined || s[k] === "";
    f[k].closest("label").hidden = f[k].disabled;
  }
  f.bedtime_on.checked = s.bedtime_on; f.lamp_min.value = s.lamp_min; f.her_bday.value = s.her_bday || "";
  for (const k of FIELDS) f[k].value = s[k];
  for (const k of CHECKS) f[k].checked = s[k];
  $("questions").replaceChildren(...d.questions.map(([k, label]) => {
    const row = el("label", { className: "row", textContent: label });
    row.append(el("input", { type: "checkbox", checked: s.questions[k] !== false }));
    row.lastChild.dataset.q = k;
    return row;
  }));
  drawWeek(d.week);
  const t = d.toy, known = (v) => v !== null && v !== undefined;
  $("status").replaceChildren(...[
    ["Son görülme", ago(d.seen)], ["Pil", known(t.battery) && t.battery >= 0 ? "%" + t.battery : "—"],
    ["Şarjda", known(t.plugged) ? (t.plugged ? "evet" : "hayır") : "—"], ["Yazılım sürümü", known(t.fw) ? t.fw : "—"],
    ["“Annemi babamı seviyorum”", known(t.love) ? t.love + " kez" : "—"]].map(([name, v]) => {
    const row = el("div", { className: "row" });
    row.append(el("span", { textContent: name }), el("span", { textContent: v }));
    return row;
  }));
  const rs = s.holiday_ranges.slice();
  while (rs.length < d.hol_max) rs.push(["", ""]);
  $("ranges").replaceChildren(...rs.map(([a, b]) => {
    const row = el("div", { className: "range" });
    row.append(el("input", { type: "date", value: a }), el("input", { type: "date", value: b }));
    return row;
  }));
  $("pending").textContent = d.pending ? "Son değişiklik oyuncağa henüz ulaşmadı; bir sonraki bağlanışında alır."
                                       : "Oyuncak güncel ✓";
  $("customform").hidden = true;
  $("app").hidden = $("gear").hidden = true;
  $("settings").hidden = false;
  call("GET", "/api/routines").then(drawCustoms).catch((err) => flash(err.message));
  call("GET", "/api/wifi").then(drawWifi).catch(() => {});
  scrollTo(0, 0);
});
$("setform").addEventListener("submit", async (e) => {
  e.preventDefault();
  const f = $("setform").elements;
  const ranges = [...$("ranges").children].map((r) => [...r.children].map((i) => i.value)).filter(([a, b]) => a || b);
  if (ranges.some(([a, b]) => !a || !b || a > b)) return flash("Tatil: iki tarih de gerekli, başlangıç bitişten önce.");
  const patch = { holiday_ranges: ranges, questions: Object.fromEntries(
    [...$("questions").querySelectorAll("input")].map((c) => [c.dataset.q, c.checked])) };
  for (const k of FIELDS) patch[k] = ["volume", "brightness", "play_min", "break_min"].includes(k) ? Number(f[k].value) : f[k].value;
  for (const k of CHECKS) patch[k] = f[k].checked;
  if (!f.bedtime_on.disabled) patch.bedtime_on = f.bedtime_on.checked;
  if (!f.lamp_min.disabled) patch.lamp_min = Number(f.lamp_min.value);
  if (!f.her_bday.disabled && f.her_bday.value) patch.her_bday = f.her_bday.value;
  try {
    await post("/api/settings", patch);
    flash("Kaydedildi ✓ Oyuncak bir sonraki bağlanışında alır.");
    closeSettings();
  } catch (err) { flash(err.message); }
});

// The parents' own routines: each saved on its own (her voice is made on the Mac, then the toy fetches it).
const WHEN = { am: "Sabah", pm: "Akşam" }, DAYS = { all: "her gün", school: "okul günleri", free: "hafta sonu ve tatil" };
let customs = { routines: [], max: 8 }, editing = -1;
function drawCustoms(d) {
  customs = d;
  $("customs").replaceChildren(...d.routines.flatMap((r, i) => r ? [(() => {
    const box = el("div", { className: "custom" });
    const when = r.when === "at" ? r.at : WHEN[r.when];
    box.append(el("p", { textContent: "“" + r.text + "”" }),
               el("p", { className: "hint", textContent: when + ", " + DAYS[r.days] + " · " +
                         (r.ready ? "hazır ✓" : d.busy ? "ses hazırlanıyor…" : "ses bekliyor (sonra tekrar denenecek)") }));
    const row = el("div", { className: "range" });
    const edit = el("button", { type: "button", className: "soft", textContent: "Düzenle" });
    const del = el("button", { type: "button", className: "soft", textContent: "Sil" });
    edit.addEventListener("click", () => openCustom(i));
    del.addEventListener("click", async () => {
      if (del.textContent === "Sil") { del.textContent = "Emin misiniz? Sil"; return; }
      try { drawCustoms(await post("/api/routines", { slot: i, routine: null })); flash("Silindi ✓"); }
      catch (err) { flash(err.message); }
    });
    row.append(edit, del);
    box.append(row);
    return box;
  })()] : []));
  $("addcustom").hidden = !$("customform").hidden || d.routines.every((r) => r);
  clearTimeout(drawCustoms.t);
  if (d.busy && !$("settings").hidden)       // her voice is being made: look again shortly
    drawCustoms.t = setTimeout(() => call("GET", "/api/routines").then(drawCustoms).catch(() => {}), 3000);
}
function openCustom(i) {
  editing = i;
  const f = $("customform").elements, r = customs.routines[i] || { text: "", when: "am", at: "17:00", days: "all" };
  f.text.value = r.text; f.when.value = r.when; f.at.value = r.at || "17:00"; f.days.value = r.days;
  $("custom_at").hidden = r.when !== "at";
  $("customform").hidden = false;
  $("addcustom").hidden = true;
  f.text.focus();
}
function closeCustom() { $("customform").hidden = true; drawCustoms(customs); }
$("customform").elements.when.addEventListener("change", (e) => { $("custom_at").hidden = e.target.value !== "at"; });
$("addcustom").addEventListener("click", () => openCustom(customs.routines.findIndex((r) => !r)));
$("cancelcustom").addEventListener("click", closeCustom);
$("customform").addEventListener("submit", async (e) => {
  e.preventDefault();
  const f = $("customform").elements;
  const routine = { text: f.text.value, when: f.when.value, days: f.days.value };
  if (routine.when === "at") routine.at = f.at.value;
  try {
    const d = await post("/api/routines", { slot: editing, routine });
    $("customform").hidden = true;
    drawCustoms(d);
    flash("Kaydedildi ✓ Ses hazırlanınca oyuncak alır.");
  } catch (err) { flash(err.message); }
});

// The toy's WiFi networks: as it last reported them, and the changes still on their way to it.
function drawWifi(d) {
  $("wifi").hidden = !d.known;               // an older toy reports none: nothing to change from here
  if (!d.known) return;
  $("wifiseen").textContent = "Oyuncağın son bildirdiği: " + ago(d.seen);
  const wait = Object.fromEntries(d.pending.map((p) => [p.ssid, p.op]));
  const rows = d.nets.map((n) => ({ ...n, op: wait[n.ssid] }));
  for (const p of d.pending) if (p.op === "add" && !d.nets.some((n) => n.ssid === p.ssid)) rows.push({ ssid: p.ssid, op: "add" });
  $("wifinets").replaceChildren(...rows.map((n) => {
    const box = el("div", { className: "custom" });
    const tags = [n.ssid === d.on && "şu an bağlı ✓", n.fixed && "gömülü", n.untested && !n.op && "henüz denenmedi",
                  n.op === "add" && "oyuncağa gidiyor…", n.op === "del" && "silinecek…"].filter(Boolean);
    box.append(el("p", { textContent: n.ssid }), el("p", { className: "hint", textContent: tags.join(" · ") }));
    const act = n.op ? "Geri al" : !n.fixed && n.ssid !== d.on ? "Sil" : "";
    if (act) {
      const b = el("button", { type: "button", className: "soft", textContent: act });
      b.addEventListener("click", async () => {
        if (b.textContent === "Sil") { b.textContent = "Emin misiniz? Sil"; return; }
        try { drawWifi(await post("/api/wifi", n.op ? { cancel: n.ssid } : { del: n.ssid })); }
        catch (err) { flash(err.message); }
      });
      box.append(b);
    }
    return box;
  }));
}
$("wifiform").addEventListener("submit", async (e) => {
  e.preventDefault();
  const f = $("wifiform").elements;
  try {
    drawWifi(await post("/api/wifi", { add: f.ssid.value, pass: f.pass.value }));
    f.ssid.value = f.pass.value = "";
    flash("Eklendi ✓ Oyuncak bir sonraki bağlanışında alır.");
  } catch (err) { flash(err.message); }
});

refresh().then(() => { if ($("app").hidden) show(false); });
setInterval(() => document.visibilityState === "visible" && !$("app").hidden && refresh(), 15000);
