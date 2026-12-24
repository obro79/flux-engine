// Shows what show.py says, five times a second. It decides nothing. What is missing becomes a dash.
const $ = (id) => document.getElementById(id);
const whole = (n) => (n ?? null) === null ? "–" : Math.round(n).toLocaleString("en-US");
const put = (node, text) => node.textContent === text || (node.textContent = text);

function span(us) {
  if ((us ?? null) === null) return "–";
  if (us < 1000) return `${whole(us)} µs`;
  return us < 10_000 ? `${(us / 1000).toFixed(1)} ms` : `${whole(us / 1000)} ms`;
}
// Seven digits or so for any coin, and always the same number for one coin.
function dollars(x, like = x) {
  if ((x ?? null) === null) return "–";
  const places = like >= 1000 ? 2 : like >= 1 ? 4 : 6;
  return x.toLocaleString("en-US", { minimumFractionDigits: places, maximumFractionDigits: places });
}
// Rows are made once and then only filled, so nothing moves.
function rows(table, count, columns) {
  const body = $(table).tBodies[0];
  while (body.rows.length < count) for (let i = 0, row = body.insertRow(); i < columns; i++) row.insertCell();
  return body.rows;
}
function fill(row, ...texts) {
  texts.forEach((text, i) => put(row.cells[i], text));
}

function showMarket(s) {
  const m = s.market;
  put($("order"), m ? `${whole(m.order)} ${s.coin}` : "–");
  put($("cost"), m?.cost ? `$${dollars(m.cost)}` : "–");
  [...rows("venues", 4, 4)].forEach((row, i) => {
    const v = m?.venues[i];
    fill(row, v?.name ?? "–", dollars(v?.bid), dollars(v?.ask), v?.from ?? "–");
    row.cells[1].className = "buy";
    row.cells[2].className = "sell";
  });
  put($("delay-half"), span(m?.delay_us.half));
  put($("delay-most"), span(m?.delay_us.most));
  put($("messages"), whole(Math.max(...s.parts.recorder.map((r) => r.per_second ?? 0)) || null));
  put($("checked"), whole(m?.checked));
  put($("wrong"), whole(m?.wrong));
  $("wrong").parentNode.dataset.tone = m?.wrong ? "bad" : "";
  const coins = $("coins");
  if (!coins.children.length)
    for (const coin of s.coins) {
      const button = coins.appendChild(document.createElement("button"));
      button.textContent = button.dataset.to = coin;
      button.dataset.what = "coin";
    }
  for (const button of coins.children) button.ariaPressed = button.dataset.to === s.coin;
}

function showVenue(s) {
  const v = s.venue;
  const levels = v ? [...v.asks.map((l) => ["sell", ...l]).reverse(), ...v.bids.map((l) => ["buy", ...l])] : [];
  const deepest = Math.max(...levels.map((l) => l[2]));
  [...rows("book", 10, 2)].forEach((row, i) => {
    const [side, price, quantity] = levels[i] ?? ["", null, null];
    fill(row, whole(price), whole(quantity));
    row.cells[0].className = side;
    row.cells[1].style.setProperty("--full", `${(100 * (quantity ?? 0)) / deepest}%`);
  });
  [...rows("trades", 10, 2)].forEach((row, i) => {
    const t = v?.trades[i];
    fill(row, whole(t?.price), whole(t?.quantity));
    row.cells[0].className = t ? ["buy", "sell"][t.side] : "";
  });
  put($("took-half"), span(v?.took_us.half));
  put($("took-most"), span(v?.took_us.most));
  put($("orders"), whole(v?.per_second));
}

const TONE = { Working: "", Leading: "", Following: "", Stopped: "bad", "Saving nothing": "bad", "Not answering": "bad" };
function showParts(side, parts, fact, count) {
  const box = $(`${side}-parts`);
  while (box.children.length < parts.length) {
    const part = box.appendChild(document.createElement("div"));
    part.className = "part";
    part.innerHTML = '<b></b><span class="state"></span><span class="fact"></span><span class="count"></span>';
  }
  parts.forEach((p, i) => {
    const box_ = box.children[i];
    box_.dataset.tone = TONE[p.state] ?? "mend";
    [p.name, p.state, ...(i < 2 ? [fact, count(p)] : [])].forEach((text, k) => put(box_.children[k], text));
  });
}
function showMoment(side, m) {
  const box = $(`${side}-moment`);
  box.dataset.tone = m.tone;
  put(box.querySelector("b"), m.first_ms ? span(m.first_ms * 1000) : "–");
  put(box.querySelector("p"), m.text);
  document.querySelector(`[data-what="kill"][data-to="${side}"]`).ariaDisabled = m.busy;
}

const PHASE = { starting: "Starting the programs.", running: "Live on this laptop" };
let why = "Not connected. Start it with: make live"; // Or what the last state said.
// Nothing here gets older than a second, also when no word comes from the server.
const OLD_MS = 1000;
const timer = {};
const later = (name, ms, act) => (timer[name] = setTimeout(act, ms));
function hear(s) {
  let last = s;
  show(s);
  Object.values(timer).forEach(clearTimeout);
  if (s.phase === "ended") return;
  for (const side of ["market", "venue"]) later(side, OLD_MS - (s[side]?.age_ms ?? 0), () => show((last = { ...last, [side]: null })));
  later("all", OLD_MS, () => show(silent(s)));
}
function silent(s) {
  const words = { tone: "mend", text: "–", first_ms: null, busy: true };
  const unknown = (parts) => parts.map((p) => ({ name: p.name, state: "Not known" }));
  const parts = s.parts && { recorder: unknown(s.parts.recorder), leader: unknown(s.parts.leader) };
  return { ...s, why: "This page has heard nothing for a second.", parts, market: null, venue: null, moments: { recorder: words, leader: words } };
}
function show(s) {
  document.body.dataset.phase = s.phase;
  put($("status"), s.why ?? PHASE[s.phase]);
  if (s.phase === "ended") why = s.why;
  if (!s.parts) return;
  put($("prices"), s.recorded ? "Left: recorded prices, played again. Right: made up" : "All prices here are made up");
  showMarket(s);
  showVenue(s);
  showParts("recorder", s.parts.recorder, "Its copy was first", (p) => ((p.share ?? null) === null ? "–" : `${p.share}%`));
  showParts("leader", s.parts.leader, "Entries in its log", (p) => whole(p.entries));
  for (const side of ["recorder", "leader"]) showMoment(side, s.moments[side]);
}

const line = new EventSource("/live");
line.onmessage = (e) => hear(JSON.parse(e.data));
line.onerror = () => {
  Object.values(timer).forEach(clearTimeout);
  document.body.dataset.phase = "gone";
  put($("status"), why);
};

let hide;
document.addEventListener("click", async (e) => {
  const button = e.target.closest("button");
  if (!button) return;
  let error = "Not connected.";
  try {
    const reply = await fetch("/break", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ what: button.dataset.what, to: button.dataset.to }),
    });
    error = (await reply.json()).error ?? "";
  } catch {} // The program is gone.
  put($("refused"), error);
  clearTimeout(hide);
  hide = setTimeout(() => put($("refused"), ""), 4000);
});
