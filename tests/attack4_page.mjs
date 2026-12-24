// The server stands still (kill -STOP, or a laptop too full to answer). notes/live.md says that a
// number older than a second becomes a dash. Runs the real page.js on a small pretend document.
//
//   node tests/attack4_page.mjs
import assert from "node:assert";
class Node {
  constructor() { Object.assign(this, { textContent: "", dataset: {}, children: [], cells: [], style: { setProperty() {} }, made: {} }); }
  appendChild(x) { this.children.push(x); return x; }
  insertCell() { const x = new Node(); this.cells.push(x); return x; }
  insertRow() { const x = new Node(); this.rows.push(x); return x; }
  get rows() { return (this.list ??= []); }
  get tBodies() { return [(this.body ??= new Node())]; }
  querySelector(q) { return (this.made[q] ??= new Node()); }
  set innerHTML(_) { this.children = [0, 1, 2, 3].map(() => new Node()); }
}
const all = {};
globalThis.document = {
  body: new Node(), getElementById: (id) => (all[id] ??= new Node()), createElement: () => new Node(),
  querySelector: () => new Node(), addEventListener() {},
};
let line;
globalThis.EventSource = class { constructor() { line = this; } };
await import("../live/page.js");
const part = (name, state) => ({ name, state, per_second: 5000, share: 50, entries: 9 });
const calm = { tone: "calm", text: "", first_ms: null, busy: false };
line.onmessage({ data: JSON.stringify({
  phase: "running", coin: "BTC", coins: ["BTC"], recorded: false, engine: "Working",
  parts: { recorder: [part("Recorder A", "Working"), part("Recorder B", "Working")], leader: [part("Machine 1", "Leading"), part("Machine 2", "Following")] },
  market: { venues: [], order: 1, cost: 1234.5, delay_us: { half: 50, most: 90 }, checked: 1, wrong: 0 },
  venue: null, moments: { recorder: calm, leader: calm },
}) });
assert.equal(all.cost.textContent, "$1,234.50");
await new Promise((r) => setTimeout(r, 5000)); // The connection is open, and nothing comes.
assert.equal(all.cost.textContent, "–", `5 s without a word from the server, and the page shows ${all.cost.textContent} and "${all.status.textContent}"`);
