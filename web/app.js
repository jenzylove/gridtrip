/* GridTrip front panel. Shows only what the relay, plant and breaker report. */
(function () {
  'use strict';

  const $ = (id) => document.getElementById(id);
  const root = document.documentElement;

  /* ------------------------------------------------------------ state */
  let S = null;              // last /api/state
  let serverUp = true;
  let evStarted = false;
  let evOpenedAt = 0;
  const trips = [];          // trips for the curve: {i, el, t, op_ms, tf, seq}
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
    if (Math.abs(ms) < 1000) return (Math.abs(ms) < 100 ? +ms.toFixed(2) : Math.round(ms)) + ' ms';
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
  const typeWords = { '3PH': 'Three phase fault', AG: 'Phase A to ground fault', BG: 'Phase B to ground fault', CG: 'Phase C to ground fault', AB: 'Phase A to B fault', BC: 'Phase B to C fault', CA: 'Phase C to A fault' };

  async function api(path, body) {
    if (SIM.on) return simApi(path, body);
    if (PB.on) return pbApi(path, body);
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
    if (r.ok && r.data) { S = r.data; serverUp = true; } else serverUp = false;
    render();
    if (!evStarted && S) { evStarted = true; connectEvents(); }
    setTimeout(poll, 100);
  }

  let quickBusy = false;
  async function quickState() {
    if (quickBusy) return; quickBusy = true;
    const r = await api('/api/state');
    quickBusy = false;
    if (r.ok && r.data) { S = r.data; noteFault(); }
  }

  function partUp(k) { return serverUp && S && S.parts && S.parts[k] ? !!S.parts[k].up : false; }

  // the relay that speaks for the feeder: relay a, or relay b of a standby pair when b is the active one
  function relayNode() {
    const a = partUp('relay') && S.relay ? S.relay : null;
    const b = S && S.relay_b ? S.relay_b : null;
    const role = (n) => n && n.redundancy ? n.redundancy.role : null;
    if (b && role(b) === 'active' && role(a) !== 'active') return b;
    // relay A back from a restart is the standby, even when relay B's own report of taking over is a poll behind
    if (b && role(a) === 'standby') return b;
    return a;
  }
  // a standby relay's node can be a poll or more behind the plant; then the plant's own currents are the fresh ones
  function curNow(R, P) {
    const stale = R && P && S && R === S.relay_b && num(P.t_ns) != null && num(R.t_ns) != null && num(P.t_ns) - num(R.t_ns) > 3e8;
    if (R && Array.isArray(R.i_rms) && !stale) return R.i_rms;
    return P && Array.isArray(P.i_rms) ? P.i_rms : null;
  }
  // playback of a kill: from gt-failover's SIGKILL until relay B's own report catches up, the step's answer tells the story
  function killWindow() {
    if (!PB.on || !PB.s || !PB.started) return null;
    const pb = pbNow();
    for (const st of PB.s.steps || []) {
      if (!/"signal":"KILL"/.test(st.answer || '')) continue;
      const d = /-d (\d+)/.exec(st.cmd || ''), at = st.t + (d ? +d[1] : 0);
      const b = S && S.relay_b && S.relay_b.redundancy;
      if (pb >= at && !(b && b.role === 'active')) { const k = /"kill_to_goose_us":([\d.]+)/.exec(st.answer); return { us: k ? +k[1] : null }; }
    }
    return null;
  }
  const q2Of = () => (S && S.plant && S.plant.q2 && typeof S.plant.q2 === 'object') ? S.plant.q2 : null;
  const hasTrip = (s) => !!s && (s.tripsBy.length > 0 || s.bf != null || !!(s.r2 && s.r2.trip));
  // what the panel itself saw, poll by poll: CT2 and the tap load for the replay (the records hold CT1 only)
  const hist = [];
  function keepHist() {
    const q2 = q2Of(), r2 = S && S.relay2, P0 = S && S.plant;
    if (!P0) return;
    const t = num(P0.t_ns); if (t == null) return;
    if (hist.length && hist[hist.length - 1].t === t) return;
    const a = partUp('relay') && S.relay ? S.relay : null, b = S.relay_b || null;
    const ra = a && a.redundancy, rb = b && b.redundancy;
    const i1 = curNow(relayNode(), P0);
    hist.push({ t, i1: i1 ? i1.map(num) : null, i2: !q2 ? null : r2 && Array.isArray(r2.i_rms) ? r2.i_rms.map(num) : (Array.isArray(q2.i_rms) ? q2.i_rms.map(num) : null),
      pair: ra || rb ? { a: !a ? 'stopped' : ra && ra.role === 'active' ? 'active' : 'standby', b: rb && rb.role === 'active' ? 'active' : (!a || (ra && ra.role === 'standby')) ? 'active' : 'standby' } : null });
    if (hist.length > 1200) hist.shift();
  }
  // R2's events are not on the panel's event stream yet; when they are missing, its trip and Q2's moves come from their nodes
  let ev2Seen = false, r2TripKey = '', q2OpKey = '';
  function deriveR2() {
    if (ev2Seen || PB.on || !S) return;
    const lt = S.relay2 && S.relay2.last_trip;
    if (lt && num(lt.t_trip_ns) != null) {
      const k = String(lt.t_trip_ns);
      if (k !== r2TripKey) { const first = !r2TripKey; r2TripKey = k; if (!first) addEvent({ t: num(lt.t_trip_ns), type: 'TRIP', el: String(lt.element || ''), ph: typeof lt.phase === 'string' ? PH.indexOf(lt.phase) : -1, v: num(lt.i_a), tf: num(lt.t_fault_ns), op_ms: num(lt.operate_ms), dev: '2', name: '', text: '', at: Date.now() }); }
    }
    const lo = S.breaker2 && S.breaker2.last_op;
    if (lo && num(lo.plant_t_ns) != null && (lo.cmd === 'open_own' || lo.cmd === 'close_own')) {
      const k = lo.cmd + lo.plant_t_ns;
      if (k !== q2OpKey) { const first = !q2OpKey; q2OpKey = k; if (!first) addEvent({ t: num(lo.plant_t_ns), type: lo.cmd === 'open_own' ? 'BREAKER_OPEN' : 'BREAKER_CLOSED', el: '', ph: -1, dev: '2', name: '', text: '', at: Date.now() }); }
    }
  }

  function render() {
    keepHist();
    deriveR2();
    renderProcs();
    noteFault();
    renderStrip();
    if (!replay) renderMimic();
    renderStatus();
    renderBench();
    renderHappened();
    trackTrips();
    if (drawerOpen) { fillSettings(); renderStats(); }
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
    // the plant's clock is the line's time; a relay's own clock restarts with the relay
    const rn = S ? relayNode() || S.relay : null;
    const t = S && S.plant && num(S.plant.t_ns) != null ? num(S.plant.t_ns) : rn && num(rn.t_ns) != null ? rn.t_ns : null;
    $('clock').textContent = t == null ? 'stopped' : (t / 1e9).toFixed(3) + ' s';
  }

  /* -------------------------------------------------------- incidents */
  function lastSeq() { return seqs[seqs.length - 1] || null; }
  function activeSeq() { const s = lastSeq(); return s && !s.ended ? s : null; }
  // zero of an incident: the fault start the relay reports with its first trip, else its first event
  const seqRef = (s) => !s ? 0 : (s.tf != null ? s.tf : s.start);
  // operate time of a trip in ms: the relay's own figure, else trip time minus its fault start
  const tripOpMs = (tp) => tp.op_ms != null ? tp.op_ms : (tp.tf != null ? (tp.t - tp.tf) / 1e6 : null);

  // the plant describes a fault only while it is on the line; keep it for the incident's story
  function noteFault() {
    const P = partUp('plant') && S.plant ? S.plant : null;
    if (!P || !P.fault || typeof P.fault !== 'object') return;
    const s = activeSeq();
    if (s && !s.fault) s.fault = P.fault;
    lastPlantFault = P.fault;
  }
  let lastPlantFault = null;

  /* ------------------------------------------------- relay LED strip */
  const ledState = {};
  function setLed(name, on, flash) {
    const el = document.querySelector('[data-led="' + name + '"]');
    if (!el) return;
    const was = !!ledState[name];
    on = !!on;
    if (on && !was) { el.classList.remove('just'); void el.offsetWidth; el.classList.add('just'); }
    if (!on) el.classList.remove('just');
    ledState[name] = on;
    el.classList.toggle('on', on);
    el.classList.toggle('flash', on && !!flash);
  }

  function renderStrip() {
    const R = relayNode();
    $('plate').classList.toggle('relay-down', !R);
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
    for (const k of ['READY', 'DEAD', 'RECLAIM', 'LOCKOUT']) setLed('ar_' + k, !!R && R.ar_state === k, k === 'DEAD');
    const st = R && R.settings;
    const shots = st ? num(st.shots) : null;
    $('shot').textContent = R && st && num(st.en79) === 0 ? 'off' : (R && shots != null ? 'shot ' + (num(R.shot) || 0) + ' of ' + shots : '');
    $('resetBtn').classList.toggle('armed', !!R && (R.ar_state === 'LOCKOUT' || !!R.bf_trip));
    $('resetBtn').disabled = !R;
    renderPair();
    renderAuth();
  }

  const TAKE_WHY = { peer_died: 'Relay A stopped.', peer_stopped: 'Relay A was stopped.', peer_silent: 'Relay A went silent.', no_active_peer: 'No relay was active.', both_standby: 'Both relays were standby.' };
  function paintPair(pa, pb) {
    setLed('rel_a', pa === 'active'); setLed('rel_b', pb === 'active');
    $('pairGrp').querySelector('[data-led="rel_a"]').parentElement.lastChild.textContent = 'A ' + pa;
    $('pairGrp').querySelector('[data-led="rel_b"]').parentElement.lastChild.textContent = 'B ' + pb;
  }
  function renderPair() {
    if (replay && replay.pairAt) return;   // the replay shows the pair as it was at the playhead
    const a = partUp('relay') && S.relay ? S.relay : null, b = S && S.relay_b ? S.relay_b : null;
    const ra = a && a.redundancy ? a.redundancy : null, rb = b && b.redundancy ? b.redundancy : null;
    const on = !!(ra || rb);
    $('pairGrp').hidden = !on;
    let note = '';
    if (on) {
      const aActive = ra && ra.role === 'active', bActive = (rb && rb.role === 'active') || (!aActive && ra && ra.role === 'standby');
      paintPair(!a ? 'stopped' : aActive ? 'active' : 'standby', bActive ? 'active' : 'standby');
      const lt = rb && rb.last_takeover;
      const recent = lt && num(lt.age_ms) != null && num(lt.age_ms) < 60000 && lt.reason !== 'no_active_peer';
      if (recent) {
        const ms = PB.on && PB.takeMs != null ? PB.takeMs : (num(lt.detect_to_goose_us) != null ? num(lt.detect_to_goose_us) / 1000 : null);
        note = (TAKE_WHY[lt.reason] || 'Relay A stopped.') + ' Relay B took over' + (ms != null ? ' in ' + (ms < 10 ? ms.toFixed(1) : Math.round(ms)) + ' ms' + (PB.on && PB.takeMs != null ? (PB.emu ? ' (emulated)' : ' (wall clock)') : ' after noticing') : '') + '.' + (a && ra && ra.role === 'standby' ? ' Relay A is back as the standby.' : '');
      } else if (!a && bActive) note = 'Relay A stopped. Relay B is protecting the feeder.';
    }
    pairNote = note;
    paintNote();
  }
  const REFUSE_WHY = { no_mac: 'it carried no signature', bad_mac: 'its signature did not match', bad_key: 'it was signed with an unknown key', replay: 'it was a replay of an earlier frame', stale: 'it was too old' };
  let authCount = -1, pairNote = '', authNote = '';
  function renderAuth() {
    const bs = [S && S.breaker, S && S.breaker2].filter((b) => b && b.auth && num(b.auth.enabled));
    $('authGrp').hidden = !bs.length;
    if (!bs.length) { authNote = ''; return; }
    let n = 0, forged = 0, replayed = 0, last = null;
    for (const b of bs) {
      const r = b.auth.refused || {};
      for (const k of Object.keys(r)) { const v = num(r[k]) || 0; n += v; if (k === 'replay') replayed += v; else forged += v; }
      const lr = b.auth.last_refused;
      if (lr && (last == null || num(lr.age_ms) < num(last.age_ms))) last = lr;
    }
    $('authTxt').textContent = 'Refused: ' + forged + ' forged, ' + replayed + ' replayed';
    const g = $('authGrp');
    if (authCount >= 0 && n > authCount) { g.classList.remove('hit'); void g.offsetWidth; g.classList.add('hit'); setTimeout(() => g.classList.remove('hit'), 3000); }
    authCount = n;
    authNote = last && num(last.age_ms) < 20000 ? 'The breaker refused a trip frame because ' + (REFUSE_WHY[last.why] || 'it did not check out') + ', ' + fmtS1(num(last.age_ms) * 1e6) + ' ago.' : '';
    paintNote();
  }
  function paintNote() {
    const t = [pairNote, authNote].filter(Boolean).join(' ');
    const el = $('stripNote');
    if (el.textContent !== t) el.textContent = t;
    el.hidden = !t;
  }

  function renderStats() {
    const R = relayNode();
    $('stTrips').textContent = R && num(R.trips) != null ? String(R.trips) : 'n/a';
    const lt = R && R.last_trip;
    const op = lt ? num(lt.operate_ms) : null;
    $('stOp').textContent = lt ? (op != null ? fmtMs(op * 1e6) + ' by ' + elName(lt.element) : 'by ' + elName(lt.element) + ', time not known') : 'none';
    const L = R && R.latency_us;
    $('stLat').textContent = L && num(L.n) > 0 && num(L.max) != null ? (num(L.p99) != null ? 'p99 ' + Math.round(L.p99) + ', max ' + Math.round(L.max) + ' µs' : 'max ' + Math.round(L.max) + ' µs') + (PB.on && PB.emu ? ', emulated' : '') : 'not measured yet';
    const sv = R && R.sv;
    $('stSv').textContent = sv && num(sv.frames) != null ? Number(sv.frames).toLocaleString('en-US') + (num(sv.lost) ? ', ' + Number(sv.lost).toLocaleString('en-US') + ' lost' : ', none lost') : 'n/a';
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
    let h = '';
    for (let k = 0; k <= 10; k++) {
      const x = LX0 + (LX1 - LX0) * k / 10;
      h += '<line x1="' + x + '" y1="190" x2="' + x + '" y2="' + (k % 2 ? 195 : 199) + '"/>';
      if (k % 2 === 0) h += '<text x="' + x + '" y="214" text-anchor="middle">' + k + '</text>';
    }
    h += '<text x="' + (LX1 + 12) + '" y="214">km</text>';
    $('scale').innerHTML = h;
  })();

  function setLive(id, on) { $(id).classList.toggle('live', !!on); }
  const brkState = {};
  function setBrk(id, closed, jammed, known) {
    const g = $(id);
    const key = known ? (closed ? 'c' : 'o') : 'u';
    if (brkState[id] && brkState[id] !== key && known) { g.classList.remove('changed'); void g.getBBox(); g.classList.add('changed'); }
    brkState[id] = key;
    g.classList.toggle('closed', known && closed);
    g.classList.toggle('open', known && !closed);
    g.classList.toggle('jammed', known && !!jammed);
    g.classList.toggle('unknown', !known);
    g.querySelector('.brk-word').textContent = !known ? 'no data' : (closed ? (jammed ? 'jammed' : 'closed') : 'open');
  }

  function renderMimic() {
    const P = partUp('plant') && S.plant ? S.plant : null;
    const R = relayNode();
    $('plate').classList.toggle('plant-down', !P);
    const up = P ? !!num(P.up_closed) : false;
    const own = P ? !!num(P.own_closed) : false;
    const lineLive = up && own;
    setLive('segSrc', !!P); $('src').classList.toggle('live', !!P);
    setLive('segUp', up); setLive('segBus', up); setLive('segFd', up);
    setLive('segLine', lineLive); setLive('segLoad', lineLive);
    $('load').classList.toggle('live', lineLive);
    setBrk('brkUp', up, false, !!P);
    setBrk('brkOwn', own, P && !!num(P.jammed), !!P);

    const f = P && P.fault && typeof P.fault === 'object' ? P.fault : null;
    const fm = $('faultMark');
    const loc = f && num(f.location) != null ? Math.min(1, Math.max(0, num(f.location))) : 0.5;
    const fx = LX0 + (LX1 - LX0) * loc;
    fm.setAttribute('transform', 'translate(' + fx.toFixed(1) + ' 180)');
    fm.setAttribute('opacity', f ? '1' : '0');
    fm.classList.toggle('active', !!f && lineLive);
    $('faultWord').textContent = f ? String(f.type || 'Fault') + (num(f.permanent) ? ' permanent' : ' temporary') : '';
    const fp = $('segFault');
    fp.setAttribute('d', 'M88 180 H150 M186 180 H246 M254 180 H402 M438 180 H' + fx.toFixed(1));
    fp.classList.toggle('on', !!f && lineLive);

    const i = curNow(R, P);
    $('fA').textContent = i ? fmtA(num(i[0])) : 'n/a';
    $('fB').textContent = i ? fmtA(num(i[1])) : 'n/a';
    $('fC').textContent = i ? fmtA(num(i[2])) : 'n/a';
    $('loadWord').textContent = P && num(P.load_mva) != null ? num(P.load_mva).toFixed(1) + ' MVA' : 'n/a';

    const tripping = !!(R && R.trip) || Date.now() < tripFlashUntil;
    $('wireTrip').classList.toggle('on', tripping);
    $('relayBox').classList.toggle('tripping', tripping || !!(R && R.bf_trip));
    $('wireBf').classList.toggle('on', !!(R && R.bf_trip));
    $('mimicHint').textContent = !P && serverUp ? 'The plant process is not running, so the feeder state is unknown.' : '';
    renderQ2(P, R, lineLive, f, fx);
    drawPair();
  }

  // hot standby pair: relay A and relay B with their roles. A kill is seen two ways: in a recording,
  // gt-failover's own answer (SIGKILL delivered, B's first GOOSE) at the moment it ran; live, relay A's
  // clock starting again (gt-keep restarts it faster than the panel polls)
  let pairPrevT = null, pairDeadUntil = 0, pairTakeUs = null;
  function drawPair() {
    const A = S && S.relay, B = S && S.relay_b;
    const on = !!(B && B.redundancy && A && A.redundancy);
    $('mimicSvg').classList.toggle('pair', on);
    if (!on) return;
    let roleA = A.redundancy.role || '', roleB = B.redundancy.role || '';
    const ta = num(A.t_ns);
    if (!PB.on && ta != null && pairPrevT != null && ta < pairPrevT) pairDeadUntil = Date.now() + 1800;
    pairPrevT = ta;
    let dead = !PB.on && (Date.now() < pairDeadUntil || !!(S.parts && S.parts.relay && !S.parts.relay.up));
    if (PB.on && PB.s && PB.started) {
      const pb = pbNow();
      for (const st of PB.s.steps || []) {
        if (!/"signal":"KILL"/.test(st.answer || '')) continue;
        const d = /-d (\d+)/.exec(st.cmd || ''), at = st.t + (d ? +d[1] : 0);
        if (pb < at) continue;
        const k = /"kill_to_goose_us":([\d.]+)/.exec(st.answer);
        if (k) pairTakeUs = +k[1];
        roleB = 'active';
        if (pb < at + 1800) dead = true; else if (roleA === 'active') roleA = 'standby';
      }
    }
    if (dead) roleA = 'killed';
    if (roleB === 'active' && roleA === 'active') roleA = 'standby';
    $('relay1Name').textContent = 'A';
    $('roleA').textContent = dead ? 'killed' : roleA;
    $('roleA').setAttribute('class', 'sub pair-role' + (dead ? ' dead' : roleA === 'active' ? ' active' : ''));
    $('roleB').textContent = roleB;
    $('roleB').setAttribute('class', 'sub pair-role' + (roleB === 'active' ? ' active' : ''));
    $('noteB').textContent = roleB === 'active' && pairTakeUs != null ? 'took over in ' + Math.round(pairTakeUs) + ' µs' : roleB === 'active' ? '' : 'watching A';
    $('relayBox').classList.toggle('dead', dead);
    $('relayBox').classList.toggle('act', !dead && roleA === 'active');
    $('relayBBox').classList.toggle('act', roleB === 'active');
    $('wireB').classList.toggle('on', roleB === 'active' && !!(B.trip));
    $('wireHb').classList.toggle('off', dead);
    const pickB = anyBits(B.picked50) || anyBits(B.picked51);
    $('relayBLamp').setAttribute('class', 'rlamp' + (B.trip ? ' red' : pickB ? ' amber' : ''));
  }

  // second section: Q2 at its place on the line, R2 above it, the tap load before it
  function q2Geom(q2) { const loc = Math.min(0.95, Math.max(0.05, num(q2.location) || 0.5)); return LX0 + (LX1 - LX0) * loc; }
  function layoutQ2(q2) {
    const qx = q2Geom(q2), dx = qx - 665;
    $('q2Group').setAttribute('transform', 'translate(' + dx.toFixed(1) + ' 0)');
    $('segLine').setAttribute('d', 'M438 180 H' + (qx - 18).toFixed(1));
    $('segLine2').setAttribute('d', 'M' + (qx + 18).toFixed(1) + ' 180 H880');
    return qx;
  }
  function setCur(id, txt) { const a = $(id), b = $('m-' + id); if (a.textContent !== txt) a.textContent = txt; if (b && b.textContent !== txt) b.textContent = txt; }
  function renderQ2(P, R, lineLive, f, fx) {
    const q2 = P ? q2Of() : null;
    const on = !!q2;
    $('mimicSvg').classList.toggle('coord', on);
    $('mimic').classList.toggle('coord', on);
    $('curLine').hidden = !on;
    $('relay1Name').textContent = on ? 'R1' : 'Relay';
    if (!on) { $('segLine').setAttribute('d', 'M438 180 H880'); return; }
    const qx = layoutQ2(q2);
    const q2c = !!num(q2.closed);
    const live2 = lineLive && q2c;
    setLive('segLine2', live2); setLive('segLoad', live2); $('load').classList.toggle('live', live2);
    setLive('segTap', lineLive); $('tapLoad').classList.toggle('live', lineLive);
    $('tapWord').textContent = 'tap ' + (num(q2.tap_load_mva) != null ? num(q2.tap_load_mva).toFixed(1) + ' MVA' : '');
    setBrk('brkQ2', q2c, !!num(q2.jammed), true);
    const R2 = S && S.relay2 ? S.relay2 : null;
    const pick2 = R2 && (anyBits(R2.picked50) || anyBits(R2.picked51));
    $('relay2Lamp').setAttribute('class', 'rlamp' + (R2 && R2.trip ? ' red' : pick2 ? ' amber' : ''));
    $('wireTrip2').classList.toggle('on', !!(R2 && R2.trip));
    $('relay2Box').classList.toggle('tripping', !!(R2 && R2.trip));
    // fault current path: to the fault, through Q2 only when the fault is beyond it and Q2 is shut
    if (f) {
      const beyond = fx > qx;
      $('segFault').setAttribute('d', 'M88 180 H150 M186 180 H246 M254 180 H402 M438 180 H' + (beyond ? (qx - 18).toFixed(1) + ' M' + (qx + 18).toFixed(1) + ' 180 H' : '') + fx.toFixed(1));
      $('segFault').classList.toggle('on', lineLive && (!beyond || q2c));
      $('faultMark').classList.toggle('active', lineLive && (!beyond || q2c));
    }
    const i1 = R && Array.isArray(R.i_rms) ? R.i_rms : (Array.isArray(P.i_rms) ? P.i_rms : null);
    const i2 = R2 && Array.isArray(R2.i_rms) ? R2.i_rms : (Array.isArray(q2.i_rms) ? q2.i_rms : null);
    ['A', 'B', 'C'].forEach((ph, p) => { setCur('c1' + ph, i1 ? fmtA(num(i1[p])) : 'n/a'); setCur('c2' + ph, i2 ? fmtA(num(i2[p])) : 'n/a'); });
  }

  /* ----------------------------------------------------------- status */
  let tripSince = 0, trip2Since = 0;
  const tripSince2 = () => trip2Since ? Date.now() - trip2Since : 0;
  function renderStatus() {
    if (PB.on && PB.s && !PB.started) { paintStatus('Ready. Press Play to start the test.', T.run ? T.run.expect || '' : '', 'green', false, false); return; }
    const R = relayNode();
    const P = partUp('plant') && S.plant ? S.plant : null;
    if (R && R.trip) { if (!tripSince) tripSince = Date.now(); } else tripSince = 0;
    if (S && S.relay2 && S.relay2.trip) { if (!trip2Since) trip2Since = Date.now(); } else trip2Since = 0;
    const st = R && R.settings ? R.settings : {};
    let main = '', sub = '', tone = 'green', alarm = false;
    const now = R ? num(R.t_ns) : null;
    const seq = lastSeq();
    const ref = seqRef(seq);
    const lastTrip = seq && seq.tripsBy.length ? seq.tripsBy[seq.tripsBy.length - 1] : null;
    const tripIn = (t) => { const op = tripOpMs(t); return op != null ? ' in ' + fmtMs(op * 1e6) : ''; };
    const tripTxt = (t) => 'Tripped by ' + elName(t.el) + tripIn(t) + (t.again ? ' after the reclose' : '') + '.';
    const why = (t) => (t.ph >= 0 ? 'Phase ' + PH[t.ph] + ' at ' : '') + (t.i != null ? fmtA(t.i) + ' A, ' : '') + (t.el === '50' ? 'above the high set.' : 'timed on the ' + curveNames[curveKey(st.curve)] + ' curve.');

    if (!serverUp) { main = 'The panel has lost contact with the relay box.'; sub = 'Nothing on this page is live until it answers again.'; tone = 'red'; alarm = true; }
    else if (!R) { main = S && S.relay_b ? 'Relay A is not running and relay B is not active yet.' : 'The relay is not running. The feeder has no protection.'; sub = P ? 'The plant is still reporting, so the diagram stays live.' : ''; tone = 'red'; alarm = true; }
    else if (R.bf_trip || (seq && !seq.ended && seq.bf != null)) {
      main = 'The breaker would not open. The upstream breaker cleared the fault.';
      sub = (seq && seq.bf != null ? '50BF tripped Q0 ' + fmtMs(seq.bf - ref) + ' after the fault. ' : '') + (P && !num(P.up_closed) ? 'The bus is dead. Free the breaker, reset the lockout, then close Q0.' : 'Reset the lockout once the breaker is free.');
      tone = 'red'; alarm = true;
    } else if (R.ar_state === 'LOCKOUT') {
      const n = seq ? seq.recloses : 0;
      main = n ? 'The fault is still there after ' + n + ' tr' + (n > 1 ? 'ies' : 'y') + '. Locked out.' : 'Locked out. The relay will not try again.';
      sub = 'Clear the fault on the bench, then press Reset lockout.';
      tone = 'red'; alarm = true;
    } else if (R.ar_state === 'DEAD') {
      const deadArr = Array.isArray(st.dead_ns) ? st.dead_ns : [];
      const dead = num(deadArr[num(R.shot) || 0]);
      const parts = ['Fault on the line.'];
      if (lastTrip) parts.push(tripTxt(lastTrip).replace(' after the reclose', ''));
      if (seq && seq.cleared != null) {
        const from = Math.max(seq.cleared, seq.open != null ? seq.open : seq.cleared);
        const left = dead != null && now != null ? dead - (now - from) : null;
        parts.push(left == null ? 'Waiting to try power again.' : left < 5e7 ? 'Trying power again now.' : 'Trying power again in ' + fmtS1(left) + '.');
      } else parts.push('Waiting for the current to stop.');
      main = parts.join(' ');
      sub = lastTrip ? why(lastTrip) : '';
      tone = 'amber';
    } else if (R.ar_state === 'RECLAIM') {
      const rc = num(st.reclaim_ns);
      main = 'Power is back on. Watching the line' + (seq && seq.closedAgain != null && rc != null && now != null ? ' for ' + fmtS1(rc - (now - seq.closedAgain)) + ' more.' : '.');
      sub = 'If the fault is still there the relay trips again' + (num(R.shot) >= num(st.shots) ? ' and locks out.' : ' and tries once more.');
      tone = 'amber';
    } else if (R.trip) {
      const stuck = tripSince && Date.now() - tripSince > 1500 && P && num(P.own_closed);
      main = stuck ? 'The relay is tripping but the feeder breaker has not opened.' : 'Fault on the line. ' + (lastTrip ? tripTxt(lastTrip) : 'Tripping.');
      sub = stuck ? 'The trip is out on GOOSE. Check that the breaker process is receiving it.' : 'Waiting for the breaker to open.';
      tone = 'red'; alarm = true;
    } else if (anyBits(R.picked50) || anyBits(R.picked51)) {
      const ph = words(phasesOf([0, 1, 2].map((k) => bit(R.picked50, k) || bit(R.picked51, k))));
      main = 'Overcurrent on phase ' + ph + '. The relay is timing.';
      sub = anyBits(R.picked51) && !anyBits(R.picked50) ? '51 follows the ' + curveNames[curveKey(st.curve)] + ' curve.' : '50 picked up.';
      tone = 'amber';
    } else if (anyBits(R.blocked)) {
      main = 'Transformer inrush, not a fault. The relay holds back.';
      sub = 'The second harmonic on phase ' + words(phasesOf(R.blocked)) + ' says this is magnetising current.';
      tone = 'amber';
    } else if (S && S.relay2 && S.relay2.trip) {
      const q2 = q2Of();
      main = 'Fault beyond Q2. R2 tripped.'; sub = q2 && num(q2.closed) ? (tripSince2() > 1500 ? 'Q2 has not opened. R1 will back up after the grading margin.' : 'Waiting for Q2 to open.') : 'Q2 is open.'; tone = 'red'; alarm = true;
    } else if (q2Of() && !num(q2Of().closed) && P && num(P.own_closed) && num(P.up_closed)) {
      const s2 = seq && seq.r2 && seq.r2.trip ? seq.r2.trip : null;
      main = 'Q2 is open. The first section keeps power.';
      sub = (s2 ? 'R2 tripped by ' + elName(s2.el) + (s2.op_ms != null ? ' in ' + fmtMs(s2.op_ms * 1e6) : '') + '. ' : '') + 'The line beyond ' + (num(q2Of().location) * 10).toFixed(1) + ' km is dead; the tap load still has power.';
      tone = 'amber';
    } else if (P && !num(P.up_closed)) {
      main = 'The upstream breaker is open. The bus is dead.'; sub = 'Close Q0 from the bench when the feeder is safe.'; tone = 'red'; alarm = true;
    } else if (P && !num(P.own_closed)) {
      main = 'The feeder breaker is open.'; sub = 'Nothing flows to the load. Close Q1 from the bench when the line is safe.'; tone = 'amber';
      if (seq && seq.r2 && seq.r2.trip && seq.tripsBy.length) {
        const a = seq.r2.trip, b = seq.tripsBy[0], oa = tripOpMs(a), ob = tripOpMs(b);
        main = 'Q2 did not open. R1 backed up and opened Q1.';
        sub = 'R2 tripped in ' + (oa != null ? fmtMs(oa * 1e6) : 'time') + ', R1 in ' + (ob != null ? fmtMs(ob * 1e6) : 'time') + (oa != null && ob != null ? ', ' + fmtMs((ob - oa) * 1e6) + ' later, the grading margin.' : '.') + ' The whole line is dead.';
        tone = 'red'; alarm = true;
      }
    } else if (seq && seq.ended && seq.reclaimOk != null && now != null && now - seq.reclaimOk < 30e9) {
      main = 'Back in service. The fault was temporary.';
      sub = seq.tripsBy.length ? tripTxt(seq.tripsBy[0]) + (seq.firstCleared != null ? ' Cleared in ' + fmtMs(seq.firstCleared - ref) + '.' : '') + ' Power came back and held.' : '';
    } else if (seq && seq.inrush && !seq.tripsBy.length && now != null && now - seq.end < 15e9) {
      main = 'In service. The transformer came on without a trip.';
      sub = 'Inrush blocking held 51 back on phase ' + words(seq.inrushPh.slice().sort().map((p) => PH[p])) + '.';
    } else {
      const ic = curNow(R, P), i = ic ? Math.max(...ic.map((v) => num(v) || 0)) : null;
      main = P && num(P.fault_active) ? 'Fault on the line.' : 'In service. No fault on the line.';
      sub = P && num(P.fault_active) ? 'The relay is measuring it.' : 'Load ' + (i != null ? fmtA(i) + ' A' : 'normal') + '. The relay trips above ' + fmtA(num(st.pickup51_a)) + ' A on a curve, and at once above ' + fmtA(num(st.pickup50_a)) + ' A.';
    }
    const kw = killWindow();
    if (kw) { main = 'Relay A was killed mid fault. Relay B took over.'; sub = kw.us != null ? 'gt-failover measured ' + Math.round(kw.us) + ' µs from the SIGKILL to relay B\'s first GOOSE as the active relay.' : ''; tone = 'amber'; alarm = false; }
    if (replay) return;   // while a replay runs, drawReplay owns the headline
    paintStatus(main, sub, tone, alarm, false);
  }
  function paintStatus(main, sub, tone, alarm, isReplay) {
    $('statusMain').textContent = main;
    $('statusSubTxt').textContent = sub;
    $('statusRp').hidden = !isReplay;
    $('status').classList.toggle('alarm', alarm);
    const led = $('statusLed');
    const cls = 'led big on ' + (tone === 'green' ? 'green' : tone === 'amber' ? 'amber' : 'red');
    if (led.dataset.tone !== tone) { led.dataset.tone = tone; led.className = cls; void led.offsetWidth; led.classList.add('just'); }
  }

  // the headline for the replay step at the playhead, from the incident's own events only
  function replayHeadline(r, evs, t, last) {
    const ref = r.ref;
    const nextOf = (type) => evs.find((e) => e.t > t && e.type === type);
    const tries = evs.filter((e) => e.t <= t && e.type === 'RECLOSE').length;   // power tries, not trips
    const secs = (ns) => fmtS1(Math.max(0, ns));
    if (t < ref || !last) return ['In service. No fault on the line.', 'Replay starts a moment before the fault.', 'green', false];
    if (last.dev === '2') {
      const q2km = q2Of() ? (num(q2Of().location) * 10).toFixed(1) + ' km' : 'Q2';
      switch (last.type) {
        case 'PICKUP': return ['Fault beyond Q2.', 'R2 and R1 both see it; R2 is set to trip first.', 'amber', false];
        case 'TRIP': return ['Fault beyond Q2. R2 tripped.', 'R2 tripped by ' + elName(last.el) + (last.op_ms != null ? ' in ' + fmtMs(last.op_ms * 1e6) : '') + '. Q2 opening.', 'red', true];
        case 'BREAKER_OPEN': return ['Q2 open. The first section keeps power.', 'Power stops at ' + q2km + '; the tap load still has it.', 'amber', false];
        case 'BREAKER_CLOSED': return ['Q2 closed. Power is back beyond ' + q2km + '.', '', 'green', false];
        default: {
          const opened = evs.filter((e) => e.dev === '2' && e.t <= t && (e.type === 'BREAKER_OPEN' || e.type === 'BREAKER_CLOSED')).pop();
          return opened && opened.type === 'BREAKER_OPEN' ? ['Q2 open. The first section keeps power.', 'The fault current beyond ' + q2km + ' is gone.', 'amber', false] : ['Fault beyond Q2.', 'R2 is timing.', 'amber', false];
        }
      }
    }
    switch (last.type) {
      case 'PICKUP': case 'INRUSH_BLOCK': case 'DROPOUT':
        return last.type === 'INRUSH_BLOCK' ? ['Transformer inrush, not a fault. The relay holds back.', 'Inrush blocking held 51 back.', 'amber', false]
          : ['Fault on the line.', (last.el ? 'The ' + last.el + ' element ' + (last.type === 'DROPOUT' ? 'dropped out.' : 'picked up. The relay is timing.') : 'The relay is timing.'), 'amber', false];
      case 'TRIP':
        return ['Fault on the line.', 'Tripped by ' + elName(last.el) + (last.op_ms != null ? ' in ' + fmtMs(last.op_ms * 1e6) : '') + (last.again ? ' after the reclose' : '') + '. Breaker opening.', 'red', true];
      case 'BREAKER_OPEN': case 'FAULT_CLEARED': {
        const rc = nextOf('RECLOSE');
        if (rc) return ['Line dead. Trying power again ' + (rc.t - t < 5e7 ? 'now.' : 'in ' + secs(rc.t - t) + '.'), last.type === 'FAULT_CLEARED' ? 'The fault current is gone.' : 'The breaker is open.', 'amber', false];
        return ['Line dead.', last.type === 'FAULT_CLEARED' ? 'The fault current is gone.' : 'The breaker is open. Waiting for the current to stop.', 'amber', false];
      }
      case 'RECLOSE': return ['Trying power again now.', 'Closing the breaker.', 'amber', false];
      case 'BREAKER_CLOSED': {
        const ok = nextOf('RECLAIM_OK');
        return ['Power back on.' + (ok && ok.t - t >= 5e7 ? ' Watching the line for ' + secs(ok.t - t) + ' more.' : ''), 'If the fault is still there the relay trips again.', 'amber', false];
      }
      case 'RECLAIM_OK': return ['Back in service. The fault was temporary.', 'Power came back and held.', 'green', false];
      case 'BF_TRIP': return ['The breaker would not open. The upstream breaker cleared the fault.', '50BF tripped Q0 ' + fmtMs(last.t - ref) + ' after the fault.', 'red', true];
      case 'LOCKOUT': return [tries ? 'The fault is still there after ' + tries + ' tr' + (tries === 1 ? 'y' : 'ies') + '. Locked out.' : 'Locked out. The relay will not try again.', 'The relay will not try again.', 'red', true];
      case 'RESET': return ['Lockout reset by the operator.', '', 'green', false];
      default: return ['In service. No fault on the line.', '', 'green', false];
    }
  }

  /* ------------------------------------------------ what just happened */
  let hapShown = false;
  function renderHappened() {
    const R = relayNode();
    const show = seqs.some((s) => hasTrip(s)) || (!PB.on && R && num(R.trips) > 0) || trips.length > 0;
    if (PB.on) $('happened').hidden = !PB.verdict;
    if (show !== hapShown) {
      hapShown = show;
      $('hapBody').hidden = !show;
      $('hapTabs').hidden = !show;
      if (show) { requestAnimationFrame(() => { drawWave(); drawCurve(); }); renderEvents(); }
    }
    $('story').textContent = storyLine();
    const ls = lastSeq();
    $('storyReplay').hidden = !hasTrip(ls);
  }
  function storyLine() {
    const s = lastSeq();
    if (!s) return hapShown ? 'The last record the relay kept is below.' : PB.on ? 'Nothing has happened yet in this run. Watch the line.' : 'Nothing has happened yet. Apply a fault and the relay\'s record, its time on the curve and every event land here.';
    const ref = seqRef(s);
    const bits = [];
    const f = s.fault;
    if (f) bits.push((typeWords[f.type] || 'Fault') + (num(f.location) != null ? ' at ' + (num(f.location) * 10).toFixed(1) + ' km' : '') + '.');
    else if (s.tripsBy.length) bits.push('Fault on the line.');
    else if (s.inrush) bits.push('Transformer energised.');
    const t0 = s.tripsBy[0];
    if (s.r2 && s.r2.trip) {
      const a = s.r2.trip, oa = tripOpMs(a);
      bits.push('R2 tripped by ' + elName(a.el) + (oa != null ? ' in ' + fmtMs(oa * 1e6) : '') + '.');
      if (!t0) bits.push(s.r2.open != null ? 'Q2 opened; R1 only picked up and the first section kept power.' : 'Q2 has not opened yet.');
      else { const ob = tripOpMs(t0); bits.push('Q2 stayed shut, so R1 backed up' + (ob != null ? ' in ' + fmtMs(ob * 1e6) : '') + (oa != null && ob != null ? ', ' + fmtMs((ob - oa) * 1e6) + ' later' : '') + '.'); }
      if (s.r2.closed != null && s.r2.open != null && s.r2.closed > s.r2.open) bits.push('Q2 closed again.');
      return 'Incident ' + s.n + '. ' + bits.join(' ');
    }
    if (t0) { const op = tripOpMs(t0); bits.push('Tripped by ' + elName(t0.el) + (op != null ? ' in ' + fmtMs(op * 1e6) : '') + '.'); }
    if (s.bf != null) bits.push('The breaker stuck and 50BF opened the upstream breaker in ' + fmtMs(s.bf - ref) + '.');
    else if (s.firstCleared != null) bits.push('Cleared in ' + fmtMs(s.firstCleared - ref) + '.');
    if (s.reclaimOk != null) bits.push(s.recloses ? 'Power came back and held.' : 'Back in service.');
    else if (s.lockout != null) bits.push(s.recloses ? 'Tried power ' + s.recloses + (s.recloses > 1 ? ' times' : ' time') + ', the fault was still there. Locked out.' : 'Locked out.');
    else if (s.recloses) bits.push('Trying power again.');
    else if (!s.tripsBy.length && s.inrush) bits.push('Inrush block held 51 back, no trip.');
    else if (!s.tripsBy.length) bits.push(s.ended ? 'No trip.' : 'The relay is timing.');
    return 'Incident ' + s.n + '. ' + bits.join(' ');
  }

  /* ----------------------------------------------------------- events */
  function normEv(o) {
    if (!o || typeof o !== 'object') return null;
    const type = String(o.type != null ? o.type : (o.event != null ? o.event : '')).toUpperCase();
    if (!type) return null;
    let ph = o.phase;
    if (typeof ph === 'string') ph = PH.indexOf(ph.toUpperCase());
    ph = num(ph); if (ph == null || ph < 0 || ph > 2) ph = -1;
    const el = o.element != null ? String(o.element) : '';
    const t = num(o.t_ns);
    if (t == null) return null;
    const tf = num(o.t_fault_ns);
    return { t, type, el: el === '0' ? '' : el, ph, v: num(o.i_a != null ? o.i_a : o.value_a), shot: num(o.shot),
      tf: tf != null && tf >= 0 ? tf : null, op_ms: num(o.operate_ms),
      name: typeof o.name === 'string' ? o.name : '', text: typeof o.text === 'string' ? o.text : '', sq: num(o.seq), dev: '1' };
  }

  function addEvent(e) {
    // relay a and relay b of a standby pair report the same protection events: one row each; R2's are its own
    const key = (e.dev === '2' ? 'R2|' : '') + e.t + '|' + e.type + '|' + e.ph + '|' + e.el + '|' + (e.text ? (e.sq != null ? e.sq : '') : '') + '|' + (e.dev === 'b' && e.text ? 'b' : '') + e.name;
    if (evKeys.has(key)) return false;
    evKeys.add(key);
    e.key = key;
    events.push(e);
    if (events.length > 400) { const x = events.shift(); evKeys.delete(x.key); }
    if (!EVT[e.type] && !e.text && e.type !== 'RECORD') { e.seq = null; return true; }
    let s = lastSeq();
    // an incident that went quiet with the relay back at ready is over
    if (s && !s.ended) {
      const ar = S && S.relay ? S.relay.ar_state : null;
      const reclaim = S && S.relay && S.relay.settings ? num(S.relay.settings.reclaim_ns) || 10e9 : 10e9;
      if (e.t - s.end > reclaim + 1e9 || (ar === 'READY' && e.t - s.end > 2e9 && s.lockout == null)) s.ended = true;
    }
    const starts = e.type === 'PICKUP' || e.type === 'INRUSH_BLOCK' || e.type === 'TRIP' || e.type === 'BF_TRIP';
    if (starts && (!s || s.ended)) {
      s = { start: e.t, end: e.t, ended: false, tf: null, tripsBy: [], recloses: 0, open: null, cleared: null, firstCleared: null, closedAgain: null, reclaimOk: null, lockout: null, bf: null, inrush: false, inrushPh: [], fault: null, n: (seqs.length ? seqs[seqs.length - 1].n : 0) + 1 };
      seqs.push(s);
      if (seqs.length > 50) seqs.shift();
    }
    e.seq = s && (!s.ended || e.type === 'RESET' || e.type === 'RECLAIM_OK') ? s : null;
    // operator and settings notes belong to an incident only while it waits on the operator
    if (e.text && !EVT[e.type] && e.seq && e.seq.lockout == null && e.seq.bf == null) e.seq = null;
    if (!s || !e.seq) return true;
    if (!e.text) s.end = e.t;
    if (e.dev === '2') {
      s.r2 = s.r2 || { trip: null, open: null, closed: null };
      if (e.type === 'TRIP' && !s.r2.trip) { s.r2.trip = { el: e.el, ph: e.ph, i: e.v, t: e.t, tf: e.tf, op_ms: e.op_ms, seq: s }; if (e.tf != null && s.tf == null) s.tf = e.tf; s.ended = false; }
      if (e.type === 'BREAKER_OPEN') s.r2.open = e.t;
      if (e.type === 'BREAKER_CLOSED') s.r2.closed = e.t;
      return true;
    }
    switch (e.type) {
      case 'TRIP': {
        const tp = { el: e.el, ph: e.ph, i: e.v, t: e.t, tf: e.tf, op_ms: e.op_ms, seq: s, again: s.closedAgain != null };
        if (!s.tripsBy.length && e.tf != null) s.tf = e.tf;
        s.tripsBy.push(tp);
        s.ended = false; tripFlashUntil = Date.now() + 400;
        if (e.v != null && e.v > 0) { trips.push(tp); if (trips.length > 40) trips.shift(); lastCurveSig = ''; }
        break;
      }
      case 'BREAKER_OPEN': s.open = e.t; break;
      case 'FAULT_CLEARED': s.cleared = e.t; if (s.firstCleared == null) s.firstCleared = e.t; break;
      case 'BF_TRIP': s.bf = e.t; if (s.tf == null && e.tf != null) s.tf = e.tf; break;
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
    TRIP: ['Trip', 'trip', (e) => 'Trip by ' + elName(e.el) + (e.op_ms != null ? ' in ' + fmtMs(e.op_ms * 1e6) : '')],
    INRUSH_BLOCK: ['Inrush', 'warn', () => 'Inrush block, 51 held back'],
    BREAKER_OPEN: ['Breaker', '', () => 'Feeder breaker open'],
    BREAKER_CLOSED: ['Breaker', '', () => 'Feeder breaker closed'],
    FAULT_CLEARED: ['Cleared', 'ok', () => 'Fault current gone'],
    BF_TRIP: ['50BF', 'trip', () => 'Breaker failure, upstream breaker tripped'],
    RECLOSE: ['79', '', (e) => 'Trying power again' + (e.shot ? ', shot ' + e.shot : '')],
    RECLAIM_OK: ['79', 'ok', () => 'Reclose held, back to ready'],
    LOCKOUT: ['Lockout', 'trip', () => 'Lockout, no more tries'],
    RESET: ['Reset', 'ok', () => 'Lockout reset by the operator'],
  };

  function renderEvents() {
    const ol = $('evList');
    $('evEmpty').hidden = events.length > 0;
    const frag = document.createDocumentFragment();
    const now = Date.now();
    const rows = [];
    for (const e of events) {
      // the stream health lines (SV_VALID, SV_INVALID) are kept out of the operator's event list
      if (/^SV_/.test(e.type)) continue;
      const r = rows[rows.length - 1];
      if (r && e.ph >= 0 && r.ph.length && r.type === e.type && r.el === e.el && r.dev === e.dev && r.seq === e.seq && e.t - r.t < 25e6 && !r.ph.includes(e.ph)) {
        r.ph.push(e.ph); if (e.v != null && (r.v == null || e.v > r.v)) r.v = e.v; if (e.at > r.at) r.at = e.at; continue;
      }
      rows.push({ t: e.t, type: e.type, el: e.el, ph: e.ph >= 0 ? [e.ph] : [], v: e.v, seq: e.seq, at: e.at, shot: e.shot, text: e.text, name: e.name, op_ms: e.op_ms, dev: e.dev });
    }
    let lastSeqObj;
    for (let k = rows.length - 1; k >= 0; k--) {
      const e = rows[k];
      if (e.seq !== lastSeqObj && e.seq) {
        const sep = document.createElement('li'); sep.className = 'ev-sep';
        sep.textContent = 'Incident ' + e.seq.n;
        if (hasTrip(e.seq)) { const b = document.createElement('button'); b.type = 'button'; b.className = 'rp-btn'; b.dataset.replay = e.seq.n; b.innerHTML = '<svg viewBox="0 0 24 24" aria-hidden="true"><path d="M8 5v14l11-7z"/></svg>Replay'; sep.appendChild(b); }
        frag.appendChild(sep);
      } else if (!e.seq && lastSeqObj) {
        const sep = document.createElement('li'); sep.className = 'ev-sep';
        sep.textContent = 'Between incidents';
        frag.appendChild(sep);
      }
      lastSeqObj = e.seq;
      const d = EVT[e.type] || (e.type === 'RECORD' ? ['Record', '', () => 'Disturbance record saved'] :
        [e.type.charAt(0) + e.type.slice(1).replace(/_/g, ' ').toLowerCase(), '', () => e.text || e.type.replace(/_/g, ' ').toLowerCase()]);
      const li = document.createElement('li');
      li.className = 'ev' + (d[1] ? ' sev-' + d[1] : '') + (e.at && now - e.at < 1200 ? ' fresh' : '');
      const t = document.createElement('span'); t.className = 'ev-t';
      if (e.seq) { const dt = e.t - seqRef(e.seq); t.textContent = (dt >= 0 ? '+' : '') + fmtMs(dt); }
      else t.textContent = (e.t / 1e9).toFixed(2) + ' s';
      const b = document.createElement('span'); b.className = 'ev-body';
      const tag = document.createElement('span'); tag.className = 'ev-tag'; tag.textContent = d[0];
      b.appendChild(tag);
      b.appendChild(document.createTextNode(e.dev === '2' ? 'R2: ' + d[2](e).replace('Feeder breaker', 'Q2') : d[2](e)));
      if (e.ph.length) {
        b.appendChild(document.createTextNode(e.ph.length > 1 ? ', phases ' : ', phase '));
        e.ph.sort().forEach((p, j) => {
          const ph = document.createElement('span'); ph.className = 'ev-ph p' + p; ph.textContent = PH[p];
          if (j) b.appendChild(document.createTextNode(' '));
          b.appendChild(ph);
        });
      }
      if (e.v != null && e.v > 0 && (e.type === 'TRIP' || e.type === 'BF_TRIP')) { b.appendChild(document.createTextNode(', ')); const v = document.createElement('span'); v.className = 'ev-v'; v.textContent = fmtA(e.v) + ' A'; b.appendChild(v); }
      li.appendChild(t); li.appendChild(b);
      frag.appendChild(li);
    }
    ol.replaceChildren(frag);
  }

  function connectEvents() {
    let pending = false;
    const handle = (m) => {
      let o; try { o = JSON.parse(m.data); } catch (e) { return; }
      const e = normEv(o);
      if (!e) return;
      // the source: tagged by gt-panel inside the line (src), or by a playback of a recording
      const src = m.src || (typeof o.src === 'string' ? o.src : '');
      if (src === '2') { e.dev = '2'; ev2Seen = true; } else if (src === 'b') e.dev = 'b';
      // records and notes of R2 and relay b are not served by the panel; their protection events are
      if (e.dev !== '1' && (e.type === 'RECORD' || e.text)) return;
      e.at = Date.now();
      if (addEvent(e)) {
        freshUntil = Date.now() + 1200;
        if (!pending) { pending = true; requestAnimationFrame(() => { pending = false; renderEvents(); }); }
        if (e.type === 'RECORD' && e.name && e.seq) { (e.seq.recs = e.seq.recs || []).push(e.name); if (replay && replay.s === e.seq) { const sq = e.seq, k = sq.recs.length - 1; getRecord(e.name).then((rc) => { const an = recordAnchors(sq)[k]; if (rc && an != null && replay && replay.s === sq && !replay.recs.includes(rc)) { rc.anchor = an; replay.recs.push(rc); $('rpTraceBox').hidden = false; } }); } }
        // auto play only for an incident happening now, not for the backlog a fresh page receives
        const nn = relayNode() || (S && S.relay_b) || (S && S.plant);
        const nowT = nn ? num(nn.t_ns) : null;
        if ((e.type === 'FAULT_CLEARED' || e.type === 'LOCKOUT') && e.seq && nowT != null && Math.abs(nowT - e.t) < 3e9 && Date.now() - evOpenedAt > 1500) maybeAutoReplay(e.seq);
        if (e.type === 'PICKUP' && e.seq && !e.seq.fault) quickState();
        if (e.type === 'RECORD' && e.name) { recPinned = false; pollRecords().then(() => { if (!recPinned) loadRecord(e.name); }); }
        else if (e.type === 'FAULT_CLEARED' || e.type === 'LOCKOUT' || e.type === 'BF_TRIP' || e.type === 'RECLAIM_OK') setTimeout(pollRecords, 900);
      }
    };
    evOpenedAt = Date.now();
    if (PB.on) { PB.onLine = handle; return; }
    if (SIM.on) { SIM.onLine = handle; return; }
    let es;
    try { es = new EventSource('/api/events'); } catch (e) { return; }
    es.onmessage = handle;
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
    if (PB.on) { pbBench(part, cmd); return false; }
    if (SIM.on && part === 'plant' && cmd === 'reset') { location.href = '?sim'; return true; }
    const r = await api('/api/' + part, { cmd });
    if (r.ok) benchMsg(okText || 'Done.', false); else benchMsg(r.message, true);
    return r.ok;
  }

  $('applyFault').addEventListener('click', () => {
    const type = getType(), kind = getKind(), rf = getRf(), x = loc.value / 100;
    send('plant', 'fault ' + type + ' ' + x.toFixed(2) + ' ' + rf + ' 0 ' + kind,
      typeHelp[type] + ' at ' + (x * 10).toFixed(1) + ' km, ' + (kind === 'perm' ? 'permanent.' : 'temporary.'));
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
  $('resetPlant').addEventListener('click', () => send('plant', 'reset', 'Plant model reset to normal load.'));
  $('resetBtn').addEventListener('click', async () => {
    const r = await api('/api/relay', { cmd: 'reset_lockout' });
    benchMsg(r.ok ? 'Lockout reset.' : r.message, !r.ok);
  });

  function renderBench() {
    const P = partUp('plant') && S.plant ? S.plant : null;
    const R0 = relayNode();
    for (const id of ['applyFault', 'inrush', 'loadStep', 'jam', 'resetPlant']) $(id).disabled = !P;
    const upOpen = P && !num(P.up_closed), ownOpen = P && !num(P.own_closed);
    $('closeBrk').disabled = !partUp('breaker') || !P || (!upOpen && !ownOpen) || (R0 && R0.ar_state !== 'READY' && !upOpen);
    $('closeBrk').textContent = upOpen ? 'Close Q0' : 'Close Q1';
    const j = P && !!num(P.jammed);
    $('jam').classList.toggle('on', j);
    $('jam').textContent = j ? 'Free breaker' : 'Jam breaker';
    const hi = P && num(P.load_mva) >= 8;
    $('loadStepSub').textContent = hi ? 'back to 5 MVA' : 'to 9 MVA';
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
    // markers: trigger, trip, breaker open. All lines first, then the labels on top, so no line crosses a label.
    let lastEdge = -1, lane = 0;
    const marks = [];
    c.font = '600 11.5px "Barlow Condensed", sans-serif';
    const mark = (ms, label, col) => {
      const x = Math.round(X(ms)) + 0.5;
      lane = x < lastEdge + 4 ? lane + 1 : 0;
      const tw = c.measureText(label).width + 10;
      const lx = Math.min(x + 4, w - Rr - tw);
      marks.push({ x, label, col, tw, lx, ly: T + 2 + lane * 18 });
      lastEdge = Math.max(lastEdge, lx + tw);
    };
    const after = (what, ms) => what + (Math.abs(ms) < 0.05 ? ' AT THE TRIGGER' : ' ' + ms.toFixed(1) + ' MS AFTER TRIGGER');
    const find = (arr, from, val) => { if (!arr) return -1; for (let i = Math.max(1, from); i < n; i++) if (!!arr[i] === val && !!arr[i - 1] !== val) return i; return -1; };
    const iTrip = find(rec.trip, 1, true);
    const iOpen = find(rec.brk, 1, false);
    mark(0, 'TRIGGER', css('--ink-2'));
    if (iTrip > 0) { const ms = (rec.t_us[iTrip] - trig) / 1000; mark(ms, after('TRIP', ms), css('--led-red')); }
    if (iOpen > 0) { const ms = (rec.t_us[iOpen] - trig) / 1000; mark(ms, after('OPEN', ms), css('--ink')); }
    const iBf = find(rec.bf, 1, true);
    if (iBf > 0) { const ms = (rec.t_us[iBf] - trig) / 1000; mark(ms, after('50BF', ms), css('--led-amber')); }
    c.lineWidth = 1; c.setLineDash([3, 3]);
    for (const m of marks) { c.strokeStyle = m.col; c.beginPath(); c.moveTo(m.x, T); c.lineTo(m.x, T + aH + dH - 4); c.stroke(); }
    c.setLineDash([]); c.textAlign = 'left';
    for (const m of marks) { c.fillStyle = bg; c.fillRect(m.lx, m.ly, m.tw, 16); c.fillStyle = m.col; c.fillText(m.label, m.lx + 5, m.ly + 8); }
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
    const R = relayNode();
    const lt = R && R.last_trip;
    if (!lt || partUp('events')) return;
    const tt = num(lt.t_trip_ns), i = num(lt.i_a), op = num(lt.operate_ms);
    if (tt == null || i == null || i <= 0) return;
    const key = String(tt);
    if (key === lastTripKey) return;
    lastTripKey = key;
    trips.push({ i, t: tt, op_ms: op, tf: null, el: lt.element });
    if (trips.length > 40) trips.shift();
    drawCurve();
  }

  let lastCurveSig = '';
  function drawCurve() {
    const cv = $('curve');
    const { c, w, h } = setupCanvas(cv);
    if (w < 50 || h < 50) return;
    const R = S && relayNode();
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
    const pts = trips.map((tp) => ({ i: tp.i, op_s: (tripOpMs(tp) || 0) / 1000, el: elName(tp.el) })).filter((p) => p.op_s > 0);
    pts.forEach((tp, k) => {
      const x = X(Math.min(Math.max(tp.i, 100), 30000)), y = Y(Math.min(Math.max(tp.op_s, 0.01), 100));
      const last = k === pts.length - 1;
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
    const sig = JSON.stringify(st || null) + root.dataset.theme + trips.map((t) => tripOpMs(t)).join();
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
    if (PB.on) { showMsg(msg, box, 'This is a recording of a real run, so settings cannot change here.', true); return; }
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
  document.addEventListener('keydown', (e) => { if (e.key !== 'Escape') return; if (drawerOpen) openDrawer(false); else if (replay) stopReplay(); });

  /* ----------------------------------------------------------- replay */
  // Plays an incident back on the mimic, slowed down, from the relay's own
  // events (relay clock) and its COMTRADE records. Nothing is invented: a
  // value the data does not give is not drawn.
  let replay = null;            // { s, t, t0, t1, speed, playing, ... }
  let lastInput = 0;
  for (const ev of ['pointerdown', 'keydown', 'wheel', 'touchstart']) window.addEventListener(ev, () => { lastInput = Date.now(); }, { passive: true, capture: true });
  const recCache = new Map();   // name -> Promise of parsed record with rms arrays

  function getRecord(name) {
    if (!recCache.has(name)) {
      recCache.set(name, api('/api/records/' + encodeURIComponent(name)).then((r) => {
        if (!r.ok || !r.data || !Array.isArray(r.data.t_us)) return null;
        const d = r.data, n = d.t_us.length;
        const win = Math.max(8, Math.round((num(d.fs) || 4000) / (num(d.f0) || 50)));
        d.rms = ['ia', 'ib', 'ic'].map((k) => {
          const a = d[k]; const out = new Float32Array(n);
          if (!a) return out;
          let acc = 0;
          for (let i = 0; i < n; i++) {
            acc += a[i] * a[i];
            if (i >= win) acc -= a[i - win] * a[i - win];
            out[i] = Math.sqrt(Math.max(0, acc) / Math.min(i + 1, win));
          }
          return out;
        });
        d.pre = d.rms.map((r) => r[Math.min(n - 1, win)]);  // first full cycle: the load before the fault
        return d;
      }));
      if (recCache.size > 30) recCache.delete(recCache.keys().next().value);
    }
    return recCache.get(name);
  }

  const seqEvents = (s) => events.filter((e) => e.seq === s && EVT[e.type]).sort((a, b) => a.t - b.t);

  // each record triggers on the incident's first pickup or trip, and again after each reclose
  function recordAnchors(s) {
    const evs = seqEvents(s), out = [];
    let armed = true;
    for (const e of evs) {
      if (e.type === 'BREAKER_CLOSED' && e.dev !== '2') armed = true;
      else if (armed && e.dev !== '2' && (e.type === 'PICKUP' || e.type === 'TRIP')) { out.push(e.t); armed = false; }
    }
    return out;
  }

  const TICK = {
    PICKUP: ['pickup', 'Pickup'], TRIP: ['trip', 'Trip'], BREAKER_OPEN: ['', 'Open'], FAULT_CLEARED: ['ok', 'Cleared'],
    RECLOSE: ['', 'Reclose'], BREAKER_CLOSED: ['', 'Closed'], RECLAIM_OK: ['ok', 'Held'], LOCKOUT: ['lockout', 'Lockout'], BF_TRIP: ['bf', '50BF'],
  };

  async function startReplay(s, auto) {
    if (!s) return;
    if (replay) stopReplay(true);
    const recNames = (s.recs || []).slice();
    const recs = (await Promise.all(recNames.map(getRecord))).filter(Boolean);
    const anchors = recordAnchors(s);
    recs.forEach((r, k) => { r.anchor = anchors[k] != null ? anchors[k] : null; });
    const ref = seqRef(s);
    replay = { s, auto, recs: recs.filter((r) => r.anchor != null), ref, t: ref - 60e6, speed: replaySpeed, playing: true, wall: 0, hold: 0, cache: {}, ticksSig: '' };
    $('mimic').classList.add('replaying');
    $('replay').hidden = false;
    $('rpTraceBox').hidden = !replay.recs.length;
    setPlayIcon();
    if (hapShown && replay.recs[0] && recShown !== replay.recs[0].name) loadRecord(replay.recs[0].name);
    rpFrame.id = requestAnimationFrame(rpFrame);
  }

  function stopReplay(quiet) {
    if (!replay) return;
    cancelAnimationFrame(rpFrame.id);
    replay = null;
    $('mimic').classList.remove('replaying');
    $('replay').hidden = true;
    $('rpTraceBox').hidden = true;
    for (const id of ['wireTrip', 'wireBf', 'wireTrip2']) $(id).classList.remove('pulse');
    $('relayLamp').setAttribute('class', 'rlamp');
    $('relay2Lamp').setAttribute('class', 'rlamp');
    const hc = $('waveHead'); hc.getContext('2d').clearRect(0, 0, hc.width, hc.height);
    for (const k of Object.keys(brkState)) delete brkState[k];
    if (!quiet && S) { renderMimic(); renderStatus(); }
  }

  function rpBounds(r) {
    const evs = seqEvents(r.s);
    const last = evs.length ? evs[evs.length - 1].t : r.ref;
    return [r.ref - 60e6, last + 300e6, evs];
  }

  // quiet stretches (nothing happening for a while) play at least at 1x, so a 5 s dead time does not take a minute
  function rateAt(r, t, evs) {
    let near = false;
    for (const e of evs) if (t >= e.t - 40e6 && t <= e.t + 160e6) { near = true; break; }
    if (!near) for (const rec of r.recs) { const a = rec.anchor - (rec.trigger_us || 0) * 1e3; if (t >= a && t <= a + rec.t_us[rec.t_us.length - 1] * 1e3) { near = true; break; } }
    return near ? r.speed : Math.max(r.speed, 1);
  }

  function rpFrame(now) {
    const r = replay;
    if (!r) return;
    const [t0, t1, evs] = rpBounds(r);
    r.t0 = t0; r.t1 = t1;
    const dt = r.wall ? Math.min(100, now - r.wall) : 0;
    r.wall = now;
    let rate = r.speed;
    if (r.playing) {
      rate = rateAt(r, r.t, evs);
      r.t += dt * 1e6 * rate;
      // a long wait with nothing happening (dead time, a lockout waiting for the operator) is skipped
      if (rate > r.speed) {
        const next = evs.find((e) => e.t > r.t);
        const gapEnd = next ? next.t : r.t1;
        if (gapEnd - r.t > 1.2e9) r.t = gapEnd - 200e6;
      }
      // never run ahead of the incident while it is still going on
      const ln = S ? relayNode() : null, liveEnd = S && S.plant && num(S.plant.t_ns) != null ? num(S.plant.t_ns) : ln ? num(ln.t_ns) : null;
      if (!r.s.ended && liveEnd != null && r.t > liveEnd) r.t = liveEnd;
      if (r.t >= t1) {
        r.t = t1;
        if (r.s.ended || r.s.lockout != null) { if (!r.hold) r.hold = now; if (now - r.hold > 1200) { stopReplay(); return; } }
      }
    }
    drawReplay(r, evs, rate);
    rpFrame.id = requestAnimationFrame(rpFrame);
  }

  function setTxt(r, id, v) { if (r.cache[id] !== v) { r.cache[id] = v; $(id).textContent = v; } }
  function setAttr(r, key, el, name, v) { if (r.cache[key] !== v) { r.cache[key] = v; el.setAttribute(name, v); } }
  function setCls(r, key, el, cls, on) { on = !!on; if (r.cache[key] !== on) { r.cache[key] = on; el.classList.toggle(cls, on); } }

  function recAt(r, t) {
    for (const rec of r.recs) {
      const us = (t - rec.anchor) / 1e3 + (rec.trigger_us || 0);
      const n = rec.t_us.length;
      if (us >= rec.t_us[0] && us <= rec.t_us[n - 1]) {
        let lo = 0, hi = n - 1;
        while (hi - lo > 1) { const m = (lo + hi) >> 1; if (rec.t_us[m] <= us) lo = m; else hi = m; }
        return { rec, i: lo, us };
      }
    }
    return null;
  }

  function drawReplay(r, evs, rate) {
    const s = r.s, t = r.t, ref = r.ref;
    // breaker and fault state from the events up to t
    let own = true, up = true, pick = false, trip = false, bf = false, last = null, cleared = null, bfSeen = false;
    let q2c = true, pick2 = false, trip2 = false;
    const evI = [null, null, null];   // the current the relay reported with its pickups and trips, per phase
    for (const e of evs) {
      if (e.t > t) break;
      last = e;
      if (e.dev === '2') {
        if (e.type === 'PICKUP') pick2 = true; else if (e.type === 'TRIP') trip2 = true; else if (e.type === 'BREAKER_OPEN') { q2c = false; trip2 = false; pick2 = false; } else if (e.type === 'BREAKER_CLOSED') q2c = true; else if (e.type === 'DROPOUT' || e.type === 'FAULT_CLEARED') pick2 = false;
        continue;
      }
      switch (e.type) {
        case 'PICKUP': case 'INRUSH_BLOCK': pick = true; if (e.ph >= 0 && e.v != null) evI[e.ph] = e.v; break;
        case 'TRIP': trip = true; if (e.ph >= 0 && e.v != null) evI[e.ph] = e.v; break;
        case 'BREAKER_OPEN': own = false; trip = false; pick = false; break;
        case 'BREAKER_CLOSED': own = true; evI.fill(null); break;
        case 'BF_TRIP': bf = true; bfSeen = true; break;
        case 'FAULT_CLEARED': if (cleared == null) cleared = e.t; if (bfSeen) { up = false; bf = false; trip = false; } pick = false; break;
        case 'DROPOUT': break;
        default: break;
      }
    }
    const live = own && up;
    const perm = s.fault ? !!num(s.fault.permanent) : s.lockout != null;
    const clr = s.firstCleared != null ? s.firstCleared : (s.r2 && s.r2.open != null ? s.r2.open : null);
    const faultOn = t >= ref && (perm || clr == null || t < clr) && hasTrip(s);
    const f = s.fault;

    // conductors and breakers
    for (const [id, on] of [['segSrc', true], ['segUp', up], ['segBus', up], ['segFd', up], ['segLine', live], ['segLoad', live]]) setCls(r, id, $(id), 'live', on);
    setCls(r, 'srcL', $('src'), 'live', true);
    setCls(r, 'loadL', $('load'), 'live', live);
    setBrk('brkUp', up, false, true);
    setBrk('brkOwn', own, s.bf != null, true);
    const loc = f && num(f.location) != null ? Math.min(1, Math.max(0, num(f.location))) : null;
    const fx = LX0 + (LX1 - LX0) * (loc != null ? loc : 0);
    const fm = $('faultMark');
    setAttr(r, 'fmT', fm, 'transform', 'translate(' + fx.toFixed(1) + ' 180)');
    setAttr(r, 'fmO', fm, 'opacity', faultOn && loc != null ? '1' : '0');
    setCls(r, 'fmA', fm, 'active', faultOn && live);
    setTxt(r, 'faultWord', f ? String(f.type || '') + (perm ? ' permanent' : ' temporary') : '');
    // the fault current path: to the fault if the plant told us where it is, else as far as the relay can see
    setAttr(r, 'fpD', $('segFault'), 'd', 'M88 180 H150 M186 180 H246 M254 180 H402 M438 180 H' + (loc != null ? fx.toFixed(1) : '470'));
    setCls(r, 'fpOn', $('segFault'), 'on', faultOn && live);
    const q2 = q2Of();
    if (q2) {
      const qx = layoutQ2(q2), beyond = loc != null && fx > qx, live2 = live && q2c;
      for (const [id, on] of [['segLine2', live2], ['segLoad', live2], ['segTap', live]]) setCls(r, id, $(id), 'live', on);
      setCls(r, 'loadL', $('load'), 'live', live2);
      setCls(r, 'tapL', $('tapLoad'), 'live', live);
      setBrk('brkQ2', q2c, s.r2 && s.r2.trip && s.tripsBy.length > 0, true);
      setAttr(r, 'fpD', $('segFault'), 'd', 'M88 180 H150 M186 180 H246 M254 180 H402 M438 180 H' + (beyond ? (qx - 18).toFixed(1) + ' M' + (qx + 18).toFixed(1) + ' 180 H' : '') + (loc != null ? fx.toFixed(1) : '470'));
      setCls(r, 'fpOn', $('segFault'), 'on', faultOn && live && (!beyond || q2c));
      setCls(r, 'fmA', fm, 'active', faultOn && live && (!beyond || q2c));
      setAttr(r, 'lamp2', $('relay2Lamp'), 'class', 'rlamp' + (trip2 ? ' red' : pick2 ? ' amber' : ''));
      setCls(r, 'tw2', $('wireTrip2'), 'on', trip2);
      setCls(r, 'tw2p', $('wireTrip2'), 'pulse', trip2);
      setCls(r, 'rb2', $('relay2Box'), 'tripping', trip2);
      // CT2 as the panel saw it, poll by poll (no record of CT2 reaches the panel)
      let h = null; for (let k = hist.length - 1; k >= 0; k--) if (hist[k].t <= t) { h = hist[k]; break; }
      ['A', 'B', 'C'].forEach((ph, p) => setCur('c2' + ph, !live2 ? '0.0' : h && h.i2 ? fmtA(h.i2[p]) : 'n/a'));
    }

    // relay lamp and trip wires
    setAttr(r, 'lamp', $('relayLamp'), 'class', 'rlamp' + (trip || bf ? ' red' : pick ? ' amber' : ''));
    setCls(r, 'tw', $('wireTrip'), 'on', trip);
    setCls(r, 'twp', $('wireTrip'), 'pulse', trip);
    setCls(r, 'bw', $('wireBf'), 'on', bf);
    setCls(r, 'bwp', $('wireBf'), 'pulse', bf);
    setCls(r, 'rb', $('relayBox'), 'tripping', trip || bf);

    // phase currents: one cycle RMS from the record at t; outside the record, the load before the fault while the line is live
    const at = recAt(r, t);
    const first = r.recs[0];
    for (let p = 0; p < 3; p++) {
      let v = null;
      if (at) v = at.rec.rms[p][at.i];
      else if (!live) v = 0;
      else if (first && (t < first.anchor || !faultOn)) v = first.pre[p];
      else if (faultOn && evI[p] != null) v = evI[p];
      if (v == null) { let h = null; for (let k = hist.length - 1; k >= 0; k--) if (hist[k].t <= t) { h = hist[k]; break; } if (h && h.i1) v = h.i1[p]; }
      setTxt(r, ['fA', 'fB', 'fC'][p], v == null ? 'n/a' : fmtA(v));
      if (q2) setCur('c1' + PH[p], v == null ? 'n/a' : fmtA(v));
    }

    // bar: label, time, head, ticks, step text
    const sig = evs.length + '|' + r.t0 + '|' + r.t1 + '|' + scrubW;
    if (sig !== r.ticksSig) { r.ticksSig = sig; buildTicks(r, evs); }
    const frac = tToX(r, t);
    const quick = rate > r.speed;
    setTxt(r, 'rpTag', 'Replay ×' + (quick ? (rate >= 1 ? '1 through quiet time' : rate) : (r.speed === 1 ? '1' : r.speed)));
    const dtMs = (t - ref) / 1e6;
    setTxt(r, 'rpTime', (dtMs >= 0 ? '+' : '') + (Math.abs(dtMs) < 1000 ? dtMs.toFixed(1) + ' ms' : (dtMs / 1000).toFixed(2) + ' s'));
    const w = scrubW;
    $('rpHead').style.transform = 'translateX(' + (frac * w).toFixed(1) + 'px)';
    $('rpFill').style.width = (frac * 100).toFixed(2) + '%';
    const d = last ? EVT[last.type] : null;
    const stepTxt = t < ref ? 'Before the fault. Load current on the line.' : last ? (d ? d[2](last) : last.type) + (last.ph >= 0 ? ', phase ' + PH[last.ph] : '') : (faultOn ? 'Fault on the line.' : '');
    const stepTag = t < ref ? 'Before' : last ? '+' + fmtMs(last.t - ref) : 'Fault';
    const key = stepTag + stepTxt;
    if (r.cache.step !== key) { r.cache.step = key; const el = $('rpStep'); el.replaceChildren(); const b = document.createElement('b'); b.textContent = stepTag; el.append(b, stepTxt); }

    const hl = replayHeadline(r, evs, t, last).slice();
    // a standby pair as it was at the playhead, from what the panel saw poll by poll
    let hp = null; for (let k = hist.length - 1; k >= 0; k--) if (hist[k].t <= t) { hp = hist[k]; break; }
    if (hp && hp.pair) {
      r.pairAt = true;
      const pk = hp.pair.a + hp.pair.b;
      if (r.cache.pair !== pk) { r.cache.pair = pk; paintPair(hp.pair.a, hp.pair.b); }
      if (hp.pair.a === 'stopped') hl[1] = 'Relay A stopped. Relay B carries on' + (hp.pair.b === 'active' ? ' as the active relay.' : '.') + (hl[1] ? ' ' + hl[1] : '');
      else if (hp.pair.b === 'active' && hp.pair.a === 'standby') hl[1] = 'Relay B is the active relay now; relay A came back as the standby.' + (hl[1] ? ' ' + hl[1] : '');
    }
    const hk = hl.join('|');
    if (r.cache.hl !== hk) { r.cache.hl = hk; paintStatus(hl[0], hl[1], hl[2], hl[3], true); }

    drawTrace(r, at);
    drawWaveHead(r, t);
  }

  // scrubber position follows playback time (quiet stretches weigh a tenth), so the busy first milliseconds get room
  function buildWarp(r, evs) {
    const step = 2e6, n = Math.max(2, Math.ceil((r.t1 - r.t0) / step) + 1);
    const cum = new Float64Array(n);
    const sp = r.speed; r.speed = 0.1;
    for (let i = 1; i < n; i++) cum[i] = cum[i - 1] + (rateAt(r, r.t0 + i * step, evs) > 0.1 ? 0.02 : 1);
    r.speed = sp;
    r.warp = { step, cum, total: cum[n - 1] || 1 };
  }
  function tToX(r, t) {
    const w = r.warp; if (!w) return (t - r.t0) / Math.max(1, r.t1 - r.t0);
    const f = (t - r.t0) / w.step, i = Math.max(0, Math.min(w.cum.length - 2, Math.floor(f)));
    const v = w.cum[i] + (w.cum[i + 1] - w.cum[i]) * Math.min(1, Math.max(0, f - i));
    return Math.min(1, Math.max(0, v / w.total));
  }
  function xToT(r, x) {
    const w = r.warp; if (!w) return r.t0 + x * (r.t1 - r.t0);
    const target = x * w.total; let lo = 0, hi = w.cum.length - 1;
    while (hi - lo > 1) { const m = (lo + hi) >> 1; if (w.cum[m] <= target) lo = m; else hi = m; }
    const seg = w.cum[hi] - w.cum[lo] || 1;
    return r.t0 + (lo + (target - w.cum[lo]) / seg) * w.step;
  }

  function buildTicks(r, evs) {
    buildWarp(r, evs);
    const box = $('rpTicks'); box.replaceChildren();
    // labels go above the track, or below when above is taken; a label with no room is left out (the tick stays)
    const rowEnd = [-1e9, -1e9];
    const W = scrubW || 600;
    const add = (t, k, label) => {
      const x = tToX(r, t), px = x * W;
      const el = document.createElement('span'); el.className = 'rp-tick k-' + (k || 'n');
      el.style.left = (x * 100).toFixed(2) + '%';
      const half = label.length * 3.2 + 4;
      const row = px - half > rowEnd[0] ? 0 : px - half > rowEnd[1] ? 1 : -1;
      if (row >= 0) {
        rowEnd[row] = px + half;
        if (row === 1) el.classList.add('lo');
        const b = document.createElement('b'); b.textContent = label; el.appendChild(b);
      }
      box.appendChild(el);
    };
    if (r.s.tf != null || r.s.tripsBy.length) add(r.ref, 'fault', 'Fault');
    const done = new Set();
    for (const e of evs) {
      const k = TICK[e.type]; if (!k) continue;
      const key = e.dev + e.type + Math.round(e.t / 5e6);
      if (done.has(key)) continue; done.add(key);
      add(e.t, k[0], e.dev === '2' ? (e.type === 'TRIP' ? 'R2 trip' : e.type === 'BREAKER_OPEN' ? 'Q2 open' : e.type === 'BREAKER_CLOSED' ? 'Q2 shut' : 'R2') : k[1]);
    }
  }

  function drawTrace(r, at) {
    const cv = $('rpTrace');
    if ($('rpTraceBox').hidden) return;
    const { c, w, h } = setupCanvas(cv);
    if (!at) { c.fillStyle = css('--ink-3'); c.font = '11px "Barlow Semi Condensed", sans-serif'; c.textAlign = 'center'; c.textBaseline = 'middle'; c.fillText('outside the recorded window', w / 2, h / 2 - 6); return; }
    const rec = at.rec, n = rec.t_us.length;
    const span = 80e3;   // 80 ms, four cycles, ending at the playhead
    if (rec.peak == null) { rec.peak = 1; for (const k of ['ia', 'ib', 'ic']) if (rec[k]) for (const v of rec[k]) if (Math.abs(v) > rec.peak) rec.peak = Math.abs(v); }
    const peak = rec.peak;
    const X = (us) => (us - (at.us - span)) / span * (w - 6) + 3;
    const Y = (v) => (h - 18) / 2 + 4 - v / peak * ((h - 22) / 2);
    c.strokeStyle = css('--grat'); c.lineWidth = 1; c.beginPath(); c.moveTo(0, Y(0)); c.lineTo(w, Y(0)); c.stroke();
    const cols = [css('--pa'), css('--pb'), css('--pc')];
    ['ia', 'ib', 'ic'].forEach((k, p) => {
      const a = rec[k]; if (!a) return;
      c.strokeStyle = cols[p]; c.lineWidth = 1.3; c.beginPath();
      let started = false;
      for (let i = Math.max(0, at.i - 400); i <= at.i && i < n; i++) {
        if (rec.t_us[i] < at.us - span) continue;
        const x = X(rec.t_us[i]), y = Y(a[i]);
        started ? c.lineTo(x, y) : (c.moveTo(x, y), started = true);
      }
      c.stroke();
    });
  }

  function drawWaveHead(r, t) {
    const cv = $('waveHead');
    if (!hapShown || !rec || !rec.t_us) return;
    const { c, w, h } = setupCanvas(cv);
    const mine = r.recs.find((x) => x.name === rec.name);
    if (!mine) return;
    const us = (t - mine.anchor) / 1e3 + (mine.trigger_us || 0);
    const n = rec.t_us.length;
    if (us < rec.t_us[0] || us > rec.t_us[n - 1]) return;
    const trig = num(rec.trigger_us) != null ? rec.trigger_us : rec.t_us[0];
    const t0 = (rec.t_us[0] - trig) / 1000, t1 = (rec.t_us[n - 1] - trig) / 1000;
    const x = 52 + ((us - trig) / 1000 - t0) / (t1 - t0) * (w - 52 - 14);
    c.strokeStyle = css('--ink'); c.lineWidth = 1.5; c.beginPath(); c.moveTo(x, 10); c.lineTo(x, h - 22); c.stroke();
  }

  // controls
  let replaySpeed = 0.1;
  let scrubW = 0;
  if ('ResizeObserver' in window) new ResizeObserver((en) => { scrubW = en[0].contentRect.width; }).observe($('rpScrub'));
  const getSpeed = segCtl('rpSpeed', (v) => { replaySpeed = +v; if (replay) { replay.speed = replaySpeed; replay.cache = {}; } });
  void getSpeed;
  function setPlayIcon() { $('rpPlayIcon').setAttribute('d', replay && replay.playing ? 'M7 5h4v14H7zM13 5h4v14h-4z' : 'M8 5v14l11-7z'); }
  $('rpPlay').addEventListener('click', () => {
    if (!replay) return;
    if (!replay.playing && replay.t >= replay.t1) { replay.t = replay.t0; replay.hold = 0; }
    replay.playing = !replay.playing; replay.hold = 0; setPlayIcon();
  });
  $('rpLive').addEventListener('click', () => stopReplay());
  (function scrubber() {
    const el = $('rpScrub');
    let drag = false;
    const seek = (ev) => {
      if (!replay) return;
      const b = el.getBoundingClientRect();
      const x = Math.min(1, Math.max(0, (ev.clientX - b.left) / b.width));
      replay.t = xToT(replay, x);
      replay.hold = 0;
    };
    el.addEventListener('pointerdown', (ev) => { drag = true; el.setPointerCapture(ev.pointerId); if (replay) { replay.wasPlaying = replay.playing; replay.playing = false; } seek(ev); });
    el.addEventListener('pointermove', (ev) => { if (drag) seek(ev); });
    el.addEventListener('pointerup', () => { drag = false; if (replay) { replay.playing = !!replay.wasPlaying; setPlayIcon(); } });
  })();
  $('storyReplay').addEventListener('click', () => startReplay(lastSeq(), false));
  $('evList').addEventListener('click', (ev) => {
    const b = ev.target.closest('[data-replay]'); if (!b) return;
    const s = seqs.find((x) => x.n === +b.dataset.replay);
    if (s) { startReplay(s, false); $('mimic').scrollIntoView({ behavior: 'smooth', block: 'center' }); }
  });

  // auto play once, right after an incident's fault current is gone (or it locks out), unless someone is using the panel
  function maybeAutoReplay(s) {
    if (!s || s.autoPlayed || !hasTrip(s)) return;
    // a recorded run plays on as it happened, so the diagram and the checklist agree; its replay is a click away
    if (PB.on) return;
    s.autoPlayed = true;
    const go = (tries) => {
      if (replay || drawerOpen) return;
      if (Date.now() - lastInput < 2500 && tries < 8) { setTimeout(() => go(tries + 1), 800); return; }
      if (Date.now() - lastInput < 2500) return;
      startReplay(s, true);
    };
    // give the relay time to write the record of the fault first
    const t0 = Date.now();
    const wait = () => { if ((s.recs && s.recs.length) || Date.now() - t0 > 2500) go(0); else setTimeout(wait, 200); };
    setTimeout(wait, 200);
  }

  /* ------------------------------------------------------ data source */
  // Live: the panel API of a running GridTrip system (HTTP and the event stream).
  // Playback: a session recorded from a real QNX run by tools/gt-record, played
  // back in real time through the same rendering code. In playback every value
  // comes from the recording; a click that the recording does not contain gets a
  // plain sentence, never a made up answer.
  const REPO = 'https://github.com/jenzylove/gridtrip#readme';
  const PB = { on: false, s: null, index: null, start: 0, evI: 0, onLine: null, stepI: 0, ended: false, started: false, verdict: false };
  const pbNow = () => !PB.started ? 0 : Math.min(Date.now() - PB.start, PB.s ? PB.s.duration_ms : 0);
  function lastAt(arr, t) {      // last item with item.t <= t (arr sorted by t)
    let lo = 0, hi = arr.length - 1, k = -1;
    while (lo <= hi) { const m = (lo + hi) >> 1; if (arr[m].t <= t) { k = m; lo = m + 1; } else hi = m - 1; }
    return k >= 0 ? arr[k] : null;
  }
  const PB_SORRY = 'This is a recording of a real run, so the panel cannot send commands here. Pick a recorded run, or run GridTrip live from the repo.';
  function pbApi(p, body) {
    const s = PB.s;
    if (body) return { ok: false, message: PB_SORRY };
    if (!s) return { ok: false, message: 'No recorded run is loaded.' };
    const t = pbNow();
    if (p === '/api/state') { const x = lastAt(s.states, t) || s.states[0]; return x ? { ok: true, data: x.d } : { ok: false, message: 'This recording has no state.' }; }
    if (p === '/api/records') {
      const x = lastAt(s.record_lists, t);
      const have = (n) => s.records[n] && s.records[n].t <= t;
      return { ok: true, data: { records: x ? x.list.filter((r) => have(r.name) && !PB.oldRecs.has(r.name)) : [] } };
    }
    if (p.startsWith('/api/records/')) {
      const n = decodeURIComponent(p.slice(13));
      return s.records[n] ? { ok: true, data: s.records[n].data } : { ok: false, message: 'That record is not part of this recording.' };
    }
    return { ok: false, message: PB_SORRY };
  }
  function pbTick() {
    if (!PB.on || !PB.s) return;
    const t = pbNow(), ev = PB.s.events;
    $('pbBar').dataset.t = String(t);
    while (PB.evI < ev.length && ev[PB.evI].t <= t) {
      const l = ev[PB.evI++].line;
      if (PB.t0ns != null) { let o = null; try { o = JSON.parse(l); } catch (e) { o = null; } if (o && Number(o.t_ns) < PB.t0ns) continue; }
      if (PB.onLine) PB.onLine({ data: l, src: PB.s.events[PB.evI - 1].src || '' });
    }
    const st = PB.s.steps;
    while (PB.stepI < st.length && st[PB.stepI].t <= t) pbStep(st[PB.stepI++]);
    const d = PB.s.duration_ms;
    $('pbTime').textContent = fmtClock(t) + ' / ' + fmtClock(d);
    $('pbFill').style.width = (100 * t / d).toFixed(2) + '%';
    tickChecks(t, false);
    tickClock(t);
    if (t >= d && !PB.ended) { PB.ended = true; $('pbState').textContent = 'End of the recording.'; $('pbAgain').hidden = false; finishTest(); }
  }
  const fmtClock = (ms) => { const s = Math.floor(ms / 1000); return Math.floor(s / 60) + ':' + String(s % 60).padStart(2, '0'); };
  // the recorded operator steps show on the bench as they happened
  function pbStep(st) {
    const tk = st.answer && /"kill_to_goose_us":([\d.]+)/.exec(st.answer);
    if (tk) PB.takeMs = +tk[1] / 1000;
    benchMsg('Recorded step: ' + (st.say || st.cmd), false);
    $('runStep').textContent = 'Recorded step: ' + (st.say || st.cmd);
    const m = /^fault (\w+) ([\d.]+) [\d.]+ [\d.]+ (temp|perm)$/.exec(st.cmd);
    if (m) {
      for (const b of $('fType').querySelectorAll('button')) b.classList.toggle('on', b.dataset.v === m[1]);
      $('fTypeHelp').textContent = typeHelp[m[1]] || '';
      loc.value = Math.round(+m[2] * 100); locUpd();
      for (const b of $('fKind').querySelectorAll('button')) b.classList.toggle('on', b.dataset.v === m[3]);
    }
  }
  // a bench click in playback starts the recorded run that matches it, if there is one
  function pbBench(part, cmd) {
    const runs = PB.index ? PB.index.sessions : [];
    const find = (fn) => runs.find((r) => r.steps.some(fn));
    let run = null;
    const m = /^fault (\w+) ([\d.]+) \S+ \S+ (temp|perm)$/.exec(cmd);
    if (m) {
      const cands = runs.map((r) => ({ r, st: r.steps.find((s) => { const k = /^fault (\w+) ([\d.]+) \S+ \S+ (temp|perm)$/.exec(s.cmd); return k && k[1] === m[1] && k[3] === m[3] && !r.steps.some((x) => x.cmd === 'jam 1'); }) }))
        .filter((x) => x.st).sort((a, b) => Math.abs(+a.st.cmd.split(' ')[2] - +m[2]) - Math.abs(+b.st.cmd.split(' ')[2] - +m[2]));
      run = cands.length ? cands[0].r : null;
      if (!run) { benchMsg('There is no recorded run with that fault. Recorded runs: ' + runs.map((r) => r.title).join('; ') + '.', true); return false; }
    } else if (/^inrush/.test(cmd)) run = find((s) => /^inrush/.test(s.cmd));
    else if (cmd === 'jam 1') run = find((s) => s.cmd === 'jam 1');
    if (!run) { benchMsg(PB_SORRY, true); return false; }
    location.href = '?playback&s=' + encodeURIComponent(run.id);
    return true;
  }

  const RUN_SEE = {
    'temp-3ph-2km': 'A fast trip by 50, then power comes back and holds.',
    'perm-bc-6km': '51 trips three times and locks out, then the operator restores it.',
    'jammed-breaker': 'The breaker sticks, and 50BF opens the upstream breaker.',
    'inrush': 'A transformer comes on and the relay holds back on purpose.',
    'timed-51-5km': '51 times the fault on the curve and trips in about 0.4 s.',
    'coord-beyond-q2': 'Two breakers in a row: only R2 trips, the first section keeps power.',
    'coord-q2-jammed': 'Q2 is jammed, so R1 backs up after the grading margin.',
    'standby-kill': 'The active relay is killed mid fault; the standby trips anyway.',
    'goose-attack': 'Forged and replayed trips are refused; a real fault still trips.',
  };
  function buildRunSel(runs, active) {
    $('benchLive').hidden = true;
    $('runSel').hidden = false;
    $('runList').replaceChildren(...runs.map((r) => {
      const li = document.createElement('li');
      const a = document.createElement('a');
      a.className = 'run' + (r.id === active ? ' on' : '');
      a.href = '?playback&s=' + encodeURIComponent(r.id) + '&ready=1';
      if (r.id === active) a.setAttribute('aria-current', 'true');
      const b = document.createElement('b'); b.textContent = r.test || r.title;
      const sp = document.createElement('span'); sp.textContent = r.expect ? r.expect.split('. ')[0].replace(/\.$/, '') + '.' : (RUN_SEE[r.id] || '');
      a.append(b, sp); li.appendChild(a); return li;
    }));
  }
  async function chooseSource() {
    const meta = document.querySelector('meta[name="gt-mode"]');
    const q = new URLSearchParams(location.search);
    if (q.has('sim')) {
      SIM.on = true;
      document.documentElement.classList.add('sim');
      $('simBar').hidden = false;
      try { await simStart(); } catch (e) { SIM.on = false; $('banner').textContent = 'This browser could not start the relay. Pick a recorded run instead.'; $('banner').hidden = false; }
      if (SIM.on) return false;
    }
    let playback = (meta && meta.content === 'playback') || q.has('playback');
    if (!playback) {
      try { const r = await fetch('/api/state', { cache: 'no-store' }); const j = await r.json(); playback = !(r.ok && j && j.parts); } catch (e) { playback = true; }
    }
    if (!playback) return false;
    PB.on = true;
    document.documentElement.classList.add('playback');
    $('pbBar').hidden = false;
    try { PB.index = await (await fetch('sessions/index.json', { cache: 'no-store' })).json(); } catch (e) { PB.index = null; }
    const runs = PB.index && Array.isArray(PB.index.sessions) ? PB.index.sessions : [];
    buildPicker(runs);
    if (runs[0]) $('pbDate').textContent = new Date(runs[0].recorded_at).toLocaleDateString('en-GB', { day: 'numeric', month: 'long', year: 'numeric', timeZone: 'UTC' });
    const want = q.get('s');
    /* with no run named, load the recommended test; nothing plays until the viewer presses Play */
    const rec = PB.index && PB.index.recommended;
    const run = want ? runs.find((r) => r.id === want) : (runs.find((r) => r.id === rec) || runs[0]);
    $('strip').classList.add('collapsed');
    $('stripToggle').hidden = false;
    $('happened').hidden = true;
    $('rpLive').textContent = 'Close replay';
    if (!want && !q.has('ready')) $('intro').hidden = false;
    buildRunSel(runs, run ? run.id : '');
    if (!run) { openPicker(true); $('pbTitle').textContent = runs.length ? 'Pick a recorded run' : 'No recorded runs are published here.'; return true; }
    let s = null;
    try { s = await (await fetch('sessions/' + run.file, { cache: 'no-store' })).json(); } catch (e) { s = null; }
    if (!s) { $('pbTitle').textContent = 'That recording could not be loaded.'; openPicker(true); return true; }
    PB.s = s;
    // the recording starts with the event backlog and records of earlier runs; a playback shows only this run
    const r0 = s.states && s.states[0] && s.states[0].d && s.states[0].d.relay ? Number(s.states[0].d.relay.t_ns) : null;
    PB.t0ns = isFinite(r0) ? r0 : null;
    PB.oldRecs = new Set(s.record_lists && s.record_lists[0] ? s.record_lists[0].names || s.record_lists[0].list.map((x) => x.name) : []);
    $('pbTitle').textContent = run.test || s.title;
    const d = new Date(s.recorded_at);
    $('pbDate').textContent = d.toLocaleDateString('en-GB', { day: 'numeric', month: 'long', year: 'numeric', timeZone: 'UTC' });
    // where it was recorded: QEMU recordings have emulated wall clock times, hardware ones real times
    PB.emu = s.emulated !== false && /QEMU/.test(s.target || 'QEMU');
    $('pbTarget').textContent = PB.emu ? 'QNX 8.0 under QEMU' : (s.target || 'QNX on hardware');
    $('pbClock').textContent = PB.emu ? 'Wall clock times are emulated.' : 'Wall clock times are real, measured on the target.';
    prepTest(run, s);
    $('testName').textContent = run.test || s.title;
    $('testExpect').textContent = run.expect || s.description || '';
    buildChecks();
    if (T.faultPb != null) {
      $('testWatch').textContent = 'Watch the line at ' + fmtClock(T.faultPb) + ', when the ' + (T.tripT == null && T.lines.some((x) => x.o.type === 'INRUSH_BLOCK') ? 'transformer comes on' : 'fault comes') + '.';
      const mk = document.createElement('span'); mk.className = 'pb-mark'; mk.style.left = (100 * T.faultPb / s.duration_ms).toFixed(2) + '%'; $('pbFill').parentElement.appendChild(mk);
    }
    $('pbTime').textContent = '0:00 / ' + fmtClock(s.duration_ms);
    if (q.has('play')) startPlay();
    return true;
  }
  function buildPicker(runs) {
    const ol = $('pbList');
    ol.replaceChildren(...runs.map((r) => {
      const li = document.createElement('li');
      const a = document.createElement('a');
      a.href = '?playback&s=' + encodeURIComponent(r.id) + '&ready=1';
      const h = document.createElement('b'); h.textContent = r.test || r.title;
      const p = document.createElement('span'); p.textContent = r.expect || r.description;
      const m = document.createElement('i'); m.textContent = fmtClock(r.duration_ms) + ', recorded ' + new Date(r.recorded_at).toLocaleDateString('en-GB', { day: 'numeric', month: 'short', timeZone: 'UTC' }) + ' on ' + r.target;
      a.append(h, p, m); li.appendChild(a); return li;
    }));
  }
  function openPicker(o) { $('pbPicker').hidden = !o; }
  $('pbRuns').addEventListener('click', () => openPicker(true));
  $('pbClose').addEventListener('click', () => openPicker(false));
  $('pbAgain').addEventListener('click', () => location.reload());

  /* ------------------------------------------------ in the browser (sim) */
  // ?sim: the grid model and relay core (src/core, the C files QNX runs) compiled to WebAssembly
  // (web/sim/gt_sim.c) and stepped here in real time, 4000 samples a second. The console is the
  // same; only its source changes. Records are cut from the sample ring like the relay's own.
  const SIM = { on: false, x: null, mem: null, seq: 0, last: 0, recs: [], data: {}, armed: true, pend: null, onLine: null, trips: 0, bfTrips: 0, lastTrip: null, held: false };
  const EV_NAMES = ['PICKUP', 'DROPOUT', 'TRIP', 'INRUSH_BLOCK', 'BREAKER_OPEN', 'BREAKER_CLOSED', 'FAULT_CLEARED', 'BF_TRIP', 'RECLOSE', 'RECLAIM_OK', 'LOCKOUT', 'RESET', 'SV_INVALID', 'SV_VALID'];
  const EL_NAMES = ['', '50', '51', '50BF', '79'];
  const FT_NAMES = ['NONE', '3PH', 'AG', 'BG', 'CG', 'AB', 'BC', 'CA'];
  const AR_NAMES = ['READY', 'DEAD', 'RECLAIM', 'LOCKOUT'];
  const CURVES = ['SI', 'VI', 'EI', 'LTI'];
  async function simStart() {
    const bytes = await (await fetch('sim/gt_sim.wasm')).arrayBuffer();
    const mod = await WebAssembly.compile(bytes);
    const imp = {};
    for (const i of WebAssembly.Module.imports(mod)) { (imp[i.module] = imp[i.module] || {})[i.name] = () => 52; }   // no files here: WASI calls answer "not supported"
    const inst = await WebAssembly.instantiate(mod, imp);
    const x = inst.exports;
    if (x.sim_init(1) !== 0) throw new Error('init');
    SIM.x = x;
    x.sim_run(4000);                     // one second of load before the page shows anything
    x.sim_ev_clear();
    SIM.last = performance.now();
    setInterval(simTick, 20);
  }
  const bits3 = (v) => [v & 1, (v >> 1) & 1, (v >> 2) & 1];
  function simTick() {
    const x = SIM.x, now = performance.now();
    const n = Math.min(800, Math.round((now - SIM.last) * 4));
    if (n <= 0) return;
    SIM.last += n / 4;
    x.sim_run(n);
    const cnt = x.sim_ev_count();
    if (cnt) {
      const v = new DataView(x.memory.buffer, x.sim_ev_ptr(), cnt * 32);
      for (let k = 0; k < cnt; k++) {
        const o = k * 32, t = v.getFloat64(o, true), tf = v.getFloat64(o + 8, true);
        const type = EV_NAMES[v.getInt32(o + 16, true)] || 'EVENT', el = EL_NAMES[v.getInt32(o + 20, true)] || '', ph = v.getInt32(o + 24, true), val = v.getFloat32(o + 28, true);
        const e = { seq: ++SIM.seq, t_ns: t, type, element: el, phase: ph >= 0 && ph < 3 ? PH[ph] : null, i_a: Math.round(val * 10) / 10 };
        if (type === 'TRIP' || type === 'BF_TRIP') {
          const f = tf >= 0 && tf <= t ? tf : -1;
          e.t_fault_ns = f;
          if (f >= 0) { e.operate_ms = Math.round((t - f) / 1e4) / 100; e.held_ms = 0; }
          if (type === 'TRIP') { SIM.trips++; SIM.lastTrip = { element: el, phase: e.phase, i_a: e.i_a, t_trip_ns: t, t_fault_ns: f, operate_ms: e.operate_ms != null ? e.operate_ms : null }; }
          else SIM.bfTrips++;
        }
        // a record starts at the first pickup or trip, and again after each reclose, like the relay's
        if (type === 'BREAKER_CLOSED') SIM.armed = true;
        else if (SIM.armed && !SIM.pend && (type === 'PICKUP' || type === 'TRIP')) { SIM.armed = false; SIM.pend = { at: x.sim_nsamp() - Math.round((x.sim_t() - t) / 250000) }; }
        simEmit(e);
      }
      x.sim_ev_clear();
    }
    if (SIM.pend && x.sim_nsamp() >= SIM.pend.at + 1600) simRecord();
  }
  function simEmit(e) { if (SIM.onLine) SIM.onLine({ data: JSON.stringify(e), src: '' }); }
  function simRecord() {
    const x = SIM.x, L = x.sim_ring_len(), end = x.sim_nsamp(), start = Math.max(0, SIM.pend.at - 320, end - L + 1);
    const I = new Float32Array(x.memory.buffer, x.sim_ring_i(), L * 3), D = new Uint8Array(x.memory.buffer, x.sim_ring_d(), L);
    const d = { t_us: [], ia: [], ib: [], ic: [], trip: [], close: [], brk: [], bf: [] };
    for (let k = start; k <= Math.min(end - 1, SIM.pend.at + 1600); k++) {
      const s = k % L;
      d.t_us.push((k - start) * 250);
      d.ia.push(Math.round(I[s * 3] * 10) / 10); d.ib.push(Math.round(I[s * 3 + 1] * 10) / 10); d.ic.push(Math.round(I[s * 3 + 2] * 10) / 10);
      d.trip.push(D[s] & 1); d.close.push((D[s] >> 1) & 1); d.brk.push((D[s] >> 2) & 1); d.bf.push((D[s] >> 3) & 1);
    }
    const name = 'browser-run-' + (SIM.recs.length + 1);
    SIM.data[name] = Object.assign({ name, station: 'GRIDTRIP', device: 'GTRELAY01 (browser)', f0: 50, fs: 4000, rows: d.t_us.length, trigger_us: (SIM.pend.at - start) * 250, analog: ['IA', 'IB', 'IC'], digital: ['TRIP', 'CLOSE', 'BRK_CLOSED', 'BF_TRIP'] }, d);
    SIM.recs.unshift({ name, bytes: 0 });
    SIM.pend = null;
    simEmit({ seq: ++SIM.seq, t_ns: x.sim_t(), type: 'RECORD', name });
  }
  function simState() {
    const x = SIM.x, t = x.sim_t(), b = x.sim_status();
    const set = { en50: 1, pickup50_a: x.sim_set(0), delay50_ns: x.sim_set(11), en51: 1, pickup51_a: x.sim_set(1), curve: CURVES[x.sim_set(3)] || 'SI', tms: x.sim_set(2), en_inrush: 1, h2_ratio: x.sim_set(4), inrush_blocks_50: 0, en50bf: 1, bf_current_a: x.sim_set(5), bf_time_ns: x.sim_set(6), en79: 1, shots: x.sim_set(7), dead_ns: [x.sim_set(8), x.sim_set(9)], reclaim_ns: x.sim_set(10), reset51_ns: x.sim_set(12) };
    const ar = AR_NAMES[(b >> 12) & 3];
    const pr = new Float32Array(x.memory.buffer, x.sim_plant_rms(), 3);
    const fa = x.sim_fault_active(), ft = FT_NAMES[x.sim_fault_type()] || 'NONE';
    const rnd = (v) => Math.round(v * 10) / 10;
    return {
      relay: { t_ns: t, picked50: bits3(b), picked51: bits3(b >> 3), blocked: bits3(b >> 6), trip: (b >> 9) & 1, close: (b >> 10) & 1, bf_trip: (b >> 11) & 1, ar_state: ar, shot: (b >> 14) & 15, lockout: ar === 'LOCKOUT' ? 1 : 0, i_rms: [0, 1, 2].map((p) => rnd(x.sim_relay_rms(p))), settings: set, trips: SIM.trips, bf_trips: SIM.bfTrips, last_trip: SIM.lastTrip },
      plant: { t_ns: t, own_closed: x.sim_own(), up_closed: x.sim_up(), jammed: x.sim_jammed(), fault_active: fa, fault_t_ns: fa ? x.sim_fault_t() : -1, fault: fa && ft !== 'NONE' ? { type: ft, location: x.sim_fault_loc(), permanent: x.sim_fault_perm() } : null, i_rms: [rnd(pr[0]), rnd(pr[1]), rnd(pr[2])], load_mva: x.sim_load_mva(), q2: null },
      breaker: { own_closed: x.sim_own(), up_closed: x.sim_up(), jammed: x.sim_jammed(), state_known: 1 },
      relay2: null, breaker2: null, relay_b: null,
      parts: { relay: { up: true, message: '' }, plant: { up: true, message: '' }, breaker: { up: true, message: '' }, events: { up: true, message: '' } },
    };
  }
  const SIM_NO = 'In the browser the relay runs with its default settings. Change settings on GridTrip running on QNX.';
  function simApi(p, body) {
    if (!SIM.x) return { ok: false, message: 'The relay is still loading.' };
    if (!body) {
      if (p === '/api/state') return { ok: true, data: simState() };
      if (p === '/api/records') return { ok: true, data: { records: SIM.recs.slice(0, 30) } };
      if (p.startsWith('/api/records/')) { const n = decodeURIComponent(p.slice(13)); return SIM.data[n] ? { ok: true, data: SIM.data[n] } : { ok: false, message: 'That record is not here.' }; }
      return { ok: false, message: SIM_NO };
    }
    const x = SIM.x, c = String(body.cmd || '').trim().split(/\s+/);
    if (p === '/api/plant') {
      if (c[0] === 'fault' && c.length === 6) {
        const ti = FT_NAMES.indexOf(c[1]), loc = +c[2], rf = +c[3], deg = +c[4];
        if (ti < 1 || !(loc >= 0 && loc <= 1) || !(rf >= 0 && rf <= 1000) || !isFinite(deg)) return { ok: false, message: 'That fault is not one the plant model takes.' };
        x.sim_fault(ti, loc, rf, deg, c[5] === 'perm' ? 1 : 0); return { ok: true, data: {} };
      }
      if (c[0] === 'clear') { x.sim_clear(); return { ok: true, data: {} }; }
      if (c[0] === 'inrush' && c.length === 4) { x.sim_inrush(+c[1], +c[2], +c[3]); return { ok: true, data: {} }; }
      if (c[0] === 'load' && c.length === 2 && +c[1] >= 0 && +c[1] <= 30) { x.sim_load(+c[1]); return { ok: true, data: {} }; }
      if (c[0] === 'jam' && c.length === 2) { x.sim_jam(c[1] === '1' ? 1 : 0); return { ok: true, data: {} }; }
    }
    if (p === '/api/breaker') {
      if (c[0] === 'close_own') { x.sim_close_own(); return { ok: true, data: {} }; }
      if (c[0] === 'close_upstream') { x.sim_close_up(); return { ok: true, data: {} }; }
    }
    if (p === '/api/relay' && c[0] === 'reset_lockout') { x.sim_reset_lockout(); simEmit({ seq: ++SIM.seq, t_ns: x.sim_t(), type: 'OPERATOR', text: 'Lockout and breaker failure trip reset by the operator.' }); return { ok: true, data: {} }; }
    return { ok: false, message: SIM_NO };
  }

  /* -------------------------------------------------- tests (playback) */
  // Each recorded run is a test: a plain name, what should happen, and a checklist
  // (web/sessions/index.json). The items are judged from the run's own recorded
  // events and states as the playback reaches them: the measured value comes from
  // the data and so does PASS or FAIL.
  const T = { run: null, lines: [], states: [], faultT: null, tripT: null, faultPb: null, items: [], ended: false };
  const devOf = (src) => src === '2' ? '2' : '1';
  function prepTest(run, s) {
    T.run = run;
    const t0 = PB.t0ns;
    T.lines = s.events.map((e) => { let o = null; try { o = JSON.parse(e.line); } catch (x) { o = null; } return o ? { t: e.t, o, dev: devOf(e.src || o.src || '') } : null; })
      .filter((x) => x && (t0 == null || Number(x.o.t_ns) >= t0));
    // relay A and relay B of a standby pair report the same protection event, and a reconnect can send it twice: keep one
    const seen = new Set();
    T.lines = T.lines.filter((x) => { const k = [x.dev, x.o.type, x.o.t_ns, x.o.element, x.o.phase, x.o.text || ''].join('|'); if (seen.has(k)) return false; seen.add(k); return true; });
    T.states = s.states;
    // the fault start: what the relay reports with its first trip, else the plant's inception, else the first sign
    const tr = T.lines.find((x) => (x.o.type === 'TRIP' || x.o.type === 'BF_TRIP') && num(x.o.t_fault_ns) != null && num(x.o.t_fault_ns) >= 0);
    let ft = tr ? num(tr.o.t_fault_ns) : null;
    if (ft == null) for (const st of T.states) { const v = st.d.plant ? num(st.d.plant.fault_t_ns) : null; if (v != null && v >= 0) { ft = v; break; } }
    if (ft == null) { const f = T.lines.find((x) => x.o.type === 'INRUSH_BLOCK' || x.o.type === 'PICKUP'); if (f) ft = num(f.o.t_ns); }
    T.faultT = ft;
    const firstTrip = T.lines.find((x) => x.o.type === 'TRIP');
    T.tripT = firstTrip ? num(firstTrip.o.t_ns) : null;
    // when the fault started on the playback clock: event lines arrive in real time, so the first trip (or the first sign) places it
    const anchor = firstTrip || T.lines.find((x) => x.o.type === 'INRUSH_BLOCK' || x.o.type === 'PICKUP');
    T.faultPb = ft != null && anchor ? Math.max(0, anchor.t - (num(anchor.o.t_ns) - ft) / 1e6) : null;
    T.items = (run.checks || []).map((c) => ({ c, st: 'pending', val: '' }));
  }
  // playback time (ms) of a model time, and back, on the relay's clock (the events' clock) in the recorded states
  const clkOf = (d) => {
    if (d.plant && num(d.plant.t_ns) != null) return num(d.plant.t_ns);   // the line's own time
    const sb = d.relay && d.relay.redundancy && d.relay.redundancy.role === 'standby' && d.relay_b && num(d.relay_b.t_ns) != null;
    for (const n of sb ? [d.relay_b] : [d.relay, d.relay_b, d.relay2]) if (n && num(n.t_ns) != null) return num(n.t_ns);
    return null;
  };
  function modelOfPb(pb) {
    if (T.faultT != null && T.faultPb != null) return T.faultT + (pb - T.faultPb) * 1e6;   // the plant runs in real time
    const a = T.states; if (!a.length) return null;
    let k = 0; while (k + 1 < a.length && a[k + 1].t <= pb) k++;
    const p0 = a[k], p1 = a[Math.min(k + 1, a.length - 1)];
    const m0 = clkOf(p0.d), m1 = clkOf(p1.d);
    if (m0 == null) return null;
    if (m1 == null || p1.t === p0.t) return m0 + (pb - p0.t) * 1e6;
    return m0 + (m1 - m0) * Math.min(1.5, (pb - p0.t) / (p1.t - p0.t));
  }
  function pbOfModel(m) {
    const a = T.states;
    for (let k = 0; k < a.length; k++) { const v = clkOf(a[k].d); if (v != null && v >= m) return Math.max(0, a[k].t - (v - m) / 1e6); }
    return null;
  }
  const relOf = (ns) => T.faultT != null ? (ns - T.faultT) / 1e6 : null;
  const msTxt = (ms) => ms == null ? '' : Math.abs(ms) < 1000 ? (Math.abs(ms) < 100 ? +ms.toFixed(2) : Math.round(ms)) + ' ms' : (ms / 1000).toFixed(2) + ' s';
  // every refusal, or every refusal but one kind (forged frames are every refusal except replays)
  function refusedSum(d, except) { let n = 0; for (const b of [d.breaker, d.breaker2]) if (b && b.auth && b.auth.refused) for (const k of Object.keys(b.auth.refused)) if (k !== except) n += num(b.auth.refused[k]) || 0; return n; }

  // judge one item at playback time pb; returns [state, measured]
  function judge(c, pb, final) {
    const r = c.rule || {};
    const L = T.lines.filter((x) => x.t <= pb);
    const SS = T.states.filter((x) => x.t <= pb);
    const match = (x, type) => x.o.type === type && (!r.dev || x.dev === r.dev) && (!r.el || String(x.o.element) === r.el);
    const pend = (why) => [final ? 'fail' : 'pending', final ? why : ''];
    switch (r.k) {
      case 'trip': {
        const x = L.find((y) => match(y, 'TRIP'));
        if (!x) return pend('no trip');
        const op = num(x.o.operate_ms) != null ? num(x.o.operate_ms) : relOf(num(x.o.t_ns));
        if (r.curve_tol) {
          const st = (SS[SS.length - 1] || T.states[0]).d;
          const node = st.relay || st.relay_b || {};
          const set = node.settings || {};
          const p = num(set.pickup51_a), tms = num(set.tms), i = num(x.o.i_a);
          if (p && tms && i) {
            const tc = iecTime(set.curve, tms, i / p) * 1000;
            const dev = Math.abs(op - tc) / tc;
            return [dev <= r.curve_tol ? 'pass' : 'fail', msTxt(op) + ', curve ' + msTxt(tc)];
          }
          return ['pass', msTxt(op)];
        }
        if (r.max_ms != null) return [op != null && op <= r.max_ms ? 'pass' : 'fail', msTxt(op)];
        return ['pass', msTxt(op)];
      }
      case 'curve51': {
        // every timed (51) trip of the relay against its own IEC curve; the timed value is
        // operate minus any time the relay held its measurement (reported as held_ms)
        const xs = L.filter((y) => y.o.type === 'TRIP' && String(y.o.element) === '51' && (!r.dev || y.dev === r.dev));
        if (!xs.length) return pend('no timed trip');
        const parts = [], bad = [];
        let worst = 0;
        for (const x of xs) {
          const st = (T.states.filter((q) => q.t <= x.t).pop() || T.states[0]).d;
          const node = (r.dev === '2' ? st.relay2 : (st.relay || st.relay_b)) || {};
          const set = node.settings || {};
          const p = num(set.pickup51_a), tms = num(set.tms), i = num(x.o.i_a), op = num(x.o.operate_ms), held = num(x.o.held_ms) || 0;
          if (!p || !tms || !i || op == null) { parts.push('no settings'); continue; }
          const timed = op - held, tc = iecTime(set.curve, tms, i / p) * 1000, dv = (timed - tc) / tc;
          parts.push(msTxt(timed) + (held ? ' (' + msTxt(op) + ' less ' + msTxt(held) + ' held)' : '') + ' vs ' + msTxt(tc));
          worst = Math.max(worst, Math.abs(dv));
          if (Math.abs(dv) > r.tol) bad.push(Math.round(Math.abs(dv) * 100) + ' % ' + (dv > 0 ? 'slower' : 'faster') + ' than the curve');
        }
        const txt = xs.length > 1 ? xs.length + ' trips, each within ' + Math.max(1, Math.ceil(worst * 100)) + ' % of the curve' : parts.join('; ');
        if (bad.length) return ['fail', txt + '. ' + bad.join(', ')];
        return ['pass', txt];
      }
      case 'no_trip': {
        const x = L.find((y) => match(y, 'TRIP'));
        if (x) return ['fail', 'tripped at ' + msTxt(relOf(num(x.o.t_ns)))];
        return final ? ['pass', 'none'] : ['pending', ''];
      }
      case 'no_open': {
        const x = L.find((y) => y.dev === '1' && y.o.type === 'BREAKER_OPEN');
        if (x) return ['fail', 'opened'];
        return final ? ['pass', 'stayed closed'] : ['pending', ''];
      }
      case 'cleared': {
        const x = L.find((y) => y.dev === '1' && y.o.type === 'FAULT_CLEARED');
        if (!x) return pend('not cleared');
        const ms = relOf(num(x.o.t_ns));
        return [r.max_ms == null || ms <= r.max_ms ? 'pass' : 'fail', msTxt(ms)];
      }
      case 'event': {
        const x = L.find((y) => match(y, r.type));
        if (!x) return pend('did not happen');
        const ms = relOf(num(x.o.t_ns));
        if (r.max_ms != null) return [ms != null && ms <= r.max_ms ? 'pass' : 'fail', msTxt(ms)];
        return ['pass', ms != null ? 'at ' + msTxt(ms) : 'yes'];
      }
      case 'count': {
        const n = L.filter((y) => match(y, r.type)).length;
        if (n >= r.min) return ['pass', String(n)];
        return final ? ['fail', String(n)] : ['pending', n ? String(n) + ' so far' : ''];
      }
      case 'restore_after_clear': {
        const x = L.find((y) => y.dev === '1' && y.o.type === 'FAULT_CLEARED');
        const y = x && L.find((z) => z.dev === '1' && z.o.type === 'BREAKER_CLOSED' && num(z.o.t_ns) > num(x.o.t_ns));
        if (!y) return pend('power did not come back');
        const ms = (num(y.o.t_ns) - num(x.o.t_ns)) / 1e6;
        return [ms <= r.max_ms ? 'pass' : 'fail', msTxt(ms)];
      }
      case 'restored': {
        const ev = L.find((y) => y.o.type === 'LOCKOUT' || y.o.type === 'BF_TRIP' || (y.dev === '1' && y.o.type === 'BREAKER_OPEN'));
        if (!ev) return pend('did not happen');
        const ok = SS.find((x) => x.t > ev.t && (() => {
          const d = x.d, P = d.plant || {}, R = (d.relay && d.relay.redundancy && d.relay.redundancy.role === 'standby' && d.relay_b) ? d.relay_b : d.relay;
          const q2ok = !P.q2 || num(P.q2.closed);
          return R && num(P.own_closed) && num(P.up_closed) && q2ok && !num(P.fault_active) && R.ar_state === 'READY' && !R.trip && !R.bf_trip;
        })());
        if (!ok) return pend('not restored');
        return ['pass', 'at ' + fmtClock(ok.t)];
      }
      case 'margin': {
        const a = L.find((y) => y.dev === '2' && y.o.type === 'TRIP'), b = L.find((y) => y.dev === '1' && y.o.type === 'TRIP');
        if (!a || !b) return pend('no backup trip');
        const ms = (num(b.o.operate_ms) != null && num(a.o.operate_ms) != null) ? num(b.o.operate_ms) - num(a.o.operate_ms) : (num(b.o.t_ns) - num(a.o.t_ns)) / 1e6;
        return [ms >= r.min_ms ? 'pass' : 'fail', msTxt(ms)];
      }
      case 'q2_only': {
        if (L.find((y) => y.dev === '1' && y.o.type === 'BREAKER_OPEN')) return ['fail', 'Q1 opened'];
        const q = L.find((y) => y.dev === '2' && y.o.type === 'BREAKER_OPEN');
        if (!q) return pend('Q2 did not open');
        return final ? ['pass', 'Q2 open at ' + msTxt(relOf(num(q.o.t_ns)))] : ['pending', 'Q2 open at ' + msTxt(relOf(num(q.o.t_ns)))];
      }
      case 'tap_power': {
        const x = SS.filter((s) => s.d.plant && s.d.plant.q2 && !num(s.d.plant.q2.closed) && num(s.d.plant.own_closed));
        if (!x.length) return pend('not seen');
        const a = Math.max(...x.map((s) => Math.max(...(s.d.plant.q2.tap_i_rms || [0]).map((v) => num(v) || 0))));
        return [a >= (r.min_a || 1) ? 'pass' : 'fail', fmtA(a) + ' A'];
      }
      case 'relay_a_stopped': {
        // gt-keep restarts relay A within milliseconds, faster than the panel polls, so the kill is judged on
        // gt-failover's own answer (SIGKILL delivered) and on relay A's clock starting again as the standby
        const step = (PB.s.steps || []).find((s) => s.t <= pb && /"signal":"KILL"/.test(s.answer || ''));
        if (!step) return pend('relay A was not killed');
        const k = /"kill_rc":(-?\d+)/.exec(step.answer);
        if (!k || +k[1] !== 0) return ['fail', 'the kill failed'];
        const d = /-d (\d+)/.exec(step.cmd || '');
        const back = SS.some((s, i) => i > 0 && s.d.relay && SS[i - 1].d.relay && num(s.d.relay.t_ns) < num(SS[i - 1].d.relay.t_ns));
        return ['pass', 'SIGKILL' + (d ? ' at ' + d[1] + ' ms' : '') + (back ? ', back as standby' : '')];
      }
      case 'b_active': {
        // gt-failover watches relay B's node and reports B's first GOOSE as the active relay; the panel's own poll confirms it later
        const step = (PB.s.steps || []).find((s) => /kill_to_goose_us/.test(s.answer || ''));
        const sd = step && /-d (\d+)/.exec(step.cmd || '');
        const x = SS.find((s) => s.d.relay_b && s.d.relay_b.redundancy && s.d.relay_b.redundancy.role === 'active') || (step && pb >= step.t + (sd ? +sd[1] : 0) ? step : null);
        if (!x) return pend('no takeover');
        const k = step && /"kill_to_goose_us":([\d.]+)/.exec(step.answer);
        return ['pass', k ? 'in ' + (+k[1] < 1000 ? Math.round(+k[1]) + ' µs' : msTxt(+k[1] / 1000)) : 'yes'];
      }
      case 'refused': {
        if (!SS.length) return ['pending', ''];
        const d0 = T.states[0].d, d1 = SS[SS.length - 1].d;
        const n = r.kind ? ((d1.breaker && d1.breaker.auth && num(d1.breaker.auth.refused[r.kind])) || 0) - ((d0.breaker && d0.breaker.auth && num(d0.breaker.auth.refused[r.kind])) || 0)
          : refusedSum(d1, r.except) - refusedSum(d0, r.except);
        if (n >= r.min) return ['pass', n + ' refused'];
        return final ? ['fail', n + ' refused'] : ['pending', n ? n + ' so far' : ''];
      }
      default: return ['pending', ''];
    }
  }

  function buildChecks() {
    $('checkList').replaceChildren(...T.items.map((it, k) => {
      const li = document.createElement('li'); li.className = 'chk'; li.id = 'chk' + k;
      const i = document.createElement('i');
      const b = document.createElement('b'); b.textContent = it.c.label;
      const sm = document.createElement('small'); sm.textContent = 'Requirement: ' + it.c.req;
      const em = document.createElement('em'); em.textContent = 'Waiting';
      li.append(i, b, em, sm); return li;
    }));
  }
  function tickChecks(pb, final) {
    T.items.forEach((it, k) => {
      if (it.st !== 'pending' && !final) return;
      const [st, val] = judge(it.c, pb, final);
      if (st === it.st && val === it.val) return;
      const was = it.st;
      it.st = st; it.val = val;
      const li = $('chk' + k);
      li.classList.toggle('pass', st === 'pass'); li.classList.toggle('fail', st === 'fail');
      if (st !== 'pending' && was === 'pending') { li.classList.remove('just'); void li.offsetWidth; li.classList.add('just'); }
      const em = li.querySelector('em');
      em.replaceChildren(document.createTextNode(st === 'pass' ? 'Pass' : st === 'fail' ? 'Fail' : 'Waiting'));
      if (val) { const sp = document.createElement('span'); sp.textContent = val; em.appendChild(sp); }
    });
  }
  function finishTest() {
    tickChecks(PB.s.duration_ms + 1, true);
    const n = T.items.length, ok = T.items.filter((x) => x.st === 'pass').length;
    const v = $('verdict');
    v.hidden = false;
    v.className = 'verdict ' + (ok === n ? 'pass' : 'fail');
    $('verdictTxt').textContent = ok === n ? 'PASS. All ' + n + ' checks passed.' : 'FAIL. ' + ok + ' of ' + n + ' checks passed.';
    $('lnkSession').href = 'sessions/' + T.run.file;
    if (T.run.evidence_url) { $('lnkEvidence').href = T.run.evidence_url; $('lnkEvidence').hidden = false; } else $('lnkEvidence').hidden = true;
    $('testWatch').textContent = '';
    PB.verdict = true;
    $('happened').hidden = false;
  }
  // the one big number: ms since the fault, frozen at the trip
  function tickClock(pb) {
    const c = $('fclock');
    if (T.faultT == null || T.faultPb == null || pb < T.faultPb) { c.hidden = true; return; }
    c.hidden = false;
    const tripSeen = T.tripT != null && T.lines.some((x) => x.o.type === 'TRIP' && x.t <= pb);
    if (tripSeen) {
      const op = relOf(T.tripT);
      c.classList.add('frozen');
      $('fclockV').textContent = op < 100 ? +op.toFixed(2) : Math.round(op);
      $('fclockL').textContent = 'ms from the fault to the trip';
      return;
    }
    const m = modelOfPb(pb);
    const ms = m != null ? Math.max(0, (m - T.faultT) / 1e6) : 0;
    if (T.tripT == null && ms > 1500) { c.classList.add('frozen', 'held'); $('fclockV').textContent = 'No trip'; $('fclockL').textContent = T.lines.some((x) => x.o.type === 'INRUSH_BLOCK') ? 'held back on purpose: inrush, not a fault' : ''; return; }
    c.classList.remove('frozen', 'held');
    $('fclockV').textContent = Math.round(ms);
    $('fclockL').textContent = T.lines.some((x) => x.o.type === 'INRUSH_BLOCK') && T.tripT == null ? 'ms since the transformer came on' : 'ms since the fault';
  }
  function startPlay() {
    if (!PB.s || PB.started) return;
    PB.started = true;
    PB.start = Date.now();
    $('playBtn').hidden = true;
    $('intro').hidden = true;
    lastInput = Date.now();
    setInterval(pbTick, 30);
  }
  $('playBtn').addEventListener('click', startPlay);
  $('playAgain').addEventListener('click', () => { location.href = '?playback&s=' + encodeURIComponent(T.run.id) + '&play=1'; });
  $('introStart').addEventListener('click', () => {
    const rec = PB.index && PB.index.recommended;
    if (rec && (!T.run || T.run.id !== rec)) { location.href = '?playback&s=' + encodeURIComponent(rec) + '&play=1'; return; }
    startPlay();
  });
  $('introPick').addEventListener('click', () => { $('intro').hidden = true; openPicker(true); });
  $('otherTests').addEventListener('click', () => openPicker(true));
  $('stripToggle').addEventListener('click', () => {
    const st = $('strip'); const open = st.classList.toggle('collapsed') === false;
    $('stripToggle').textContent = open ? 'Hide relay details' : 'Relay details';
  });
  document.querySelectorAll('#hapTabs button').forEach((b) => b.addEventListener('click', () => {
    document.querySelectorAll('#hapTabs button').forEach((x) => x.classList.toggle('on', x === b));
    document.querySelectorAll('#hapBody .pane').forEach((p) => p.classList.toggle('on', p.classList.contains(b.dataset.pane)));
    requestAnimationFrame(() => { drawWave(); drawCurve(); });
  }));

  /* ------------------------------------------------------------ start */
  if ('ResizeObserver' in window) {
    new ResizeObserver(() => drawWave()).observe($('wave').parentElement);
    new ResizeObserver(() => drawCurve()).observe($('curve').parentElement);
  } else window.addEventListener('resize', () => { drawWave(); drawCurve(); });
  if (document.fonts && document.fonts.ready) document.fonts.ready.then(() => { drawWave(); drawCurve(); });
  renderEvents();
  chooseSource().then((pb) => {
    if (pb && !PB.s) return;   // playback with no run chosen yet: the picker is open
    poll();
    setTimeout(() => { if (!evStarted) { evStarted = true; connectEvents(); } }, 3000);
    pollRecords();
    setInterval(pollRecords, 2500);
  });
  setInterval(curveTick, 250);
  setInterval(() => { if (events.length) renderEvents(); }, 1000);
})();
