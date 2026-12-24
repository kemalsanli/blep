/* blep.js: "Install on PS5" buttons for any page that lists .pkg links.

   On a page served over plain http on your network:
     <script src="http://<console>:2537/blep.js"></script>
   Or host a copy yourself and say where the console is:
     <script src="/js/blep.js" data-console="192.168.1.50:2537"></script>
     <script src="/js/blep.js" data-console="/blep"></script>   (a reverse proxy)

   Every link whose path ends in .pkg, and every element with data-blep-url,
   gets a button that installs it and shows the progress in place. A
   <button data-blep-url="..."> is used as it is: blep.js only changes its
   text, data-blep-state and the CSS variable --blep-progress, so it keeps
   the page's own look; with data-blep-label="off" it leaves the text alone
   too (an icon button) and puts the state in the tooltip and aria-label.
   Optional attributes: data-blep-name, data-blep-icon, data-blep="off"
   (skip). An element with data-blep-all becomes an
   "Install all" button.
   Script use: Blep.install(url or [urls], {name, icon}) returns a Promise of
   blep's answer; Blep.enhance(root) adds buttons; every change fires a
   bubbling "blep:state" event on the link. docs/INTEGRATION.md has more.

   Plain ES5, so it also runs in the PS5's own browser.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: MIT
   Copy it into any project, with these lines; the license's text:
   https://github.com/kemalsanli/blep/blob/main/LICENSES/MIT.txt  */

(function () {
  "use strict";

  if (window.Blep && window.Blep.version) {
    window.Blep.enhance(document);   /* loaded again: just look for new links */
    return;
  }

  var script = document.currentScript;
  var base = consoleBase();
  var items = [];        /* {link, button, url, state, job} */
  var known = {};        /* url -> the last state shown, for redrawn lists */
  var timer = null;
  var asking = false;       /* GET /api/jobs is on its way */
  var failures = 0;
  var observer = null;

  var TEXT = {
    idle: "Install on PS5",
    checking: "Checking\u2026",
    captcha: "Check on the TV",
    waiting: "Server busy\u2026",
    queued: "Queued",
    starting: "Starting\u2026",
    installing: "Installing\u2026",
    done: "Installed \u2713",
    handed: "Sent to PS5 \u2713",
    link: "Install via blep \u2197",
    unreachable: "Can't reach PS5 \u00b7 Retry",
    lost: "Status unavailable"
  };
  var FINAL = { done: 1, handed: 1, failed: 1 };

  function consoleBase() {
    var given = script && script.getAttribute("data-console");
    var m;

    if (given) {
      given = given.replace(/\/+$/, "");
      return /^https?:\/\//i.test(given) || given.charAt(0) === "/" ? given : "http://" + given;
    }
    m = script && script.src && /^(https?:\/\/[^\/?#]+)/i.exec(script.src);
    return m ? m[1] : "http://127.0.0.1:2537";
  }

  /* ---- talking to blep ---------------------------------------------------- */

  function request(method, path, body) {
    var options = { method: method, cache: "no-store" };

    if (body) {
      options.headers = { "Content-Type": "application/json" };
      options.body = JSON.stringify(body);
    }
    return fetch(base + path, options).then(function (r) { return r.json(); });
  }

  /* blep.install(url or urls, {name, icon}): resolves to blep's answer,
     rejects when blep cannot be reached. */
  function install(urls, opts) {
    var body = {};

    opts = opts || {};
    if (typeof urls === "string") {
      body.url = urls;
      if (opts.name) { body.name = opts.name; }
      if (opts.icon) { body.icon = opts.icon; }
    } else {
      body.urls = urls;
    }
    return request("POST", "/api/install", body);
  }

  /* An https page cannot reach an http console in most browsers. */
  function blockedByBrowser() {
    return location.protocol === "https:" && /^http:/i.test(base);
  }

  /* ---- buttons ------------------------------------------------------------ */

  function size(n) {
    var units = ["B", "KB", "MB", "GB", "TB"];
    var i = Math.min(units.length - 1, Math.floor(Math.log(Math.max(n, 1)) / Math.log(1024)));
    var v = n / Math.pow(1024, i);
    return (v >= 100 || i === 0 ? v.toFixed(0) : v.toFixed(1)) + " " + units[i];
  }

  /* A short text for the button and a longer one for its tooltip. */
  function refusal(r) {
    switch (r.code) {
      case "no_space":
        return ["Not enough space", "Needs " + size(r.needed) + ", " + size(r.free) + " free on the PS5."];
      case "not_package":
        return ["Not a package", r.error];
      case "http_status":
        return ["Link answered " + r.status, "The PS5 cannot open this link (HTTP " + r.status +
                "). It needs a link without a login."];
      case "unreachable":
        return ["PS5 can't reach the link", r.error];
    }
    return ["Not installed", r.error || "Refused."];
  }

  /* Show a state on an item, and on any button drawn again for the same link
     meanwhile (a list redrawn while a request was on its way). */
  function show(item, state, text, detail, job) {
    paint(item, state, text, detail, job);
    items.forEach(function (other) {
      if (other !== item && other.url === item.url) { paint(other, state, text, detail, item.job); }
    });
  }

  function paint(item, state, text, detail, job) {
    var b = item.button;
    var pct = job && job.total ? Math.min(100, Math.floor(job.done * 100 / job.total)) : -1;
    var bad = state === "refused" || state === "failed" || state === "unreachable";

    item.state = state;
    if (job) { item.job = job; }
    known[item.url] = { state: state, text: text, detail: detail, job: item.job };
    if (state === "downloading") {
      text = (job && job.paused ? "Paused " : "Downloading ") + (pct >= 0 ? pct + "%" : "\u2026");
    }
    text = text || (state === "idle" ? item.idleText : TEXT[state]) || state;
    if (item.keepLabel) {
      b.title = state === "idle" ? item.idleTitle : text + (detail ? ": " + detail : "");
      b.setAttribute("aria-label", b.title);
    } else {
      if (b.textContent !== text) { b.textContent = text; }
      b.title = detail || "";
    }
    b.disabled = !(state === "idle" || bad || state === "lost" || state === "link");
    b.setAttribute("data-blep-state", state);
    if (b.style.setProperty) {
      b.style.setProperty("--blep-progress", state === "downloading" && pct >= 0 ? pct + "%" : "");
    }
    if (!item.own) {
      /* Disabled buttons are greyed by the browser; keep the state readable. */
      b.style.color = bad ? "#d33" : "inherit";
      b.style.opacity = "1";
      b.style.backgroundImage = state === "downloading" && pct >= 0 ?
        "linear-gradient(to right, rgba(76,141,255,.25) " + pct + "%, transparent " + pct + "%)" : "";
    }

    try {
      item.link.dispatchEvent(new CustomEvent("blep:state", {
        bubbles: true,
        detail: { state: state, text: text, detail: detail || "", job: job || null }
      }));
    } catch (e) {}
    updateAll();
  }

  /* The console does not have it: it was installed and then deleted there, or
     the user cancelled it, here or under Downloads. The button offers it again. */
  function deleted(job) {
    return job.state === "done" ? job.installed === false : job.state === "failed" && job.cancelled === true;
  }

  function fromJob(item, job) {
    var text = null, detail = job.message || "";

    if (deleted(job)) {
      item.job = null;
      show(item, "idle");
      return;
    }
    if (job.state === "failed") {
      text = "Failed \u00b7 Retry";
      detail = (job.message || "The install failed") + (job.error ? " (" + job.error + ")" : "");
    } else if (job.state === "handed") {
      detail = "Check Downloads on the PS5.";
    }
    show(item, job.state, text, detail, job);
  }

  function makeButton(link) {
    var b = document.createElement("button");

    b.type = "button";
    b.className = "blep-install";
    b.style.marginLeft = "0.5em";
    b.style.padding = "0.1em 0.6em";
    b.style.font = "inherit";
    b.style.fontSize = "0.9em";
    b.style.borderRadius = "6px";
    b.style.border = "1px solid currentColor";
    b.style.background = "transparent";
    b.style.color = "inherit";
    b.style.cursor = "pointer";
    b.textContent = TEXT.idle;
    link.parentNode.insertBefore(b, link.nextSibling);
    return b;
  }

  /* The console needs whole addresses: "/files/42" is read as in a link. */
  function whole(address) {
    var a = document.createElement("a");

    if (!address) { return ""; }
    a.href = address;
    return a.href;
  }

  function urlOf(el) {
    return whole(el.getAttribute("data-blep-url")) || el.href;
  }

  function isPackage(el) {
    if (el.getAttribute("data-blep") === "off" || el.getAttribute("data-blep-seen")) { return false; }
    if (el.getAttribute("data-blep-url")) { return true; }
    return el.tagName === "A" && el.href && /\.pkg$/i.test(el.pathname || "");
  }

  function enhance(root) {
    var found = (root || document).querySelectorAll("a[href], [data-blep-url]");
    var added = 0, i, el, item, last;

    /* Pages that redraw their lists leave old buttons behind: forget them. */
    items = items.filter(function (it) { return document.documentElement.contains(it.button); });

    for (i = 0; i < found.length; i++) {
      el = found[i];
      if (!isPackage(el)) { continue; }
      el.setAttribute("data-blep-seen", "1");
      item = { link: el, url: urlOf(el), state: "idle", job: null, own: el.tagName === "BUTTON" };
      item.button = item.own ? el : makeButton(el);
      item.idleText = item.own ? el.textContent : TEXT.idle;
      item.keepLabel = item.own && el.getAttribute("data-blep-label") === "off";
      item.idleTitle = el.title || TEXT.idle;
      item.button.addEventListener("click", onClick(item));
      items.push(item);
      last = known[item.url];
      if (last && last.state !== "idle") {
        /* the same link drawn again: carry its state over at once */
        item.job = last.job;
        show(item, last.state, last.text, last.detail, last.job);
      }
      /* new here, or installed then and deleted since: blep knows */
      if (item.state === "idle" || item.state === "done") { added++; }
    }
    /* Not poll() at once: this also runs after each change that blep.js
       makes to its own buttons. */
    if (added) { resume(); } else if (!timer && !asking) { poll(); }
    allButtons();
    return added;
  }

  /* Drop the old job of a link, on every button drawn for it. */
  function forget(item) {
    items.forEach(function (other) { if (other.url === item.url) { other.job = null; } });
    item.job = null;
  }

  function onClick(item) {
    return function () {
      if (item.state === "link") {
        if (!window.open(installPage(item), "blep")) { location.href = installPage(item); }
        return;
      }
      if (item.state === "lost") {
        failures = 0;
        show(item, "checking");
        poll();
        return;
      }
      forget(item);   /* a new try: the old job no longer speaks for it */
      show(item, "checking");
      send(item).then(function (res) {
        answered(item, res);
      }, function () {
        unreachable(item);
      });
    };
  }

  function send(item) {
    return install(item.url, {
      name: item.link.getAttribute("data-blep-name") || "",
      icon: whole(item.link.getAttribute("data-blep-icon"))
    });
  }

  /* One answer for one item: a job to follow, or a refusal. "results" is
     blep's own; the standard has only "ids". */
  function answered(item, res) {
    res = res || {};
    var result = !res.ok ? res : res.results ? res.results[0] : { id: (res.ids || [])[0] };

    if (result && result.id) {
      item.job = { id: result.id };
      show(item, "queued", null, result.duplicate ? "Already on its way to the PS5." : "");
      poll();
    } else {
      var t = refusal(result || res || {});
      show(item, "refused", t[0], t[1]);
    }
  }

  /* The link, name and cover of an item as query fields. */
  function fields(item) {
    var q = "url=" + encodeURIComponent(item.url);
    var name = item.link.getAttribute("data-blep-name");
    var icon = whole(item.link.getAttribute("data-blep-icon"));

    if (name) { q += "&name=" + encodeURIComponent(name); }
    if (icon) { q += "&icon=" + encodeURIComponent(icon); }
    return q;
  }

  function installPage(item) {
    return base + "/install?" + fields(item);
  }

  /* Whether this page can load images from blep: its logo loads. */
  function logoLoads(done) {
    var img = new Image();

    img.onload = function () { done(true); };
    img.onerror = function () { done(false); };
    img.src = base + "/favicon.svg?t=" + new Date().getTime();
  }

  /* An https page whose browser blocks requests to an http console may still
     load images from it (the PS5's browser does): GET /api/install as an
     image. It loads when blep took the link; the PS5 then shows the download.
     It fails both when blep refused the link (the TV says why) and when the
     browser blocks the image too: the logo tells the two apart. */
  function viaImage(item) {
    var img = new Image();

    img.onload = function () {
      show(item, "handed", null, "The PS5 shows the download under Downloads.");
    };
    img.onerror = function () {
      logoLoads(function (reachable) {
        if (reachable) {
          show(item, "refused", "Not installed", "The PS5 shows why on the TV.");
        } else {
          show(item, "link", null, "This page cannot reach the PS5 itself: open blep's page to install.");
        }
      });
    };
    img.src = base + "/api/install?as=image&" + fields(item) + "&t=" + new Date().getTime();
  }

  /* blep did not answer. When the browser blocked the request, it was never
     sent: install through an image instead. */
  function unreachable(item) {
    if (blockedByBrowser()) {
      viaImage(item);
      return;
    }
    show(item, "unreachable", null, "Start blep on the PS5 and check that it is on this network.");
  }

  /* ---- following jobs ----------------------------------------------------- */

  function active() {
    for (var i = 0; i < items.length; i++) {
      if (items[i].job && items[i].job.id && !FINAL[items[i].state] && items[i].state !== "lost") {
        return true;
      }
    }
    return false;
  }

  function poll() {
    clearTimeout(timer);
    timer = null;
    if (!active() || document.hidden) { return; }
    asking = true;
    var had = {};            /* a link sent after this is not in the answer yet */
    items.forEach(function (item) { if (item.job && item.job.id) { had[item.job.id] = true; } });
    request("GET", "/api/jobs").then(function (data) {
      var byId = {};
      asking = false;
      (data.jobs || []).forEach(function (j) { byId[j.id] = j; });
      failures = 0;
      items.forEach(function (item) {
        if (!item.job || !item.job.id || FINAL[item.state]) { return; }
        var job = byId[item.job.id];
        /* the numbers start again when blep does */
        if (job && (!item.job.url || item.job.url === job.url)) {
          fromJob(item, job);
        } else if (had[item.job.id]) {
          show(item, "handed", null, "Check Downloads on the PS5.");
        }
      });
      if (active()) { timer = setTimeout(poll, 2000); }
    }, function () {
      asking = false;
      if (++failures >= 3) {
        items.forEach(function (item) {
          if (item.job && item.job.id && !FINAL[item.state]) {
            show(item, "lost", null, "blep stopped answering; the PS5 keeps downloading. Tap to check again.");
          }
        });
        return;
      }
      timer = setTimeout(poll, 5000);
    });
  }

  /* After a reload: show what blep already has for these links. */
  function resume() {
    request("GET", "/api/jobs").then(function (data) {
      var byUrl = {};
      (data.jobs || []).forEach(function (j) { if (!byUrl[j.url]) { byUrl[j.url] = j; } });
      items.forEach(function (item) {
        var job = byUrl[item.url];
        if (!job) { return; }
        if (deleted(job) ? item.state === "done" : item.state === "idle" && job.state !== "failed") {
          fromJob(item, job);
        }
      });
      poll();
    }, function () {});
  }

  /* Back on this page: what it calls installed can be deleted by now. */
  function back() {
    var asked = items.some(function (item) { return item.state === "done" && item.job && item.job.id; });

    if (document.hidden) { return; }
    poll();
    if (!asked) { return; }
    request("GET", "/api/jobs").then(function (data) {
      var gone = {};
      (data.jobs || []).forEach(function (j) { if (deleted(j)) { gone[j.id] = j; } });
      items.forEach(function (item) {
        if (item.state === "done" && item.job && gone[item.job.id]) { fromJob(item, gone[item.job.id]); }
      });
    }, function () {});
  }

  document.addEventListener("visibilitychange", back);
  window.addEventListener("focus", back);

  /* ---- "Install all" ------------------------------------------------------ */

  var alls = [];

  function allButtons() {
    var found = document.querySelectorAll("[data-blep-all]");

    for (var i = 0; i < found.length; i++) {
      if (found[i].getAttribute("data-blep-seen")) { continue; }
      found[i].setAttribute("data-blep-seen", "1");
      found[i].addEventListener("click", installAll);
      alls.push(found[i]);
    }
    updateAll();
  }

  function updateAll() {
    var waiting = 0, done = 0, refused = 0, moving = 0;

    items.forEach(function (item) {
      if (item.state === "idle") { waiting++; }
      else if (item.state === "done" || item.state === "handed") { done++; }
      else if (item.state === "refused" || item.state === "failed" ||
               item.state === "unreachable" || item.state === "link") { refused++; }
      else { moving++; }
    });
    alls.forEach(function (el) {
      var parts = [];
      if (waiting) {
        el.textContent = "Install all (" + waiting + ") on PS5";
        el.disabled = false;
        return;
      }
      if (done) { parts.push(done + " installed"); }
      if (moving) { parts.push(moving + " on the way"); }
      if (refused) { parts.push(refused + " not installed"); }
      el.textContent = parts.join(" \u00b7 ") || "Install all on PS5";
      el.disabled = true;
    });
  }

  /* One after another: each link is looked at before the next is sent. */
  function installAll() {
    var todo = items.filter(function (item) { return item.state === "idle"; });

    function next() {
      var item = todo.shift();

      if (!item) { return; }
      send(item).then(function (res) {
        answered(item, res);
        next();
      }, function () {
        unreachable(item);
        todo.splice(0).forEach(unreachable);
      });
    }
    todo.forEach(function (item) { forget(item); show(item, "checking"); });
    next();
  }

  /* ---- start -------------------------------------------------------------- */

  window.Blep = {
    version: 1,
    base: base,
    install: install,
    enhance: enhance
  };

  function start() {
    enhance(document);
    if (window.MutationObserver && !observer) {
      var pending = null;
      observer = new MutationObserver(function () {
        clearTimeout(pending);
        pending = setTimeout(function () { enhance(document); }, 100);
      });
      observer.observe(document.body, { childList: true, subtree: true });
    }
  }

  if (document.readyState === "loading") {
    document.addEventListener("DOMContentLoaded", start);
  } else {
    start();
  }
})();
