#!/usr/bin/env node
/*
 * gt-record: records a scripted run of a live GridTrip system, exactly as the
 * front panel receives it, so the panel can play it back where QNX cannot run.
 *
 *   node tools/gt-record/record.js [--api http://localhost:8091] [--out web/sessions]
 *        [--ssh root@<target>] [--key ~/.ssh/id_ed25519]
 *        [--target 'QNX 8.0 x86_64 QEMU'] [--emulated yes|no] [scenario ...]
 *
 * --target labels where the run was recorded; --emulated no says its wall clock
 * times are real (hardware), so the panel does not mark them emulated.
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
 * --ssh adds what the panel API does not carry yet but the target does:
 * relay b's node (/dev/gridtrip/relay-b, standby pair) merged into each state
 * snapshot as "relay_b", and the event streams of R2 (/dev/gridtrip/events2)
 * and relay b (events-b), each line tagged with "src". Scenario steps can also
 * run a command on the target over ssh, or on this host (for example the GOOSE
 * attack tool); their output is kept with the step.
 *
 * No dependencies beyond Node.js.
 */
'use strict';
const http = require('http');
const fs = require('fs');
const path = require('path');
const { execSync, spawn } = require('child_process');

const args = process.argv.slice(2);
const opt = (k, d) => { const i = args.indexOf(k); if (i < 0) return d; const v = args[i + 1]; args.splice(i, 2); return v; };
const API = new URL(opt('--api', 'http://localhost:8091'));
const OUT = opt('--out', path.join(__dirname, '..', '..', 'web', 'sessions'));
const SSH = opt('--ssh', '');
const KEY = opt('--key', '');
const TARGET = opt('--target', 'QNX 8.0 x86_64 QEMU');
const EMULATED = opt('--emulated', 'yes') !== 'no';
const SIDE_EVENTS = opt('--side-events', 'yes') !== 'no';
const MAX_BYTES = 2 * 1024 * 1024;
const sshArgs = () => [...(KEY ? ['-i', KEY] : []), '-o', 'StrictHostKeyChecking=no', '-o', 'UserKnownHostsFile=/dev/null', '-o', 'LogLevel=ERROR', '-o', 'BatchMode=yes', SSH];
// one ssh shell kept open, so a step runs on the target at once (an ssh connection takes seconds to set up)
let tsh = null, tshBuf = '', tshWait = null, tshN = 0;
function targetShell() {
  if (tsh) return tsh;
  tsh = spawn('ssh', [...sshArgs(), 'sh']);
  tsh.stdout.on('data', (c) => { tshBuf += c; if (tshWait) tshWait(); });
  tsh.stderr.on('data', (c) => { tshBuf += c; });
  tsh.on('close', () => { tsh = null; });
  return tsh;
}
function onTarget(cmd, timeoutMs = 30000) {
  if (SSH) {
    return new Promise((resolve) => {
      const sh = targetShell();
      const mark = '__gt_done_' + (++tshN) + '__';
      tshBuf = '';
      const to = setTimeout(() => { tshWait = null; resolve({ ok: false, out: tshBuf.trim() }); }, timeoutMs);
      tshWait = () => {
        const k = tshBuf.indexOf(mark);
        if (k < 0) return;
        clearTimeout(to); tshWait = null;
        const rc = parseInt(tshBuf.slice(k + mark.length), 10);
        resolve({ ok: rc === 0, out: tshBuf.slice(0, k).trim() });
      };
      sh.stdin.write('{ ' + cmd + '\n} 2>&1; echo ' + mark + ' $?\n');
    });
  }
  return onTargetOnce(cmd, timeoutMs);
}
function onTargetOnce(cmd, timeoutMs = 30000) {
  return new Promise((resolve) => {
    if (!SSH) { resolve({ ok: false, out: 'no --ssh target' }); return; }
    const p = spawn('ssh', [...sshArgs(), cmd]);
    let out = '';
    p.stdout.on('data', (c) => { out += c; });
    p.stderr.on('data', (c) => { out += c; });
    const to = setTimeout(() => p.kill(), timeoutMs);
    p.on('close', (code) => { clearTimeout(to); resolve({ ok: code === 0, out: out.trim() }); });
  });
}
function onHost(cmd, onLine) {
  return new Promise((resolve) => {
    const p = spawn('bash', ['-c', cmd], { cwd: path.join(__dirname, '..', '..') });
    let buf = '', out = '';
    const feed = (c) => { buf += c; out += c; let k; while ((k = buf.indexOf('\n')) >= 0) { const l = buf.slice(0, k); buf = buf.slice(k + 1); if (onLine) onLine(l); } };
    p.stdout.on('data', feed); p.stderr.on('data', feed);
    p.on('close', (code) => resolve({ ok: code === 0, out: out.trim() }));
  });
}
// a long running command on the target whose output lines come back as they appear
function stream(cmd, onLine) {
  if (!SSH) return () => {};
  const p = spawn('ssh', [...sshArgs(), cmd]);
  let buf = '';
  p.stdout.on('data', (c) => { buf += c; let k; while ((k = buf.indexOf('\n')) >= 0) { const l = buf.slice(0, k); buf = buf.slice(k + 1); onLine(l); } });
  p.on('error', () => {});
  return () => { try { p.kill(); } catch (e) { /* gone */ } };
}
const { oneCopyPerEvent } = require('./onecopy');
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

/* Scenarios on the sectionalised feeder (deploy/start-coord.sh) and on the standby pair
   (GT_STANDBY=1 deploy/start.sh), both with GOOSE authentication (-K, GT_KEY=1). */
Object.assign(SCENARIOS, {
  'coord-beyond-q2': {
    stack: 'coord',
    title: 'Fault beyond Q2: only R2 trips',
    description: 'A sectionalised feeder with a second breaker Q2 at 5 km and its own relay R2. A permanent phase A to ground fault at 7.5 km is beyond Q2: R2 trips Q2 on its faster setting, R1 at the substation only picks up, and the first section with the tap load keeps power.',
    steps: [
      { at: 3000, part: 'plant', cmd: 'fault AG 0.75 0 0 perm', say: 'Applied a permanent phase A to ground fault at 7.5 km, beyond Q2.' },
      { at: 9000, part: 'plant', cmd: 'clear', say: 'Operator cleared the fault from the line.' },
      { at: 10500, ssh: 'echo close_own > /dev/gridtrip/breaker2', say: 'Operator closed Q2.' },
    ],
    duration: 15000,
  },
  'coord-q2-jammed': {
    stack: 'coord',
    title: 'Q2 jammed: R1 backs up after the grading margin',
    description: 'The same fault beyond Q2, but Q2 is jammed. R2 trips and Q2 stays shut, so R1 at the substation trips Q1 after the grading margin and the whole line goes dead. The operator frees Q2 and restores both breakers.',
    steps: [
      { at: 2000, part: 'plant', cmd: 'jam 1 q2', say: 'Jammed breaker Q2.' },
      { at: 3500, part: 'plant', cmd: 'fault AG 0.75 0 0 perm', say: 'Applied a permanent phase A to ground fault at 7.5 km, beyond Q2.' },
      { at: 9000, part: 'plant', cmd: 'clear', say: 'Operator cleared the fault from the line.' },
      { at: 10000, part: 'plant', cmd: 'jam 0 q2', say: 'Operator freed Q2.' },
      { at: 11500, part: 'breaker', cmd: 'close_own', say: 'Operator closed Q1.' },
      { at: 13000, ssh: 'echo close_own > /dev/gridtrip/breaker2', say: 'Operator closed Q2.' },
    ],
    duration: 17000,
  },
  'standby-kill': {
    stack: 'standby',
    title: 'Active relay killed mid fault, the standby trips',
    description: 'Two relays watch the same feeder; only the active one speaks. During a three phase fault at 5 km the active relay is killed. The standby notices through the QNX kernel, takes over and trips on the curve as if nothing happened; the killed relay comes back as the new standby.',
    steps: [
      { at: 3000, ssh: "P=$(sed -n 's/.*\"pid\":\\([0-9]*\\).*/\\1/p' /dev/gridtrip/relay | head -1); echo 'fault 3PH 0.50 0.01 0 temp' > /dev/gridtrip/plant && /data/gridtrip/bin/gt-failover -d 150 -w /dev/gridtrip/relay-b $P",
        say: (out) => { let j = null; try { j = JSON.parse(out.split('\n').pop()); } catch (e) { j = null; }
          return 'Applied a temporary three phase fault at 5.0 km and killed the active relay A 150 ms later.' + (j && j.kill_to_goose_us != null ? ' Relay B took over in ' + (j.kill_to_goose_us / 1000).toFixed(1) + ' ms (kill to its first GOOSE' + (EMULATED ? ', emulated' : ', wall clock') + ').' : ''); } },
    ],
    duration: 20000,
  },
  'goose-attack': {
    stack: 'standby',
    title: 'Forged and replayed trips refused',
    description: 'An attacker on the station bus without the key sends forged trip GOOSE frames and replays a real, signed trip. The breaker refuses every one and says why, while a real fault still trips and recloses.',
    steps: [
      { at: 2000, host: 'python3 deploy/goose_attack.py ' + (SSH.split('@')[1] || '') + ' --if br2', say: 'Started the GOOSE attack from the host on the station bus.',
        lines: (l) => /^(A\d|--) /.test(l.trim()) ? l.trim().replace(/\s{2,}/g, ' ') : null },
    ],
    duration: 27000,
  },
});

async function knownState() {
  for (const [p, c] of [['plant', 'clear'], ['plant', 'jam 0'], ['plant', 'load 5'], ['relay', 'reset_lockout'], ['breaker', 'close_upstream']]) { await cmd(p, c); await sleep(300); }
  await sleep(500);
  await cmd('breaker', 'close_own');
  const st0 = (await get('/api/state')).json;
  if (st0 && st0.plant && st0.plant.q2) { await cmd('plant', 'jam 0 q2'); await sleep(300); await onTarget('echo close_own > /dev/gridtrip/breaker2'); }
  for (let i = 0; i < 60; i++) {
    const s = (await get('/api/state')).json;
    const q2ok = !s || !s.plant || !s.plant.q2 || (s.plant.q2.closed && !s.plant.q2.jammed);
    if (s && s.relay && s.plant && s.relay.ar_state === 'READY' && s.plant.own_closed && s.plant.up_closed && !s.plant.fault_active && !s.relay.trip && q2ok) return true;
    if (s && s.plant && s.plant.q2 && !s.plant.q2.closed && i % 4 === 3) await onTarget('echo close_own > /dev/gridtrip/breaker2');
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
  if (SSH) await onTarget('true');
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
  // side channel over ssh: relay b's node, and the R2 and relay b event streams
  S.side = [];
  const stops = [];
  if (SSH) {
    stops.push(stream("[ -e /dev/gridtrip/relay-b ] || exit 0; while :; do echo '@@'; while IFS= read -r l || [ -n \"$l\" ]; do echo \"$l\"; done < /dev/gridtrip/relay-b; echo; sleep 0.5; done", (() => { let acc = ''; return (l) => {
      if (l === '@@') { const txt = acc.trim(); acc = ''; if (txt.startsWith('{')) { try { S.side.push({ t: now(), relay_b: JSON.parse(txt) }); } catch (e) { /* partial */ } } } else acc += l + '\n'; }; })()));
    // gt-panel now merges R2's and relay b's event streams into /api/events (tagged "src" in the line);
    // these side streams are only for a panel that does not, so a newer panel's sessions hold both copies
    // (the console and the landing extractor keep one). --side-events no turns them off.
    if (SIDE_EVENTS) for (const [src, node] of [['2', 'events2'], ['b', 'events-b']]) {
      stops.push(stream('[ -e /dev/gridtrip/' + node + ' ] && exec cat /dev/gridtrip/' + node, (l) => { if (l.trim().startsWith('{')) S.events.push({ t: now(), line: l.trim(), src }); }));
    }
  }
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
    const t1 = now();
    if (st.ssh) {
      const r = await onTarget(st.ssh);
      S.steps.push({ t: t1, part: 'target', cmd: st.ssh, say: typeof st.say === 'function' ? st.say(r.out) : st.say, ok: r.ok, answer: r.out.slice(-600) });
    } else if (st.host) {
      S.steps.push({ t: t1, part: 'host', cmd: st.host, say: st.say, ok: true });
      const r = await onHost(st.host, (l) => { const say = st.lines && st.lines(l); if (say) S.steps.push({ t: now(), part: 'host', cmd: 'output', say, ok: true }); });
      S.steps.push({ t: now(), part: 'host', cmd: 'done', say: r.ok ? 'The attack tool finished.' : 'The attack tool stopped with an error.', ok: r.ok, answer: r.out.slice(-2000) });
    } else {
      const r = await cmd(st.part, st.cmd);
      S.steps.push({ t: t1, part: st.part, cmd: st.cmd, say: st.say, ok: r.status === 200, answer: r.json && r.json.message });
    }
  }
  await sleep(Math.max(0, sc.duration - now()));
  // one last look for records written near the end
  const lr = await get('/api/records');
  if (lr.json && Array.isArray(lr.json.records)) for (const x of lr.json.records) if (!S.baseline || !S.baseline.has(x.name)) await fetchRecord(x.name);
  stop = true;
  closeEv();
  for (const f of stops) f();
  if (tsh) { try { tsh.stdin.end(); tsh.kill(); } catch (e) { /* gone */ } tsh = null; }
  // merge relay b's node into the state snapshots (latest reading at or before each snapshot)
  if (S.side.length) { let k = -1; for (const st of S.states) { while (k + 1 < S.side.length && S.side[k + 1].t <= st.t) k++; if (k >= 0) st.d.relay_b = S.side[k].relay_b; } }
  S.events.sort((a, b) => a.t - b.t);
  S.events = oneCopyPerEvent(S.events);
  // recording quality: samples lost and measurement holds over the run, per relay
  const q = {};
  const f0 = S.states[0] && S.states[0].d, f1 = S.states[S.states.length - 1] && S.states[S.states.length - 1].d;
  for (const k of ['relay', 'relay2', 'relay_b']) {
    const a = f0 && f0[k] && f0[k].sv, b = f1 && f1[k] && f1[k].sv;
    if (a && b) q[k] = { lost: (b.lost || 0) - (a.lost || 0), holds: (b.holds || 0) - (a.holds || 0), gaps_unfilled: (b.gaps_unfilled || 0) - (a.gaps_unfilled || 0) };
    if (q[k]) { const at = []; let prev = null; for (const st of S.states) { const h = st.d[k] && st.d[k].sv ? st.d[k].sv.holds : null; if (prev != null && h != null && h !== prev) at.push(st.t); if (h != null) prev = h; } q[k].hold_at_ms = at; }
  }
  S.quality = q;
  await statePoll; await recPoll;
  const duration = now();

  let commit = '';
  try { commit = execSync('git rev-parse --short HEAD', { cwd: __dirname }).toString().trim(); } catch (e) { /* not a repo */ }
  const session = {
    version: 1, id, title: sc.title, description: sc.description,
    recorded_at: new Date(t0).toISOString(), target: TARGET, emulated: EMULATED, commit, duration_ms: duration,
    poll_ms: 100, quality: S.quality, side_channel: SSH ? ['relay_b from /dev/gridtrip/relay-b', 'events2 (src 2)', 'events-b (src b)'] : [], steps: S.steps, states: S.states, events: S.events, record_lists: S.record_lists, records: S.records,
  };
  let json = JSON.stringify(session);
  // size limit: drop snapshots that change nothing the panel shows, oldest duplicates first, never invent one
  const sig = (d) => JSON.stringify([d.relay && [d.relay.ar_state, d.relay.trip, d.relay.bf_trip, d.relay.picked50, d.relay.picked51, d.relay.blocked, d.relay.shot, d.relay.trips],
    d.plant && [d.plant.own_closed, d.plant.up_closed, d.plant.fault_active, d.plant.jammed, d.plant.load_mva, d.plant.q2 && [d.plant.q2.closed, d.plant.q2.jammed]],
    d.relay2 && [d.relay2.trip, d.relay2.picked50, d.relay2.picked51], d.relay_b && d.relay_b.redundancy && d.relay_b.redundancy.role,
    d.relay && d.relay.redundancy && d.relay.redundancy.role, d.breaker && d.breaker.auth && d.breaker.auth.refused, d.parts]);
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
    Object.keys(S.records).length + ' records, ' + (Buffer.byteLength(json) / 1024).toFixed(0) + ' KB, quality ' + JSON.stringify(S.quality));
  return { id, stack: sc.stack || 'single', title: sc.title, description: sc.description, recorded_at: session.recorded_at, target: session.target, emulated: EMULATED, commit,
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
    // merge: what the recorder measures replaces its own fields; what people wrote for the run
    // (test name, expectation, checklist, evidence links, any other field) is kept
    const old = index.sessions.find((s) => s.id === id) || {};
    index.sessions = index.sessions.filter((s) => s.id !== id);
    index.sessions.push(Object.assign({}, old, meta));
  }
  const order = ['temp-3ph-2km', 'perm-bc-6km', 'jammed-breaker', 'inrush', 'timed-51-5km', 'coord-beyond-q2', 'coord-q2-jammed', 'standby-kill', 'goose-attack'];
  index.sessions.sort((a, b) => order.indexOf(a.id) - order.indexOf(b.id));
  index.generated_at = new Date().toISOString();
  fs.writeFileSync(idxPath, JSON.stringify(index, null, 2));
  console.log('index: ' + idxPath);
  await cmd('plant', 'clear'); await cmd('plant', 'jam 0');
})().catch((e) => { console.error(e.message || e); process.exit(1); });
