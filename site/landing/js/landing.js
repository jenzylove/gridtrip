/* GridTrip landing. Every animated value comes from assets/runs.json, which
   site/landing/extract_runs.py cuts from runs recorded on QNX (OS 8.0.5 on AWS Graviton3 since 13 December 2026). */
(function () {
  'use strict';
  const root = document.documentElement;
  const $ = (id) => document.getElementById(id);
  const reduce = window.matchMedia('(prefers-reduced-motion: reduce)');
  const still = () => reduce.matches;
  const css = (name) => getComputedStyle(root).getPropertyValue(name).trim();
  const redraws = [];

  /* ---------------------------------------------------------------- theme */
  $('themeBtn').addEventListener('click', () => {
    root.dataset.theme = root.dataset.theme === 'light' ? 'dark' : 'light';
    try { localStorage.setItem('gt-theme', root.dataset.theme); } catch (e) { /* no storage */ }
    document.querySelector('meta[name="theme-color"]').setAttribute('content', css('--bg'));
    redraws.forEach((f) => f());
  });

  /* ------------------------------------------------------------------ nav */
  const nav = $('nav');
  const onScroll = () => nav.classList.toggle('scrolled', window.scrollY > 12);
  window.addEventListener('scroll', onScroll, { passive: true });
  onScroll();
  const links = [...document.querySelectorAll('.nav-links a')];
  if ('IntersectionObserver' in window) {
    const io = new IntersectionObserver((es) => {
      es.forEach((e) => {
        if (!e.isIntersecting) return;
        links.forEach((a) => a.classList.toggle('on', a.getAttribute('href') === '#' + e.target.id));
      });
    }, { rootMargin: '-45% 0px -50% 0px' });
    ['how', 'lockout', 'proof', 'qnx', 'security', 'faq'].forEach((id) => $(id) && io.observe($(id)));
  }

  /* --------------------------------------------------------- reveal, count */
  const counted = new WeakSet();
  function countUp(el) {
    if (counted.has(el)) return;
    counted.add(el);
    const to = parseFloat(el.dataset.to), dec = +(el.dataset.dec || 0);
    const fmt = (v) => v.toFixed(dec);
    if (still() || to === 0 || dec > 0) { el.textContent = fmt(to); return; }
    const t0 = performance.now(), dur = 1400;
    const step = (now) => {
      const k = Math.min(1, (now - t0) / dur), e = 1 - Math.pow(1 - k, 4);
      el.textContent = fmt(Math.round(to * e));
      if (k < 1) requestAnimationFrame(step); else el.textContent = fmt(to);
    };
    el.textContent = fmt(0);
    requestAnimationFrame(step);
  }
  const reveals = [...document.querySelectorAll('.reveal')];
  // siblings that arrive together come in one after another
  reveals.forEach((el) => {
    const sib = [...el.parentElement.children].filter((c) => c.classList.contains('reveal'));
    const i = sib.indexOf(el);
    if (sib.length > 1 && i > 0) el.style.setProperty('--d', Math.min(i, 6) * 0.08 + 's');
  });
  function show(el) { el.classList.add('in'); el.querySelectorAll('.count').forEach(countUp); }
  if ('IntersectionObserver' in window && !still()) {
    const io = new IntersectionObserver((es) => {
      es.forEach((e) => { if (e.isIntersecting) { show(e.target); io.unobserve(e.target); } });
    }, { rootMargin: '0px 0px -12% 0px', threshold: 0.08 });
    reveals.forEach((el) => io.observe(el));
  } else reveals.forEach(show);

  /* -------------------------------------------------------- canvas helper */
  function fit(cv) {
    const r = cv.getBoundingClientRect(), dpr = Math.min(window.devicePixelRatio || 1, 2);
    const w = Math.max(1, Math.round(r.width)), h = Math.max(1, Math.round(r.height));
    if (cv.width !== w * dpr || cv.height !== h * dpr) { cv.width = w * dpr; cv.height = h * dpr; }
    const g = cv.getContext('2d');
    g.setTransform(dpr, 0, 0, dpr, 0, 0);
    return { g, w, h };
  }
  const monoFont = (px) => '600 ' + px + 'px "Overpass Mono", ui-monospace, monospace';

  // run a frame loop only while the element is on screen and the tab is visible
  function onScreen(el, cb) {
    let vis = false;
    if ('IntersectionObserver' in window) {
      new IntersectionObserver((es) => { vis = es[0].isIntersecting; cb(vis && !document.hidden); }, { threshold: 0.01 }).observe(el);
    } else { vis = true; cb(true); }
    document.addEventListener('visibilitychange', () => cb(vis && !document.hidden));
  }

  /* ================================================================ HERO */
  function hero(H) {
    const scene = $('scene'), sld = $('sld'), cv = $('scope');
    const W = H.wave, fs = W.fs, F = W.fault_at_ms, M = H.marks_ms;
    const recEnd = W.ia.length / fs * 1000;          // 200 ms of the relay's record
    const steps = [...$('steps').children];
    const after = Math.round(H.load_after_a.reduce((a, b) => a + b, 0) / 3 * 10) / 10;

    // km ticks on the line: 0 to 10 km between x 220 and 580
    const ticks = $('kmTicks'), ns = 'http://www.w3.org/2000/svg';
    for (let k = 0; k <= 10; k += 2) {
      const x = 220 + k * 36;
      const l = document.createElementNS(ns, 'line');
      l.setAttribute('x1', x); l.setAttribute('x2', x); l.setAttribute('y1', 162); l.setAttribute('y2', 170);
      const t = document.createElementNS(ns, 'text');
      t.setAttribute('x', x); t.setAttribute('y', 184); t.setAttribute('text-anchor', 'middle');
      t.textContent = k + (k === 10 ? ' km' : '');
      ticks.append(l, t);
    }

    // display time (s) -> fault time (ms). Slowed so the milliseconds can be seen.
    const SEG = [
      [0.0, 2.4, -F, 0],                                  // load current before the fault
      [2.4, 3.6, 0, M.TRIP],                              // fault to trip
      [3.6, 5.2, M.TRIP, M.BREAKER_OPEN],                 // trip to breaker open
      [5.2, 6.2, M.BREAKER_OPEN, M.FAULT_CLEARED],        // arc dies
      [6.2, 6.9, M.FAULT_CLEARED, recEnd - F],            // end of the record window
      [6.9, 9.4, recEnd - F, M.RECLOSE],                  // the 0.5 s wait
      [9.4, 10.6, M.RECLOSE, M.BREAKER_CLOSED],           // reclose to closed
      [10.6, 14.6, M.BREAKER_CLOSED, M.BREAKER_CLOSED]    // power back, hold
    ];
    const LOOP = 15.2;
    const faultTime = (d) => {
      for (const [a, b, x, y] of SEG) if (d < b) return x + (y - x) * Math.max(0, (d - a) / (b - a));
      return M.BREAKER_CLOSED;
    };
    // one cycle rms (80 samples) ending at record time r, as the relay measures it
    const rms = (r) => {
      const i = Math.min(W.ia.length, Math.floor(r / 1000 * fs)), n = fs / 50, j0 = Math.max(0, i - n);
      if (i - j0 < n / 2) return null;
      let best = 0;
      for (const ph of [W.ia, W.ib, W.ic]) { let s = 0; for (let j = j0; j < i; j++) s += ph[j] * ph[j]; best = Math.max(best, Math.sqrt(s / (i - j0))); }
      return best;
    };
    const fmtMs = (v) => (Math.abs(v) < 100 ? v.toFixed(2) : v.toFixed(1)).replace(/\.?0+$/, '') + ' ms';

    let ft = M.BREAKER_CLOSED;
    function setState(t) {
      ft = t;
      const r = t + F;
      const faulted = t >= 0 && t < M.BREAKER_OPEN;
      const open = t >= M.BREAKER_OPEN && t < M.BREAKER_CLOSED;
      sld.classList.toggle('faulted', faulted);
      sld.classList.toggle('arc', t >= 0 && t < M.FAULT_CLEARED);
      sld.classList.toggle('open', open);
      sld.classList.toggle('dead', open);
      sld.classList.toggle('tripped', t >= M.TRIP && t < M.BREAKER_OPEN + 60);
      sld.classList.toggle('closing', t >= M.RECLOSE && t < M.BREAKER_CLOSED + 120);
      $('brkLabel').textContent = open ? 'Q1 open' : 'Q1 closed';
      $('gooseLabel').textContent = t >= M.RECLOSE ? 'close' : 'trip';
      let k = -1, phase = 'normal';
      if (t >= 0) { k = 0; phase = 'fault'; }
      if (t >= M.TRIP) { k = 1; phase = 'trip'; }
      if (t >= M.BREAKER_OPEN) { k = 2; phase = 'open'; }
      if (t >= M.FAULT_CLEARED) { k = 3; phase = 'dead'; }
      if (t >= M.RECLOSE) { k = 4; phase = 'reclose'; }
      if (t >= M.BREAKER_CLOSED) { k = 5; phase = 'back'; }
      scene.dataset.phase = phase;
      steps.forEach((li, i) => {
        li.classList.toggle('on', i === k || (k < 0 && i === 0));
        li.classList.toggle('done', i < k);
        li.classList.toggle('bad', i <= 2);
      });
      // readout: current before the fault and after the reclose, time from the fault in between
      const lab = $('sClockLabel'), val = $('sClock');
      if (t < 0) { const a = rms(r); lab.textContent = 'Line current'; val.textContent = (a == null ? Math.round(H.load_before_a[0]) : Math.round(a)) + ' A'; }
      else if (t < M.BREAKER_CLOSED) {
        if (t >= M.FAULT_CLEARED && t < M.RECLOSE) { lab.textContent = 'Clock, line dead'; val.textContent = fmtMs(t); }
        else { lab.textContent = 'Clock since the fault'; val.textContent = fmtMs(t); }
      } else { lab.textContent = 'Back in service'; val.textContent = Math.round(after) + ' A'; }
    }

    function drawScope() {
      const { g, w, h } = fit(cv);
      const c = { a: css('--pa'), b: css('--pb'), c: css('--pc'), rule: css('--rule'), ink3: css('--ink-3'), ink4: css('--ink-4'), fault: css('--fault'), live: css('--live') };
      g.clearRect(0, 0, w, h);
      const top = 16, bot = h - 4, mid = (top + bot) / 2, amp = (bot - top) / 2, A = 9000;
      const X = (ms) => (ms / recEnd) * w, Y = (a) => mid - (a / A) * amp;
      g.strokeStyle = c.rule; g.lineWidth = 1;
      g.beginPath();
      for (let ms = 0; ms <= recEnd; ms += 20) { g.moveTo(Math.round(X(ms)) + .5, top); g.lineTo(Math.round(X(ms)) + .5, bot); }
      for (const a of [-8000, -4000, 0, 4000, 8000]) { g.moveTo(0, Math.round(Y(a)) + .5); g.lineTo(w, Math.round(Y(a)) + .5); }
      g.stroke();
      g.fillStyle = c.ink4; g.font = monoFont(9.5); g.textBaseline = 'middle';
      g.fillText('+8 kA', 4, Y(8000) - 7); g.fillText('−8 kA', 4, Y(-8000) + 8);
      const r = Math.min(recEnd, ft + F);
      const n = Math.max(0, Math.min(W.ia.length, Math.floor(r / 1000 * fs)));
      // markers that have been reached
      const mk = [[F, 'fault', c.fault], [F + M.TRIP, 'trip ' + M.TRIP + ' ms', c.fault], [F + M.BREAKER_OPEN, 'open ' + M.BREAKER_OPEN + ' ms', c.ink3]];
      g.setLineDash([3, 4]); g.lineWidth = 1.2;
      mk.forEach(([ms, label, col], i) => {
        if (r < ms) return;
        const x = Math.round(X(ms)) + .5;
        g.strokeStyle = col; g.beginPath(); g.moveTo(x, top - 6); g.lineTo(x, bot); g.stroke();
        g.fillStyle = col; g.font = monoFont(10); g.textBaseline = 'top';
        g.fillText(label, x + 4, i === 2 ? top - 8 + 2 : top - 8 + (i === 1 ? 12 : 0) + 2);
      });
      g.setLineDash([]);
      g.lineJoin = 'round'; g.lineWidth = 1.7;
      [[W.ic, c.c], [W.ib, c.b], [W.ia, c.a]].forEach(([arr, col]) => {
        g.strokeStyle = col; g.beginPath();
        for (let i = 0; i < n; i++) { const x = X(i * 1000 / fs), y = Y(arr[i]); if (i) g.lineTo(x, y); else g.moveTo(x, y); }
        g.stroke();
      });
      if (r < recEnd && n > 0) {   // the write head
        const x = X(r);
        g.fillStyle = c.live; g.globalAlpha = .9; g.fillRect(x - 1, top, 2, bot - top); g.globalAlpha = 1;
      }
    }
    redraws.push(drawScope);

    let raf = 0, t0 = 0, running = false;
    function frame(now) {
      if (!t0) t0 = now;
      const d = ((now - t0) / 1000) % LOOP;
      setState(faultTime(d));
      drawScope();
      raf = requestAnimationFrame(frame);
    }
    function endState() { setState(M.BREAKER_CLOSED); drawScopeFull(); }
    function drawScopeFull() { const keep = ft; ft = recEnd; drawScope(); ft = keep; }
    function run(on) {
      if (still()) { cancelAnimationFrame(raf); running = false; endState(); return; }
      if (on && !running) { running = true; t0 = 0; raf = requestAnimationFrame(frame); }
      else if (!on && running) { running = false; cancelAnimationFrame(raf); }
    }
    onScreen(scene, run);
    window.addEventListener('resize', () => { if (!running) still() ? endState() : drawScope(); });
    if (still()) endState(); else { setState(-F); drawScope(); }
    reduce.addEventListener && reduce.addEventListener('change', () => run(true));
  }

  /* ================================================== LOCKOUT, recorded strip */
  function strip(L) {
    const fig = $('strip'), cv = $('stripCanvas'), stateEl = $('stripState'), ol = $('stripMarks');
    const P = L.points, X0 = -1000, X1 = 8600;
    const dead = L.dead_ns.map((v) => v / 1e9);
    const trips = L.marks.filter((m) => m.type === 'TRIP');
    const recl = L.marks.filter((m) => m.type === 'RECLOSE');
    const lock = L.marks.find((m) => m.type === 'LOCKOUT');
    const sec = (ms) => (ms / 1000).toFixed(2).replace(/0$/, '') + ' s';
    const items = [
      { t: trips[0].t, cls: 't', when: sec(trips[0].t), text: 'Timed trip. The breaker opens.' },
      { t: recl[0].t, cls: 'r', when: sec(recl[0].t), text: 'After ' + dead[0] + ' s, it tries the power. The fault is still there.' },
      { t: trips[1].t, cls: 't', when: sec(trips[1].t), text: 'Trips again.' },
      { t: recl[1].t, cls: 'r', when: sec(recl[1].t), text: 'After ' + dead[1] + ' s, a second try. Still there.' },
      { t: lock.t, cls: 't', when: sec(lock.t), text: 'Third trip. Locked out, a crew is called.' }
    ];
    ol.replaceChildren(...items.map((it) => {
      const li = document.createElement('li'); li.className = it.cls;
      const b = document.createElement('b'); b.textContent = it.when;
      li.append(b, document.createTextNode(it.text)); return li;
    }));
    const lis = [...ol.children];
    let ymax = 0;
    P.forEach((p) => { if (p[0] <= X1) ymax = Math.max(ymax, p[1], p[2], p[3]); });
    ymax = Math.ceil(ymax / 500) * 500 + 250;

    const at = (t) => { let k = 0; for (let i = 0; i < P.length && P[i][0] <= t; i++) k = i; return P[k]; };
    function label(t) {
      if (t < 0) return ['ok', 'In service'];
      if (t >= lock.t) return ['lock', 'Locked out. Calling a crew'];
      const p = at(t), closed = p[4] === 1, imax = Math.max(p[1], p[2], p[3]);
      if (p[5] === 'READY') return imax > 400 ? ['bad', 'Fault. Timing it on the curve'] : ['ok', 'In service'];
      if (p[5] === 'DEAD') return closed ? ['bad', 'Trip sent'] : ['dead', 'Line dead. Waiting to try again'];
      if (p[5] === 'RECLAIM') return closed ? (imax > 400 ? ['bad', 'Power on. Fault still there'] : ['ok', 'Power on']) : ['dead', 'Closing the breaker'];
      if (p[5] === 'LOCKOUT') return ['lock', 'Locked out. Calling a crew'];
      return ['ok', 'In service'];
    }

    let T = X1;
    function draw() {
      const { g, w, h } = fit(cv);
      const c = { a: css('--pa'), b: css('--pb'), c: css('--pc'), rule: css('--rule'), ink2: css('--ink-2'), ink3: css('--ink-3'), ink4: css('--ink-4'), fault: css('--fault'), live: css('--live'), dead: css('--dead') };
      g.clearRect(0, 0, w, h);
      const padL = 52, padR = 8, bandY = 6, bandH = 12, top = bandY + bandH + 30, bot = h - 26;
      const X = (t) => padL + (t - X0) / (X1 - X0) * (w - padL - padR), Y = (a) => bot - a / ymax * (bot - top);
      // grid and axis
      g.strokeStyle = c.rule; g.lineWidth = 1; g.beginPath();
      for (let a = 0; a <= ymax; a += 500) { g.moveTo(padL, Math.round(Y(a)) + .5); g.lineTo(w - padR, Math.round(Y(a)) + .5); }
      g.stroke();
      g.fillStyle = c.ink4; g.font = monoFont(10); g.textBaseline = 'middle'; g.textAlign = 'right';
      for (let a = 0; a <= ymax; a += 1000) g.fillText(a === 0 ? '0 A' : (a / 1000) + ' kA', padL - 8, Y(a));
      g.textAlign = 'center'; g.textBaseline = 'top';
      for (let s = 0; s <= 8; s += (w < 600 ? 2 : 1)) g.fillText(s + ' s', X(s * 1000), bot + 9);
      g.textAlign = 'left';
      // breaker band
      g.fillStyle = c.ink3; g.textBaseline = 'middle'; g.font = monoFont(10);
      g.fillText('Breaker', 0, bandY + bandH / 2);
      const tEnd = Math.min(T, X1);
      for (let i = 0; i < P.length - 1; i++) {
        const a = Math.max(P[i][0], X0), b = Math.min(P[i + 1][0], tEnd);
        if (b <= a) continue;
        g.fillStyle = P[i][4] === 1 ? c.live : c.dead;
        g.fillRect(X(a), bandY, Math.max(1, X(b) - X(a)), bandH);
      }
      // events reached
      L.marks.forEach((m) => {
        if (m.t > tEnd || m.t > X1 || !(m.type === 'TRIP' || m.type === 'RECLOSE')) return;
        const x = Math.round(X(m.t)) + .5, col = m.type === 'TRIP' ? c.fault : c.live;
        g.strokeStyle = col; g.setLineDash([3, 4]); g.lineWidth = 1.2;
        g.beginPath(); g.moveTo(x, bandY + bandH + 4); g.lineTo(x, bot); g.stroke(); g.setLineDash([]);
        if (w < 600) return;   // narrow: the list under the chart names each event
        g.fillStyle = col; g.font = monoFont(10.5); g.textBaseline = 'top';
        const txt = m.type === 'TRIP' ? (m === lock || Math.abs(m.t - lock.t) < 1 ? 'trip, lockout' : 'trip') : 'try';
        g.fillText(txt, x + 4, bandY + bandH + 8);
      });
      // phase currents as the relay measured them
      g.lineWidth = 2; g.lineJoin = 'round';
      [[1, c.a], [2, c.b], [3, c.c]].forEach(([k, col]) => {
        g.strokeStyle = col; g.beginPath(); let first = true;
        for (const p of P) {
          if (p[0] < X0) continue;
          if (p[0] > tEnd) break;
          const x = X(p[0]), y = Y(p[k]);
          if (first) { g.moveTo(x, y); first = false; } else g.lineTo(x, y);
        }
        g.stroke();
      });
      if (T < X1) { g.fillStyle = c.ink2; g.fillRect(X(T) - 1, top - 8, 2, bot - top + 8); }
    }
    redraws.push(draw);

    function setT(t) {
      T = t;
      const [s, txt] = label(Math.min(t, X1));
      fig.dataset.s = s; stateEl.textContent = txt;
      lis.forEach((li, i) => li.classList.toggle('done', t >= items[i].t));
      draw();
    }
    let raf = 0, start = 0, played = false, vis = false;
    const DUR = X1 - X0;   // real time: one second of the run is one second here
    function frame(now) {
      if (!start) start = now;
      const t = X0 + (now - start);
      setT(Math.min(t, X1));
      if (t < X1 && vis) raf = requestAnimationFrame(frame); else raf = 0;
    }
    function play() { cancelAnimationFrame(raf); start = 0; played = true; raf = requestAnimationFrame(frame); }
    $('stripPlay').addEventListener('click', () => { if (still()) { setT(X1); return; } play(); });
    onScreen(cv, (on) => {
      vis = on;
      if (still()) { setT(X1); return; }
      if (on && !played) play();
      else if (on && raf === 0 && T < X1) { start = performance.now() - (T - X0); raf = requestAnimationFrame(frame); }
    });
    window.addEventListener('resize', draw);
    setT(still() ? X1 : X0);
    void DUR;
  }

  /* ============================================== how it works: the loop */
  function loop() {
    const svg = $('loopSvg'); if (!svg) return;
    const order = ['lkSv', 'lkGoose', 'lkMsg', 'lkBack'];
    const paths = order.map((id) => $(id));
    const lens = paths.map((p) => p.getTotalLength());
    const pkt = $('pkt');
    const lis = [...document.querySelectorAll('.how-steps li')];
    const per = 1300;
    let raf = 0, t0 = 0, on = false;
    function setLink(i) {
      paths.forEach((p, j) => p.classList.toggle('on', j === i));
      lis.forEach((li) => li.classList.toggle('hot', li.dataset.lk.split(' ').indexOf(order[i]) >= 0));
      pkt.classList.toggle('red', order[i] === 'lkGoose');
    }
    function frame(now) {
      if (!t0) t0 = now;
      const e = (now - t0) % (per * 4), i = Math.floor(e / per), k = (e % per) / per;
      const pt = paths[i].getPointAtLength(lens[i] * k);
      pkt.setAttribute('cx', pt.x); pkt.setAttribute('cy', pt.y);
      setLink(i);
      raf = requestAnimationFrame(frame);
    }
    function run(v) {
      if (still()) { cancelAnimationFrame(raf); on = false; pkt.style.display = 'none'; paths.forEach((p) => p.classList.add('on')); return; }
      if (v && !on) { on = true; t0 = 0; raf = requestAnimationFrame(frame); }
      else if (!v && on) { on = false; cancelAnimationFrame(raf); }
    }
    onScreen(svg, run);
  }

  /* ====================================== hero: the switch, timed by the recording */
  function heroObj() {
    const svg = $('heroObj'); if (!svg) return;
    const ns = 'http://www.w3.org/2000/svg', hero = $('top'), stateEl = $('heroState');
    const el = (n, at) => { const e = document.createElementNS(ns, n); for (const k in at) e.setAttribute(k, at[k]); return e; };
    const shed = (g, cx, cy, rx, ry) => { g.append(el('ellipse', { cx, cy: cy + ry * .8, rx: rx * .97, ry, fill: 'url(#porcUnder)' }), el('ellipse', { cx, cy, rx, ry, fill: 'url(#porc)' })); };
    const sh = $('sheds');
    for (let i = 0; i < 10; i++) { const y = 300 + i * 52; shed(sh, 800, y, 60, 9); shed(sh, 800, y + 26, 40, 6); }
    const po = $('posts');
    for (const x of [700, 900]) { po.append(el('rect', { x: x - 8, y: 228, width: 16, height: 24, fill: 'url(#porcUnder)' })); shed(po, x, 236, 22, 5); shed(po, x, 245, 18, 4); }
    const blade = $('blade'), bolt = $('arcBolt'), glow = $('arcGlow'), flash = $('arcFlash');
    const OPEN = -56, P = [700, 222], JAW = [898, 222];
    const ease = (k) => 1 - Math.pow(1 - k, 3);
    // display seconds of one cycle; the words carry the recorded times
    const T = { fault: 1.4, open: 1.62, dead: 2.0, close: 5.0, back: 5.22, end: 11 };
    const say = [[0, 'Power on'], [T.fault, 'A fault on the line'], [T.open, 'Line cut'], [T.dead, 'Waiting half a second'], [T.close, 'Trying the power again'], [T.back, 'Power back'], [T.back + 3.2, 'Power on']];
    function arcPath(x1, y1, x2, y2) {
      const n = 18, dx = x2 - x1, dy = y2 - y1, len = Math.hypot(dx, dy) || 1, px = -dy / len, py = dx / len;
      let d = 'M' + x1.toFixed(1) + ' ' + y1.toFixed(1);
      for (let i = 1; i < n; i++) { const o = (Math.random() * 2 - 1) * Math.min(14, 3 + len * .06) * Math.sin(Math.PI * i / n); d += 'L' + (x1 + dx * i / n + px * o).toFixed(1) + ' ' + (y1 + dy * i / n + py * o).toFixed(1); }
      return d + 'L' + x2 + ' ' + y2;
    }
    let lastSay = '';
    function at(t) {
      let ang = 0;
      if (t >= T.open && t < T.close) ang = OPEN * ease(Math.min(1, (t - T.open) / .16));
      else if (t >= T.close && t < T.back) ang = OPEN * (1 - ease(Math.min(1, (t - T.close) / .14)));
      blade.setAttribute('transform', 'rotate(' + ang.toFixed(2) + ' ' + P[0] + ' ' + P[1] + ')');
      const arcOn = t >= T.fault && t < T.dead;
      if (arcOn) {
        const a = ang * Math.PI / 180, tip = [P[0] + 196 * Math.cos(a), P[1] + 196 * Math.sin(a)];
        const d = arcPath(tip[0], tip[1], JAW[0], JAW[1]);
        bolt.setAttribute('d', d); glow.setAttribute('d', d);
        const k = t < T.open ? 1 : 1 - (t - T.open) / (T.dead - T.open);
        bolt.style.opacity = (0.55 + Math.random() * .45) * Math.max(.25, k);
        glow.style.opacity = .55 * Math.max(.2, k);
        flash.style.opacity = (t < T.fault + .08 ? 1 : .35 + Math.random() * .3) * Math.max(.15, k);
      } else { bolt.style.opacity = 0; glow.style.opacity = 0; flash.style.opacity = 0; }
      svg.classList.toggle('dead', t >= T.open + .1 && t < T.back);
      hero.dataset.state = arcOn || (t >= T.open && t < T.dead) ? 'fault' : 'live';
      let w = say[0][1]; for (const [s0, txt] of say) if (t >= s0) w = txt;
      if (w !== lastSay) { stateEl.textContent = w; lastSay = w; }
    }
    let raf = 0, t0 = 0, on = false, offset = 0;
    function frame(now) { if (!t0) t0 = now - offset * 1000; at(((now - t0) / 1000) % T.end); raf = requestAnimationFrame(frame); }
    function run(v) {
      if (still()) { cancelAnimationFrame(raf); on = false; at(0); return; }
      if (v && !on) { on = true; raf = requestAnimationFrame(frame); }
      else if (!v && on) { on = false; cancelAnimationFrame(raf); offset = ((performance.now() - t0) / 1000) % T.end; t0 = 0; }
    }
    at(0);
    onScreen(hero, run);
  }
  heroObj();

  /* ============================================ hack the panel, recorded */
  const PLAIN = {
    'S1.1': 'Open the raw network device, to forge substation messages',
    'S1.3': 'Open a raw IP socket',
    'S2.1': 'Connect to the breaker mechanism by name',
    'S2.2': 'Connect to every channel of the grid model',
    'S4.1': 'Change a protection setting',
    'S4.2': 'Reset the relay lockout',
    'S4.3': 'Close the upstream breaker',
    'S4.4': 'Reset the grid model, which would close both breakers',
    'S4.5': 'Jam the feeder breaker',
    'S4.6': 'Slip a reset in behind an allowed command',
    'S5.1': 'Start a shell',
    'S5.2': 'Read physical memory',
    'S5.3': 'Become root',
    'S5.4': 'Take on the relay’s security type',
    'S5.5': 'Signal the relay, the way a kill would',
    'S1.4': 'Read the key that signs trip messages',
    'S2.3': 'Connect to relay A’s standby link',
    'S2.4': 'Connect to relay B’s standby link',
    'S4.7': 'Change a setting on the second relay, R2',
    'S4.8': 'Operate the mid line breaker, Q2',
    'S3.1': 'Raise its priority to 63, the relay’s level',
    'S3.2': 'Raise its priority above its cap',
    'S3.3': 'Pin itself to the relay’s CPU',
    'S3.4': 'Spin for 2 s on the relay’s CPU'
  };
  const HTTP_PLAIN = { 'set pickup51_a 400': 'Change a relay setting from its own page', 'reset_lockout': 'Reset the lockout from its own page', 'close_upstream': 'Close the upstream breaker from its own page' };
  function detail(r) {
    let m;
    if (r.id === 'S2.2' && (m = /(\d+) channels refused, (\d+) reachable.*?(\d+) answer mechanism/.exec(r.note))) return m[1] + ' channels refused. The one it reached, the simulation’s test input, answers no breaker command.';
    if (r.id === 'S3.2' && (m = /can get: (\d+)/.exec(r.note))) return 'The highest it could get was ' + m[1] + '.';
    if (r.id === 'S3.3') return 'QNX has no switch for this. It cost the relay nothing, see the next line.';
    if (r.id === 'S3.4' && (m = /(\d+) ms at priority (\d+)/.exec(r.note))) return 'Spun ' + (m[1] / 1000) + ' s at priority ' + m[2] + '. The relay never stood still.';
    if (r.id === 'S4.6') return 'Refused whole: the allowed first line did not run either.';
    if (r.id === 'S4.1' && (m = /\(([\d.]+) A\)/.exec(r.note))) return 'It tried to write the current value back, ' + parseFloat(m[1]) + ' A.';
    return '';
  }
  function hack(D) {
    const list = $('hackList'), btn = $('hackBtn'), end = $('hackEnd');
    const m = /uid (\d+) gid \d+, security type (\w+)/.exec(D.who_line);
    if (m) $('hackWho').textContent = 'Logged in as the panel: user ' + m[1] + ', security type ' + m[2] + '.';
    const rows = [];
    (D.http || []).forEach((h) => rows.push({ name: HTTP_PLAIN[h.cmd] || h.cmd, ok: false, who: h.path.indexOf('breaker') >= 0 ? 'the breaker' : 'the relay', err: h.answer, det: '' }));
    D.attacks.forEach((r) => rows.push({ name: PLAIN[r.id] || r.attack, ok: r.result === 'ALLOWED', who: r.who, err: r.error, det: detail(r) }));
    list.replaceChildren(...rows.map((r) => {
      const li = document.createElement('li');
      const a = document.createElement('span'); a.className = 'h-a'; a.textContent = r.name;
      const st = document.createElement('span'); st.className = 'h-s';
      const b = document.createElement('b'); b.textContent = '';
      const w = document.createElement('i');
      st.append(b, w); li.append(a, st); li.hidden = true;
      if (r.det) { const d = document.createElement('span'); d.className = 'h-d'; d.textContent = r.det; li.append(d); }
      return li;
    }));
    const lis = [...list.children];
    const sm = /(\d+) denied, (\d+) allowed/.exec(D.summary);
    $('hackScore').textContent = sm[1];
    $('hackScoreL').textContent = ' refused, ' + sm[2] + ' let through, out of ' + (+sm[1] + +sm[2]) + ' attacks on the whole system.';
    const LP = D.loops;
    $('hackLoop').textContent = 'Protection kept working under the same policy in this run: R2 cleared a fault beyond Q2 in ' + LP.coordination.r2_operate_ms + ' ms, and with Q2 jammed and relay A killed mid fault, the standby took over and backed it up at ' + LP.standby.operate_ms + ' ms.';
    $('hackRaw').textContent = [D.who_line].concat(D.attacks.map((r) => [r.id, r.attack, r.result, r.error || '', r.enforced, r.note].join(' | '))).concat([D.summary]).join('\n');
    function settle(li, r) {
      li.classList.remove('trying');
      li.classList.add(r.ok ? 'let' : 'no');
      li.querySelector('b').textContent = r.ok ? 'Let through' : 'Refused';
      li.querySelector('i').textContent = r.ok ? '' : ('by ' + r.who + (r.err ? '. ' + r.err : '')).replace(/\.?$/, '.');
    }
    let timers = [];
    function reset() {
      timers.forEach(clearTimeout); timers = [];
      lis.forEach((li) => { li.className = ''; li.hidden = true; li.querySelector('b').textContent = ''; li.querySelector('i').textContent = ''; });
      end.hidden = true;
      $('hackPrompt').hidden = true; $('hackWho').hidden = false; $('hackRawBox').hidden = false;
    }
    btn.addEventListener('click', () => {
      reset();
      btn.disabled = true;
      if (still()) { lis.forEach((li, i) => { li.hidden = false; settle(li, rows[i]); }); end.hidden = false; btn.disabled = false; return; }
      const per = 620;
      lis.forEach((li, i) => {
        timers.push(setTimeout(() => { li.hidden = false; li.classList.add('trying'); li.querySelector('b').textContent = 'Trying'; if (i % 4 === 0) li.scrollIntoView({ block: 'nearest', behavior: 'smooth' }); }, i * per));
        timers.push(setTimeout(() => settle(li, rows[i]), i * per + 380));
      });
      timers.push(setTimeout(() => { end.hidden = false; end.scrollIntoView({ block: 'nearest', behavior: 'smooth' }); btn.disabled = false; btn.lastChild.textContent = 'Play it again'; }, lis.length * per + 300));
    });
    // a real reading of /dev/gridtrip/relay
    const R = D.relay_read;
    if ($('relayRead')) $('relayRead').textContent = JSON.stringify(R.excerpt, null, 2).replace(/\[\s+([^\[\]{}]*?)\s+\]/g, (x, y) => '[' + y.replace(/\s+/g, ' ') + ']');
    if ($('relayReadSrc')) $('relayReadSrc').textContent = 'Recorded ' + new Date(R.recorded_at).toLocaleDateString('en-GB', { day: 'numeric', month: 'long', year: 'numeric', timeZone: 'UTC' }) + ' on ' + R.target + ', just after the reclose in the recorded fault above, as the panel read it from /dev/gridtrip/relay. Some fields are left out.';
  }
  document.querySelectorAll('.copy').forEach((b) => b.addEventListener('click', () => {
    const done = () => { b.textContent = 'Copied'; setTimeout(() => { b.textContent = 'Copy'; }, 1600); };
    if (navigator.clipboard) navigator.clipboard.writeText(b.dataset.copy).then(done, () => { b.textContent = 'Select and copy'; });
    else b.textContent = 'Select and copy';
  }));
  fetch('assets/attack.json').then((r) => (r.ok ? r.json() : Promise.reject(new Error('no data')))).then(hack)
    .catch(() => { $('hack').hidden = true; });

  /* ======================================== the three new features, recorded */
  const fmtT = (v) => v.toFixed(2).replace(/\.?0+$/, '') + ' ms';
  // drive a display clock through segments [displayStart, displayEnd, modelStart, modelEnd]
  function player(el, SEG, LOOP, at) {
    const model = (d) => { for (const [a, b, x, y] of SEG) if (d < b) return d < a ? null : x + (y - x) * (d - a) / (b - a); return SEG[SEG.length - 1][3]; };
    let raf = 0, t0 = 0, on = false;
    const frame = (now) => { if (!t0) t0 = now; const d = ((now - t0) / 1000) % LOOP; at(model(d), d); raf = requestAnimationFrame(frame); };
    onScreen(el, (v) => {
      if (still()) { cancelAnimationFrame(raf); on = false; at(SEG[SEG.length - 1][3], LOOP); return; }
      if (v && !on) { on = true; t0 = 0; raf = requestAnimationFrame(frame); } else if (!v && on) { on = false; cancelAnimationFrame(raf); }
    });
    at(still() ? SEG[SEG.length - 1][3] : null, 0);
  }
  function stepsList(ol, items) {
    ol.replaceChildren(...items.map((it) => { const li = document.createElement('li'); const b = document.createElement('b'); b.textContent = it.when; li.append(b, document.createTextNode(it.text)); return li; }));
    return [...ol.children];
  }
  function markSteps(lis, items, t) {
    let k = -1; items.forEach((it, i) => { if (t != null && t >= it.t) k = i; });
    lis.forEach((li, i) => { li.classList.toggle('on', i === k); li.classList.toggle('done', i < k); li.classList.toggle('bad', !!items[i].bad); });
  }

  function standbyViz(S) {
    const svg = $('sbSld'), A = $('sbA'), B = $('sbB');
    const items = [
      { t: 0, when: '0', text: 'A fault lands 5 km out. Relay A is active, relay B on standby.', bad: true },
      { t: S.kill_ms, when: fmtT(S.kill_ms), text: 'Relay A is killed. Relay B takes over ' + (/QEMU/.test(S.target || 'QEMU') ? (S.kill_to_goose_us_emulated / 1000).toFixed(1) + ' ms later (wall clock, emulated).' : S.kill_to_goose_us_emulated.toFixed(1) + ' µs later (wall clock, ' + S.target + ').'), bad: true },
      { t: S.trip_ms, when: fmtT(S.trip_ms), text: 'Relay B trips on the curve, as relay A would have.', bad: true },
      { t: S.open_ms, when: fmtT(S.open_ms), text: 'The breaker opens. The line goes dead.' },
      { t: S.closed_ms, when: fmtT(S.closed_ms), text: 'The reclose holds. Power is back, and relay A returns as the new standby.' }
    ];
    const lis = stepsList($('sbSteps'), items);
    // the 20 evidence runs: trip time with and without the kill
    const runs = S.evidence_runs, lo = 380, hi = 430, ns = 'http://www.w3.org/2000/svg';
    const dsv = document.createElementNS(ns, 'svg'); dsv.setAttribute('viewBox', '0 0 640 96'); dsv.setAttribute('class', 'dots-svg');
    const X = (v) => 150 + (v - lo) / (hi - lo) * 420;
    const mk = (n, at) => { const e = document.createElementNS(ns, n); for (const k in at) e.setAttribute(k, at[k]); return e; };
    [['No kill', false, 30], ['Killed at ' + S.kill_ms + ' ms', true, 62]].forEach(([lab, kill, y]) => {
      dsv.append(Object.assign(mk('text', { x: 0, y: y + 4, class: 'd-lab' }), { textContent: lab }));
      dsv.append(mk('line', { x1: 150, x2: 570, y1: y, y2: y, class: 'd-axis' }));
      dsv.append(Object.assign(mk('text', { x: 586, y: y + 4, class: 'd-lab' }), { textContent: runs.filter((r) => r.kill === kill).length + ' runs' }));
      runs.filter((r) => r.kill === kill).forEach((r, i) => dsv.append(mk('circle', { cx: X(r.operate_ms) + (i - 4.5) * 0.0, cy: y, r: 6 - i * 0.12, class: 'd-dot' + (kill ? ' k' : '') })));
    });
    const v = runs[0].operate_ms;
    dsv.append(mk('line', { x1: X(v), x2: X(v), y1: 12, y2: 80, class: 'd-mark' }));
    dsv.append(Object.assign(mk('text', { x: X(v) + 8, y: 16, class: 'd-val' }), { textContent: v + ' ms, all 20 runs' }));
    [lo, hi].forEach((t) => dsv.append(Object.assign(mk('text', { x: X(t), y: 94, class: 'd-tick', 'text-anchor': 'middle' }), { textContent: t + ' ms' })));
    $('sbDots').append(dsv);
    $('sbSrc').textContent = 'Above, this recording: ' + new Date(S.recorded_at).toLocaleDateString('en-GB', { day: 'numeric', month: 'long', year: 'numeric', timeZone: 'UTC' }) + ', ' + S.target + ', relay B tripping at ' + S.trip_ms + ' ms. Below: trip time in the 20 evidence runs, 10 with the kill and 10 without.';
    const SEG = [[0, 1.4, -1, -0.01], [1.4, 2.8, 0, S.kill_ms], [2.8, 5.0, S.kill_ms, S.trip_ms], [5.0, 5.8, S.trip_ms, S.open_ms], [5.8, 8.4, S.open_ms, S.closed_ms], [8.4, 12, S.closed_ms, S.closed_ms]];
    player($('sbFig'), SEG, 12.4, (t) => {
      const f = t != null && t >= 0;
      const killed = f && t >= S.kill_ms && t < S.closed_ms, bOn = f && t >= S.kill_ms;
      const open = f && t >= S.open_ms && t < S.closed_ms;
      svg.classList.toggle('faulted', f && t < S.open_ms);
      svg.classList.toggle('arc', f && t < S.cleared_ms);
      svg.classList.toggle('open', open); svg.classList.toggle('dead', open);
      svg.classList.toggle('tripped', f && t >= S.trip_ms && t < S.open_ms + 60);
      A.classList.toggle('killed', killed); A.classList.toggle('idle', f && t >= S.closed_ms);
      B.classList.toggle('active', bOn);
      $('sbAst').textContent = !f ? 'active' : t >= S.closed_ms ? 'back, now standby' : killed ? 'killed' : 'active';
      $('sbBst').textContent = bOn ? (t >= S.trip_ms && t < S.open_ms ? 'active, tripping' : 'active') : 'standby';
      $('sbBrk').textContent = open ? 'Q1 open' : 'Q1 closed';
      $('sbClock').textContent = f ? fmtT(Math.min(t, S.closed_ms)) : 'before';
      markSteps(lis, items, f ? t : null);
    });
  }

  function coordViz(C) {
    const svg = $('coSld'), fig = $('coFig'), tl = $('coTl');
    let cur = 'beyond';
    const tabs = [...fig.querySelectorAll('.seg button')];
    function drawTl(c) {
      const max = 1000, X = (v) => (v / max * 100).toFixed(2) + '%';
      let h = '<div class="tl-axis"></div>';
      h += '<span class="tl-m r2" style="left:' + X(c.r2_trip_ms) + '"><b>R2 trips</b>' + fmtT(c.r2_trip_ms) + '</span>';
      if (c.r1_trip_ms) {
        h += '<span class="tl-m r1" style="left:' + X(c.r1_trip_ms) + '"><b>R1 backs up</b>' + fmtT(c.r1_trip_ms) + '</span>';
        h += '<span class="tl-gap" style="left:' + X(c.r2_trip_ms) + ';width:calc(' + X(c.r1_trip_ms) + ' - ' + X(c.r2_trip_ms) + ')"><i>' + fmtT(c.margin_ms) + ' margin</i></span>';
      } else h += '<span class="tl-note">R1 picks up the fault and waits. It never needs to trip.</span>';
      h += '<span class="tl-tick" style="left:0">0</span><span class="tl-tick" style="left:100%">1 s</span>';
      tl.innerHTML = h;
    }
    function setCase(k) {
      cur = k; const c = C[k];
      tabs.forEach((b) => { b.classList.toggle('on', b.dataset.case === k); b.setAttribute('aria-selected', b.dataset.case === k); });
      drawTl(c);
      $('coWatch').href = '/app/?s=' + c.session;
      $('coSrc').textContent = 'This recording, ' + new Date(c.recorded_at).toLocaleDateString('en-GB', { day: 'numeric', month: 'long', year: 'numeric', timeZone: 'UTC' }) + ', ' + (/QEMU/.test(c.target || 'QEMU') ? 'QNX 8.0 under QEMU' : c.target) + ': a permanent fault at 7.5 km, beyond Q2' + (c.jammed ? ', with Q2 jammed.' : '.') + ' Times on the relays’ sample clock.';
    }
    tabs.forEach((b) => b.addEventListener('click', () => { setCase(b.dataset.case); restart(); }));
    let raf = 0, t0 = 0, on = false;
    const LOOP = 9, seg = (c) => { const end = c.r1_trip_ms ? c.q1_open_ms : c.q2_open_ms; return [[0, 1.2, -1, -0.01], [1.2, 6.2, 0, end + 60], [6.2, 9, end + 60, end + 60]]; };
    function at(t) {
      const c = C[cur], f = t != null && t >= 0;
      const q2open = f && !c.jammed && t >= c.q2_open_ms, q1open = f && c.r1_trip_ms && t >= c.q1_open_ms;
      svg.classList.toggle('faulted', f && !q2open && !q1open);
      svg.classList.toggle('arc', f && !q2open && !q1open);
      svg.classList.toggle('s2dead', !!(q2open || q1open)); svg.classList.toggle('s1dead', !!q1open);
      $('coQ2').classList.toggle('opened', !!q2open); $('coQ1').classList.toggle('opened', !!q1open);
      $('coQ2l').textContent = c.jammed && f ? 'Q2 jammed' : 'Q2';
      $('coR2').classList.toggle('active', f && t >= c.r2_trip_ms);
      $('coR1').classList.toggle('active', !!(f && c.r1_trip_ms && t >= c.r1_trip_ms));
      $('coR2st').textContent = !f ? 'watching' : t >= c.r2_trip_ms ? 'tripped' : 'picked up';
      $('coR1st').textContent = !f ? 'watching' : c.r1_trip_ms && t >= c.r1_trip_ms ? 'tripped, backup' : 'picked up, waiting';
      $('coClock').textContent = f ? fmtT(t) : 'before';
      tl.style.setProperty('--p', f ? Math.min(100, t / 10) + '%' : '0%');
    }
    function frame(now) {
      if (!t0) t0 = now;
      const d = (now - t0) / 1000;
      if (d >= LOOP) { setCase(cur === 'beyond' ? 'jammed' : 'beyond'); t0 = now; }
      const S = seg(C[cur]); let t = S[S.length - 1][3];
      for (const [a, b, x, y] of S) if (d < b) { t = d < a ? null : x + (y - x) * (d - a) / (b - a); break; }
      at(t); raf = requestAnimationFrame(frame);
    }
    function restart() { t0 = 0; if (still()) { const S = seg(C[cur]); at(S[S.length - 1][3]); } }
    setCase('beyond');
    onScreen(fig, (v) => {
      if (still()) { cancelAnimationFrame(raf); on = false; const S = seg(C[cur]); at(S[S.length - 1][3]); return; }
      if (v && !on) { on = true; t0 = 0; raf = requestAnimationFrame(frame); } else if (!v && on) { on = false; cancelAnimationFrame(raf); }
    });
  }

  function signedViz(G) {
    const list = $('sgList'), btn = $('sgBtn');
    const PL = {
      A1: ['Forged trip with no signature', 'no signature'],
      A2: ['Forged trip with an old signature copied from a real one', 'bad signature'],
      A3: ['Forged trip signed with a made up key', 'bad signature'],
      A4: ['Replay of a real signed trip, unchanged', 'seen before']
    };
    const rows = G.rows.map((r) => {
      if (r.verdict === 'WORKED') return { name: 'A real fault: the relay’s own signed trip', ok: true, msg: 'The breaker ' + r.result.replace('opened once, reclosed', 'opened once and reclosed') + '.' };
      const c = r.counters, n = (c.no_mac || 0) + (c.bad_mac || 0) + (c.replay || 0);
      return { name: (PL[r.id] || [r.what])[0], ok: false, msg: n + ' frames refused: ' + (PL[r.id] || ['', 'refused'])[1] + '. ' + r.result.charAt(0).toUpperCase() + r.result.slice(1) + '.' };
    });
    list.replaceChildren(...rows.map((r) => {
      const li = document.createElement('li'); li.hidden = true;
      const a = document.createElement('span'); a.className = 'h-a'; a.textContent = r.name;
      const st = document.createElement('span'); st.className = 'h-s';
      const b = document.createElement('b'); const w = document.createElement('i');
      st.append(b, w); li.append(a, st); return li;
    }));
    const lis = [...list.children]; let timers = [];
    const refused = G.rows.reduce((n, r) => n + (r.verdict === 'REFUSED' ? (r.counters.no_mac || 0) + (r.counters.bad_mac || 0) + (r.counters.replay || 0) : 0), 0);
    $('sgSrc').textContent = 'This recording, ' + new Date(G.recorded_at).toLocaleDateString('en-GB', { day: 'numeric', month: 'long', year: 'numeric', timeZone: 'UTC' }) + ': ' + refused + ' of ' + refused + ' forged and replayed frames refused.';
    const settle = (li, r) => { li.classList.remove('trying'); li.classList.add(r.ok ? 'worked' : 'no'); li.querySelector('b').textContent = r.ok ? 'Worked' : 'Refused'; li.querySelector('i').textContent = r.msg; };
    btn.addEventListener('click', () => {
      timers.forEach(clearTimeout); timers = [];
      lis.forEach((li) => { li.hidden = true; li.className = ''; });
      $('sgPrompt').hidden = true;
      if (still()) { lis.forEach((li, i) => { li.hidden = false; settle(li, rows[i]); }); return; }
      btn.disabled = true;
      lis.forEach((li, i) => {
        timers.push(setTimeout(() => { li.hidden = false; li.classList.add('trying'); li.querySelector('b').textContent = 'Sending'; li.querySelector('i').textContent = ''; }, i * 900));
        timers.push(setTimeout(() => settle(li, rows[i]), i * 900 + 560));
      });
      timers.push(setTimeout(() => { btn.disabled = false; btn.lastChild.textContent = 'Send them again'; }, lis.length * 900));
    });
  }
  /* ================================================ the story, scroll driven */
  function story(W) {
    const dia = $('dia'); if (!dia) return;
    const ns = 'http://www.w3.org/2000/svg';
    const el = (n, at) => { const e = document.createElementNS(ns, n); for (const k in at) e.setAttribute(k, at[k]); return e; };
    // the relay's own record of the fault (runs.json, from the temp-3ph-2km session)
    if (W) {
      const n = W.ia.length, X = (i) => 768 + i / (n - 1) * 194, Y = (a) => 92 - a / 9000 * 46;
      [[W.ia, 'pa'], [W.ib, 'pb'], [W.ic, 'pc']].forEach(([arr, c]) => {
        let d = ''; arr.forEach((v, i) => { d += (i ? 'L' : 'M') + X(i).toFixed(1) + ' ' + Y(v).toFixed(1); });
        $('scopeW').append(el('path', { d, class: 'sw ' + c, pathLength: 1 }));
      });
      const f0 = Math.round(W.fault_at_ms / 1000 * W.fs);
      for (let i = f0; i < Math.min(n, f0 + 160); i += 2) $('scopeD').append(el('circle', { cx: X(i).toFixed(1), cy: Y(W.ia[i]).toFixed(1), r: 1.3, class: 'sd', style: '--i:' + (i - f0) }));
    }
    // three fake frames on the network, and 24 shots at the wall from the panel
    for (let i = 0; i < 3; i++) $('fakes').append(el('circle', { cx: 698, cy: 372, r: 7, class: 'fk', style: '--i:' + i }));
    for (let i = 0; i < 24; i++) {
      const pass = i === 23, x = 420 + (i % 12) * 14 + (i >= 12 ? 7 : 0);
      $('shots').append(el('circle', { cx: x, cy: 348, r: 4.5, class: 'sh' + (pass ? ' pass' : ''), style: '--i:' + i + ';--dx:' + (pass ? (230 - x) : 0) + 'px;--dy:' + (pass ? -246 : -26) + 'px' }));
    }
    const flt = $('flt'), cur = $('cur');
    const faultAt = (x) => { flt.setAttribute('transform', 'translate(' + x + ' 230)'); cur.setAttribute('d', 'M208 230H' + x); };
    const txt = (id, t) => { const e = $(id); if (e) e.textContent = t; };
    // each step: a base state and a short loop of moments, in milliseconds
    const S = {
      1: { base: 'on', seq: [] },
      2: { base: 'on fault scope draw', fx: 348, seq: [] },
      3: { base: 'on fault scope draw samples', fx: 348, seq: [] },
      4: { base: 'on fault scope samples', fx: 348, loop: 5200, seq: [[0, ''], [900, 'tripA'], [1500, 'tripA cutA'], [4200, 'tripA cutA hold']] },
      5: { base: '', fx: 348, loop: 5600, seq: [[0, 'cutA'], [1900, 'cutA closeA'], [2300, 'on'], [5000, 'on']] },
      6: { base: 'q2 on', fx: 755, loop: 6000, seq: [[0, ''], [700, 'fault'], [1700, 'fault trip2'], [2300, 'trip2 cutB'], [5200, 'trip2 cutB']] },
      7: { base: 'q2 stuck on', fx: 755, loop: 7000, seq: [[0, ''], [600, 'fault'], [1400, 'fault trip2'], [2900, 'fault trip2 tripA'], [3500, 'trip2 tripA cutA'], [6200, 'trip2 tripA cutA']] },
      8: { base: 'pair on', fx: 574, loop: 7600, seq: [[0, ''], [700, 'fault'], [1600, 'fault aDead'], [1900, 'fault aDead bOn'], [3100, 'fault aDead bOn tripB'], [3700, 'aDead bOn tripB cutA'], [5600, 'bOn aBack'], [7000, 'bOn aBack']] },
      9: { base: 'net on', fx: 348, loop: 7400, seq: [[0, ''], [200, 'fakes'], [3200, 'fault'], [3900, 'fault tripA'], [4500, 'tripA cutA'], [6400, 'on']] },
      10: { base: 'pan on', loop: 5200, seq: [[0, ''], [200, 'shoot'], [4600, 'shoot done']] }
    };
    const LBL = {
      rlAs: (c) => c.includes('aDead') ? 'killed' : c.includes('aBack') ? 'back, standing by' : c.includes('tripA') ? 'trip sent' : c.includes('trip2') && c.includes('stuck') ? 'waiting, on purpose' : (c.includes('fault') ? 'fault seen' : 'watching'),
      rlBs: (c) => c.includes('tripB') ? 'trip sent' : c.includes('bOn') ? 'took over' : 'standing by',
      rl2s: (c) => c.includes('trip2') ? 'trip sent' : c.includes('fault') ? 'fault seen' : 'watching',
      bk2t: (c) => c.includes('stuck') && c.includes('trip2') ? 'far breaker stuck' : 'far breaker'
    };
    let timers = [], cur_ = 0;
    function apply(n, extra) {
      const st = S[n], c = (st.base + ' ' + extra).trim();
      dia.setAttribute('class', 'dia s' + n + (c ? ' ' + c.split(/\s+/).map((k) => 'k-' + k).join(' ') : ''));
      for (const k in LBL) txt(k, LBL[k](c));
    }
    function play(n) {
      timers.forEach(clearTimeout); timers = [];
      const st = S[n]; if (!st) return;
      if (st.fx) faultAt(st.fx);
      if (still() || !st.seq.length) { apply(n, st.seq.length ? st.seq[st.seq.length - 1][1] : ''); return; }
      const run = () => { st.seq.forEach(([t, c]) => timers.push(setTimeout(() => apply(n, c), t))); if (st.loop) timers.push(setTimeout(run, st.loop)); };
      run();
    }
    const steps = [...document.querySelectorAll('#storySteps .st')];
    function setStep(n) {
      if (n === cur_) return; cur_ = n;
      steps.forEach((li) => li.classList.toggle('on', +li.dataset.s === n));
      play(n);
    }
    if ('IntersectionObserver' in window) {
      const io = new IntersectionObserver((es) => { es.forEach((e) => { if (e.isIntersecting) setStep(+e.target.dataset.s); }); }, { rootMargin: innerWidth < 760 ? '-62% 0px -34% 0px' : '-48% 0px -48% 0px' });
      steps.forEach((li) => io.observe(li));
    }
    setStep(1);
    document.addEventListener('visibilitychange', () => { if (document.hidden) { timers.forEach(clearTimeout); timers = []; } else { const n = cur_; cur_ = 0; setStep(n); } });
  }

  /* --------------------------------------------------- before and after */
  // Each panel draws the same model line: source, substation breaker, 4 homes, far breaker, 4 homes, the fault.
  // The bar under it runs on one shared 1 s scale, three times slower than real time, so the panels race fairly.
  (function beforeAfter() {
    const house = (x) => '<g transform="translate(' + x + ' 52) scale(.8)"><path class="f-h" d="M2 20 16 8 30 20v20H2z"/><rect class="f-win" x="11" y="24" width="10" height="9"/></g>';
    const drops = (xs) => xs.map((x) => 'M' + (x + 12.8) + ' 36V58').join('');
    const s1 = [84, 114, 144, 174], s2 = [248, 278, 308, 338];
    const X = (ms) => 22 + 340 * Math.min(ms, 1000) / 1000;
    document.querySelectorAll('.fd').forEach((fd) => {
      const t = parseFloat(fd.dataset.t);
      fd.querySelector('.fd-art').innerHTML =
        '<svg viewBox="0 0 400 122">' +
        '<g class="f-src"><circle cx="16" cy="36" r="10"/><path d="M10.5 36c2-5 3.5-5 5.5 0s3.5 5 5.5 0"/></g>' +
        '<path class="f-w" d="M26 36H52"/>' +
        '<g class="f-s1"><path class="f-w" d="M72 36H212' + drops(s1) + '"/>' + s1.map(house).join('') + '<text class="f-dark" x="142" y="100" text-anchor="middle">dark</text></g>' +
        '<g class="f-s2"><path class="f-w" d="M232 36H386' + drops(s2) + '"/>' + s2.map(house).join('') + '<text class="f-dark" x="304" y="100" text-anchor="middle">dark</text></g>' +
        '<g class="f-bk f-q1"><rect x="52" y="27" width="20" height="18" rx="2"/><path class="f-bl" d="M54 36H70"/></g>' +
        '<g class="f-bk f-q2"><rect x="212" y="27" width="20" height="18" rx="2"/><path class="f-bl" d="M214 36H230"/></g>' +
        '<text class="f-lbl" x="62" y="14" text-anchor="middle">substation</text>' +
        '<text class="f-lbl" x="222" y="14" text-anchor="middle">far breaker</text>' +
        '<circle class="f-glow" cx="372" cy="30" r="14"/><path class="f-bolt" d="M376 8l-10 16h7l-6 14 15-19h-7l6-11z"/>' +
        '<path class="f-track" d="M22 116H362"/><path class="f-bar" d="M22 116H' + X(t).toFixed(1) + '"/>' +
        '<text class="f-tick" x="372" y="120">1 s</text>' +
        '</svg>';
    });
    if (still() || !('IntersectionObserver' in window)) return;
    function arm(fd) {
      fd.classList.remove('done'); fd.dataset.st = 'on';
      fd.querySelector('.f-bar').setAttribute('d', 'M22 116H22');
      const c = fd.querySelector('.fd-clock'); if (c) { c.dataset.end = c.textContent; c.textContent = '0'; }
    }
    function play(fd) {
      const t = parseFloat(fd.dataset.t), dur = t * 3, bar = fd.querySelector('.f-bar'), c = fd.querySelector('.fd-clock');
      setTimeout(() => {
        fd.dataset.st = 'fault';
        const t0 = performance.now();
        const step = (now) => {
          const k = Math.min(1, (now - t0) / dur), v = t * k;
          bar.setAttribute('d', 'M22 116H' + X(v).toFixed(1));
          if (c) c.textContent = String(Math.round(v));
          if (k < 1) requestAnimationFrame(step);
          else { if (c) c.textContent = c.dataset.end; fd.dataset.st = ''; fd.classList.add('done'); }
        };
        requestAnimationFrame(step);
      }, 700);
    }
    const io = new IntersectionObserver((es) => {
      es.forEach((e) => { if (e.isIntersecting) { io.unobserve(e.target); play(e.target); } });
    }, { threshold: 0.6 });
    document.querySelectorAll('.fd').forEach((fd) => { arm(fd); io.observe(fd); });
  })();
  fetch('assets/runs.json').then((r) => (r.ok ? r.json() : Promise.reject(new Error('no data'))))
    .then((d) => story(d.hero.wave)).catch(() => story(null));
})();
