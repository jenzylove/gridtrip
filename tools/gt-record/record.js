#!/usr/bin/env node
/*
 * gt-record: records a scripted run of a live GridTrip system, exactly as the
 * front panel receives it, so the panel can play it back where QNX cannot run.
 *
 *   node tools/gt-record/record.js [--api http://localhost:8091] [--out web/sessions] [scenario ...]
 *
 * For each scenario it brings the plant and relay to a known state (not
 * recorded), then records from a clean start:
 *   - GET /api/state every 100 ms (the panel's poll rate)
 *   - every line of the /api/events stream
 *   - /api/records every 2.5 s, and each COMTRADE record the panel would load
 *   - the scripted operator commands with the system's answers
 * all with their offset in ms from the start of the session. Nothing is made
 * up: when a session file would exceed the size limit, state snapshots that
 * carry nothing new for the panel are dropped, never interpolated.
 *
 * No dependencies beyond Node.js.
 */
'use strict';
const http = require('http');
const fs = require('fs');
const path = require('path');
const { execSync } = require('child_process');

const args = process.argv.slice(2);
const opt = (k, d) => { const i = args.indexOf(k); if (i < 0) return d; const v = args[i + 1]; args.splice(i, 2); return v; };
const API = new URL(opt('--api', 'http://localhost:8091'));
const OUT = opt('--out', path.join(__dirname, '..', '..', 'web', 'sessions'));
const MAX_BYTES = 2 * 1024 * 1024;
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

function req(method, p, body) {
  return new Promise((resolve) => {
    const data = body ? JSON.stringify(body) : null;
    const r = http.request({ host: API.hostname, port: API.port, path: p, method, timeout: 5000,
      headers: data ? { 'Content-Type': 'application/json', 'Content-Length': Buffer.byteLength(data) } : {} }, (res) => {
      let s = '';
      res.setEncoding('utf8');
      res.on('data', (c) => { s += c; });
      res.on('end', () => { let j = null; try { j = JSON.parse(s); } catch (e) { /* not JSON */ } resolve({ status: res.statusCode, json: j }); });
    });
    r.on('timeout', () => r.destroy());
    r.on('error', () => resolve({ status: 0, json: null }));
    if (data) r.write(data);
    r.end();
  });
}
const get = (p) => req('GET', p);
const cmd = (part, c) => req('POST', '/api/' + part, { cmd: c });

/* Scenarios. at: ms from the start of the recording. until: optional state predicate that ends the wait early. */
const SCENARIOS = {
  'temp-3ph-2km': {
    title: 'Temporary three phase fault at 2 km',
    description: 'A bolted three phase fault near the bus. 50 trips at once, the arc goes out with the line dead, the relay tries power again after 0.5 s and it holds.',
    steps: [{ at: 3000, part: 'plant', cmd: 'fault 3PH 0.20 0.01 0 temp', say: 'Applied a temporary three phase fault at 2.0 km.' }],
    duration: 19000,
  },
  'perm-bc-6km': {
    title: 'Permanent phase B to C fault at 6 km, lockout',
    description: 'A fault that does not go away. 51 times out on the curve, the relay tries power twice, finds the fault still there and locks out. The operator clears the fault, resets the lockout and closes the breaker.',
    steps: [
      { at: 3000, part: 'plant', cmd: 'fault BC 0.60 0.01 0 perm', say: 'Applied a permanent phase B to C fault at 6.0 km.' },
      { at: 16000, part: 'plant', cmd: 'clear', say: 'Operator cleared the fault from the line.' },
      { at: 17500, part: 'relay', cmd: 'reset_lockout', say: 'Operator reset the lockout.' },
      { at: 19000, part: 'breaker', cmd: 'close_own', say: 'Operator closed the feeder breaker Q1.' },
    ],
    duration: 24000,
  },
  'jammed-breaker': {
    title: 'Jammed breaker, 50BF trips upstream',
    description: 'The feeder breaker is jammed before a phase A to ground fault. The relay trips, the breaker does not open, and 50BF opens the upstream breaker. The operator frees the breaker, resets and closes Q0.',
    steps: [
      { at: 2000, part: 'plant', cmd: 'jam 1', say: 'Jammed the feeder breaker Q1.' },
      { at: 4000, part: 'plant', cmd: 'fault AG 0.10 0.01 0 temp', say: 'Applied a temporary phase A to ground fault at 1.0 km.' },
      { at: 10000, part: 'plant', cmd: 'jam 0', say: 'Operator freed the feeder breaker.' },
      { at: 11000, part: 'relay', cmd: 'reset_lockout', say: 'Operator reset the lockout.' },
      { at: 12500, part: 'breaker', cmd: 'close_upstream', say: 'Operator closed the upstream breaker Q0.' },
      { at: 14500, part: 'breaker', cmd: 'close_own', say: 'Operator closed the feeder breaker Q1.' },
    ],
    duration: 19000,
  },
  'inrush': {
    title: 'Transformer energised, inrush blocked',
    description: 'A transformer comes on and draws a large, lopsided magnetising current. The second harmonic tells the relay it is not a fault, so 51 is held back and nothing trips.',
    steps: [{ at: 3000, part: 'plant', cmd: 'inrush 3000 0.3 0.35', say: 'Energised a transformer on the feeder.' }],
    duration: 11000,
  },
  'timed-51-5km': {
    title: 'Three phase fault at 5 km, timed trip on the curve',
    description: 'A fault further out, below the 50 high set. 51 times it on the IEC standard inverse curve and trips in about 0.4 s; the measured time lands on the curve. The reclose holds.',
    steps: [{ at: 3000, part: 'plant', cmd: 'fault 3PH 0.50 0.01 0 temp', say: 'Applied a temporary three phase fault at 5.0 km.' }],
    duration: 19000,
  },
};

async function knownState() {
  for (const [p, c] of [['plant', 'clear'], ['plant', 'jam 0'], ['plant', 'load 5'], ['relay', 'reset_lockout'], ['breaker', 'close_upstream']]) { await cmd(p, c); await sleep(300); }
  await sleep(500);
  await cmd('breaker', 'close_own');
  for (let i = 0; i < 60; i++) {
    const s = (await get('/api/state')).json;
    if (s && s.relay && s.plant && s.relay.ar_state === 'READY' && s.plant.own_closed && s.plant.up_closed && !s.plant.fault_active && !s.relay.trip) return true;
    await sleep(500);
  }
  return false;
}

function openEvents(onLine) {
  let buf = '';
  const r = http.get({ host: API.hostname, port: API.port, path: '/api/events', headers: { Accept: 'text/event-stream' } }, (res) => {
    res.setEncoding('utf8');
    res.on('data', (c) => {
      buf += c;
      let k;
      while ((k = buf.indexOf('\n')) >= 0) {
        const line = buf.slice(0, k).replace(/\r$/, '');
        buf = buf.slice(k + 1);
        if (line.startsWith('data: ')) onLine(line.slice(6));
      }
    });
  });
  r.on('error', () => {});
  return () => r.destroy();
}

async function record(id) {
  const sc = SCENARIOS[id];
  if (!sc) throw new Error('no scenario ' + id);
  process.stdout.write(id + ': preparing ... ');
  if (!(await knownState())) console.log('(the system did not settle; recording anyway)');
  await sleep(2000);
  const t0 = Date.now();
  const now = () => Date.now() - t0;
  const S = { states: [], events: [], record_lists: [], records: {}, steps: [] };
  let stop = false;
  const want = new Set();
  const fetchRecord = async (name) => {
    if (!name || S.records[name] || want.has(name)) return;
    want.add(name);
    const r = await get('/api/records/' + encodeURIComponent(name));
    if (r.status === 200 && r.json) S.records[name] = { t: now(), data: r.json };
  };
  const closeEv = openEvents((line) => {
    S.events.push({ t: now(), line });
    try { const o = JSON.parse(line); if (o.type === 'RECORD' && o.name && now() > 1500) fetchRecord(o.name); } catch (e) { /* keep the raw line */ }
  });
  const statePoll = (async () => {
    while (!stop) {
      const t = now();
      const r = await get('/api/state');
      if (r.json) S.states.push({ t, d: r.json });
      const wait = 100 - (now() - t);
      if (wait > 0) await sleep(wait);
    }
  })();
  let first = true;
  const recPoll = (async () => {
    while (!stop) {
      const r = await get('/api/records');
      if (r.json && Array.isArray(r.json.records)) {
        const names = r.json.records.map((x) => x.name);
        const last = S.record_lists[S.record_lists.length - 1];
        if (!last || last.names.join() !== names.join()) S.record_lists.push({ t: now(), names, list: r.json.records.slice(0, 30) });
        if (first) { first = false; S.baseline = new Set(names); if (names[0]) await fetchRecord(names[0]); }
        else for (const n of names) if (!S.baseline.has(n)) await fetchRecord(n);
      }
      for (let i = 0; i < 25 && !stop; i++) await sleep(100);
    }
  })();
  for (const st of sc.steps) {
    const wait = st.at - now();
    if (wait > 0) await sleep(wait);
    const r = await cmd(st.part, st.cmd);
    S.steps.push({ t: now(), part: st.part, cmd: st.cmd, say: st.say, ok: r.status === 200, answer: r.json && r.json.message });
  }
  await sleep(Math.max(0, sc.duration - now()));
  // one last look for records written near the end
  const lr = await get('/api/records');
  if (lr.json && Array.isArray(lr.json.records)) for (const x of lr.json.records) if (!S.baseline || !S.baseline.has(x.name)) await fetchRecord(x.name);
  stop = true;
  closeEv();
  await statePoll; await recPoll;
  const duration = now();

  let commit = '';
  try { commit = execSync('git rev-parse --short HEAD', { cwd: __dirname }).toString().trim(); } catch (e) { /* not a repo */ }
  const session = {
    version: 1, id, title: sc.title, description: sc.description,
    recorded_at: new Date(t0).toISOString(), target: 'QNX 8.0 x86_64 QEMU', commit, duration_ms: duration,
    poll_ms: 100, steps: S.steps, states: S.states, events: S.events, record_lists: S.record_lists, records: S.records,
  };
  let json = JSON.stringify(session);
  // size limit: drop snapshots that change nothing the panel shows, oldest duplicates first, never invent one
  const sig = (d) => JSON.stringify([d.relay && [d.relay.ar_state, d.relay.trip, d.relay.bf_trip, d.relay.picked50, d.relay.picked51, d.relay.blocked, d.relay.shot, d.relay.trips],
    d.plant && [d.plant.own_closed, d.plant.up_closed, d.plant.fault_active, d.plant.jammed, d.plant.load_mva], d.parts]);
  let keepEvery = 2;
  while (Buffer.byteLength(json) > MAX_BYTES && keepEvery <= 10) {
    session.states = S.states.filter((s, i) => i % keepEvery === 0 || i === 0 || sig(s.d) !== sig(S.states[i - 1].d));
    session.decimated = 'state snapshots kept every ' + keepEvery * 100 + ' ms, and every one where the panel state changed';
    json = JSON.stringify(session);
    keepEvery++;
  }
  fs.mkdirSync(OUT, { recursive: true });
  fs.writeFileSync(path.join(OUT, id + '.json'), json);
  console.log('recorded ' + (duration / 1000).toFixed(1) + ' s, ' + session.states.length + ' states, ' + S.events.length + ' event lines, ' +
    Object.keys(S.records).length + ' records, ' + (Buffer.byteLength(json) / 1024).toFixed(0) + ' KB');
  return { id, title: sc.title, description: sc.description, recorded_at: session.recorded_at, target: session.target, commit,
    duration_ms: duration, file: id + '.json', bytes: Buffer.byteLength(json), steps: S.steps.map((s) => ({ t: s.t, part: s.part, cmd: s.cmd, say: s.say })) };
}

(async () => {
  const ids = args.length ? args : Object.keys(SCENARIOS);
  const ping = await get('/api/state');
  if (!ping.json) { console.error('No GridTrip panel API answers at ' + API.href + '.'); process.exit(1); }
  const idxPath = path.join(OUT, 'index.json');
  let index = { sessions: [] };
  try { index = JSON.parse(fs.readFileSync(idxPath, 'utf8')); } catch (e) { /* new index */ }
  for (const id of ids) {
    const meta = await record(id);
    index.sessions = index.sessions.filter((s) => s.id !== id);
    index.sessions.push(meta);
  }
  const order = Object.keys(SCENARIOS);
  index.sessions.sort((a, b) => order.indexOf(a.id) - order.indexOf(b.id));
  index.generated_at = new Date().toISOString();
  fs.writeFileSync(idxPath, JSON.stringify(index, null, 2));
  console.log('index: ' + idxPath);
  await cmd('plant', 'clear'); await cmd('plant', 'jam 0');
})().catch((e) => { console.error(e.message || e); process.exit(1); });
