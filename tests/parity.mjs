// Feeds one log to Flux's existing browser order books and router, then checks
// that the C++ engine had the same books after every update.
//
//   node tests/parity.mjs LOG_DIR
//   node tests/parity.mjs LOG_DIR time     how fast the browser code does the same work
import { execFileSync } from "node:child_process";
import { openSync, readSync, readdirSync } from "node:fs";
import { join } from "node:path";
// The browser code is in the Flux repo: FLUX_WEB=/path/to/Flux/web node tests/parity.mjs ...
const web = process.env.FLUX_WEB ?? "../../Flux/web";
const { subscribeDepth } = await import(new URL(`${web}/depth.mjs`, import.meta.url));
const { routeImpact } = await import(new URL(`${web}/router.mjs`, import.meta.url));

const VENUES = ["coinbase", "kraken", "bitstamp", "bitfinex"];
const ASSETS = "BTC ETH SOL XRP DOGE ADA LINK AVAX LTC SUI XLM DOT".split(" ");
const ORDER = [1, 10, 100, 5000, 20000, 5000, 200, 200, 50, 2000, 20000, 1000];
const directory = process.argv[2];
const timing = process.argv[3] === "time";

// The browser code opens its own sockets. Give it ones we control.
let opening;
globalThis.WebSocket = class {
  constructor() {
    opening.socket = this;
  }
  send() {}
  close() {}
};
const realTimeout = globalThis.setTimeout;
globalThis.setTimeout = () => 0; // No reconnects, no delayed drawing.
globalThis.clearTimeout = () => {};

const lines = [];
const streams = Array.from({ length: 48 }, () => ({ hash: 0, updates: 0, top: null }));
function connect(s, i) {
  opening = s;
  subscribeDepth({
    venue: VENUES[Math.floor(i / 12)],
    asset: ASSETS[i % 12],
    onBook() {},
    onUpdate(read) {
      s.top = read();
      s.changed = true;
    },
    onStatus(status) {
      if (status === "retrying") s.broke = true;
    },
  });
}
streams.forEach(connect);
const mix = (h, v) => Math.imul(h ^ Math.round(v * 1e8) % 1000000007, 16777619);

let n = 0;
let answering = false;
const answers = (a) => {
  const books = {};
  VENUES.forEach((venue, v) => {
    if (streams[v * 12 + a].top) books[venue] = streams[v * 12 + a].top;
  });
  return [
    [1, "buy"],
    [0, "sell"],
  ].map(([s, side]) => [s, routeImpact(books, ORDER[a], side).route]);
};
function feed(seq, i, text) {
  const s = streams[i];
  if (!s.socket?.onmessage) return;
  s.changed = s.broke = false;
  const socket = s.socket;
  socket.onmessage({ data: text });
  if (s.broke) {
    lines.push(`broken ${i} ${seq}`);
    s.top = null;
    connect(s, i); // The browser reconnects after a bad book. Bitstamp's next message is a whole book.
  }
  if (!s.changed) return;
  s.updates++;
  if (timing) return answering && answers(i % 12);
  for (const side of [s.top.bids, s.top.asks])
    for (const [price, size] of side) s.hash = mix(mix(s.hash, price), size);
  if (++n % 997) return;
  for (const [s, route] of answers(i % 12))
    lines.push(`route ${n} ${s} ${route.notional.toFixed(3)} ${route.filled.toFixed(6)}`);
}

const waiting = []; // When timing, reading the files is not part of the time.
for (const name of readdirSync(directory).filter((f) => /^A-\d+\.log$/.test(f)).sort()) {
  const fd = openSync(join(directory, name));
  const head = Buffer.alloc(48);
  let body = Buffer.alloc(1 << 23);
  while (readSync(fd, head) === 48) {
    if (head.readBigUInt64LE(0) === 0n || head.readBigUInt64LE(0) === 0xffffffffffffffffn) break;
    const length = head.readUInt32LE(0);
    const padded = (length + 7) & ~7;
    if (padded > body.length) body = Buffer.alloc(padded * 2);
    if (padded && readSync(fd, body, 0, padded) !== padded) break;
    if (head[42] !== 1) continue;
    const message = [Number(head.readBigUInt64LE(8)), head.readUInt16LE(40), body.toString("latin1", 0, length)];
    if (timing) waiting.push(message);
    else feed(...message);
  }
}
if (timing) {
  for (let round = 0; round < 5; round++) {
    for (answering of [false, true]) {
      streams.forEach((s, i) => connect(Object.assign(s, { hash: 0, updates: 0, top: null }), i));
      const messages = answering ? waiting.slice(0, 100_000) : waiting; // Answering is slow, so time fewer.
      const start = performance.now();
      for (const message of messages) feed(...message);
      const per_second = Math.round((messages.length / (performance.now() - start)) * 1000);
      console.log(JSON.stringify({ answer_every_message: answering, messages: messages.length, per_second }));
    }
  }
  process.exit();
}
streams.forEach((s, i) => lines.push(`book ${i} ${s.updates} ${s.hash >>> 0}`));
globalThis.setTimeout = realTimeout;

const engine = execFileSync(new URL("../build/tops", import.meta.url).pathname, [directory], { maxBuffer: 1 << 28 });
const theirs = engine.toString().trim().split("\n");
let different = Math.abs(theirs.length - lines.length);
for (let i = 0; i < Math.min(theirs.length, lines.length); i++) {
  if (theirs[i] === lines[i]) continue;
  // The browser rounds to the nearest tenth of a cent, C++ rounds down first.
  const [a, b] = [theirs[i].split(" "), lines[i].split(" ")];
  if (a[0] === "route" && a[1] === b[1] && a[2] === b[2] && a[4] === b[4] && Math.abs(a[3] - b[3]) < 0.0011) continue;
  if (different++ < 10) console.log("C++    ", theirs[i], "\nbrowser", lines[i]);
}
const count = (word) => lines.filter((l) => l.startsWith(word)).length;
console.log(
  JSON.stringify({
    updates: streams.reduce((sum, s) => sum + s.updates, 0),
    books: streams.filter((s) => s.updates).length,
    routes: count("route"),
    broken: count("broken"),
    different,
  }),
);
process.exit(different ? 1 : 0);
