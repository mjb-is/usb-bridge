// usb-bridge desktop front end. Talks to the Go side (window.go.main.App),
// which in turn uses the local usb-bridge service's control API.
"use strict";

const api = () => window.go.main.App;
const $ = (id) => document.getElementById(id);
const esc = (s) => String(s ?? "").replace(/[&<>"']/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));
// An amber note: a title line, then the text (escaped).
const noteHTML = (title, text) => `<span class="t">${esc(title)}</span>${esc(text)}`;
const noteBlock = (title, text) => `<div class="note">${noteHTML(title, text)}</div>`;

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

// A remote device's state for this computer (view.Availability on the Go
// side): the same four everywhere, in the tray as on these pages.
function availPill(d) {
  const cls = { available: "ok", "attached here": "info", "in use elsewhere": "warn", unplugged: "mute" }[d.avail] || "info";
  return `<span class="pill ${cls}">${esc(d.availText || d.avail || d.state)}</span>`;
}

// The one action that fits a device's state: attach, detach, or none.
function availButton(d, i) {
  switch (d.avail) {
    case "available": return `<button class="btn" data-dattach="${i}">Attach</button>`;
    case "attached here": return `<button class="btn secondary" data-ddetach="${i}">Detach</button>`;
    case "in use elsewhere": return `<button class="btn" disabled title="Another machine is using it. It is free again when that machine detaches it.">In use</button>`;
  }
  return "";
}

// Wires the Attach and Detach buttons of a device list; rows[i] is [peer, device].
function wireAvail(root, rows) {
  root.querySelectorAll("[data-dattach]").forEach((b) => b.addEventListener("click", () => {
    const [peer, d] = rows[+b.dataset.dattach];
    if ((d.modes || []).length > 1) { attachDialog(peer, d); return; }
    act(() => api().Attach(peer, d.key || d.busid), `Attaching ${d.description}`);
  }));
  root.querySelectorAll("[data-ddetach]").forEach((b) => b.addEventListener("click", () => {
    const [peer, d] = rows[+b.dataset.ddetach];
    confirmDialog(`Detach ${d.description}?`, `It is unplugged from this computer and no longer reconnected. ${peer} keeps sharing it.`, "Detach",
      () => act(() => api().Detach(peer, d.attachId || d.key), "Detached " + d.description));
  }));
}

// A serial adapter can be used in two ways, and this computer picks one. The
// way it is offered now is chosen to start with.
function attachDialog(peer, d) {
  // Without the USB/IP driver on this computer only the serial port works.
  const usb = !overview || overview.canAttach, first = usb ? d.mode : "serial";
  const radio = (mode, text) => `<label class="check"><input type="radio" name="amode" value="${mode}" ${first === mode ? "checked" : ""} ${mode === "usbip" && !usb ? "disabled" : ""}> ${text}</label>`;
  modal(`
    <h3>Attach ${esc(d.description)}</h3>
    <label>How to use it</label>
    ${radio("usbip", "USB device: plugged into this computer, which needs a driver for it" + (usb ? "" : " (not now: the USB/IP driver is missing here, see Overview)"))}
    ${radio("serial", "Serial port: a network address that programs open (Zigbee2MQTT, ZHA, pyserial)")}
    <p class="sub">${esc(peer)} switches the device over if it has to.</p>
    <div class="row"><button class="btn secondary" id="cancel">Cancel</button><button class="btn" id="ok">Attach</button></div>`,
    () => {
      $("cancel").onclick = closeModal;
      $("ok").onclick = () => {
        const mode = document.querySelector('input[name="amode"]:checked').value;
        closeModal();
        act(() => api().AttachMode(peer, d.key || d.busid, mode), `Attaching ${d.description}${mode === "serial" ? " as a serial port" : ""}`);
      };
    });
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
    if (view === "devices") loadDevices();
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
  if (view === "devices") loadDevices();
  if (view === "peers" && selectedPeer && !busy) loadRemote(selectedPeer, true);
  learnNames();
}

// ---------- devices of every paired machine ----------

let devLoading = false, unpairedAt = 0, unpaired = [];

async function loadDevices() {
  if (devLoading || !overview || !overview.reachable) return;
  devLoading = true;
  try {
    // Machines on the network not paired yet: mDNS takes 2 s, so every 30 s.
    if (Date.now() - unpairedAt > 30000) {
      unpairedAt = Date.now();
      api().GetUnpaired().then((u) => { unpaired = u || []; renderUnpaired(); }).catch(() => {});
    }
    renderDevices((await api().GetDevices()) || []);
  } catch (e) {
    $("dev-nodes").innerHTML = `<div class="panel"><div class="sub">${esc(String(e))}</div></div>`;
  } finally {
    devLoading = false;
  }
}

function deviceItem(d, i) {
  const how = d.mode === "serial" ? "serial port" : "USB device";
  const extra = d.avail === "attached here" && d.attachment && d.attachment !== "attached" ? " " + pill(d.attachment) : "";
  const parts = [d.busid, d.speed, how, d.where].filter((x) => x && x !== "-").map(esc);
  return `<div class="item"><div><div class="main">${esc(d.description)}</div>` +
    `<div class="sub">${parts.join(" · ")} · ${availPill(d)}${extra}</div></div>` +
    `${availButton(d, i)}</div>`;
}

function renderDevices(nodes) {
  if (view !== "devices") return;
  const box = $("dev-nodes");
  if (!nodes.length) {
    box.innerHTML = `<div class="panel"><div class="sub">No paired machine shares devices with this computer yet. Pair with one of the machines below, or use "Pair with a machine".</div></div>`;
    return;
  }
  const rows = [];
  box.innerHTML = nodes.map((n) => {
    const devs = n.devices || [];
    const live = devs.filter((d) => d.avail !== "unplugged"), gone = devs.filter((d) => d.avail === "unplugged");
    const items = live.map((d) => { rows.push([n.peer, d]); return deviceItem(d, rows.length - 1); }).join("");
    devs.forEach((d) => { if (d.key && d.description !== d.key) names[d.key] = d.description; });
    return `<div class="panel"><h2>${esc(n.peer)}</h2>` +
      (n.error ? `<div class="sub">Not reachable: ${esc(n.error)}</div>` : "") +
      `<div class="list">${items || (n.error ? "" : `<div class="sub">Nothing plugged in that it shares with this computer.</div>`)}</div>` +
      (gone.length ? `<details class="sub"><summary>Not plugged in (${gone.length})</summary>${gone.map((d) => `<div>${esc(d.description)}</div>`).join("")}</details>` : "") +
      `</div>`;
  }).join("");
  wireAvail(box, rows);
}

function renderUnpaired() {
  const panel = $("dev-unpaired-panel");
  panel.classList.toggle("hidden", !unpaired.length);
  $("dev-unpaired").innerHTML = unpaired.map((f, i) => `<div class="item"><div><div class="main">${esc(f.name)}</div>` +
    `<div class="sub">${esc(f.addr)} · ${esc(f.role === "share" ? "shares devices" : f.role === "use" ? "uses devices" : "shares and uses devices")} · key ${esc(f.key)}</div></div>` +
    `<button class="btn secondary" data-upair="${i}">Pair</button></div>`).join("");
  $("dev-unpaired").querySelectorAll("[data-upair]").forEach((b) => b.addEventListener("click", () => pairDialog(unpaired[+b.dataset.upair].addr)));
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
    ? sessions.map((s) => `<div class="item"><div><div class="main">${esc(s.busid)}</div><div class="sub">since ${new Date(s.started).toLocaleTimeString()}${s.serial ? " · serial port" : ""}</div></div><span class="pill warn">${esc(s.peer)}</span></div>`).join("")
    : `<div class="sub">No peer is using a device from this machine.</div>`;
  $("ov-attach").innerHTML = att.length
    ? att.map((a) => `<div class="item"><div><div class="main">${esc(label(a.device))}</div><div class="sub">from ${esc(a.peer)}${a.where ? " · " + esc(a.where) : ""}</div></div>${pill(a.state)}</div>`).join("")
    : `<div class="sub">Nothing attached.</div>`;
  $("ov-machine").innerHTML = [
    ["Name", o.name], ["Key", o.key], ["Listening on", o.listen],
    ["Can share devices", o.canShare ? "yes" : (o.shareNote ? "no, see below" : "no (driver missing)")],
    ["Can use remote devices", o.canAttach ? "yes" : "serial ports only" + (o.attachNote ? ", see below" : " (driver missing)")],
    ["Version", o.version],
  ].map(([k, v]) => `<div class="k">${esc(k)}</div><div>${esc(v)}</div>`).join("");
  $("ov-notes").innerHTML = [
    [o.canShare, "Sharing this computer's devices", o.shareNote],
    [o.canAttach, "Using devices from other machines", o.attachNote],
  ].filter(([can, , note]) => !can && note).map(([, t, note]) => noteBlock(t, note)).join("");
  if (!busy) {
    $("acc-paired").checked = !!o.pairedOnly;
    $("acc-any").checked = !o.pairedOnly;
  }
  $("ov-accept").textContent = [
    o.pairingOpen ? `Pairing is open until ${o.pairingOpen} (a pairing code is shown).` : "Pairing is closed: no pairing code is active.",
    o.refused ? `Refused unpaired connections: ${o.refused}.` : "",
  ].filter(Boolean).join(" ");
  renderPeers();
  renderAttach();
}

// ---------- this machine ----------

async function loadLocal() {
  if (!overview || !overview.reachable) return;
  const empty = $("local-empty"), rows = $("local-rows"), note = $("local-note");
  $("local-table").classList.toggle("hidden", !overview.canShare);
  if (!overview.canShare) {
    rows.innerHTML = "";
    empty.classList.add("hidden");
    note.innerHTML = noteHTML("Sharing is not available on this computer",
      overview.shareNote || "The USB/IP sharing driver is missing (usbip-host on Linux, usbipd-win on Windows).");
    note.classList.remove("hidden");
    return;
  }
  note.classList.add("hidden");
  let devs;
  try { devs = await api().GetLocal(); } catch (e) { toast(String(e), true); return; }
  empty.classList.toggle("hidden", devs.length > 0);
  empty.textContent = "No USB devices found.";
  rows.innerHTML = devs.map((d, i) => `
    <tr>
      <td><div>${esc(d.description)}</div><div class="sub">${esc(d.key)}</div></td>
      <td>${esc(d.busid)}</td><td>${esc(d.class)}</td><td>${esc(d.speed)}</td>
      <td>${d.shared ? (d.state !== "-" ? pill(d.state) : `<span class="pill info">shared</span>`) + `<div class="sub">${d.mode === "serial" ? "as a serial port" : "over USB/IP"}</div>` : '<span class="pill mute">not shared</span>'}${d.serialPort ? `<div class="sub">serial port ${esc(d.serialPort)}</div>` : ""}</td>
      <td><div class="row">${d.shared
        ? `<button class="btn secondary" data-unshare="${i}">Stop sharing</button>${d.canSerial ? `<button class="btn secondary" data-share="${i}">Change</button>` : ""}`
        : `<button class="btn" data-share="${i}">Share</button>`}</div></td>
    </tr>`).join("");
  rows.querySelectorAll("[data-share]").forEach((b) => b.addEventListener("click", () => shareDialog(devs[+b.dataset.share])));
  rows.querySelectorAll("[data-unshare]").forEach((b) => b.addEventListener("click", () => {
    const d = devs[+b.dataset.unshare];
    confirmDialog(`Stop sharing ${d.description}?`, "Any machine using it loses it now, and it returns to this computer.", "Stop sharing",
      () => act(() => api().Unshare(d.busid), "Stopped sharing " + d.description));
  }));
}

function shareDialog(d) {
  const serialNow = d.shared && d.mode === "serial";
  // USB/IP stays the default. A serial port suits USB serial adapters (Zigbee
  // and Z-Wave sticks, Arduino and ESP boards): the device stays on this computer.
  const serialOffer = d.canSerial || serialNow
    ? `<label class="check"><input type="radio" name="mode" value="serial" ${serialNow ? "checked" : ""}> Serial port: this computer keeps the adapter and shares its serial port (for Zigbee2MQTT, ZHA, pyserial)</label>`
    : `<div class="sub">This device does not look like a serial adapter, so it can be shared over USB/IP only.</div>`;
  modal(`
    <h3>${d.shared ? "Change sharing of" : "Share"} ${esc(d.description)}</h3>
    <label>How to share it</label>
    <label class="check"><input type="radio" name="mode" value="usbip" ${serialNow ? "" : "checked"}> USB/IP: the whole device is plugged into the other machine${d.shared ? "" : " (it leaves this computer while shared)"}</label>
    ${serialOffer}
    <div id="baud-row" class="hidden"><label for="baud">Baud rate for plain socket clients (RFC 2217 clients choose their own)</label>
    <input id="baud" placeholder="115200" inputmode="numeric"></div>
    ${d.shared ? `<p class="sub">The machines that may use it stay as they are.</p>` : `<label for="allow">Only these machines (optional, comma separated)</label>
    <input id="allow" placeholder="e.g. homeserver, office-pc">
    <p class="sub">Leave the list empty to let every machine that paired with a code from this computer use it.</p>`}
    <div class="row"><button class="btn secondary" id="cancel">Cancel</button><button class="btn" id="ok">${d.shared ? "Save" : "Share"}</button></div>`,
    () => {
      const chosen = () => (document.querySelector('input[name="mode"]:checked') || { value: "usbip" }).value;
      const sync = () => $("baud-row").classList.toggle("hidden", chosen() !== "serial");
      document.querySelectorAll('input[name="mode"]').forEach((r) => r.addEventListener("change", sync));
      sync();
      if ($("allow")) $("allow").focus();
      $("cancel").onclick = closeModal;
      $("ok").onclick = () => {
        const allow = $("allow") ? $("allow").value : "", mode = chosen(), baud = parseInt($("baud").value, 10) || 0;
        closeModal();
        act(() => (d.shared ? api().SetShareMode(d.busid, mode, baud) : api().Share(d.busid, allow, mode, baud)),
          (id) => `Shared ${d.description}${mode === "serial" ? " as a serial port" : ""}` + (id.includes(":") ? "" : " (no serial number: tied to this USB port)"));
      };
    });
}

// ---------- peers ----------

// Peers ticked for Unpair (names), kept across refreshes.
const peerSel = new Set();
// A list of names for a question: all of them up to 6, else 5 and a count.
function nameList(names) {
  return names.length <= 6 ? names.join(", ") : names.slice(0, 5).join(", ") + ` and ${names.length - 5} more`;
}
// Unpair the ticked peers with one question.
function unpairPeers(names) {
  if (!names.length) return;
  const one = names.length === 1;
  confirmDialog(one ? `Unpair ${names[0]}?` : `Unpair these ${names.length} machines?`,
    (one ? "It loses" : nameList(names) + ". They lose") + " access to this computer's devices, and devices attached from " + (one ? "it" : "them") + " are removed. You can pair again later with a new code.",
    "Unpair", () => {
      if (names.includes(selectedPeer)) { selectedPeer = null; $("remote-list").innerHTML = ""; }
      act(async () => {
        let done = 0;
        try {
          for (const n of names) { await api().Unpair(n); done++; peerSel.delete(n); }
        } catch (e) {
          throw new Error((done ? `Unpaired ${done} of ${names.length}. ` : "") + String(e));
        }
      }, one ? "Unpaired " + names[0] : `Unpaired ${names.length} machines`);
    }, true);
}
function peerSelUpdate(peers) {
  const n = peerSel.size, all = $("peer-selall");
  if (!all) return;
  all.checked = n > 0 && n === peers.length;
  all.indeterminate = n > 0 && n < peers.length;
  $("peer-unpair-sel").textContent = `Unpair ${n}`;
  $("peer-unpair-sel").classList.toggle("hidden", n === 0);
}

function renderPeers() {
  const peers = (overview && overview.peers) || [];
  const list = $("peer-list");
  for (const k of [...peerSel]) if (!peers.some((p) => p.name === k)) peerSel.delete(k);
  if (!peers.length) {
    list.innerHTML = `<div class="sub">No peers yet. Use "Pair with a machine" with a code from the other machine, or "Show pairing code" to let another machine pair with this one.</div>`;
    $("remote-list").innerHTML = "";
    return;
  }
  const multi = peers.length > 1;
  list.innerHTML = (multi ? `<div class="selbar"><label class="check"><input type="checkbox" id="peer-selall"> Select all</label>` +
      `<button class="btn danger hidden" id="peer-unpair-sel">Unpair</button></div>` : "") +
    peers.map((p, i) => `
    <div class="item ${multi ? "pickable" : ""} ${p.name === selectedPeer ? "sel" : ""}" data-peer="${i}">
      ${multi ? `<input type="checkbox" class="pick" data-pick="${i}" aria-label="Pick ${esc(p.name)}" ${peerSel.has(p.name) ? "checked" : ""}>` : ""}
      <div class="grow"><div class="main">${esc(p.name)}</div>${flowHTML(p)}${p.shareOnly ? `<div class="sub">It only shares its own devices</div>` : ""}<div class="sub">${p.addr ? esc(p.addr) : ""}</div>${p.link ? `<div class="sub">${esc(p.link)}</div>` : ""}</div>
      <div class="row">
        ${p.canBothWays ? `<button class="btn secondary" data-bothways="${i}" ${!p.bothWays && !overview.canShare ? "disabled" : ""} title="${p.bothWays ? `Stop ${esc(p.name)} using this computer's devices` : overview.canShare ? `Let ${esc(p.name)} use this computer's devices in return` : "This computer cannot share its devices now (see Overview)"}">${p.bothWays ? "Both ways: on" : "Both ways: off"}</button>` : ""}
        <button class="btn secondary" data-unpair="${i}" title="Forget this machine">Unpair</button>
      </div>
    </div>`).join("");
  if (multi) {
    $("peer-selall").addEventListener("change", (e) => {
      if (e.target.checked) peers.forEach((p) => peerSel.add(p.name)); else peerSel.clear();
      list.querySelectorAll("[data-pick]").forEach((c) => { c.checked = e.target.checked; });
      peerSelUpdate(peers);
    });
    $("peer-unpair-sel").addEventListener("click", () => unpairPeers(peers.map((p) => p.name).filter((n) => peerSel.has(n))));
    list.querySelectorAll("[data-pick]").forEach((c) => {
      c.addEventListener("click", (e) => e.stopPropagation());
      c.addEventListener("change", () => {
        const n = peers[+c.dataset.pick].name;
        if (c.checked) peerSel.add(n); else peerSel.delete(n);
        peerSelUpdate(peers);
      });
    });
    peerSelUpdate(peers);
  }
  list.querySelectorAll("[data-peer]").forEach((el) => el.addEventListener("click", (e) => {
    if (e.target.dataset.unpair !== undefined || e.target.dataset.bothways !== undefined || e.target.dataset.pick !== undefined) return;
    const p = peers[+el.dataset.peer];
    selectedPeer = p.name;
    renderPeers();
    if (!p.canList) {
      $("remote-title").textContent = "Shared with you";
      $("remote-list").innerHTML = `<div class="sub">${esc(p.name)} paired with this computer to use its devices. To use devices on ${esc(p.name)}, turn on Both ways for this computer on ${esc(p.name)}, or show a code there and pair from here.</div>`;
      return;
    }
    loadRemote(p.name);
  }));
  list.querySelectorAll("[data-bothways]").forEach((b) => b.addEventListener("click", () => {
    const p = peers[+b.dataset.bothways];
    if (p.bothWays) {
      confirmDialog(`Stop ${p.name} using this computer's devices?`, `Any device it is using from here is detached. This computer can still use the devices ${p.name} shares.`, "Stop",
        () => act(() => api().SetBothWays(p.name, false), `${p.name} can no longer use the devices shared here`));
      return;
    }
    confirmDialog(`Let ${p.name} use this computer's devices?`, `${p.name} can then use every device shared here that is not limited to other machines. This computer keeps a connection open to ${p.name}, so it works even if ${p.name} cannot connect to this computer.`, "Turn on",
      () => act(() => api().SetBothWays(p.name, true), `${p.name} can use the devices shared here`));
  }));
  list.querySelectorAll("[data-unpair]").forEach((b) => b.addEventListener("click", () => unpairPeers([peers[+b.dataset.unpair].name])));
}

// The connection diagram for a peer: arrows go the way the devices go, from
// the machine they are plugged into to the machine using them.
function flowHTML(p) {
  const us = !!p.usesTheirs, them = !!p.theyUseOurs;
  const arrow = us && them ? "⇄" : us ? "←" : them ? "→" : "·";
  const text = us && them ? `Each can use the other's devices`
    : us ? `This computer uses ${p.name}'s devices`
    : them ? `${p.name} uses this computer's devices` : "Paired, no devices either way";
  return `<div class="flow" title="${esc(text)}"><span class="node-tag">This computer</span><span class="arrow">${arrow}</span><span class="node-tag">${esc(p.name)}</span></div><div class="sub">${esc(text)}</div>`;
}

// loadRemote lists what a peer shares, with the same states and buttons as
// the Devices page. quiet: a refresh, so no "Asking..." flash.
async function loadRemote(peer, quiet) {
  $("remote-title").textContent = "Shared with you by " + peer;
  if (!quiet) $("remote-list").innerHTML = `<div class="sub">Asking ${esc(peer)}...</div>`;
  let devs;
  try { devs = await api().GetRemote(peer); } catch (e) {
    $("remote-list").innerHTML = `<div class="sub">${esc(String(e))}</div>`;
    return;
  }
  if (selectedPeer !== peer || view !== "peers") return;
  devs.forEach((d) => { if (d.key && d.description !== d.key) names[d.key] = d.description; });
  const rows = devs.map((d) => [peer, d]);
  $("remote-list").innerHTML = devs.length ? devs.map((d, i) => deviceItem(d, i)).join("")
    : `<div class="sub">${esc(peer)} does not share anything with this computer.</div>`;
  wireAvail($("remote-list"), rows);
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

document.querySelectorAll('input[name="accept"]').forEach((r) => r.addEventListener("change", () => {
  const on = $("acc-paired").checked;
  if (on) {
    act(() => api().SetPairedOnly(true), "Only paired machines can connect now");
    return;
  }
  confirmDialog("Let any machine connect?", "Unpaired machines can then start an encrypted connection with this computer before they are refused. Pairing works the same either way; this is for troubleshooting connections.", "Allow any machine",
    () => act(() => api().SetPairedOnly(false), "Any machine can connect now; unpaired ones are refused after connecting"));
  // Until confirmed, show the setting as it is.
  $("acc-paired").checked = true;
}));

$("btn-code").addEventListener("click", async () => {
  let c;
  try { c = await api().PairCode(); } catch (e) { toast(String(e), true); return; }
  modal(`<h3>Pairing code</h3>
    <p>On the other machine choose "Pair with a machine" (or run <code>usbbridge pair</code>) and enter this computer's address and this code. It works once, until ${esc(c.expires)}.</p>
    <div class="code">${esc(c.code)}</div>
    <p>The other machine will be allowed to use devices this computer shares. If "Both ways" is chosen there, this computer can use its devices too.</p>
    <div class="row"><button class="btn" id="ok">Done</button></div>`, () => { $("ok").onclick = closeModal; });
});

$("btn-pair").addEventListener("click", () => pairDialog(""));

// pairDialog asks for a machine's address and pairing code; prefill is an
// address to start with (a machine picked on the Devices page or in the tray).
function pairDialog(prefill) {
  modal(`<h3>Pair with a machine</h3>
    <p>Show a pairing code on the other machine first.</p>
    <label>On this network</label><div id="found" class="list"><div class="sub">Looking...</div></div>
    <label for="addr">Its address</label><input id="addr" placeholder="loft-pi.local or 192.168.1.20">
    <label for="code">Pairing code</label><input id="code" placeholder="XXXX-XXXX-XXXX" autocomplete="off">
    <label>Who can use whose devices</label>
    <label class="check"><input type="radio" name="ways" value="one" checked> <span>One way: this computer can use the devices of <span data-them></span></span></label>
    <label class="check"><input type="radio" name="ways" value="both" id="ways-both"> <span>Both ways: <span data-them></span> can also use this computer's devices</span></label>
    <p class="sub" id="ways-note"></p>
    <div class="row"><button class="btn secondary" id="cancel">Cancel</button><button class="btn" id="ok">Pair</button></div>`,
    () => {
      $("addr").value = prefill || "";
      if (prefill) $("code").focus(); else $("addr").focus();
      $("cancel").onclick = closeModal;
      // "Both ways" needs a computer here that can share and a machine there
      // that can use devices (an ESP32 board cannot).
      let near = [];
      const sync = () => {
        const a = $("addr").value.trim().toLowerCase();
        const n = near.find((x) => a && (a === x.addr.toLowerCase() || a === x.name.toLowerCase()));
        const them = n ? n.name : "the other machine", Them = n ? n.name : "The other machine";
        const canShare = !overview || overview.canShare;
        const off = (n && n.role === "share") || !canShare;
        document.querySelectorAll("[data-them]").forEach((el) => { el.textContent = them; });
        $("ways-both").disabled = off;
        if (off) document.querySelector('input[name="ways"][value="one"]').checked = true;
        $("ways-note").textContent =
          n && n.role === "share" ? `Both ways is not possible: ${them} can only share its own devices, not use any from other machines.`
            : !canShare ? `Both ways is not possible now: this computer cannot share its devices (see Overview).`
              : n && n.role === "use" ? `${Them} shares no devices now. Choose Both ways to let it use this computer's devices.` : "";
      };
      sync();
      $("addr").addEventListener("input", sync);
      // Nodes that answer on the local network (mDNS), leaving out this
      // computer and those already paired: a click fills in the address.
      api().GetUnpaired().then((nodes) => {
        const f = $("found");
        if (!f) return;
        near = nodes || [];
        sync();
        if (!nodes || !nodes.length) { f.innerHTML = `<div class="sub">None found (type the address below).</div>`; return; }
        f.innerHTML = nodes.map((n, i) => `<div class="item" data-found="${i}" style="cursor:pointer">
          <div><div class="main">${esc(n.name)}</div><div class="sub">${esc(n.addr)} · ${esc(n.role === "share" ? "shares devices" : n.role === "use" ? "uses devices" : "shares and uses")} · key ${esc(n.key)}</div></div>
          <button class="btn secondary">Use</button></div>`).join("");
        f.querySelectorAll("[data-found]").forEach((el) => el.addEventListener("click", () => {
          $("addr").value = nodes[+el.dataset.found].addr; sync(); $("code").focus();
        }));
      }).catch(() => { const f = $("found"); if (f) f.innerHTML = `<div class="sub">Could not look (type the address below).</div>`; });
      const go = () => {
        const addr = $("addr").value.trim(), code = $("code").value.trim(), both = $("ways-both").checked;
        if (!addr || !code) { toast("Enter both the address and the code", true); return; }
        closeModal();
        act(async () => {
          const name = await api().Pair(addr, code, both);
          if (!both) return `Paired with ${name}. Open Devices to see what it shares.`;
          // A typed address can turn out to be a board that only shares.
          const o = await api().GetOverview().catch(() => null);
          const p = o && o.peers.find((x) => x.name === name);
          return p && p.shareOnly ? `Paired with ${name}, one way: it only shares its own devices and cannot use this computer's.`
            : `Paired with ${name}, both ways: each can use the devices the other shares.`;
        }, (text) => text);
      };
      $("ok").onclick = go;
      $("code").addEventListener("keydown", (e) => { if (e.key === "Enter") go(); });
    });
}

// ---------- start ----------

function start() {
  if (!window.go || !window.go.main) { setTimeout(start, 50); return; }
  refresh();
  setInterval(() => { if (!busy) refresh(); }, 2000);
  // Started by the tray's "Pair with ...": open the pairing dialog for it.
  // (Desktop app only; the web page has no such call.)
  if (typeof api().StartupPair === "function") {
    Promise.resolve().then(() => api().StartupPair()).then((addr) => { if (addr) pairDialog(addr); }).catch(() => {});
  }
  // "Pair with ..." from the tray while the app is already open.
  if (window.runtime && typeof window.runtime.EventsOn === "function") {
    window.runtime.EventsOn("pair", (addr) => { if (addr) pairDialog(addr); });
  }
}
start();
