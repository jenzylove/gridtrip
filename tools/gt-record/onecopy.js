'use strict';
// One copy of each event, with the relay it came from written into the line itself.
// Relay 2 and relay b events can reach the recorder twice: from the panel's merged
// /api/events stream (src inside the line) and from the ssh side streams (src outside
// the line). The earliest copy is kept and its line always carries "src" when the
// event is not relay 1's, so the raw file never reads as relay 1 tripping.
//
//   node tools/gt-record/onecopy.js web/sessions/standby-kill.json [...]   cleans files in place

function oneCopyPerEvent(events) {
  const seen = new Set();
  const out = [];
  for (const e of events) {
    let o = null;
    try { o = JSON.parse(e.line); } catch (x) { o = null; }
    if (!o) { out.push(e); continue; }
    const src = (typeof o.src === 'string' && o.src) || e.src || '';
    const key = JSON.stringify([src, o.seq, o.t_ns, o.type, o.element, o.phase, o.name, o.text]);
    if (seen.has(key)) continue;
    seen.add(key);
    let line = e.line;
    if (src && o.src !== src) line = line.replace(/^\s*\{/, '{"src":' + JSON.stringify(src) + ',');
    const kept = { t: e.t, line };
    if (src) kept.src = src;
    out.push(kept);
  }
  return out;
}

module.exports = { oneCopyPerEvent };

if (require.main === module) {
  const fs = require('fs');
  for (const f of process.argv.slice(2)) {
    if (f.endsWith("index.json")) continue;
    const s = JSON.parse(fs.readFileSync(f, 'utf8'));
    const before = s.events.length;
    s.events = oneCopyPerEvent(s.events);
    fs.writeFileSync(f, JSON.stringify(s));
    console.log(f + ': ' + before + ' events, ' + s.events.length + ' after removing copies');
  }
}
