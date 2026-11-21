// usb-bridge desktop front end. Talks to the Go side (window.go.main.App),
// which in turn uses the local usb-bridge service's control API.
"use strict";

const api = () => window.go.main.App;
const $ = (id) => document.getElementById(id);
const esc = (s) => String(s ?? "").replace(/[&<>"']/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));

let view = "overview";
let overview = null;
let selectedPeer = null;
let busy = false;
// Device names seen in peers' listings, keyed by device key, so attachments
// can show "Sonoff Zigbee 3.0 USB Dongle Plus" rather than a raw key.
const names = {};
const label = (key) => names[key] || key;

// ---------- small helpers ----------

function toast(msg, isErr) {
  const t = $("toast");
  t.textContent = msg;
  t.className = "toast" + (isErr ? " err" : "");
  clearTimeout(toast.timer);
  toast.timer = setTimeout(() => t.classList.add("hidden"), isErr ? 7000 : 3500);
}

async function act(fn, okMsg) {
  if (busy) return;
  busy = true;
  try {
    const r = await fn();
    if (okMsg) toast(typeof okMsg === "function" ? okMsg(r) : okMsg);
    await refresh();
    if (view === "peers" && selectedPeer) await loadRemote(selectedPeer);
    return r;
  } catch (e) {
    toast(String(e), true);
  } finally {
    busy = false;
  }
}

function pill(state) {
  const map = { attached: "ok", connecting: "info", starting: "info", waiting: "warn", lost: "warn", free: "ok", unplugged: "mute" };
  let cls = map[state] || "info";
  if (state.startsWith("in use")) cls = "warn";
  return `<span class="pill ${cls}">${esc(state)}</span>`;
}

function modal(html, onReady) {
  $("dialog").innerHTML = html;
  $("modal").classList.remove("hidden");
  if (onReady) onReady();
}
function closeModal() { $("modal").classList.add("hidden"); }
$("modal").addEventListener("click", (e) => { if (e.target.id === "modal") closeModal(); });
document.addEventListener("keydown", (e) => { if (e.key === "Escape") closeModal(); });

// ---------- navigation ----------

document.querySelectorAll(".nav").forEach((b) =>
  b.addEventListener("click", () => {
    document.querySelectorAll(".nav").forEach((x) => x.classList.toggle("active", x === b));
    view = b.dataset.view;
    document.querySelectorAll(".view").forEach((v) => v.classList.toggle("hidden", v.id !== "view-" + view));
    render();
    if (view === "local") loadLocal();
  })
);

// ---------- data ----------

const askedNames = new Set();
async function learnNames() {
  for (const a of (overview && overview.attachments) || []) {
    if (names[a.device] || askedNames.has(a.peer)) continue;
    askedNames.add(a.peer);
    try {
      (await api().GetRemote(a.peer)).forEach((d) => { if (d.key && d.description !== d.key) names[d.key] = d.description; });
      render();
    } catch (e) { /* peer unreachable: keep showing keys */ }
  }
}

async function refresh() {
  overview = await api().GetOverview();
  render();
  if (view === "local") await loadLocal();
  learnNames();
}

function render() {
  const o = overview;
  const banner = $("banner");
  if (!o || !o.reachable) {
    banner.textContent = (o && o.error) || "Connecting to the usb-bridge service...";
    banner.classList.remove("hidden");
    $("node").textContent = "";
    return;
  }
  banner.classList.add("hidden");
  $("node").innerHTML = `${esc(o.name)}<br>key ${esc(o.key)}<br>${esc(o.version)}`;
  const peers = o.peers || [], shares = o.shares || [], sessions = o.sessions || [], att = o.attachments || [];
  $("n-peers").textContent = peers.length;
  $("n-shares").textContent = shares.length;
  $("n-sessions").textContent = sessions.length;
  $("n-attach").textContent = att.length;
  $("ov-sessions").innerHTML = sessions.length
    ? sessions.map((s) => `<div class="item"><div><div class="main">${esc(s.busid)}</div><div class="sub">since ${new Date(s.started).toLocaleTimeString()}</div></div><span class="pill warn">${esc(s.peer)}</span></div>`).join("")
    : `<div class="sub">No peer is using a device from this machine.</div>`;
  $("ov-attach").innerHTML = att.length
    ? att.map((a) => `<div class="item"><div><div class="main">${esc(label(a.device))}</div><div class="sub">from ${esc(a.peer)}${a.where ? " · " + esc(a.where) : ""}</div></div>${pill(a.state)}</div>`).join("")
    : `<div class="sub">Nothing attached.</div>`;
  $("ov-machine").innerHTML = [
    ["Name", o.name], ["Key", o.key], ["Listening on", o.listen],
    ["Can share devices", o.canShare ? "yes" : "no (driver missing)"],
    ["Can use remote devices", o.canAttach ? "yes" : "no (driver missing)"],
    ["Version", o.version],
  ].map(([k, v]) => `<div class="k">${esc(k)}</div><div>${esc(v)}</div>`).join("");
  renderPeers();
  renderAttach();
}

// ---------- this machine ----------

async function loadLocal() {
  if (!overview || !overview.reachable) return;
  const empty = $("local-empty"), rows = $("local-rows");
  if (!overview.canShare) {
    rows.innerHTML = "";
    empty.textContent = "Sharing is not available here: the USB/IP sharing driver is missing (usbip-host on Linux, usbipd-win on Windows).";
    empty.classList.remove("hidden");
    return;
  }
  let devs;
  try { devs = await api().GetLocal(); } catch (e) { toast(String(e), true); return; }
  empty.classList.toggle("hidden", devs.length > 0);
  empty.textContent = "No USB devices found.";
  rows.innerHTML = devs.map((d, i) => `
    <tr>
      <td><div>${esc(d.description)}</div><div class="sub">${esc(d.key)}</div></td>
      <td>${esc(d.busid)}</td><td>${esc(d.class)}</td><td>${esc(d.speed)}</td>
      <td>${d.shared ? (d.state !== "-" ? pill(d.state) : '<span class="pill info">shared</span>') : '<span class="pill mute">not shared</span>'}</td>
      <td>${d.shared
        ? `<button class="btn secondary" data-unshare="${i}">Stop sharing</button>`
        : `<button class="btn" data-share="${i}">Share</button>`}</td>
    </tr>`).join("");
  rows.querySelectorAll("[data-share]").forEach((b) => b.addEventListener("click", () => shareDialog(devs[+b.dataset.share])));
  rows.querySelectorAll("[data-unshare]").forEach((b) => b.addEventListener("click", () => {
    const d = devs[+b.dataset.unshare];
    confirmDialog(`Stop sharing ${d.description}?`, "Any machine using it loses it now, and it returns to this computer.", "Stop sharing",
      () => act(() => api().Unshare(d.busid), "Stopped sharing " + d.description));
  }));
}

function shareDialog(d) {
  modal(`
    <h3>Share ${esc(d.description)}</h3>
    <p>The device leaves this computer while shared. Leave the list empty to let every machine that paired with a code from this computer use it.</p>
    <label for="allow">Only these machines (optional, comma separated)</label>
    <input id="allow" placeholder="e.g. homeserver, office-pc">
    <div class="row"><button class="btn secondary" id="cancel">Cancel</button><button class="btn" id="ok">Share</button></div>`,
    () => {
      $("allow").focus();
      $("cancel").onclick = closeModal;
      $("ok").onclick = () => {
        const allow = $("allow").value;
        closeModal();
        act(() => api().Share(d.busid, allow), (id) => `Shared ${d.description}` + (id.includes(":") ? "" : " (no serial number: tied to this USB port)"));
      };
    });
}

// ---------- peers ----------

function renderPeers() {
  const peers = (overview && overview.peers) || [];
  const list = $("peer-list");
  if (!peers.length) {
    list.innerHTML = `<div class="sub">No peers yet. Use "Pair with a machine" with a code from the other machine, or "Show pairing code" to let another machine pair with this one.</div>`;
    $("remote-list").innerHTML = "";
    return;
  }
  list.innerHTML = peers.map((p, i) => `
    <div class="item ${p.name === selectedPeer ? "sel" : ""}" data-peer="${i}">
      <div><div class="main">${esc(p.name)}</div><div class="sub">${esc(p.relation)}${p.addr ? " · " + esc(p.addr) : ""}</div></div>
      <button class="btn secondary" data-unpair="${i}" title="Forget this machine">Unpair</button>
    </div>`).join("");
  list.querySelectorAll("[data-peer]").forEach((el) => el.addEventListener("click", (e) => {
    if (e.target.dataset.unpair !== undefined) return;
    const p = peers[+el.dataset.peer];
    selectedPeer = p.name;
    renderPeers();
    if (!p.canList) {
      $("remote-title").textContent = "Shared with you";
      $("remote-list").innerHTML = `<div class="sub">${esc(p.name)} paired with this computer to use its devices. To use devices on ${esc(p.name)}, pair the other way: show a code there and pair from here.</div>`;
      return;
    }
    loadRemote(p.name);
  }));
  list.querySelectorAll("[data-unpair]").forEach((b) => b.addEventListener("click", () => {
    const p = peers[+b.dataset.unpair];
    confirmDialog(`Unpair ${p.name}?`, "It loses access to this computer's devices, and devices attached from it are removed. You can pair again later with a new code.", "Unpair",
      () => { if (selectedPeer === p.name) { selectedPeer = null; $("remote-list").innerHTML = ""; } act(() => api().Unpair(p.name), "Unpaired " + p.name); }, true);
  }));
}

async function loadRemote(peer) {
  $("remote-title").textContent = "Shared with you by " + peer;
  $("remote-list").innerHTML = `<div class="sub">Asking ${esc(peer)}...</div>`;
  let devs;
  try { devs = await api().GetRemote(peer); } catch (e) {
    $("remote-list").innerHTML = `<div class="sub">${esc(String(e))}</div>`;
    return;
  }
  if (selectedPeer !== peer) return;
  const attached = new Set(((overview && overview.attachments) || []).filter((a) => a.peer === peer).map((a) => a.device));
  devs.forEach((d) => { if (d.key && d.description !== d.key) names[d.key] = d.description; });
  $("remote-list").innerHTML = devs.length ? devs.map((d, i) => {
    const mine = attached.has(d.key) || attached.has(d.busid);
    const elsewhere = d.state.includes("another node");
    const btn = mine ? `<span class="pill ok">attached</span>`
      : elsewhere ? `<button class="btn" disabled title="Another machine is using it">In use</button>`
      : d.present ? `<button class="btn" data-attach="${i}">Attach</button>` : "";
    return `<div class="item"><div><div class="main">${esc(d.description)}</div><div class="sub">${esc(d.key)} · ${esc(d.speed)} · ${pill(d.state)}</div></div>${btn}</div>`;
  }).join("") : `<div class="sub">${esc(peer)} does not share anything with this computer.</div>`;
  $("remote-list").querySelectorAll("[data-attach]").forEach((b) => b.addEventListener("click", () => {
    const d = devs[+b.dataset.attach];
    act(() => api().Attach(peer, d.key || d.busid), `Attaching ${d.description}: see Attachments`);
  }));
}

// ---------- attachments ----------

function renderAttach() {
  const att = (overview && overview.attachments) || [];
  $("attach-empty").classList.toggle("hidden", att.length > 0);
  $("attach-table").classList.toggle("hidden", att.length === 0);
  $("attach-rows").innerHTML = att.map((a, i) => `
    <tr>
      <td><div>${esc(label(a.device))}</div>${names[a.device] ? `<div class="sub">${esc(a.device)}</div>` : ""}</td><td>${esc(a.peer)}</td><td>${pill(a.state)}</td>
      <td><div class="sub">${esc(a.state === "attached" ? a.where : a.last_error || "")}</div></td>
      <td><button class="btn secondary" data-detach="${i}">Detach</button></td>
    </tr>`).join("");
  $("attach-rows").querySelectorAll("[data-detach]").forEach((b) => b.addEventListener("click", () => {
    const a = att[+b.dataset.detach];
    confirmDialog(`Detach ${label(a.device)}?`, `It is unplugged from this computer and no longer reconnected. ${a.peer} keeps sharing it.`, "Detach",
      () => act(() => api().Detach(a.peer, a.device), "Detached " + label(a.device)));
  }));
}

// ---------- dialogs ----------

function confirmDialog(title, text, okText, onOk, danger) {
  modal(`<h3>${esc(title)}</h3><p>${esc(text)}</p>
    <div class="row"><button class="btn secondary" id="cancel">Cancel</button><button class="btn ${danger ? "danger" : ""}" id="ok">${esc(okText)}</button></div>`,
    () => { $("cancel").onclick = closeModal; $("ok").onclick = () => { closeModal(); onOk(); }; });
}

$("btn-code").addEventListener("click", async () => {
  let c;
  try { c = await api().PairCode(); } catch (e) { toast(String(e), true); return; }
  modal(`<h3>Pairing code</h3>
    <p>On the other machine choose "Pair with a machine" (or run <code>usbbridge pair</code>) and enter this computer's address and this code. It works once, until ${esc(c.expires)}.</p>
    <div class="code">${esc(c.code)}</div>
    <p>The other machine will be allowed to use devices this computer shares.</p>
    <div class="row"><button class="btn" id="ok">Done</button></div>`, () => { $("ok").onclick = closeModal; });
});

$("btn-pair").addEventListener("click", () => {
  modal(`<h3>Pair with a machine</h3>
    <p>Show a pairing code on the other machine first. After pairing you can use the devices it shares.</p>
    <label for="addr">Its address</label><input id="addr" placeholder="loft-pi.local or 192.168.1.20">
    <label for="code">Pairing code</label><input id="code" placeholder="XXXX-XXXX-XXXX" autocomplete="off">
    <div class="row"><button class="btn secondary" id="cancel">Cancel</button><button class="btn" id="ok">Pair</button></div>`,
    () => {
      $("addr").focus();
      $("cancel").onclick = closeModal;
      const go = () => {
        const addr = $("addr").value.trim(), code = $("code").value.trim();
        if (!addr || !code) { toast("Enter both the address and the code", true); return; }
        closeModal();
        act(() => api().Pair(addr, code), (name) => `Paired with ${name}. Open Peers to see what it shares.`);
      };
      $("ok").onclick = go;
      $("code").addEventListener("keydown", (e) => { if (e.key === "Enter") go(); });
    });
});

// ---------- start ----------

function start() {
  if (!window.go || !window.go.main) { setTimeout(start, 50); return; }
  refresh();
  setInterval(() => { if (!busy) refresh(); }, 2000);
}
start();
