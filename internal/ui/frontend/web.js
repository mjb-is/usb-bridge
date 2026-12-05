// The web page's own login, password banner and account buttons. Loaded only
// when the page is served by "usbbridge daemon --web" with its login on (not
// in the desktop app, not behind Home Assistant ingress).
"use strict";
(() => {
  const post = (path, body) =>
    fetch(path, { method: "POST", headers: { "Content-Type": "application/json", "X-Requested-With": "usbbridge" }, body: JSON.stringify(body || {}) })
      .then((r) => r.json().then((j) => ("error" in j ? Promise.reject(j.error) : j.result)));
  const el = (tag, attrs, ...kids) => {
    const e = document.createElement(tag);
    for (const [k, v] of Object.entries(attrs || {})) {
      if (k === "class") e.className = v; else if (k.startsWith("on")) e[k] = v; else e.setAttribute(k, v);
    }
    for (const k of kids) e.append(k);
    return e;
  };

  let shown = false;
  function showLogin() {
    if (shown) return;
    shown = true;
    const pw = el("input", { type: "password", id: "ub-login-pw", autocomplete: "current-password" });
    const err = el("div", { class: "ub-err", role: "alert" });
    const go = el("button", { class: "btn", type: "submit" }, "Log in");
    const form = el("form", { class: "ub-card", onsubmit: (ev) => {
      ev.preventDefault();
      go.disabled = true; err.textContent = "";
      post("auth/login", { password: pw.value })
        .then(() => location.reload())
        .catch((e) => { err.textContent = e; go.disabled = false; pw.select(); });
    } },
      el("div", { class: "ub-brand" }, "usb-bridge"),
      el("h3", {}, "Log in"),
      el("p", {}, "This page controls the usb-bridge node on this machine. Enter the web page password. On a new install it is admin."),
      el("label", { for: "ub-login-pw" }, "Password"), pw, err,
      el("div", { class: "ub-row" }, go),
      el("p", { class: "ub-small" }, "Forgotten? On the machine itself run: sudo usbbridge web reset-password"));
    document.body.append(el("div", { class: "ub-login", id: "ub-login" }, form));
    setTimeout(() => pw.focus(), 0);
  }
  window.ubLogin = showLogin;

  function changePassword(force) {
    const old = el("input", { type: "password", id: "ub-old", autocomplete: "current-password" });
    const nw = el("input", { type: "password", id: "ub-new", autocomplete: "new-password" });
    const again = el("input", { type: "password", id: "ub-again", autocomplete: "new-password" });
    const err = el("div", { class: "ub-err", role: "alert" });
    const box = el("div", { class: "ub-login ub-dim", id: "ub-pw" });
    const close = () => box.remove();
    const save = el("button", { class: "btn", type: "submit" }, "Change password");
    const form = el("form", { class: "ub-card", onsubmit: (ev) => {
      ev.preventDefault();
      err.textContent = "";
      if (nw.value !== again.value) { err.textContent = "The new passwords do not match."; return; }
      save.disabled = true;
      post("auth/password", { old: old.value, new: nw.value })
        .then(() => location.reload())
        .catch((e) => { err.textContent = e; save.disabled = false; });
    } },
      el("h3", {}, "Change the web page password"),
      el("p", {}, force ? "The password is still the default, admin. Pairing and sharing from this page stay off until it is changed." : "Every other browser is logged out."),
      el("label", { for: "ub-old" }, "Current password"), old,
      el("label", { for: "ub-new" }, "New password (8 characters or more)"), nw,
      el("label", { for: "ub-again" }, "New password again"), again, err,
      el("div", { class: "ub-row" }, el("button", { class: "btn secondary", type: "button", onclick: close }, "Cancel"), save));
    box.append(form);
    document.body.append(box);
    setTimeout(() => old.focus(), 0);
  }

  function addAccount(st) {
    const foot = document.querySelector(".side-foot");
    if (!foot) return;
    const box = el("div", { class: "ub-account" },
      el("button", { class: "ghost", id: "ub-btn-pw", onclick: () => changePassword(false) }, "Change password"),
      el("button", { class: "ghost", id: "ub-btn-logout", onclick: () => post("auth/logout").finally(() => location.reload()) }, "Log out"));
    foot.prepend(box);
    if (st.defaultPassword) {
      const main = document.querySelector("main");
      const b = el("div", { class: "ub-banner", id: "ub-banner", role: "alert" },
        el("span", {}, "The web page password is still the default, admin. Pairing and sharing are off until it is changed."),
        el("button", { class: "btn", onclick: () => changePassword(true) }, "Change it now"));
      main.prepend(b);
    }
  }

  function start() {
    fetch("auth/state", { headers: { "X-Requested-With": "usbbridge" } })
      .then((r) => r.json())
      .then((st) => { if (!st.loggedIn) showLogin(); else addAccount(st); })
      .catch(() => {});
  }
  if (document.readyState === "loading") document.addEventListener("DOMContentLoaded", start);
  else start();
})();
