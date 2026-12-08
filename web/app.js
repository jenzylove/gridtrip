/* GridTrip front panel. Shows only what the relay, plant and breaker report. */
(function () {
  'use strict';

  const $ = (id) => document.getElementById(id);
  const root = document.documentElement;

  /* ------------------------------------------------------------ state */
  let S = null;              // last /api/state
  const plantFaults = [];    // fault inception times the plant has reported
  let serverUp = true;
  let evStarted = false;
  let lastFault = null;      // last fault this panel applied {type, loc, kind}
  const trips = [];          // {i, op_s, el, key} for the curve
  let lastTripKey = '';
  const events = [];         // normalised events, oldest first
  const evKeys = new Set();
  const seqs = [];           // incidents built from events
  let freshUntil = 0;
  let tripFlashUntil = 0;

  /* --------------------------------------------------------- helpers */
  const PH = ['A', 'B', 'C'];
  const fmtA = (v) => (v == null || !isFinite(v)) ? 'n/a' : (Math.abs(v) < 10 ? v.toFixed(1) : Math.round(v).toLocaleString('en-US'));
  const fmtMs = (ns) => {
    const ms = ns / 1e6;
    if (Math.abs(ms) < 1000) return (Math.abs(ms) < 100 ? ms.toFixed(1) : Math.round(ms)) + ' ms';
    return (ms / 1000).toFixed(2) + ' s';
  };
  const fmtS1 = (ns) => Math.max(0, ns / 1e9).toFixed(1) + ' s';
  const num = (v) => (typeof v === 'number' && isFinite(v)) ? v : (typeof v === 'string' && v !== '' && isFinite(+v) ? +v : null);
  const bit = (v, p) => Array.isArray(v) ? !!v[p] : (typeof v === 'number' ? !!((v >> p) & 1) : false);
  const anyBits = (v) => [0, 1, 2].some((p) => bit(v, p));
  const phasesOf = (v) => [0, 1, 2].filter((p) => bit(v, p)).map((p) => PH[p]);
  const words = (list) => list.length <= 1 ? list.join('') : list.slice(0, -1).join(', ') + ' and ' + list[list.length - 1];
  const css = (name) => getComputedStyle(root).getPropertyValue(name).trim();
  const curveNames = { SI: 'IEC standard inverse', VI: 'IEC very inverse', EI: 'IEC extremely inverse', LTI: 'IEC long time inverse' };
  const curveKeys = ['SI', 'VI', 'EI', 'LTI'];
  const curveKey = (c) => typeof c === 'number' ? curveKeys[c] || 'SI' : (curveKeys.includes(String(c).toUpperCase()) ? String(c).toUpperCase() : 'SI');
  const iecK = { SI: [0.14, 0.02], VI: [13.5, 1], EI: [80, 2], LTI: [120, 1] };
  function iecTime(curve, tms, m) {
    const [k, a] = iecK[curveKey(curve)];
    if (!(m > 1)) return Infinity;
    const d = Math.pow(m, a) - 1;
    return d > 0 ? tms * k / d : Infinity;
  }

  async function api(path, body) {
    try {
      const r = await fetch(path, body ? { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body) } : { cache: 'no-store' });
      let data = null;
      try { data = await r.json(); } catch (e) { data = null; }
      if (!r.ok) return { ok: false, message: (data && data.message) || 'The panel could not complete that.' };
      return { ok: true, data };
    } catch (e) {
      return { ok: false, message: 'The panel server is not answering.' };
    }
  }

  /* ------------------------------------------------------------ theme */
  try { const t = localStorage.getItem('gt-theme'); if (t === 'light' || t === 'dark') root.dataset.theme = t; } catch (e) { /* no storage */ }
  $('themeBtn').addEventListener('click', () => {
    root.dataset.theme = root.dataset.theme === 'light' ? 'dark' : 'light';
    try { localStorage.setItem('gt-theme', root.dataset.theme); } catch (e) { /* no storage */ }
    drawWave(); drawCurve();
  });

  /* --------------------------------------------------- state polling */
  async function poll() {
    const r = await api('/api/state');
    if (r.ok && r.data) {
      S = r.data; serverUp = true;
      const P = S.plant;
      for (const k of ['fault_t_ns', 'last_fault_t_ns']) {
        const v = P ? num(P[k]) : null;
        if (v != null && v >= 0 && !plantFaults.includes(v)) { plantFaults.push(v); if (plantFaults.length > 50) plantFaults.shift(); }
      }
    }
    else { serverUp = false; }
    render();
    if (!evStarted && S) { evStarted = true; connectEvents(); }
    setTimeout(poll, 100);
  }

  function partUp(k) { return serverUp && S && S.parts && S.parts[k] ? !!S.parts[k].up : false; }

  function render() {
    renderProcs();
    renderFace();
    renderMimic();
    renderStatus();
    renderBench();
    trackTrips();
    if (drawerOpen) fillSettings();
    if (Date.now() < freshUntil) renderEvents();
  }

  function renderProcs() {
    const msgs = [];
    for (const el of document.querySelectorAll('.proc')) {
      const k = el.dataset.part;
      const up = partUp(k);
      el.classList.toggle('up', up);
      el.classList.toggle('down', serverUp && !!S && !up);
      if (serverUp && S && S.parts && S.parts[k] && !up && S.parts[k].message) msgs.push(S.parts[k].message);
    }
    const b = $('banner');
    if (!serverUp) { b.textContent = 'The panel server is not answering. Check that gt-panel is running on the relay.'; b.hidden = false; }
    else if (msgs.length) {
      b.textContent = msgs.join(' ') + (msgs.length === 4 ? ' Start the GridTrip processes to bring the panel to life.' : ' The panel shows what is still reporting.');
      b.hidden = false;
    } else b.hidden = true;
    const t = S && S.relay && num(S.relay.t_ns) != null ? S.relay.t_ns : (S && S.plant ? num(S.plant.t_ns) : null);
    $('clock').textContent = t == null ? 'stopped' : (t / 1e9).toFixed(3) + ' s';
  }

  /* -------------------------------------------------------- incidents */
  function activeSeq() {
    const s = seqs[seqs.length - 1];
    if (!s) return null;
    if (!s.ended) return s;
    return null;
  }
  function lastSeq() { return seqs[seqs.length - 1] || null; }

  function seqRef(s) {
    // zero of the incident: the fault inception the relay reports, if it belongs to it; else first pickup
    const lt = S && S.relay && S.relay.last_trip;
    if (s && s.tf != null) return s.tf;
    if (!s) return 0;
    // the plant's fault inception (model clock) is the true zero; the relay's own
    // t_fault_ns is used when it is earlier than its trip
    const ok = (tf) => tf != null && tf >= 0 && tf <= s.start + 1e6 && tf >= s.start - 2e9;
    for (let k = plantFaults.length - 1; k >= 0; k--) if (ok(plantFaults[k])) { s.tf = plantFaults[k]; return s.tf; }
    const tf = lt ? num(lt.t_fault_ns) : null, tt = lt ? num(lt.t_trip_ns) : null;
    if (ok(tf) && tt != null && tf < tt) { s.tf = tf; return tf; }
    return s.start;
  }

  // zero for a trip: the fault start, or the breaker closing that put the line back on the fault
  function tripZero(s, t) {
    if (s && s.closedAgain != null && s.closedAgain < t) return s.closedAgain;
    return seqRef(s);
  }
  const tripZ = (tp) => tp.re != null ? tp.re : seqRef(tp.seq);
  const tripKnown = (tp) => tp.re != null || (tp.seq && (seqRef(tp.seq), tp.seq.tf != null)) || (elName(tp.el) === '51' && !!tp.seq);

  /* ------------------------------------------------------- faceplate */
  function setLed(name, on, flash) {
    const el = document.querySelector('[data-led="' + name + '"]');
    if (!el) return;
    el.classList.toggle('on', !!on);
    el.classList.toggle('flash', !!on && !!flash);
  }

  function renderFace() {
    const R = partUp('relay') && S.relay ? S.relay : null;
    $('plate').classList.toggle('relay-down', !R);
    const i = R && Array.isArray(R.i_rms) ? R.i_rms : null;
    $('mA').textContent = i ? fmtA(num(i[0])) : 'n/a';
    $('mB').textContent = i ? fmtA(num(i[1])) : 'n/a';
    $('mC').textContent = i ? fmtA(num(i[2])) : 'n/a';

    const seq = activeSeq() || (R && R.ar_state === 'LOCKOUT' ? lastSeq() : null);
    for (let p = 0; p < 3; p++) {
      const p50 = R ? bit(R.picked50, p) : false, p51 = R ? bit(R.picked51, p) : false;
      setLed('pu' + p, p50 || p51);
      const t50 = !!(seq && seq.tripsBy.some((t) => t.el === '50' && (t.ph === p || t.ph < 0)));
      const t51 = !!(seq && seq.tripsBy.some((t) => t.el === '51' && (t.ph === p || t.ph < 0)));
      setLed('50_' + p, p50 || t50);
      setLed('51_' + p, t51 || p51, p51 && !t51);   // blinking while 51 is timing
      setLed('ib' + p, R ? bit(R.blocked, p) : false);
    }
    const tripNow = !!(R && R.trip) || Date.now() < tripFlashUntil;
    setLed('trip', tripNow || !!(seq && seq.tripsBy.length));
    setLed('bf', !!(R && R.bf_trip) || !!(seq && seq.bf != null));
    setLed('svc', !!R && R.ar_state !== 'LOCKOUT' && !R.bf_trip);
    for (const k of ['READY', 'DEAD', 'RECLAIM', 'LOCKOUT']) setLed('ar_' + k, !!R && R.ar_state === k, k === 'DEAD');

    const st = R && R.settings;
    const shots = st ? num(st.shots) : null;
    $('shot').textContent = R && st && num(st.en79) === 0 ? 'off' : (R && shots != null ? 'shot ' + (num(R.shot) || 0) + ' of ' + shots : '');
    $('resetBtn').classList.toggle('armed', !!R && (R.ar_state === 'LOCKOUT' || !!R.bf_trip));
    $('resetBtn').disabled = !R;

    $('stTrips').textContent = R && num(R.trips) != null ? String(R.trips) : 'n/a';
    const lt = R && R.last_trip;
    const op = lt && num(lt.t_trip_ns) != null && num(lt.t_fault_ns) != null && lt.t_trip_ns >= 0 && lt.t_fault_ns >= 0 ? lt.t_trip_ns - lt.t_fault_ns : null;
    const lastT = trips[trips.length - 1];
    $('stOp').textContent = lastT && tripKnown(lastT) && lastT.t > tripZ(lastT) ? fmtMs(lastT.t - tripZ(lastT)) + ' by ' + elName(lastT.el)
      : (op != null && op > 0 ? fmtMs(op) + ' by ' + elName(lt.element) : (lt && lt.element ? 'by ' + elName(lt.element) : 'none'));
    renderSummary(st);
    const L = R && R.latency_us;
    $('stLat').textContent = L && num(L.n) > 0 && num(L.max) != null ? (num(L.p99) != null ? 'p99 ' + Math.round(L.p99) + ', max ' + Math.round(L.max) + ' µs' : 'max ' + Math.round(L.max) + ' µs') : 'not measured yet';
    const sv = R && R.sv;
    $('stSv').textContent = sv && num(sv.frames) != null ? Number(sv.frames).toLocaleString('en-US') + (num(sv.lost) ? ', ' + Number(sv.lost).toLocaleString('en-US') + ' lost' : ', none lost') : 'n/a';
    $('relayHealth').textContent = R ? (R.ar_state === 'LOCKOUT' ? 'locked out' : 'protecting') : 'off line';
  }

  let sumSig = '';
  function renderSummary(st) {
    const sig = JSON.stringify(st || null);
    if (sig === sumSig) return;
    sumSig = sig;
    const dl = $('summary');
    if (!st) { dl.replaceChildren(); return; }
    const sec = (ns) => { const v = num(ns); return v == null ? '?' : v >= 1e9 ? +(v / 1e9).toPrecision(3) + ' s' : +(v / 1e6).toPrecision(3) + ' ms'; };
    const deadArr = Array.isArray(st.dead_ns) ? st.dead_ns : [st.dead0_ns, st.dead1_ns, st.dead2_ns, st.dead3_ns];
    const shots = num(st.shots) || 0;
    const rows = [
      ['50', num(st.en50) !== 0, fmtA(num(st.pickup50_a)) + ' A, ' + (num(st.delay50_ns) ? sec(st.delay50_ns) : 'instant')],
      ['51', num(st.en51) !== 0, fmtA(num(st.pickup51_a)) + ' A, ' + curveKey(st.curve) + ' ' + num(st.tms)],
      ['Inrush', num(st.en_inrush) !== 0, 'block at ' + Math.round((num(st.h2_ratio) || 0) * 100) + ' % second harmonic'],
      ['50BF', num(st.en50bf) !== 0, fmtA(num(st.bf_current_a)) + ' A after ' + sec(st.bf_time_ns)],
      ['79', num(st.en79) !== 0, shots + ' shot' + (shots === 1 ? '' : 's') + (shots ? ', ' + deadArr.slice(0, shots).map(sec).join(' then ') : '')],
    ];
    dl.replaceChildren(...rows.map(([k, on, v]) => {
      const d = document.createElement('div');
      const dt = document.createElement('dt'); dt.textContent = k;
      const dd = document.createElement('dd'); dd.textContent = on ? v : 'off'; if (!on) dd.className = 'off';
      d.append(dt, dd); return d;
    }));
  }

  function elName(e) {
    const s = String(e == null ? '' : e);
    if (s === '50' || s === '51') return s;
    if (s === 'BF' || s === '50BF') return '50BF';
    if (s === '0' || s === '') return 'relay';
    return s;
  }

  /* ------------------------------------------------------------ mimic */
  const LX0 = 470, LX1 = 860;  // line 0 km .. 10 km
  (function buildScale() {
    const g = $('scale');
    let h = '';
    for (let k = 0; k <= 10; k++) {
      const x = LX0 + (LX1 - LX0) * k / 10;
      h += '<line x1="' + x + '" y1="190" x2="' + x + '" y2="' + (k % 2 ? 195 : 199) + '"/>';
      if (k % 2 === 0) h += '<text x="' + x + '" y="214" text-anchor="middle">' + k + '</text>';
    }
    h += '<text x="' + (LX1 + 12) + '" y="214">km</text>';
    g.innerHTML = h;
  })();

  function setLive(id, on) { $(id).classList.toggle('live', !!on); }
  function setBrk(id, closed, jammed, deadIn, known) {
    const g = $(id);
    g.classList.toggle('closed', known && closed);
    g.classList.toggle('open', known && !closed);
    g.classList.toggle('jammed', known && !!jammed);
    g.classList.toggle('deadin', !!deadIn);
    g.classList.toggle('unknown', !known);
    g.querySelector('.brk-word').textContent = !known ? 'no data' : (closed ? (jammed ? 'jammed' : 'closed') : 'open');
  }

  function renderMimic() {
    const P = partUp('plant') && S.plant ? S.plant : null;
    const R = partUp('relay') && S.relay ? S.relay : null;
    $('plate').querySelector('.mimic').classList.toggle('plant-down', !P);
    const up = P ? !!num(P.up_closed) : false;
    const own = P ? !!num(P.own_closed) : false;
    const lineLive = up && own;
    setLive('segSrc', !!P);
    $('src').classList.toggle('live', !!P);
    setLive('segUp', up); setLive('segBus', up); setLive('segFd', up);
    setLive('segLine', lineLive); setLive('segLoad', lineLive);
    $('load').classList.toggle('live', lineLive);
    setBrk('brkUp', up, false, !P, !!P);
    setBrk('brkOwn', own, P && !!num(P.jammed), !up, !!P);

    const pf = P && P.fault && typeof P.fault === 'object' ? P.fault : null;
    const fActive = P ? !!num(P.fault_active) : false;
    const loc = pf && num(pf.location) != null ? num(pf.location) : (lastFault ? lastFault.loc : null);
    const ftype = pf && pf.type ? String(pf.type) : (lastFault ? lastFault.type : '');
    const fkind = pf && pf.permanent != null ? (num(pf.permanent) ? 'perm' : 'temp') : (lastFault ? lastFault.kind : '');
    const fm = $('faultMark');
    const showFault = fActive;
    const fx = LX0 + (LX1 - LX0) * (loc != null ? Math.min(1, Math.max(0, loc)) : 0.5);
    fm.setAttribute('transform', 'translate(' + fx.toFixed(1) + ' 180)');
    fm.setAttribute('opacity', showFault ? '1' : '0');
    fm.classList.toggle('active', showFault && lineLive);
    $('faultWord').textContent = ftype ? ftype + (fkind ? (fkind === 'perm' ? ' permanent' : ' temporary') : '') : 'Fault';
    const fp = $('segFault');
    fp.setAttribute('d', 'M88 180 H150 M186 180 H246 M254 180 H402 M438 180 H' + fx.toFixed(1));
    fp.classList.toggle('on', showFault && lineLive);

    const i = R && Array.isArray(R.i_rms) ? R.i_rms : (P && Array.isArray(P.i_rms) ? P.i_rms : null);
    $('fA').textContent = i ? fmtA(num(i[0])) : 'n/a';
    $('fB').textContent = i ? fmtA(num(i[1])) : 'n/a';
    $('fC').textContent = i ? fmtA(num(i[2])) : 'n/a';
    $('loadWord').textContent = P && num(P.load_mva) != null ? num(P.load_mva).toFixed(1) + ' MVA' : 'n/a';

    const tripping = !!(R && R.trip) || Date.now() < tripFlashUntil;
    $('wireTrip').classList.toggle('on', tripping);
    $('relayBox').classList.toggle('tripping', tripping || !!(R && R.bf_trip));
    $('wireBf').classList.toggle('on', !!(R && R.bf_trip));
    $('mimicHint').textContent = !P ? (serverUp ? 'The plant process is not running, so the feeder state is unknown.' : '') : '';
  }

  /* ----------------------------------------------------------- status */
  let tripSince = 0;
  function renderStatus() {
    const R = partUp('relay') && S.relay ? S.relay : null;
    if (R && R.trip) { if (!tripSince) tripSince = Date.now(); } else tripSince = 0;
    const P = partUp('plant') && S.plant ? S.plant : null;
    const st = R && R.settings ? R.settings : {};
    const led = $('statusLed');
    let main = '', sub = '', tone = 'green', alarm = false;
    const now = R ? num(R.t_ns) : null;
    const seq = lastSeq();
    const ref = seq ? seqRef(seq) : 0;
    const tripTxt = (t) => 'Tripped by ' + elName(t.el) + (t.ph >= 0 ? ' on phase ' + PH[t.ph] : '') + (t.i != null ? ' at ' + fmtA(t.i) + ' A' : '') + ' in ' + fmtMs(t.t - tripZ(t)) + (t.re != null ? ' after the reclose.' : '.');

    if (!serverUp) { main = 'The panel has lost contact with the relay box.'; sub = 'Nothing on this page is live until it answers again.'; tone = 'red'; alarm = true; }
    else if (!R) { main = 'The relay is not running. The feeder has no protection.'; sub = P ? 'The plant is still reporting, so the diagram stays live.' : ''; tone = 'red'; alarm = true; }
    else if (R.bf_trip || (seq && !seq.ended && seq.bf != null)) {
      main = 'The feeder breaker failed to open. 50BF tripped the upstream breaker' + (seq && seq.bf != null ? ' ' + fmtMs(seq.bf - ref) + ' after the fault.' : '.');
      sub = P && !num(P.up_closed) ? 'The bus is dead. Free the breaker, reset the lockout, then close the upstream breaker.' : 'Reset the lockout once the breaker is free.';
      tone = 'red'; alarm = true;
    } else if (R.ar_state === 'LOCKOUT') {
      const n = seq ? seq.recloses : 0;
      main = n ? 'Locked out. The fault was still there after ' + n + ' reclose' + (n > 1 ? 's' : '') + '.' : 'Locked out. The relay will not reclose.';
      sub = 'Clear the fault on the bench, then press Reset lockout to close the breaker again.';
      tone = 'red'; alarm = true;
    } else if (R.ar_state === 'DEAD') {
      const deadArr = Array.isArray(st.dead_ns) ? st.dead_ns : [st.dead0_ns, st.dead1_ns, st.dead2_ns, st.dead3_ns];
      const shot = num(R.shot) || 0;
      const dead = num(deadArr[shot]);
      if (seq && seq.cleared != null) {
        const from = Math.max(seq.cleared, seq.open != null ? seq.open : seq.cleared);
        main = 'Fault cleared in ' + fmtMs(seq.cleared - ref) + '.' + (dead != null && now != null ? ' Reclosing in ' + fmtS1(dead - (now - from)) + '.' : ' Waiting to reclose.');
      } else main = 'Breaker open. Waiting for the fault current to clear.';
      sub = seq && seq.tripsBy.length ? tripTxt(seq.tripsBy[seq.tripsBy.length - 1]) : '';
      tone = 'amber';
    } else if (R.ar_state === 'RECLAIM') {
      const rc = num(st.reclaim_ns);
      main = 'Reclosed. The line is on trial' + (seq && seq.closedAgain != null && rc != null && now != null ? ' for ' + fmtS1(rc - (now - seq.closedAgain)) + ' more.' : '.');
      sub = 'If the fault comes back the relay trips again' + (num(R.shot) >= num(st.shots) ? ' and locks out.' : ' and tries once more.');
      tone = 'amber';
    } else if (R.trip) {
      const t = seq && seq.tripsBy.length ? seq.tripsBy[seq.tripsBy.length - 1] : null;
      const stuck = tripSince && Date.now() - tripSince > 1500 && P && num(P.own_closed);
      main = stuck ? 'The relay is tripping but the feeder breaker has not opened.' : t ? tripTxt(t) : 'Tripping.';
      sub = stuck ? 'The trip is out on GOOSE. Check that the breaker process is receiving it.' : 'Waiting for the breaker to open.';
      tone = 'red'; alarm = true;
    } else if (anyBits(R.picked50) || anyBits(R.picked51)) {
      const ph = words(phasesOf((Array.isArray(R.picked50) ? R.picked50.map((v, k) => v || bit(R.picked51, k)) : ((R.picked50 | 0) | (R.picked51 | 0)))));
      main = 'Overcurrent on phase ' + ph + '.';
      sub = anyBits(R.picked51) && !anyBits(R.picked50) ? '51 is timing on the ' + curveNames[curveKey(st.curve)] + ' curve.' : '50 picked up.';
      tone = 'amber';
    } else if (anyBits(R.blocked)) {
      main = 'Transformer inrush on phase ' + words(phasesOf(R.blocked)) + '. 51 is held back.';
      sub = 'The second harmonic says this is magnetising current, not a fault.';
      tone = 'amber';
    } else if (P && !num(P.up_closed)) {
      main = 'The upstream breaker is open. The bus is dead.'; sub = 'Close it from the bench when the feeder is safe.'; tone = 'red'; alarm = true;
    } else if (P && !num(P.own_closed)) {
      main = 'The feeder breaker is open.'; sub = 'Nothing flows to the load. Close it from the bench when the line is safe.'; tone = 'amber';
    } else if (seq && seq.ended && seq.reclaimOk != null && now != null && now - seq.reclaimOk < 30e9) {
      main = 'Back in service. The fault was temporary and the reclose held.';
      sub = seq.cleared != null ? 'Fault cleared in ' + fmtMs(seq.cleared - ref) + (seq.tripsBy.length ? ', ' + tripTxt(seq.tripsBy[0]).replace(/^T/, 't').replace(/\.$/, '') : '') + '.' : '';
    } else if (seq && seq.inrush && !seq.tripsBy.length && now != null && now - seq.end < 15e9) {
      main = 'In service. The transformer energised without a trip.';
      sub = 'Inrush blocking held 51 back on phase ' + words(seq.inrushPh.slice().sort().map((p) => PH[p])) + '.';
    } else {
      const i = Array.isArray(R.i_rms) ? Math.max(...R.i_rms.map((v) => num(v) || 0)) : null;
      main = 'In service. Load ' + (i != null ? fmtA(i) + ' A' : 'normal') + ', no fault on the line.';
      sub = num(st.pickup51_a) != null ? '51 picks up at ' + fmtA(num(st.pickup51_a)) + ' A, 50 at ' + fmtA(num(st.pickup50_a)) + ' A.' : '';
    }
    $('statusMain').textContent = main;
    $('statusSub').textContent = sub;
    $('status').classList.toggle('alarm', alarm);
    led.className = 'led big on ' + (tone === 'green' ? 'green' : tone === 'amber' ? 'amber' : 'red');
  }

  /* ----------------------------------------------------------- events */
  function normEv(o) {
    if (!o || typeof o !== 'object') return null;
    const type = String(o.type != null ? o.type : (o.event != null ? o.event : '')).toUpperCase();
    if (!type) return null;
    let ph = o.phase;
    if (typeof ph === 'string') ph = PH.indexOf(ph.toUpperCase());
    ph = num(ph); if (ph == null || ph < 0 || ph > 2) ph = -1;
    const el = o.element != null ? String(o.element) : (o.el != null ? String(o.el) : '');
    const t = num(o.t_ns != null ? o.t_ns : o.t);
    if (t == null) return null;
    return { t, type, el: el === '0' ? '' : el, ph, v: num(o.value_a != null ? o.value_a : (o.i_a != null ? o.i_a : o.value)), shot: num(o.shot),
      name: typeof o.name === 'string' ? o.name : '', text: typeof o.text === 'string' ? o.text : '', sq: num(o.seq) };
  }

  function addEvent(e) {
    const key = e.t + '|' + e.type + '|' + e.ph + '|' + e.el + '|' + (e.sq != null ? e.sq : '') + '|' + e.name;
    if (evKeys.has(key)) return false;
    evKeys.add(key);
    events.push(e);
    e.key = key;
    if (events.length > 400) { const x = events.shift(); evKeys.delete(x.key); }
    if (!EVT[e.type] && !e.text && e.type !== 'RECORD') { e.seq = null; return true; }
    // incident tracking
    let s = seqs[seqs.length - 1];
    // an incident that went quiet with the relay back at ready is over
    if (s && !s.ended) {
      const ar = S && S.relay ? S.relay.ar_state : null;
      const reclaim = S && S.relay && S.relay.settings ? num(S.relay.settings.reclaim_ns) || 10e9 : 10e9;
      if (e.t - s.end > reclaim + 1e9 || (ar === 'READY' && e.t - s.end > 2e9 && s.lockout == null)) { s.ended = true; s.quiet = false; }
    }
    const starts = e.type === 'PICKUP' || e.type === 'INRUSH_BLOCK' || e.type === 'TRIP' || e.type === 'BF_TRIP';
    if (starts && (!s || s.ended)) {
      s = { start: e.t, end: e.t, ended: false, quiet: false, tripsBy: [], recloses: 0, open: null, cleared: null, closedAgain: null, reclaimOk: null, lockout: null, bf: null, inrush: false, inrushPh: [], n: seqs.length + 1 };
      seqs.push(s);
      if (seqs.length > 50) seqs.shift();
    }
    e.seq = s && (!s.ended || e.type === 'RESET' || e.type === 'RECLAIM_OK') ? s : null;
    if (!s || !e.seq) return true;
    s.end = e.t;
    switch (e.type) {
      case 'TRIP': {
        // zero is the reclose that put the line back on the fault, else the fault start (known once the relay reports it)
        const re = s.closedAgain != null && s.closedAgain < e.t ? s.closedAgain : null;
        const tp = { el: e.el, ph: e.ph, i: e.v, t: e.t, re, seq: s };
        s.tripsBy.push(tp);
        s.ended = false; s.quiet = false; tripFlashUntil = Date.now() + 400;
        if (e.v != null && e.v > 0) { trips.push(tp); if (trips.length > 40) trips.shift(); lastCurveSig = ''; }
        break;
      }
      case 'BREAKER_OPEN': s.open = e.t; break;
      case 'FAULT_CLEARED': s.cleared = e.t; break;
      case 'BF_TRIP': s.bf = e.t; break;
      case 'RECLOSE': s.recloses++; break;
      case 'BREAKER_CLOSED': s.closedAgain = e.t; break;
      case 'RECLAIM_OK': s.reclaimOk = e.t; s.ended = true; break;
      case 'LOCKOUT': s.lockout = e.t; break;
      case 'RESET': s.ended = true; break;
      case 'INRUSH_BLOCK': s.inrush = true; if (e.ph >= 0 && !s.inrushPh.includes(e.ph)) s.inrushPh.push(e.ph); break;
      default: break;
    }
    return true;
  }

  const EVT = {
    PICKUP: ['Pickup', 'warn', (e) => (e.el ? e.el + ' picked up' : 'Picked up')],
    DROPOUT: ['Dropout', '', (e) => (e.el ? e.el + ' dropped out' : 'Dropped out')],
    TRIP: ['Trip', 'trip', (e) => 'Trip by ' + elName(e.el)],
    INRUSH_BLOCK: ['Inrush', 'warn', () => 'Inrush block, 51 held back'],
    BREAKER_OPEN: ['Breaker', '', () => 'Feeder breaker open'],
    BREAKER_CLOSED: ['Breaker', '', () => 'Feeder breaker closed'],
    FAULT_CLEARED: ['Cleared', 'ok', () => 'Fault current gone'],
    BF_TRIP: ['50BF', 'trip', () => 'Breaker failure, upstream breaker tripped'],
    RECLOSE: ['79', '', (e) => 'Reclose' + (e.shot ? ' shot ' + e.shot : '')],
    RECLAIM_OK: ['79', 'ok', () => 'Reclaim complete, back to ready'],
    LOCKOUT: ['Lockout', 'trip', () => 'Lockout, no more recloses'],
    RESET: ['Reset', 'ok', () => 'Lockout reset by the operator'],
  };

  function renderEvents() {
    const ol = $('evList');
    $('evEmpty').hidden = events.length > 0;
    const frag = document.createDocumentFragment();
    let lastSeqObj;
    const now = Date.now();
    // one row per event, phases of the same event within 25 ms folded together
    const rows = [];
    for (const e of events) {
      const r = rows[rows.length - 1];
      if (r && e.ph >= 0 && r.ph.length && r.type === e.type && r.el === e.el && r.seq === e.seq && e.t - r.t < 25e6 && !r.ph.includes(e.ph)) {
        r.ph.push(e.ph); if (e.v != null && (r.v == null || e.v > r.v)) r.v = e.v; if (e.at > r.at) r.at = e.at; continue;
      }
      rows.push({ t: e.t, type: e.type, el: e.el, ph: e.ph >= 0 ? [e.ph] : [], v: e.v, seq: e.seq, at: e.at, shot: e.shot, text: e.text, name: e.name });
    }
    for (let k = rows.length - 1; k >= 0; k--) {
      const e = rows[k];
      if (e.seq !== lastSeqObj && e.seq) {
        const sep = document.createElement('li');
        sep.className = 'ev-sep';
        const s = e.seq;
        const what = s.bf != null ? 'breaker failure' : s.lockout != null ? 'locked out' : s.reclaimOk != null ? 'reclosed' : s.tripsBy.length ? 'tripped' : s.inrush ? 'inrush, no trip' : 'pickup, no trip';
        sep.textContent = 'Incident ' + s.n + ', ' + what;
        frag.appendChild(sep);
      } else if (!e.seq && lastSeqObj) {
        const sep = document.createElement('li');
        sep.className = 'ev-sep';
        sep.textContent = 'Outside an incident';
        frag.appendChild(sep);
      }
      lastSeqObj = e.seq;
      const d = EVT[e.type] || (e.type === 'RECORD' ? ['Record', '', () => 'Disturbance record saved'] :
        [e.type.charAt(0) + e.type.slice(1).replace(/_/g, ' ').toLowerCase(), '', () => e.text || e.type.replace(/_/g, ' ').toLowerCase()]);
      const li = document.createElement('li');
      li.className = 'ev' + (d[1] ? ' sev-' + d[1] : '') + (e.at && now - e.at < 900 ? ' fresh' : '');
      const t = document.createElement('span');
      t.className = 'ev-t';
      if (e.seq) { const dt = e.t - seqRef(e.seq); t.textContent = (dt >= 0 ? '+' : '') + fmtMs(dt); }
      else t.textContent = (e.t / 1e9).toFixed(2) + ' s';
      const b = document.createElement('span');
      b.className = 'ev-body';
      const tag = document.createElement('span');
      tag.className = 'ev-tag';
      tag.textContent = d[0];
      b.appendChild(tag);
      b.appendChild(document.createTextNode(d[2](e)));
      if (e.ph.length) {
        b.appendChild(document.createTextNode(e.ph.length > 1 ? ', phases ' : ', phase '));
        e.ph.sort().forEach((p, j) => {
          const ph = document.createElement('span');
          ph.className = 'ev-ph p' + p;
          ph.textContent = PH[p];
          if (j) b.appendChild(document.createTextNode(' '));
          b.appendChild(ph);
        });
      }
      if (e.v != null && e.v > 0 && (e.type === 'PICKUP' || e.type === 'TRIP' || e.type === 'INRUSH_BLOCK' || e.type === 'BF_TRIP')) { b.appendChild(document.createTextNode(', ')); const v = document.createElement('span'); v.className = 'ev-v'; v.textContent = fmtA(e.v) + ' A'; b.appendChild(v); }
      li.appendChild(t); li.appendChild(b);
      frag.appendChild(li);
    }
    ol.replaceChildren(frag);
  }

  function connectEvents() {
    let es;
    try { es = new EventSource('/api/events'); } catch (e) { return; }
    let pending = false;
    es.onmessage = (m) => {
      let o; try { o = JSON.parse(m.data); } catch (e) { return; }
      const e = normEv(o);
      if (!e) return;
      e.at = Date.now();
      if (addEvent(e)) {
        freshUntil = Date.now() + 1000;
        if (!pending) { pending = true; requestAnimationFrame(() => { pending = false; renderEvents(); }); }
        if (e.type === 'RECORD' && e.name) { recPinned = false; pollRecords().then(() => { if (!recPinned) loadRecord(e.name); }); }
        else if (e.type === 'FAULT_CLEARED' || e.type === 'LOCKOUT' || e.type === 'BF_TRIP' || e.type === 'RECLAIM_OK') setTimeout(pollRecords, 900);
      }
    };
  }

  /* ------------------------------------------------------------ bench */
  const typeHelp = { '3PH': 'All three phases shorted together', AG: 'Phase A to ground', BG: 'Phase B to ground', CG: 'Phase C to ground', AB: 'Phase A to phase B', BC: 'Phase B to phase C', CA: 'Phase C to phase A' };
  function segCtl(id, cb) {
    const g = $(id);
    g.addEventListener('click', (ev) => {
      const b = ev.target.closest('button'); if (!b) return;
      for (const x of g.querySelectorAll('button')) x.classList.toggle('on', x === b);
      if (cb) cb(b.dataset.v);
    });
    return () => g.querySelector('button.on').dataset.v;
  }
  const getType = segCtl('fType', (v) => { $('fTypeHelp').textContent = typeHelp[v] || ''; });
  const getKind = segCtl('fKind');
  const getRf = segCtl('fRf');
  const loc = $('fLoc');
  const locUpd = () => { $('fLocVal').textContent = (loc.value / 10).toFixed(1) + ' km'; loc.style.setProperty('--p', loc.value + '%'); };
  loc.addEventListener('input', locUpd); locUpd();

  function benchMsg(t, err) { const m = $('benchMsg'); m.textContent = t; m.classList.toggle('err', !!err); }
  async function send(part, cmd, okText) {
    const r = await api('/api/' + part, { cmd });
    if (r.ok) benchMsg(okText || 'Done.', false); else benchMsg(r.message, true);
    return r.ok;
  }

  $('applyFault').addEventListener('click', async () => {
    const type = getType(), kind = getKind(), rf = getRf(), x = loc.value / 100;
    const ok = await send('plant', 'fault ' + type + ' ' + x.toFixed(2) + ' ' + rf + ' 0 ' + kind,
      typeHelp[type] + ' at ' + (x * 10).toFixed(1) + ' km, ' + (kind === 'perm' ? 'permanent.' : 'temporary.'));
    if (ok) lastFault = { type, loc: x, kind };
  });
  $('clearFault').addEventListener('click', () => send('plant', 'clear', 'Fault removed from the line.'));
  $('inrush').addEventListener('click', () => send('plant', 'inrush 3000 0.3 0.35', 'Transformer energised. Watch the inrush block.'));
  $('loadStep').addEventListener('click', () => {
    const P = S && S.plant; const hi = P && num(P.load_mva) >= 8;
    send('plant', 'load ' + (hi ? 5 : 9), hi ? 'Load back to 5 MVA.' : 'Load stepped to 9 MVA, about 470 A, above the 51 pickup.');
  });
  $('jam').addEventListener('click', () => {
    const j = S && S.plant && num(S.plant.jammed);
    send('plant', 'jam ' + (j ? 0 : 1), j ? 'Feeder breaker freed.' : 'Feeder breaker jammed. The next trip will need 50BF.');
  });
  $('closeBrk').addEventListener('click', () => {
    const P = S && S.plant;
    if (P && !num(P.up_closed)) send('breaker', 'close_upstream', 'Closing the upstream breaker Q0.');
    else send('breaker', 'close_own', 'Closing the feeder breaker Q1.');
  });
  $('resetPlant').addEventListener('click', async () => { if (await send('plant', 'reset', 'Plant model reset to normal load.')) lastFault = null; });
  $('resetBtn').addEventListener('click', async () => {
    const r = await api('/api/relay', { cmd: 'reset_lockout' });
    benchMsg(r.ok ? 'Lockout reset.' : r.message, !r.ok);
  });

  function renderBench() {
    const P = partUp('plant') && S.plant ? S.plant : null;
    const R0 = partUp('relay') && S.relay ? S.relay : null;
    for (const id of ['applyFault', 'clearFault', 'inrush', 'loadStep', 'jam', 'resetPlant']) $(id).disabled = !P;
    const upOpen = P && !num(P.up_closed), ownOpen = P && !num(P.own_closed);
    $('closeBrk').disabled = !partUp('breaker') || !P || (!upOpen && !ownOpen) || (R0 && R0.ar_state !== 'READY' && !upOpen);
    $('closeBrk').querySelector('b').textContent = upOpen ? 'Close Q0' : 'Close Q1';
    $('closeBrkSub').textContent = !P ? 'no plant' : upOpen ? 'upstream breaker' : ownOpen ? (R0 && R0.ar_state === 'LOCKOUT' ? 'reset lockout first' : R0 && R0.ar_state !== 'READY' ? 'relay recloses it' : 'feeder breaker') : 'both are closed';
    const j = P && !!num(P.jammed);
    $('jam').classList.toggle('on', j);
    $('jam').querySelector('b').textContent = j ? 'Free breaker' : 'Jam breaker';
    $('jamSub').textContent = j ? 'Q1 is jammed now' : 'Q1 will not open';
    const hi = P && num(P.load_mva) >= 8;
    $('loadStepSub').textContent = hi ? '9 back to 5 MVA' : '5 to 9 MVA';
    $('clearFault').disabled = !P || !num(P.fault_active);
  }

  /* ---------------------------------------------------------- records */
  let recNames = [];
  let recShown = '';
  let recPinned = false;
  let rec = null;
  const recLabel = (n) => {
    const m = /^(\d{4})(\d{2})(\d{2})-(\d{2})(\d{2})(\d{2})-(\d+)$/.exec(n);
    return m ? m[4] + ':' + m[5] + ':' + m[6] + ' UTC, record ' + m[7] : n;
  };
  async function pollRecords() {
    const r = await api('/api/records');
    if (!r.ok || !r.data || !Array.isArray(r.data.records)) return;
    const names = r.data.records.map((x) => x.name).slice(0, 30);
    const changed = names.join() !== recNames.join();
    recNames = names;
    if (changed) {
      const sel = $('recSelect');
      sel.replaceChildren(...(names.length ? names.map((n) => { const o = document.createElement('option'); o.value = n; o.textContent = recLabel(n); return o; }) : [Object.assign(document.createElement('option'), { value: '', textContent: 'No records yet' })]));
      if (!recPinned && names[0] && names[0] !== recShown) loadRecord(names[0]);
      else sel.value = recShown;
    }
  }
  $('recSelect').addEventListener('change', (e) => { recPinned = e.target.value !== recNames[0]; if (e.target.value) loadRecord(e.target.value); });
  async function loadRecord(name) {
    const r = await api('/api/records/' + encodeURIComponent(name));
    if (!r.ok) { $('waveEmpty').textContent = r.message; $('waveEmpty').hidden = false; rec = null; drawWave(); return; }
    rec = r.data; recShown = name; $('recSelect').value = name;
    $('waveEmpty').hidden = true;
    drawWave();
  }

  function setupCanvas(cv) {
    const w = cv.clientWidth, h = cv.clientHeight, d = window.devicePixelRatio || 1;
    if (cv.width !== Math.round(w * d) || cv.height !== Math.round(h * d)) { cv.width = Math.round(w * d); cv.height = Math.round(h * d); }
    const c = cv.getContext('2d');
    c.setTransform(d, 0, 0, d, 0, 0);
    c.clearRect(0, 0, w, h);
    return { c, w, h };
  }

  function drawWave() {
    const cv = $('wave');
    const { c, w, h } = setupCanvas(cv);
    if (w < 50 || h < 50) return;
    const ink3 = css('--ink-3'), grat = css('--grat'), gratHi = css('--grat-hi'), bg = css('--scope-bg');
    c.fillStyle = bg; c.fillRect(0, 0, w, h);
    if (!rec || !Array.isArray(rec.t_us) || rec.t_us.length < 2) return;
    const n = rec.t_us.length;
    const trig = num(rec.trigger_us) != null ? rec.trigger_us : rec.t_us[0];
    const t0 = (rec.t_us[0] - trig) / 1000, t1 = (rec.t_us[n - 1] - trig) / 1000;
    const digi = [['trip', 'Trip', css('--led-red')], ['close', 'Close', css('--live')], ['brk', 'Breaker', css('--ink-2')], ['bf', '50BF', css('--led-amber')]].filter((d) => Array.isArray(rec[d[0]]));
    const L = 52, Rr = 14, T = 12, rowH = 15, dH = digi.length * rowH + 10, B = 24;
    const aH = h - T - B - dH;
    const X = (ms) => L + (ms - t0) / (t1 - t0) * (w - L - Rr);
    let peak = 1;
    for (const k of ['ia', 'ib', 'ic']) if (rec[k]) for (const v of rec[k]) if (Math.abs(v) > peak) peak = Math.abs(v);
    const steps = [1, 2, 2.5, 5]; let step = 1, mag = Math.pow(10, Math.floor(Math.log10(peak / 2)));
    for (const s of steps) { if (s * mag * 2 >= peak / 1.0) { step = s * mag; break; } step = 10 * mag; }
    const ymax = Math.ceil(peak * 1.08 / step) * step;
    const Y = (v) => T + aH / 2 - v / ymax * aH / 2;

    c.lineWidth = 1; c.font = '11px "IBM Plex Mono", monospace'; c.fillStyle = ink3; c.textBaseline = 'middle';
    // cycles grid: one division per 20 ms cycle
    const per = 1000 / (num(rec.f0) || 50);
    for (let k = Math.ceil(t0 / per); k * per <= t1; k++) {
      const x = Math.round(X(k * per)) + 0.5;
      c.strokeStyle = k === 0 ? gratHi : grat;
      c.beginPath(); c.moveTo(x, T); c.lineTo(x, T + aH + dH - 4); c.stroke();
      if (k % 2 === 0 && x < w - Rr - 30) { c.textAlign = 'center'; c.fillText((k * per).toFixed(0), x, h - 10); }
    }
    c.textAlign = 'left'; c.fillText('ms', w - Rr - 14, h - 10);
    for (let v = -ymax; v <= ymax + 1e-9; v += step) {
      const y = Math.round(Y(v)) + 0.5;
      c.strokeStyle = v === 0 ? gratHi : grat;
      c.beginPath(); c.moveTo(L, y); c.lineTo(w - Rr, y); c.stroke();
      c.textAlign = 'right';
      c.fillText(Math.abs(ymax) >= 2000 ? (v / 1000).toFixed(step < 1000 ? 1 : 0) + ' kA' : Math.round(v) + ' A', L - 6, y);
    }
    // traces
    const cols = [css('--pa'), css('--pb'), css('--pc')];
    const keys = ['ia', 'ib', 'ic'];
    c.save(); c.beginPath(); c.rect(L, T, w - L - Rr, aH); c.clip();
    c.lineWidth = 1.5; c.lineJoin = 'round';
    keys.forEach((k, p) => {
      const a = rec[k]; if (!a) return;
      c.strokeStyle = cols[p]; c.beginPath();
      for (let i = 0; i < n; i++) { const x = X((rec.t_us[i] - trig) / 1000), y = Y(a[i]); i ? c.lineTo(x, y) : c.moveTo(x, y); }
      c.stroke();
    });
    c.restore();
    // digital rows
    let y0 = T + aH + 8;
    c.font = '600 11px "Barlow Condensed", sans-serif';
    for (const [k, label, col] of digi) {
      const a = rec[k];
      c.fillStyle = ink3; c.textAlign = 'right'; c.fillText(label.toUpperCase(), L - 6, y0 + rowH / 2 - 1);
      c.strokeStyle = col; c.fillStyle = col; c.lineWidth = 1.5;
      c.beginPath();
      const hi = y0 + 3, lo = y0 + rowH - 3;
      for (let i = 0; i < n; i++) { const x = X((rec.t_us[i] - trig) / 1000), y = a[i] ? hi : lo; if (!i) c.moveTo(x, y); else { c.lineTo(x, a[i - 1] ? hi : lo); c.lineTo(x, y); } }
      c.stroke();
      c.globalAlpha = 0.18;
      for (let i = 0; i < n - 1; i++) if (a[i]) { const x = X((rec.t_us[i] - trig) / 1000), x2 = X((rec.t_us[i + 1] - trig) / 1000); c.fillRect(x, hi, x2 - x + 0.5, lo - hi); }
      c.globalAlpha = 1;
      y0 += rowH;
    }
    // markers: trigger, trip, breaker open
    let lastEdge = -1, lane = 0;
    const mark = (ms, label, col) => {
      const x = Math.round(X(ms)) + 0.5;
      lane = x < lastEdge + 4 ? lane + 1 : 0;
      c.strokeStyle = col; c.setLineDash([3, 3]); c.lineWidth = 1;
      c.beginPath(); c.moveTo(x, T); c.lineTo(x, T + aH + dH - 4); c.stroke(); c.setLineDash([]);
      c.font = '600 11.5px "Barlow Condensed", sans-serif';
      const tw = c.measureText(label).width + 10;
      const lx = Math.min(x + 4, w - Rr - tw);
      const ly = T + 2 + lane * 18;
      c.fillStyle = bg; c.fillRect(lx, ly, tw, 16);
      c.fillStyle = col; c.textAlign = 'left'; c.fillText(label, lx + 5, ly + 8);
      lastEdge = Math.max(lastEdge, lx + tw);
      return lastEdge;
    };
    let edge = -1;
    const find = (arr, from, val) => { if (!arr) return -1; for (let i = Math.max(1, from); i < n; i++) if (!!arr[i] === val && !!arr[i - 1] !== val) return i; return -1; };
    const iTrip = find(rec.trip, 1, true);
    const iOpen = find(rec.brk, 1, false);
    edge = mark(0, 'TRIGGER', css('--ink-2'));
    if (iTrip > 0) { const ms = (rec.t_us[iTrip] - trig) / 1000; mark(ms, 'TRIP +' + ms.toFixed(1) + ' MS', css('--led-red')); }
    if (iOpen > 0) { const ms = (rec.t_us[iOpen] - trig) / 1000; mark(ms, 'OPEN +' + ms.toFixed(1) + ' MS', css('--ink')); }
    const iBf = find(rec.bf, 1, true);
    if (iBf > 0) { const ms = (rec.t_us[iBf] - trig) / 1000; mark(ms, '50BF +' + ms.toFixed(1) + ' MS', css('--led-amber')); }
    // legend: peak per phase, along the bottom of the analog area
    c.font = '600 12px "Barlow Condensed", sans-serif'; c.textAlign = 'right';
    let lx = w - Rr - 6;
    const ly = T + aH - 10;
    for (let p = 2; p >= 0; p--) {
      const pk = rec[keys[p]] ? Math.max(...rec[keys[p]].map(Math.abs)) : 0;
      const s = 'I' + PH[p] + ' PEAK ' + (pk >= 1000 ? (pk / 1000).toFixed(2) + ' KA' : Math.round(pk) + ' A');
      c.fillStyle = bg; const tw = c.measureText(s).width; c.fillRect(lx - tw - 4, ly - 8, tw + 8, 16);
      c.fillStyle = cols[p]; c.fillText(s, lx, ly); lx -= tw + 14;
    }
  }

  /* ------------------------------------------------------------ curve */
  function trackTrips() {
    const R = partUp('relay') && S.relay ? S.relay : null;
    const lt = R && R.last_trip;
    if (!lt || partUp('events')) return;
    const tf = num(lt.t_fault_ns), tt = num(lt.t_trip_ns), i = num(lt.i_a);
    if (tf == null || tt == null || i == null || tf < 0 || tt < tf || i <= 0) return;
    const key = tf + '|' + tt;
    if (key === lastTripKey) return;
    lastTripKey = key;
    trips.push({ i, t: tt, re: tf, el: lt.element, key });
    if (trips.length > 40) trips.shift();
    drawCurve();
  }

  let lastCurveSig = '';
  function drawCurve() {
    const cv = $('curve');
    const { c, w, h } = setupCanvas(cv);
    if (w < 50 || h < 50) return;
    const R = S && partUp('relay') && S.relay ? S.relay : null;
    const st = R && R.settings ? R.settings : null;
    const ink = css('--ink'), ink2 = css('--ink-2'), ink3 = css('--ink-3'), grat = css('--grat'), gratHi = css('--grat-hi'), bg = css('--scope-bg');
    c.fillStyle = bg; c.fillRect(0, 0, w, h);
    const L = 44, Rr = 14, T = 18, B = 24;
    const xmin = Math.log10(100), xmax = Math.log10(30000), ymin = Math.log10(0.01), ymax = Math.log10(100);
    const X = (I) => L + (Math.log10(I) - xmin) / (xmax - xmin) * (w - L - Rr);
    const Y = (t) => T + (ymax - Math.log10(t)) / (ymax - ymin) * (h - T - B);
    c.lineWidth = 1; c.font = '11px "IBM Plex Mono", monospace'; c.textBaseline = 'middle';
    for (let d = 2; d <= 4; d++) for (let m = 1; m < 10; m++) {
      const I = m * Math.pow(10, d); if (I < 100 || I > 30000) continue;
      const x = Math.round(X(I)) + 0.5; c.strokeStyle = m === 1 ? gratHi : grat;
      c.beginPath(); c.moveTo(x, T); c.lineTo(x, h - B); c.stroke();
      if ((m === 1 || m === 3) && I < 30000) { c.fillStyle = ink3; c.textAlign = 'center'; c.fillText(I >= 1000 ? I / 1000 + 'k' : String(I), x, h - B + 13); }
    }
    for (let d = -2; d <= 2; d++) for (let m = 1; m < 10; m++) {
      const t = m * Math.pow(10, d); if (t > 100) continue;
      const y = Math.round(Y(t)) + 0.5; c.strokeStyle = m === 1 ? gratHi : grat;
      c.beginPath(); c.moveTo(L, y); c.lineTo(w - Rr, y); c.stroke();
      if (m === 1) { c.fillStyle = ink3; c.textAlign = 'right'; c.fillText(t >= 1 ? String(t) : String(t), L - 6, y); }
    }
    c.fillStyle = ink3; c.textAlign = 'right'; c.fillText('A', w - Rr, h - B + 13);
    c.textAlign = 'right'; c.fillText('s', L - 6, 7);
    if (!st) { $('curveNote').textContent = R ? '' : 'The curve needs the relay settings, and the relay is not running.'; return; }

    const ck = curveKey(st.curve), tms = num(st.tms), p51 = num(st.pickup51_a), p50 = num(st.pickup50_a);
    const en51 = num(st.en51) !== 0, en50 = num(st.en50) !== 0;
    const d50 = Math.max(0.01, (num(st.delay50_ns) || 0) / 1e9 || 0.02);
    $('curveName').textContent = curveNames[ck] + (tms != null ? ', TMS ' + tms : '');
    c.save(); c.beginPath(); c.rect(L, T, w - L - Rr, h - T - B); c.clip();
    if (en51 && p51 && tms) {
      c.strokeStyle = ink2; c.setLineDash([2, 4]);
      c.beginPath(); c.moveTo(Math.round(X(p51)) + 0.5, T); c.lineTo(Math.round(X(p51)) + 0.5, h - B); c.stroke(); c.setLineDash([]);
      const pts = [];
      for (let lg = Math.log10(p51 * 1.01); lg <= xmax; lg += 0.005) { const I = Math.pow(10, lg); const t = iecTime(ck, tms, I / p51); if (isFinite(t) && t < 1000) pts.push([I, t]); }
      const split = en50 && p50 ? p50 : Infinity;
      c.lineWidth = 2.2; c.strokeStyle = ink; c.beginPath();
      let started = false;
      for (const [I, t] of pts) { if (I > split) break; const x = X(I), y = Y(Math.min(t, 1000)); started ? c.lineTo(x, y) : (c.moveTo(x, y), started = true); }
      c.stroke();
      if (split < Infinity) {
        c.lineWidth = 1.2; c.strokeStyle = ink3; c.setLineDash([4, 4]); c.beginPath(); started = false;
        for (const [I, t] of pts) { if (I < split) continue; const x = X(I), y = Y(t); started ? c.lineTo(x, y) : (c.moveTo(x, y), started = true); }
        c.stroke(); c.setLineDash([]);
      }
    }
    if (en50 && p50) {
      const top = en51 && p51 && tms ? Math.min(100, iecTime(ck, tms, p50 / p51)) : 100;
      const x = X(p50);
      c.lineWidth = 2.2; c.strokeStyle = ink; c.beginPath(); c.moveTo(x, Y(top)); c.lineTo(x, Y(d50)); c.lineTo(w - Rr, Y(d50)); c.stroke();
    }
    c.restore();
    c.font = '600 11.5px "Barlow Condensed", sans-serif'; c.fillStyle = ink2; c.textAlign = 'left';
    const tag = (s, x, y) => { const tw = c.measureText(s).width; const lx = x + 6 + tw > w - Rr ? x - 6 - tw : x + 6; c.fillStyle = bg; c.fillRect(lx - 2, y - 8, tw + 4, 15); c.fillStyle = ink2; c.fillText(s, lx, y); };
    if (en51 && p51) tag('51 PICKUP ' + fmtA(p51) + ' A', X(p51), T + 10);
    if (en50 && p50) tag('50 HIGH SET ' + fmtA(p50) + ' A', X(p50), Y(d50) - 12);

    // measured trips
    const fault = css('--fault');
    const pts = trips.filter(tripKnown).map((tp) => ({ i: tp.i, op_s: (tp.t - tripZ(tp)) / 1e9, el: elName(tp.el) })).filter((p) => p.op_s > 0);
    pts.forEach((tp, k) => {
      const trips = pts;
      const x = X(Math.min(Math.max(tp.i, 100), 30000)), y = Y(Math.min(Math.max(tp.op_s, 0.01), 100));
      const last = k === trips.length - 1;
      c.beginPath(); c.arc(x, y, last ? 6 : 4, 0, Math.PI * 2);
      c.fillStyle = last ? fault : bg; c.fill(); c.lineWidth = 2; c.strokeStyle = fault; c.stroke();
      if (last) {
        c.font = '500 12px "IBM Plex Mono", monospace'; const s = Math.round(tp.op_s * 1000) + ' ms';
        const tw = c.measureText(s).width; const lx = x + 10 + tw > w - Rr ? x - 10 - tw : x + 10;
        c.fillStyle = bg; c.fillRect(lx - 3, y - 9, tw + 6, 18); c.fillStyle = fault; c.textAlign = 'left'; c.fillText(s, lx, y);
      }
    });
    const tp = pts[pts.length - 1];
    let note = 'Each trip lands on the curve at its fault current and measured operate time.';
    if (tp) {
      if (tp.el === '51' && p51 && tms) {
        const tc = iecTime(ck, tms, tp.i / p51);
        note = 'Last trip ' + fmtA(tp.i) + ' A by 51: measured ' + Math.round(tp.op_s * 1000) + ' ms, the curve says ' + Math.round(tc * 1000) + ' ms.';
      } else note = 'Last trip ' + fmtA(tp.i) + ' A by ' + tp.el + (tp.el === '50' ? ' high set' : '') + ': measured ' + Math.round(tp.op_s * 1000) + ' ms from fault to trip.';
    }
    $('curveNote').textContent = note;
  }
  function curveTick() {
    const st = S && S.relay && S.relay.settings;
    const sig = JSON.stringify(st || null) + root.dataset.theme + trips.map((t) => t.t - tripZ(t)).join();
    if (sig !== lastCurveSig) { lastCurveSig = sig; drawCurve(); }
  }

  /* --------------------------------------------------------- settings */
  let drawerOpen = false;
  const GROUPS = [
    { t: '50 Instantaneous', en: 'en50', f: [['pickup50_a', 'Pickup', 'A', 1], ['delay50_ns', 'Delay', 'ms', 1e6]] },
    { t: '51 Inverse time', en: 'en51', f: [['pickup51_a', 'Pickup', 'A', 1], ['curve', 'Curve', 'curve'], ['tms', 'Time multiplier', '', 1]] },
    { t: 'Inrush block', en: 'en_inrush', f: [['h2_ratio', 'Second harmonic ratio', '%', 0.01], ['inrush_blocks_50', 'Also blocks 50', 'bool']] },
    { t: '50BF Breaker failure', en: 'en50bf', f: [['bf_current_a', 'Current check', 'A', 1], ['bf_time_ns', 'Time after trip', 'ms', 1e6]] },
    { t: '79 Auto reclose', en: 'en79', f: [['shots', 'Shots', '', 1], ['dead_ns[0]', 'Dead time 1', 's', 1e9], ['dead_ns[1]', 'Dead time 2', 's', 1e9], ['dead_ns[2]', 'Dead time 3', 's', 1e9], ['dead_ns[3]', 'Dead time 4', 's', 1e9], ['reclaim_ns', 'Reclaim', 's', 1e9]] },
  ];
  function sget(st, k) {
    const m = /^(\w+)\[(\d)\]$/.exec(k);
    if (m) { const a = st[m[1]]; if (Array.isArray(a)) return a[+m[2]]; return st['dead' + m[2] + '_ns']; }
    return st[k];
  }
  function sname(st, k) {
    const m = /^(\w+)\[(\d)\]$/.exec(k);
    if (m && !Array.isArray(st[m[1]]) && ('dead' + m[2] + '_ns') in st) return 'dead' + m[2] + '_ns';
    return k;
  }
  function buildSettings() {
    const f = $('setForm');
    f.replaceChildren();
    for (const g of GROUPS) {
      const sec = document.createElement('div'); sec.className = 'sgroup';
      const h = document.createElement('h3'); h.textContent = g.t;
      const sw = document.createElement('button'); sw.type = 'button'; sw.className = 'switch'; sw.dataset.k = g.en; sw.setAttribute('aria-label', 'Enable ' + g.t);
      sw.addEventListener('click', () => commit(g.en, sw.classList.contains('on') ? 0 : 1, sw, null));
      h.appendChild(sw); sec.appendChild(h);
      for (const [k, label, unit, scale] of g.f) {
        const row = document.createElement('div'); row.className = 'srow';
        const id = 'set_' + k.replace(/\W/g, '_');
        const lab = document.createElement('label'); lab.textContent = label; lab.htmlFor = id;
        const msg = document.createElement('p'); msg.className = 'smsg'; msg.hidden = true;
        row.appendChild(lab);
        if (unit === 'bool') {
          const b = document.createElement('button'); b.type = 'button'; b.className = 'switch'; b.id = id; b.dataset.k = k; b.style.justifySelf = 'end';
          b.addEventListener('click', () => commit(k, b.classList.contains('on') ? 0 : 1, b, msg));
          row.appendChild(b);
        } else if (unit === 'curve') {
          const w = document.createElement('div'); w.className = 'sin';
          const s = document.createElement('select'); s.id = id; s.dataset.k = k;
          for (const c of curveKeys) { const o = document.createElement('option'); o.value = c; o.textContent = c + ', ' + curveNames[c].replace('IEC ', ''); s.appendChild(o); }
          s.addEventListener('change', () => commit(k, s.value, w, msg));
          w.appendChild(s); row.appendChild(w);
        } else {
          const w = document.createElement('div'); w.className = 'sin';
          const inp = document.createElement('input'); inp.id = id; inp.inputMode = 'decimal'; inp.dataset.k = k; inp.dataset.scale = scale; inp.dataset.unit = unit;
          const u = document.createElement('span'); u.className = 'u'; u.textContent = unit === '%' ? '%' : unit;
          const go = () => {
            const v = inp.value.trim().replace(',', '.');
            if (v === '' || !isFinite(+v)) { showMsg(msg, w, 'Enter a number.', true); return; }
            let raw = unit === '%' ? +v / 100 : +v * scale;
            if (scale >= 1e6) raw = Math.round(raw);
            if (inp.dataset.sent === String(raw)) return;
            commit(k, raw, w, msg);
          };
          inp.addEventListener('change', go);
          inp.addEventListener('keydown', (e) => { if (e.key === 'Enter') { e.preventDefault(); go(); } if (e.key === 'Escape') { inp.blur(); } });
          w.appendChild(inp); w.appendChild(u); row.appendChild(w);
        }
        row.appendChild(msg);
        sec.appendChild(row);
      }
      f.appendChild(sec);
    }
  }
  function showMsg(msg, box, text, bad) {
    if (!msg) { if (bad) benchMsg(text, true); return; }
    msg.textContent = text; msg.hidden = !text; msg.classList.toggle('ok', !bad);
    if (box) box.classList.toggle('bad', !!bad);
    if (!bad && text) setTimeout(() => { if (msg.textContent === text) msg.hidden = true; }, 2500);
  }
  function checkSetting(st, k, v) {
    const s = Object.assign({}, st);
    if (/^dead_ns\[\d\]$/.test(k)) { const a = Array.isArray(st.dead_ns) ? st.dead_ns.slice() : []; a[+k[8]] = v; s.dead_ns = a; } else s[k] = v;
    const on = (x) => num(s[x]) !== 0;
    const pos = (x) => num(x) != null && num(x) > 0;
    if (on('en50') && !pos(s.pickup50_a)) return 'The 50 pickup must be a positive current.';
    if (on('en50') && (num(s.delay50_ns) < 0 || num(s.delay50_ns) > 60e9)) return 'The 50 delay must be between 0 and 60 seconds.';
    if (on('en51') && !pos(s.pickup51_a)) return 'The 51 pickup must be a positive current.';
    if (on('en51') && !(num(s.tms) >= 0.01 && num(s.tms) <= 10)) return 'The 51 time multiplier must be between 0.01 and 10.';
    if (on('en_inrush') && !(num(s.h2_ratio) > 0 && num(s.h2_ratio) < 1)) return 'The inrush ratio must be between 0 and 1.';
    if (!pos(s.bf_current_a)) return 'The breaker failure current must be a positive current.';
    if (on('en50bf') && !(num(s.bf_time_ns) > 0 && num(s.bf_time_ns) <= 10e9)) return 'The breaker failure time must be above 0 and at most 10 seconds.';
    if (on('en79')) {
      const sh = num(s.shots);
      if (sh == null || sh < 0 || sh > 4 || Math.round(sh) !== sh) return 'The reclose shots must be between 0 and 4.';
      for (let i = 0; i < sh; i++) { const d = num(sget(s, 'dead_ns[' + i + ']')); if (d == null || d < 20e6 || d > 600e9) return 'Each dead time must be between one cycle and 600 seconds.'; }
      if (!(num(s.reclaim_ns) > 0 && num(s.reclaim_ns) <= 600e9)) return 'The reclaim time must be above 0 and at most 600 seconds.';
    }
    if (!on('en50') && !on('en51')) return 'At least one of 50 and 51 must be enabled.';
    return '';
  }
  async function commit(k, raw, box, msg) {
    const st = S && S.relay && S.relay.settings;
    if (!st) { showMsg(msg, box, 'The relay is not running, so settings cannot change.', true); return; }
    const why = checkSetting(st, k, raw);
    if (why) { showMsg(msg, box, why, true); return; }
    const r = await api('/api/relay', { cmd: 'set ' + sname(st, k) + ' ' + raw });
    if (r.ok) { showMsg(msg, box, 'Saved. The relay is using it now.', false); if (box && box.querySelector) { const i = box.querySelector('input'); if (i) i.dataset.sent = String(raw); } }
    else showMsg(msg, box, r.message, true);
  }
  function fillSettings() {
    const st = S && S.relay && S.relay.settings;
    const f = $('setForm');
    if (!st) { f.dataset.state = 'none'; if (!f.querySelector('.smsg.none')) { f.replaceChildren(); const p = document.createElement('p'); p.className = 'smsg none'; p.textContent = 'The relay is not running, so its settings cannot be read.'; f.appendChild(p); } return; }
    if (f.dataset.state !== 'built') { buildSettings(); f.dataset.state = 'built'; }
    for (const el of f.querySelectorAll('[data-k]')) {
      const k = el.dataset.k, v = sget(st, k);
      if (el.classList.contains('switch')) { el.classList.toggle('on', num(v) !== 0 && v != null); continue; }
      if (document.activeElement === el) continue;
      if (el.tagName === 'SELECT') { el.value = curveKey(v); continue; }
      const sc = +el.dataset.scale, unit = el.dataset.unit;
      const n = num(v);
      const disp = n == null ? '' : unit === '%' ? +(n * 100).toFixed(2) : +(n / sc).toPrecision(6);
      if (el.value !== String(disp)) el.value = String(disp);
      el.dataset.sent = n == null ? '' : String(n);
    }
    for (const g of GROUPS) {
      const on = num(st[g.en]) !== 0;
      const sec = f.querySelector('[data-k="' + g.en + '"]').closest('.sgroup');
      sec.style.opacity = '';
      for (const r of sec.querySelectorAll('.srow')) r.style.opacity = on ? '' : '.5';
    }
    const shots = num(st.shots) || 0;
    for (let i = 0; i < 4; i++) { const el = f.querySelector('[data-k="dead_ns[' + i + ']"]'); if (el) el.closest('.srow').hidden = i >= Math.max(1, shots); }
  }
  function openDrawer(o) {
    drawerOpen = o;
    $('drawer').classList.toggle('open', o); $('drawer').setAttribute('aria-hidden', String(!o)); $('scrim').hidden = !o;
    if (o) fillSettings();
  }
  $('settingsBtn').addEventListener('click', () => openDrawer(true));
  $('drawerClose').addEventListener('click', () => openDrawer(false));
  $('scrim').addEventListener('click', () => openDrawer(false));
  document.addEventListener('keydown', (e) => { if (e.key === 'Escape' && drawerOpen) openDrawer(false); });

  /* ------------------------------------------------------------ start */
  if ('ResizeObserver' in window) {
    new ResizeObserver(() => drawWave()).observe($('wave').parentElement);
    new ResizeObserver(() => drawCurve()).observe($('curve').parentElement);
  } else window.addEventListener('resize', () => { drawWave(); drawCurve(); });
  if (document.fonts && document.fonts.ready) document.fonts.ready.then(() => { drawWave(); drawCurve(); });
  renderEvents();
  poll();
  setTimeout(() => { if (!evStarted) { evStarted = true; connectEvents(); } }, 3000);
  pollRecords();
  setInterval(pollRecords, 2500);
  setInterval(curveTick, 250);
  setInterval(() => { if (events.length) renderEvents(); }, 1000);
})();
