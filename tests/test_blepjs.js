/* Tests of web/blep.js: a page of a few elements, a scripted installer, and no
   browser. Needs Node.

       node tests/test_blepjs.js

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

"use strict";

var fs = require("fs"), vm = require("vm"), path = require("path");
var SRC = fs.readFileSync(path.join(__dirname, "..", "web", "blep.js"), "utf8");
var PAGE = "http://nas.test/games/index.html";

function world(installer) {
  var timers = [], w = {};
  function El(tag) { this.tagName = tag.toUpperCase(); this.attrs = {}; this.children = []; this.parentNode = null;
    this.style = { setProperty: function (k, v) { this[k] = v; } }; this.listeners = {}; this.textContent = ""; this.title = ""; this.disabled = false; }
  El.prototype.getAttribute = function (n) { return this.attrs.hasOwnProperty(n) ? this.attrs[n] : null; };
  El.prototype.setAttribute = function (n, v) { this.attrs[n] = String(v); };
  El.prototype.addEventListener = function (t, f) { (this.listeners[t] = this.listeners[t] || []).push(f); };
  El.prototype.dispatchEvent = function (e) { for (var n = this; n; n = n.parentNode) { (n.listeners[e.type] || []).forEach(function (f) { f(e); }); } };
  El.prototype.click = function () { if (!this.disabled) { (this.listeners.click || []).forEach(function (f) { f({}); }); } };
  El.prototype.appendChild = function (c) { c.parentNode = this; this.children.push(c); return c; };
  El.prototype.insertBefore = function (c, ref) { var i = ref ? this.children.indexOf(ref) : -1; c.parentNode = this;
    if (i < 0) { this.children.push(c); } else { this.children.splice(i, 0, c); } return c; };
  El.prototype.contains = function (o) { for (; o; o = o.parentNode) { if (o === this) { return true; } } return false; };
  Object.defineProperty(El.prototype, "nextSibling", { get: function () { var s = this.parentNode.children; return s[s.indexOf(this) + 1] || null; } });
  Object.defineProperty(El.prototype, "href", {
    get: function () { var h = this.attrs.href; return h == null ? "" : new URL(h, PAGE).href; },
    set: function (v) { this.attrs.href = v; } });
  Object.defineProperty(El.prototype, "pathname", { get: function () { return this.attrs.href == null ? "" : new URL(this.attrs.href, PAGE).pathname; } });
  function walk(n, out) { n.children.forEach(function (c) { out.push(c); walk(c, out); }); return out; }
  var html = new El("html"), body = html.appendChild(new El("body"));
  var doc = {
    currentScript: { getAttribute: function () { return null; }, src: "http://ps5.test:2537/blep.js" },
    documentElement: html, body: body, readyState: "complete", hidden: false,
    createElement: function (t) { return new El(t); },
    addEventListener: function () {},
    querySelectorAll: function (sel) {
      return walk(html, []).filter(function (e) {
        if (sel === "[data-blep-all]") { return e.getAttribute("data-blep-all") !== null; }
        return (e.tagName === "A" && e.getAttribute("href") !== null) || e.getAttribute("data-blep-url") !== null;
      });
    }
  };
  w.calls = [];
  var sandbox = {
    document: doc, location: { protocol: "http:", href: PAGE },
    setTimeout: function (f, ms) { timers.push(f); return timers.length; },
    clearTimeout: function (id) { if (id) { timers[id - 1] = null; } },
    CustomEvent: function (type, init) { this.type = type; this.detail = init.detail; },
    Image: function () {}, console: console, Promise: Promise,
    fetch: function (url, o) {
      var call = { method: o.method, path: url.replace("http://ps5.test:2537", ""), body: o.body ? JSON.parse(o.body) : null };
      w.calls.push(call);
      return new Promise(function (ok, bad) {
        installer(call, function (obj) { ok({ json: function () { return Promise.resolve(obj); } }); }, bad);
      });
    }
  };
  sandbox.window = sandbox; sandbox.addEventListener = function () {};
  vm.createContext(sandbox);
  w.sandbox = sandbox; w.body = body; w.El = El;
  w.load = function () { vm.runInContext(SRC, sandbox); };
  w.tick = function () { return new Promise(function (r) { setImmediate(r); }).then(function () { return new Promise(function (r) { setImmediate(r); }); }); };
  w.timers = function () { var t = timers.filter(Boolean); timers.length = 0; t.forEach(function (f) { f(); }); return t.length; };
  w.add = function (tag, attrs, text) { var e = new El(tag), k; for (k in attrs) { e.setAttribute(k, attrs[k]); } e.textContent = text || ""; body.appendChild(e); return e; };
  w.buttons = function () { return walk(html, []).filter(function (e) { return e.tagName === "BUTTON" && e.getAttribute("data-blep-state"); })
    .concat(walk(html, []).filter(function (e) { return e.tagName === "BUTTON" && !e.getAttribute("data-blep-state") && e.getAttribute("data-blep-all") === null; }))
    .map(function (b) { return (b.getAttribute("data-blep-state") || "idle") + ":" + b.textContent + (b.disabled ? " [disabled]" : ""); }); };
  return w;
}

var results = [];
process.on("unhandledRejection", function (e) { check("nothing is thrown in blep.js", false, e.message); });
function check(name, ok, info) { results.push(ok); console.log((ok ? "ok   " : "FAIL ") + name + (info && !ok ? "\n       " + info : "")); }

async function ids_only_and_relative() {
  var jobs = [], n = 0;
  var w = world(function (c, ok) {
    if (c.method === "POST") { n++; jobs.unshift({ id: n, url: c.body.url, state: "downloading", done: 40, total: 100, error: null, message: "", paused: true }); ok({ ok: true, ids: [n] }); }
    else { ok({ jobs: jobs }); }
  });
  var b = w.add("button", { "data-blep-url": "/files/42/download", "data-blep-icon": "covers/42.png" }, "Get");
  w.load(); await w.tick();
  b.click(); await w.tick(); await w.tick();
  var post = w.calls.filter(function (c) { return c.method === "POST"; })[0];
  check("relative data-blep-url and data-blep-icon are sent whole", post.body.url === "http://nas.test/files/42/download" && post.body.icon === "http://nas.test/games/covers/42.png", JSON.stringify(post.body));
  check("an answer with only ids is followed; paused shows", b.getAttribute("data-blep-state") === "downloading" && b.textContent === "Paused 40%", w.buttons().join(" | "));
  jobs[0] = { id: 1, url: jobs[0].url, state: "failed", cancelled: true, done: 0, total: 0, error: null, message: "cancelled on the console" };
  w.timers(); await w.tick();
  check("cancelled on the console: the button offers it again", b.getAttribute("data-blep-state") === "idle" && !b.disabled && b.textContent === "Get", w.buttons().join(" | "));
  check("... and nothing is asked any more", w.timers() === 0);
}

async function install_all(answer, title, redraw) {
  var n = 0, pending = [];
  var w = world(function (c, ok, bad) {
    if (c.method === "POST") { pending.push(function () { answer(c, ok, bad, ++n); }); }
    else { ok({ jobs: [] }); }
  });
  var links = ["a", "b", "c", "d"].map(function (x) { return w.add("a", { href: "/games/" + x + ".pkg" }, x); });
  var all = w.add("button", { "data-blep-all": "" }, "all");
  w.load(); await w.tick();
  all.click(); await w.tick();
  if (redraw) {      /* the page draws its list again while the first link is being looked at */
    w.body.children.forEach(function (c) { c.parentNode = null; }); w.body.children.length = 0;
    links = ["a", "b", "c", "d"].map(function (x) { return w.add("a", { href: "/games/" + x + ".pkg" }, x); });
    all = w.add("button", { "data-blep-all": "" }, "all");
    w.sandbox.Blep.enhance(w.sandbox.document); await w.tick();
  }
  for (var i = 0; i < 8; i++) { while (pending.length) { pending.shift()(); } await w.tick(); await w.tick(); }
  var b = w.buttons();
  check(title, b.every(function (t) { return t.indexOf("checking") !== 0; }), b.join(" | ") + "   all: " + all.textContent + (all.disabled ? " [disabled]" : ""));
}

async function number_reused_after_restart() {
  var jobs = [];
  var w = world(function (c, ok) {
    if (c.method === "POST") { jobs.unshift({ id: 3, url: c.body.url, state: "downloading", done: 10, total: 100, error: null, message: "" }); ok({ ok: true, ids: [3] }); }
    else { ok({ jobs: jobs }); }
  });
  var a = w.add("a", { href: "/games/a.pkg" }, "a");
  w.load(); await w.tick();
  var b = w.body.children[1];
  b.click(); await w.tick(); await w.tick();
  /* blep starts again; somebody else's third link gets number 3 and is installed */
  jobs = [{ id: 3, url: "http://other.test/z.pkg", state: "done", done: 100, total: 100, error: null, message: "" }];
  w.timers(); await w.tick();
  check("blep started again: a kept number is not believed for another link (S-5)", b.getAttribute("data-blep-state") !== "done", "the button for a.pkg says: " + b.textContent);
}

async function lost_and_found() {
  var jobs = [], away = false;
  var w = world(function (c, ok, bad) {
    if (away) { bad(new Error("net")); return; }
    if (c.method === "POST") { jobs.unshift({ id: 1, url: c.body.url, state: "downloading", done: 10, total: 100, error: null, message: "" }); ok({ ok: true, ids: [1] }); }
    else { ok({ jobs: jobs }); }
  });
  w.add("a", { href: "/games/a.pkg" }, "a");
  w.load(); await w.tick();
  var b = w.body.children[1], lost;
  b.click(); await w.tick(); await w.tick();
  away = true;
  for (var i = 0; i < 4; i++) { w.timers(); await w.tick(); }
  lost = b.getAttribute("data-blep-state");
  away = false;
  b.click(); await w.tick(); await w.tick();
  check("blep stopped answering: a tap asks again", lost === "lost" && b.textContent === "Downloading 10%", lost + ", then " + b.textContent);
}

async function sent_while_the_list_is_on_its_way() {
  var jobs = [], held = null;
  var w = world(function (c, ok) {
    if (c.method === "POST") {
      jobs.unshift({ id: jobs.length + 1, url: c.body.url, state: "downloading", done: 10, total: 100, error: null, message: "" });
      ok({ ok: true, ids: [jobs[0].id] });
    } else {
      var then = jobs.slice();
      if (jobs.length === 1 && !held) { held = function () { ok({ jobs: then }); }; } else { ok({ jobs: then }); }
    }
  });
  w.add("a", { href: "/games/a.pkg" }, "a"); w.add("a", { href: "/games/b.pkg" }, "b");
  w.load(); await w.tick();
  var both = w.body.children.filter(function (n) { return n.tagName === "BUTTON"; });
  both[0].click(); await w.tick(); await w.tick();
  both[1].click(); await w.tick(); await w.tick();
  held(); await w.tick(); await w.tick();
  check("a list from before the second link says nothing about it",
        both[1].getAttribute("data-blep-state") === "downloading" || both[1].getAttribute("data-blep-state") === "queued",
        both[1].getAttribute("data-blep-state"));
}

async function two_buttons_cancelled_then_cleared() {
  var jobs = [];
  var w = world(function (c, ok) {
    if (c.method === "POST") { jobs.unshift({ id: 1, url: c.body.url, state: "done", done: 100, total: 100, error: null, message: "" }); ok({ ok: true, ids: [1] }); }
    else { ok({ jobs: jobs }); }
  });
  w.add("a", { href: "/games/a.pkg" }, "a"); w.add("a", { href: "/games/a.pkg" }, "a again");
  w.load(); await w.tick();
  var b1 = w.body.children[1], b2 = w.body.children[3];
  b1.click(); await w.tick(); await w.tick(); w.timers(); await w.tick();
  /* deleted on the console; the page is looked at again (a new link appears: resume) */
  jobs[0].installed = false;
  w.add("a", { href: "/games/new.pkg" }, "new");
  w.sandbox.Blep.enhance(w.sandbox.document); await w.tick(); await w.tick();
  jobs = [];           /* POST /api/clear from blep's page */
  for (var i = 0; i < 3; i++) { w.timers(); await w.tick(); }
  check("two buttons for one link, deleted on the console, list cleared: both offer it again", b1.getAttribute("data-blep-state") === "idle" && b2.getAttribute("data-blep-state") === "idle", w.buttons().join(" | "));
}

(async function () {
  await ids_only_and_relative();
  await install_all(function (c, ok, bad, n) { ok({ ok: true, ids: [n] }); }, "installAll, ids only: no button stays at checking");
  await install_all(function (c, ok, bad, n) { if (n === 2) { ok({ ok: false, error: "the server answered HTTP 404", code: "http_status", status: 404 }); } else { ok({ ok: true, ids: [n] }); } }, "installAll, the second refused: no button stays at checking");
  await install_all(function (c, ok, bad, n) { if (n === 2) { bad(new Error("net")); } else { ok({ ok: true, ids: [n] }); } }, "installAll, the console goes away at the second: no button stays at checking");
  await install_all(function (c, ok, bad, n) { ok({ ok: true, ids: [n] }); }, "installAll, the page is drawn again meanwhile: no button stays at checking", true);
  await install_all(function (c, ok, bad, n) { if (n === 2) { bad(new Error("net")); } else { ok({ ok: true, ids: [n] }); } }, "installAll, drawn again and the console goes away: no button stays at checking", true);
  await install_all(function (c, ok, bad, n) { if (n === 2) { ok(null); } else { ok({ ok: true, ids: [n] }); } }, "installAll, one answer is JSON null: no button stays at checking");
  await install_all(function (c, ok, bad, n) { if (n === 2) { ok({ ok: true, results: [] }); } else { ok({ ok: true, ids: [n] }); } }, "installAll, one answer has empty results: no button stays at checking");
  await number_reused_after_restart();
  await lost_and_found();
  await sent_while_the_list_is_on_its_way();
  await two_buttons_cancelled_then_cleared();
  var good = results.filter(Boolean).length;
  console.log(good + "/" + results.length + " passed");
  process.exit(good === results.length && good === 15 ? 0 : 1);
})();
