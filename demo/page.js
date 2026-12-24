// Shows what the server measured. It works nothing out that was not measured:
// a missing number becomes a dash or a sentence saying so.
const $ = (id) => document.getElementById(id);
const whole = (n) => Math.round(n).toLocaleString("en-US");
const WHEN = new Intl.DateTimeFormat("en-US", {
  month: "short", day: "numeric", year: "numeric", hour: "numeric", minute: "2-digit", second: "2-digit", timeZoneName: "short",
}); // prettier-ignore
const calm = matchMedia("(prefers-reduced-motion: reduce)");

function span(ms) {
  if (ms >= 1000) return `${(ms / 1000).toFixed(1)} seconds`;
  return ms >= 10 ? `${Math.round(ms)} ms` : `${ms.toFixed(1)} ms`;
}
// A log is still being written while it is counted, so the last few can be off by one or two.
const about = (n) => (n < 10 ? "a few" : `about ${whole(Number(n.toPrecision(2)))}`);
function put(node, text) {
  if (node.textContent !== text) node.textContent = text;
}
function tag(name, text, cls) {
  const node = document.createElement(name);
  node.textContent = text;
  if (cls) node.className = cls;
  return node;
}

const NAME = { A: "Recorder A", B: "Recorder B", engine: "The engine" };
const SPOKEN = { A: "recorder A", B: "recorder B", engine: "the engine" };

// The top line: what is broken at this moment.

const ALONE = {
  dead: (x) => ["bad", `Recorder ${x} is dead.`],
  silent: (x) => ["bad", `Recorder ${x} is running but not saving any messages.`],
  cut: (x) => ["bad", `Feed ${x} is cut.`],
  damage: (x) => ["bad", `Feed ${x} sent a damaged message, so recorder ${x} is reconnecting.`],
  drop: (x) => ["mend", `Feed ${x} dropped some messages.`],
  returning: (x) => ["mend", `Recorder ${x} is coming back.`],
};
const TOGETHER = {
  dead: ["bad", "Both recorders are dead. Messages sent now are lost for good."],
  silent: ["bad", "No messages are reaching either recorder."],
  cut: ["bad", "Both feeds are cut. Messages sent now are lost for good."],
  damage: ["bad", "Both feeds sent a damaged message, so both recorders are reconnecting."],
  drop: ["bad", "Both feeds dropped some messages. Checking what was lost."],
  returning: ["mend", "Both recorders are coming back."],
};

// FRESH in stage.py is these 15 seconds. The checker may be stuck, or no messages may be coming. We do not know which.
const UNREAD = ["bad", "No finished check covers the last 15 seconds, so we cannot say if anything was lost."];
function problems(s) {
  const { A, B, engine } = s.parts;
  const out = [];
  if (s.unread) out.push(UNREAD);
  if (A !== "ok" && A === B) out.push(TOGETHER[A]);
  else {
    if (A !== "ok") out.push(ALONE[A]("A"));
    if (B !== "ok") out.push(ALONE[B]("B"));
    if (A === "ok" && B !== "ok") out.push(["mend", "Recorder A is still saving messages."]);
    if (B === "ok" && A !== "ok") out.push(["mend", "Recorder B is still saving messages."]);
  }
  if (engine === "dead" || engine === "frozen") {
    const fine = A === "ok" && B === "ok" ? " Both recorders are still saving messages." : "";
    out.push(["bad", `The engine is ${engine}, so prices have stopped.${fine}`]);
  } else if (engine === "returning") out.push(["mend", "The engine is catching up."]);
  return out;
}

// Every lost message is counted on one line only. When breaks overlap we cannot
// say which one lost it, so the line names them all.
let faults = [];
const near = (f) => f.with.map((id) => faults.find((g) => g.id === id)).filter(Boolean);
const lostHere = (f) => f.proof?.lost_here ?? 0;

// For a few seconds after the proof arrives, the top line gives the result.
const ended = new Map(); // fault id -> when this page first saw its proof
function outcome() {
  const f = faults[0];
  if (!f?.proof) return null;
  if (!ended.has(f.id)) ended.set(f.id, open.has(f.id) ? performance.now() : -Infinity);
  if (performance.now() - ended.get(f.id) > 12_000) return null;
  const lost = [f, ...near(f)].reduce((sum, g) => sum + lostHere(g), 0);
  if (lost > 0) return ["bad", `${whole(lost)} messages were lost for good. Neither recorder got them.`];
  if (f.failed || f.cut_short || f.proof.answers_wrong) return ["bad", "Something went wrong. The history below has the details."];
  const back = f.recovered_ms ? `Recovered in ${span(f.recovered_ms)}. ` : "";
  return ["good", `${back}Every message was checked and ${f.proof.missing ? "no more" : "none"} were lost.`];
}
// Faults that finished before this page opened are history, not news.
const open = new Set();

function showNow(s) {
  for (const f of faults) if (f.step !== "done") open.add(f.id);
  const wrong = problems(s);
  const checking = faults.find((f) => f.step === "checking");
  let tone = "good";
  let text = "Nothing is broken right now.";
  if (wrong.length) {
    tone = wrong.some(([t]) => t === "bad") ? "bad" : "mend";
    text = wrong.map(([, t]) => t).join(" ");
  } else if (s.busy.includes("speed") && s.rate > 2000) {
    tone = "mend";
    text = `Sending ${whole(s.rate)} messages a second.`;
  } else if (checking) {
    text = "Checking every message to see if any were lost.";
  } else {
    const end = outcome();
    if (end) [tone, text] = end;
  }
  $("now").dataset.tone = tone;
  put($("now"), text);
  for (const [part, key] of PARTS) showPart(part, s.parts[key]);
}
const PARTS = [["partA", "A"], ["partB", "B"], ["partEngine", "engine"]]; // prettier-ignore
function showPart(part, state) {
  const tones = { ok: ["Working", ""], dead: ["Dead", "bad"], silent: ["Not saving", "bad"], cut: ["Feed cut", "bad"], damage: ["Reconnecting", "bad"], drop: ["Missing some", "mend"], returning: ["Coming back", "mend"], frozen: ["Frozen", "bad"], off: ["Not running", "mend"], unknown: ["Not known", "mend"] }; // prettier-ignore
  const [label, color] = tones[state];
  $(part).dataset.tone = color;
  put($(part).querySelector(".state"), label);
}

// The history.

const WHY = {
  exchange: "The pretend exchange stopped by itself, so this run ended",
  saver: "A helper program stopped by itself, so this run ended",
  reader: "This page could not read a recording, so this run ended",
};
function title(f) {
  const feeds = f.to === "both" ? "both feeds" : `feed ${f.to}`;
  return {
    kill: `Killed ${SPOKEN[f.to]}`,
    crash: `${NAME[f.to]} stopped by itself. Nobody pressed a button.`,
    lost: "Messages went missing. Nobody pressed a button.",
    ended: WHY[f.to],
    freeze: "Froze the engine",
    cut: `Cut ${feeds}`,
    drop: `Dropped 100 messages on ${feeds}`,
    damage: `Damaged a message on ${feeds}`,
    rate: `Sped up to ${whole(Number(f.to))} messages a second`,
  }[f.what];
}

function recovery(f) {
  if (f.what === "ended" || f.what === "lost") return "";
  if (f.failed) return "It did not recover within 15 seconds.";
  if (f.cut_short) return "The run ended before this was over.";
  const time = f.recovered_ms;
  if (f.what === "rate")
    return f.step === "broken"
      ? "Running now."
      : `Ran for 10 seconds. The most a recorder saved in a second was ${whole(f.fastest)}.${known(f.worst_ms) ? ` The furthest behind we saw the engine was ${span(f.worst_ms)}.` : ""}`;
  if (f.what === "drop") {
    if (f.noticed_ms) return `Noticed after ${span(f.noticed_ms)}.`;
    return f.step === "broken" ? "Waiting for the engine to notice." : "The engine had not noticed after 3 seconds.";
  }
  if (f.what === "cut" || f.what === "damage")
    return time ? `Reconnected and saving again after ${span(time)}.` : "Reconnecting.";
  if (!f.down_ms) return f.what === "freeze" ? "Frozen for 2 seconds." : "Restarting in 2 seconds.";
  const held = `${f.what === "freeze" ? "Held still" : "Left dead"} for ${span(f.down_ms)} on purpose.`;
  if (!time) return `${held} Coming back.`;
  if (f.what === "freeze") return `${held} Caught up ${span(time)} after being released.`;
  return `${held} ${f.to === "engine" ? "Giving prices again" : "Saving again"} ${span(time)} after restarting.`;
}

function proof(f) {
  const p = f.proof;
  if (!p) return f.step === "done" ? ["bad", "The run ended before a check could cover this, so we cannot say if anything was lost."] : null;
  const answers = `${whole(p.answers_checked)} answers from this run worked out again, ${p.answers_wrong ? whole(p.answers_wrong) : "none"} wrong.`;
  const others = near(f);
  const names = others.map((g) => `“${title(g)}”`).join(" and ");
  if (p.lost_here > 0) {
    const during = others.length ? ` It overlapped with ${names}, so the loss may come from any of these. It is counted only here.` : "";
    const more = f.covered ? "" : " The run ended before a last check could cover this, so there may be more.";
    return ["bad", `${whole(p.lost_here)} messages lost. Neither recorder got them, so no copy exists.${more}${during} ${answers}`];
  }
  const elsewhere = others.filter((g) => lostHere(g) > 0);
  if (elsewhere.length)
    return ["bad", `Messages were lost while this was going on. They are counted under ${elsewhere.map((g) => `“${title(g)}”`).join(" and ")}. ${answers}`];
  const missed = { A: p.only_b, B: p.only_a }[f.to];
  const spare = missed ? ` Recorder ${f.to} has missed ${about(missed)} in this run. Recorder ${f.to === "A" ? "B" : "A"} saved those.` : "";
  return [p.answers_wrong ? "bad" : "good", `Checked ${whole(p.messages)} messages. ${p.missing ? "No more" : "None"} were lost.${spare} ${answers}`];
}

const drawn = new Map(); // id -> what is on the page, so finished lines are left alone.
function showFaults(unread) {
  const list = $("faults");
  $("empty").hidden = faults.length > 0;
  $("older").hidden = faults.length < 30;
  for (const f of faults.toReversed()) {
    const key = JSON.stringify([f, near(f).map(lostHere), unread]);
    if (drawn.get(f.id)?.key === key) continue;
    const item = document.createElement("li");
    const time = tag("time", WHEN.format(f.at * 1000));
    time.dateTime = new Date(f.at * 1000).toISOString();
    const news = recovery(f);
    item.append(time, tag("h3", title(f)));
    if (news) item.append(tag("p", news));
    const checking = unread ? "Waiting for a check that covers this." : "Checking every message.";
    const [tone, words] = proof(f) ?? ["wait", f.step === "checking" ? checking : ""];
    if (words) item.append(tag("p", words, `proof ${tone}`));
    const old = drawn.get(f.id)?.item;
    if (old) old.replaceWith(item);
    else list.prepend(item);
    drawn.set(f.id, { key, item });
  }
  const live = new Set(faults.map((f) => f.id));
  for (const [id, { item }] of drawn) if (!live.has(id)) item.remove(), drawn.delete(id);
}

// Numbers, prices and the delay chart.

function showTally(s, sure = s.sure) {
  const t = s.total ?? {};
  // A server that was just started has counted nothing. A zero would be a claim, and so would the last server's numbers.
  const counted = s.age_s !== undefined || t.sent > 0;
  for (const id of ["sent", "lost", "wrong"]) put($(id), counted ? whole(t[id]) : "–");
  // A green zero means a fresh check covers everything that broke.
  $("lost").dataset.tone = t.lost ? "bad" : sure ? "good" : "old";
  $("wrong").dataset.tone = t.wrong ? "bad" : sure ? "good" : "old";
  const age = s.age_s === undefined ? "" : `Everything up to ${s.age_s.toFixed(0)} s ago is checked. `;
  const checked = counted ? `${age}${whole(t.answers)} answers worked out again so far.` : "Waiting for the first check.";
  const gap = t.unsure ? ` The end of ${t.unsure === 1 ? "one earlier run" : `${t.unsure} earlier runs`} could not be checked, so messages may have been lost there.` : "";
  put($("checked"), checked + gap);
}

function rows(body, levels) {
  while (body.rows.length > levels.length) body.deleteRow(-1);
  while (body.rows.length < levels.length) body.insertRow().append(tag("td", ""), tag("td", ""));
  levels.forEach(([price, size], i) => {
    put(body.rows[i].cells[0], (price / 1e8).toLocaleString("en-US", { minimumFractionDigits: 2 }));
    put(body.rows[i].cells[1], (size / 1e8).toFixed(4));
  });
}
function showBook(s) {
  // Zero sources means neither copy can be trusted. The engine then gives no price at all.
  put($("cost"), s.cost ? `$${s.cost.toLocaleString("en-US", { minimumFractionDigits: 2, maximumFractionDigits: 2 })}` : "No price");
  const newest = known(s.behind_ms) ? `The newest message it has used is ${span(s.behind_ms)} old.` : "It has not used any messages yet.";
  const why = { ok: newest, returning: "The engine is catching up." }[s.parts.engine] ?? "The engine is not answering.";
  const from = `Cheapest way across ${["", "one", "two", "three", "four"][s.sources]} pretend exchange${s.sources > 1 ? "s" : ""}.`;
  $("cost").dataset.tone = s.price_old ? "old" : "";
  put($("costNote"), s.price_old ? `${s.cost ? "Old price. " : ""}${why}` : s.cost ? from : "It will not guess when it has no copy it can trust.");
  put($("bookAge"), `Buyers and sellers on one exchange, rebuilt from the recordings ${s.age_s.toFixed(1)} s ago.`);
  const { bids = [], asks = [] } = s.book ?? {};
  rows($("asks"), asks.toReversed());
  rows($("bids"), bids);
  const gap = $("gap").rows[0] ?? $("gap").insertRow();
  if (!gap.cells.length) gap.insertCell().colSpan = 2;
  const between = asks.length && bids.length ? ((asks[0][0] - bids[0][0]) / 1e8).toFixed(2) : null;
  put(gap.cells[0], between ? `Sellers above, buyers below, $${between} apart` : "No copy we can trust right now");
}

const known = (ms) => ms !== undefined && ms !== null;
const past = [];
let charted = 0;
function showDelay(s) {
  const now = performance.now();
  put($("behind"), known(s.behind_ms) ? span(s.behind_ms) : "–");
  if (known(s.behind_ms)) past.push([now, s.behind_ms]);
  while (past.length && past[0][0] < now - 60_000) past.shift();
  if (now - charted < (calm.matches ? 2000 : 0)) return;
  charted = now;
  const box = $("chart");
  const [w, h] = [box.clientWidth, box.clientHeight];
  // Each line up is ten times slower, from 0.1 ms to 10 seconds.
  const y = (ms) => 8 + (1 - Math.min(1, Math.max(0, (Math.log10(ms) + 1) / 5))) * (h - 22);
  const x = (t) => 38 + (1 - (now - t) / 60_000) * (w - 38);
  let marks = "";
  for (const [ms, label] of [[1, "1 ms"], [100, "0.1 s"], [10_000, "10 s"]])
    marks += `<line x1="38" x2="${w}" y1="${y(ms)}" y2="${y(ms)}"/><text x="0" y="${y(ms) + 4}">${label}</text>`;
  marks += `<text x="38" y="${h - 4}">1 minute ago</text><text x="${w}" y="${h - 4}" text-anchor="end">now</text>`;
  let line = "";
  past.forEach(([t, ms], i) => {
    line += `${i && t - past[i - 1][0] < 1500 ? "L" : "M"}${x(t).toFixed(1)} ${y(Math.max(ms, 0.1)).toFixed(1)}`;
  });
  box.innerHTML = `${marks}<path d="${line}"/>`; // Numbers only. Nothing from outside reaches this.
}

// Pressing things.

let latest = null;
let hush;
function refuse(text) {
  clearTimeout(hush);
  $("refused").textContent = text;
  hush = setTimeout(() => ($("refused").textContent = ""), 5000);
}
function blocked(button) {
  if (!latest) return "This page has no live connection yet. Try again in a moment.";
  if (latest.phase !== "running") return "Still starting. Try again in a moment.";
  if (latest.last_call) return "A fresh run is about to start. Try again in a moment.";
  const { what, to } = button.dataset;
  const parts = what === "rate" ? ["speed"] : to === "both" ? ["A", "B"] : [to];
  if (parts.some((p) => latest.busy.includes(p))) return "That part is still recovering. Try again in a moment.";
  return "";
}
for (const button of document.querySelectorAll("[data-what]"))
  button.addEventListener("click", async () => {
    // A blocked button stays reachable by keyboard and says why.
    const why = blocked(button);
    if (why) return refuse(why);
    $("refused").textContent = "";
    try {
      const { what, to } = button.dataset;
      const reply = await fetch("/break", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ what, to }),
        signal: AbortSignal.timeout(3000), // A browser allows six connections, and every open tab holds one.
      });
      if (!reply.ok) refuse((await reply.json()).error);
    } catch {
      refuse("No answer yet. Close other tabs showing this page, then try again.");
    }
  });

function setNow(tone, text) {
  $("now").dataset.tone = tone;
  put($("now"), text);
}
function showBlocked() {
  for (const b of document.querySelectorAll("[data-what]")) b.setAttribute("aria-disabled", String(Boolean(blocked(b))));
}
// Nothing on the screen may look current when we do not know that it is.
function showNothing(state) {
  for (const [part] of PARTS) showPart(part, state);
  for (const b of [$("rate"), $("cost"), ...document.querySelectorAll("[data-saving]")]) put(b, "–");
  put($("costNote"), "No price right now.");
  put($("bookAge"), "Nothing is updating this list right now.");
  showDelay({});
}
function show(s) {
  latest = s;
  faults = s.faults ?? [];
  document.body.dataset.phase = s.phase;
  showTally(s);
  showFaults(s.unread);
  showBlocked();
  if (s.phase !== "running") {
    showNothing("off");
    if (s.phase === "full") return setNow("wait", "This computer is low on disk space, so nothing can start.");
    return s.unread ? setNow(...UNREAD) : setNow("wait", "Starting a fresh run.");
  }
  showNow(s);
  showBook(s);
  showDelay(s);
  put($("rate"), whole(s.rate));
  for (const b of document.querySelectorAll("[data-saving]")) put(b, s.saving ? whole(s.saving[b.dataset.saving]) : "–");
}

let live;
let heard = performance.now();
function lostTouch(why) {
  if (latest) showTally(latest, false);
  showNothing("unknown");
  document.body.dataset.phase = "old";
  latest = null; // No button works until we hear from the server again.
  showBlocked();
  const old = $("sent").textContent === "–" ? "" : " The totals below are old.";
  setNow("bad", `${why}${old} Trying again.`);
}
function connect() {
  live?.close();
  live = new EventSource("/live");
  live.onmessage = (event) => {
    heard = performance.now();
    show(JSON.parse(event.data));
  };
  live.onerror = () => {
    // The browser tries again by itself, unless the server turned us away.
    const refused = live.readyState === EventSource.CLOSED;
    lostTouch(refused ? "Too many people are watching." : "This page lost touch with the server.");
    if (refused) setTimeout(() => document.hidden || connect(), 5000);
  };
}
setInterval(() => {
  if (latest && performance.now() - heard > 3000) lostTouch("The server has gone quiet.");
}, 1000);
// A hidden tab gives its connection back, so six open tabs cannot block the buttons.
document.addEventListener("visibilitychange", () => {
  live?.close();
  if (!document.hidden) connect();
});
if (!document.hidden) connect();
