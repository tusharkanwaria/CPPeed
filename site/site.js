// CPPeed site: theme toggle, and Figure 1, a price ladder run by a small price-time
// matching engine with the ITCH messages it would publish.
(function () {
  "use strict";

  // ---- theme ---------------------------------------------------------------------
  var root = document.documentElement;
  var themeButton = document.getElementById("theme");
  var themeListeners = [];
  function setTheme(t, save) {
    root.setAttribute("data-theme", t);
    themeButton.textContent = t === "dark" ? "Light mode" : "Dark mode";
    themeButton.setAttribute("aria-pressed", t === "dark" ? "true" : "false");
    if (save) { try { localStorage.setItem("cppeed-theme", t); } catch (e) {} }
    themeListeners.forEach(function (f) { f(); });
  }
  setTheme(root.getAttribute("data-theme") === "dark" ? "dark" : "light", false);
  themeButton.addEventListener("click", function () {
    setTheme(root.getAttribute("data-theme") === "dark" ? "light" : "dark", true);
  });

  // ---- Figure 1 ------------------------------------------------------------------
  var canvas = document.getElementById("book");
  var toggle = document.getElementById("book-toggle");
  var statsEl = document.getElementById("book-stats");
  if (!canvas || !canvas.getContext) return;
  var ctx = canvas.getContext("2d");

  // Prices in cents. A side: price -> array of {id, qty} in time priority.
  var bids = new Map(), asks = new Map(), where = new Map();
  var nextRef = 48211, nextMatch = 1;
  var log = [], flashes = new Map();
  var counts = { messages: 0, trades: 0 };
  var seed = 20270101;
  function rand() { // xorshift: the same session on every visit
    seed ^= seed << 13; seed ^= seed >>> 17; seed ^= seed << 5;
    return ((seed >>> 0) % 1000000) / 1000000;
  }
  function randInt(a, b) { return a + Math.floor(rand() * (b - a + 1)); }
  function bestBid() { var b = -Infinity; bids.forEach(function (q, p) { if (p > b) b = p; }); return b; }
  function bestAsk() { var a = Infinity; asks.forEach(function (q, p) { if (p < a) a = p; }); return a; }
  function px(c) { return (c / 100).toFixed(2); }
  function sideMap(s) { return s === "B" ? bids : asks; }

  function publish(type, text) {
    log.push({ type: type, text: text });
    if (log.length > 40) log.shift();
    counts.messages++;
  }
  function rest(side, price, qty) {
    var ref = nextRef++;
    var m = sideMap(side);
    if (!m.has(price)) m.set(price, []);
    m.get(price).push({ id: ref, qty: qty });
    where.set(ref, { side: side, price: price });
    publish("A", "A  " + ref + "  " + side + "  " + String(qty).padStart(4) + "  " + px(price));
  }
  // Price-time: best price first, then arrival order at that price.
  function take(side, limit, qty) {
    var opp = side === "B" ? asks : bids;
    while (qty > 0 && opp.size) {
      var best = side === "B" ? bestAsk() : bestBid();
      if (limit !== null && (side === "B" ? best > limit : best < limit)) break;
      var q = opp.get(best);
      while (qty > 0 && q.length) {
        var o = q[0], f = Math.min(qty, o.qty);
        o.qty -= f; qty -= f;
        publish("E", "E  " + o.id + "  " + String(f).padStart(4) + "  match " + nextMatch++);
        counts.trades++;
        flashes.set(best, 1);
        if (o.qty === 0) { q.shift(); where.delete(o.id); }
      }
      if (!q.length) opp.delete(best);
    }
    return qty;
  }
  function cancel(ref, partial) {
    var w = where.get(ref);
    if (!w) return;
    var m = sideMap(w.side), q = m.get(w.price);
    for (var i = 0; i < q.length; i++) {
      if (q[i].id !== ref) continue;
      if (partial && q[i].qty > 100) {
        var cut = 100 * randInt(1, Math.floor(q[i].qty / 100) - 1 || 1);
        if (cut >= q[i].qty) cut = q[i].qty - 100;
        q[i].qty -= cut;
        publish("X", "X  " + ref + "  " + String(cut).padStart(4));
      } else {
        q.splice(i, 1);
        where.delete(ref);
        if (!q.length) m.delete(w.price);
        publish("D", "D  " + ref);
      }
      return;
    }
  }

  var mid = 5096;
  function step() {
    var bb = bestBid(), ba = bestAsk();
    if (isFinite(bb) && isFinite(ba)) mid = Math.round((bb + ba) / 2);
    var r = rand(), size = 100 * randInt(1, 8);
    var side = rand() < 0.5 ? "B" : "S";
    if (where.size > 150) r = 0.75 + r * 0.25; // keep the book from growing without bound
    if (r < 0.56) { // passive: a few ticks behind the touch, nearer ones more often
      var off = Math.floor(-Math.log(1 - rand() * 0.999) * 2.2);
      var p;
      if (side === "B") p = (isFinite(ba) ? Math.min(ba - 1, mid) : mid) - off;
      else p = (isFinite(bb) ? Math.max(bb + 1, mid) : mid) + off;
      rest(side, p, size);
    } else if (r < 0.7) { // marketable: takes at the touch, sometimes a level more
      var limit = side === "B" ? (isFinite(ba) ? ba + randInt(0, 1) : null) : (isFinite(bb) ? bb - randInt(0, 1) : null);
      if (limit === null) return;
      var left = take(side, limit, size);
      if (left > 0 && rand() < 0.35) rest(side, limit, left); // day order: the rest rests
    } else if (where.size) { // cancel a resting order (recent ones more often), now and then in part
      var keys = Array.from(where.keys());
      var pick = keys[Math.floor(Math.pow(rand(), 0.6) * keys.length)];
      cancel(pick, rand() < 0.22);
    }
  }
  // Books before the open.
  for (var k = 0; k < 14; k++) { rest("B", 5095 - Math.floor(k / 2), 100 * randInt(1, 6)); rest("S", 5097 + Math.floor(k / 2), 100 * randInt(1, 6)); }
  log.length = 0; counts.messages = 0;

  // ---- drawing -------------------------------------------------------------------
  var colors = {};
  function readColors() {
    var cs = getComputedStyle(root);
    ["paper", "ink", "text", "muted", "hair", "panel", "bid", "ask", "flash"].forEach(function (n) {
      colors[n] = cs.getPropertyValue("--" + n).trim();
    });
  }
  readColors();
  themeListeners.push(function () { readColors(); draw(); });

  var W = 0, H = 0, dpr = 1;
  function resize() {
    var rect = canvas.getBoundingClientRect();
    dpr = Math.min(window.devicePixelRatio || 1, 2);
    W = Math.max(280, Math.round(rect.width));
    H = Math.round(rect.height);
    canvas.width = W * dpr;
    canvas.height = H * dpr;
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    draw();
  }

  function levelQty(m, p) {
    var q = m.get(p);
    if (!q) return [0, 0];
    var s = 0;
    for (var i = 0; i < q.length; i++) s += q[i].qty;
    return [s, q.length];
  }

  function draw() {
    if (!W) return;
    ctx.clearRect(0, 0, W, H);
    var showLog = W >= 560;
    var ladderW = showLog ? Math.round(W * 0.6) : W;
    var rows = 18, top = 34, rowH = Math.floor((H - top - 12) / rows);
    var bb = bestBid(), ba = bestAsk();
    var centre = isFinite(bb) && isFinite(ba) ? Math.round((bb + ba) / 2) : mid;
    var hi = centre + rows / 2 - 1;
    var priceW = 64, half = Math.floor((ladderW - priceW - 24) / 2);
    var xPrice = 12 + half, xBidEnd = xPrice, xAskStart = xPrice + priceW;
    var maxQty = 1;
    for (var r = 0; r < rows; r++) {
      var p = hi - r;
      maxQty = Math.max(maxQty, levelQty(bids, p)[0], levelQty(asks, p)[0]);
    }
    maxQty = Math.max(maxQty, 1200);

    ctx.font = "600 12.5px Archivo, system-ui, sans-serif";
    ctx.fillStyle = colors.muted;
    ctx.textBaseline = "middle";
    ctx.textAlign = "right";
    ctx.fillText("Bid shares", xBidEnd - 6, 18);
    ctx.textAlign = "center";
    ctx.fillText("Price", xPrice + priceW / 2, 18);
    ctx.textAlign = "left";
    ctx.fillText("Ask shares", xAskStart + 6, 18);

    for (r = 0; r < rows; r++) {
      p = hi - r;
      var y = top + r * rowH;
      var f = flashes.get(p) || 0;
      if (f > 0) {
        ctx.globalAlpha = 0.45 * f;
        ctx.fillStyle = colors.flash;
        ctx.fillRect(12, y, ladderW - 24, rowH - 1);
        ctx.globalAlpha = 1;
      }
      ctx.fillStyle = colors.hair;
      ctx.fillRect(12, y + rowH - 1, ladderW - 24, 1);
      var b = levelQty(bids, p), a = levelQty(asks, p);
      var barH = Math.max(4, rowH - 9);
      if (b[0]) {
        var wb = Math.max(2, Math.round((half - 48) * b[0] / maxQty));
        ctx.fillStyle = colors.bid;
        ctx.fillRect(xBidEnd - 4 - wb, y + (rowH - barH) / 2, wb, barH);
        ctx.fillStyle = colors.text;
        ctx.font = "500 12px Archivo, system-ui, sans-serif";
        ctx.textAlign = "right";
        ctx.fillText(b[0].toLocaleString("en-US"), xBidEnd - 8 - wb, y + rowH / 2);
      }
      if (a[0]) {
        var wa = Math.max(2, Math.round((half - 48) * a[0] / maxQty));
        ctx.fillStyle = colors.ask;
        ctx.fillRect(xAskStart + 4, y + (rowH - barH) / 2, wa, barH);
        ctx.fillStyle = colors.text;
        ctx.font = "500 12px Archivo, system-ui, sans-serif";
        ctx.textAlign = "left";
        ctx.fillText(a[0].toLocaleString("en-US"), xAskStart + 8 + wa, y + rowH / 2);
      }
      var isBest = p === bb || p === ba;
      ctx.font = (isBest ? "700 " : "500 ") + "13px Archivo, system-ui, sans-serif";
      ctx.fillStyle = p === bb ? colors.bid : p === ba ? colors.ask : colors.muted;
      ctx.textAlign = "center";
      ctx.fillText(px(p), xPrice + priceW / 2, y + rowH / 2);
    }

    if (showLog) {
      var x0 = ladderW + 6;
      ctx.fillStyle = colors.hair;
      ctx.fillRect(ladderW, 10, 1, H - 20);
      ctx.font = "600 12.5px Archivo, system-ui, sans-serif";
      ctx.fillStyle = colors.muted;
      ctx.textAlign = "left";
      ctx.fillText("ITCH 5.0 out", x0 + 8, 18);
      var lines = Math.floor((H - top - 12) / 20);
      var shown = log.slice(-lines);
      ctx.font = "400 12px 'Plex Mono', ui-monospace, monospace";
      for (var i = 0; i < shown.length; i++) {
        var e = shown[i], yy = top + 10 + i * 20;
        var age = shown.length - 1 - i;
        ctx.globalAlpha = Math.max(0.35, 1 - age * 0.045);
        ctx.fillStyle = e.type === "E" ? colors.ink : colors.text;
        if (e.type === "E") ctx.font = "500 12px 'Plex Mono', ui-monospace, monospace";
        ctx.fillText(e.text, x0 + 8, yy);
        if (e.type === "E") ctx.font = "400 12px 'Plex Mono', ui-monospace, monospace";
      }
      ctx.globalAlpha = 1;
    }
  }

  function updateStats() {
    statsEl.textContent = counts.messages.toLocaleString("en-US") + " messages, " +
      counts.trades.toLocaleString("en-US") + " executions, " + where.size + " orders resting";
  }

  // ---- running -------------------------------------------------------------------
  var reduceMotion = window.matchMedia && matchMedia("(prefers-reduced-motion: reduce)").matches;
  var running = !reduceMotion, visible = true, raf = 0, last = 0, acc = 0;
  var stepMs = 140;
  function frame(t) {
    raf = 0;
    if (!running || !visible) return;
    if (!last) last = t;
    acc += Math.min(t - last, 500);
    last = t;
    var stepped = false;
    while (acc >= stepMs) { step(); acc -= stepMs; stepped = true; }
    var fading = false;
    flashes.forEach(function (v, p) {
      var n = v - 0.035;
      if (n <= 0) flashes.delete(p); else { flashes.set(p, n); fading = true; }
    });
    if (stepped || fading) { draw(); updateStats(); }
    raf = requestAnimationFrame(frame);
  }
  function start() { if (!raf && running && visible) { last = 0; raf = requestAnimationFrame(frame); } }
  function setRunning(on) {
    running = on;
    toggle.textContent = on ? "Pause" : "Play";
    toggle.setAttribute("aria-pressed", on ? "false" : "true");
    if (on) start();
  }
  toggle.addEventListener("click", function () { setRunning(!running); });

  if (reduceMotion) { for (var s = 0; s < 120; s++) step(); flashes.clear(); }
  if ("IntersectionObserver" in window) {
    new IntersectionObserver(function (entries) {
      visible = entries[0].isIntersecting;
      start();
    }).observe(canvas);
  }
  if ("ResizeObserver" in window) new ResizeObserver(resize).observe(canvas);
  else window.addEventListener("resize", resize);
  resize();
  updateStats();
  setRunning(running);
  if (document.fonts && document.fonts.ready) document.fonts.ready.then(draw);
})();
