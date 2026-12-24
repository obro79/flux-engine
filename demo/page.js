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

function problems(s) {
  const out = [];
  const { A, B, engine } = s.parts;
  const covered = (other) => (other === "ok" ? " is still saving every message." : " has trouble too.");
  for (const [me, state, twin, other] of [["A", A, "B", B], ["B", B, "A", A]]) {
    if (state === "ok" || (me === "B" && A === B)) continue;
    const both = A === B;
    const who = both ? "Both recorders" : `Recorder ${me}`;
    const rest = both ? " Messages sent now are lost for good." : ` Recorder ${twin}${covered(other)}`;
    if (state === "dead") out.push(["bad", `${who} ${both ? "are" : "is"} dead.${rest}`]);
    else if (state === "returning") out.push(["mend", `${who} ${both ? "are" : "is"} coming back.${both ? "" : rest}`]);
    else if (state === "cut") out.push(["bad", `Feed ${me} is cut.${rest}`]);
    else if (state === "damage") out.push(["bad", `Feed ${me} sent a damaged message, so it is reconnecting.${rest}`]);
    else if (both) out.push(["bad", "Both feeds dropped the same messages. Those are lost for good."]);
    else out.push(["mend", `Feed ${me} dropped messages. It is asking for a fresh copy.${rest}`]);
  }
  if (engine === "dead") out.push(["bad", "The engine is dead, so prices have stopped. Both recorders are still running."]);
  else if (engine === "frozen") out.push(["bad", "The engine is frozen, so prices are old. Both recorders are still running."]);
  else if (s.busy.includes("engine")) out.push(["mend", "The engine is catching up."]);
  // Only claim the recorders are fine while the engine is down if they are.
  if (engine !== "ok" && (A !== "ok" || B !== "ok")) out.at(-1)[1] = `The engine is ${engine}, so prices have stopped.`;
  return out;
}

// For a few seconds after the proof arrives, the top line gives the result.
const ended = new Map(); // fault id -> when this page first saw its proof
function outcome(faults) {
  const f = faults[0];
  if (!f?.proof) return null;
  if (!ended.has(f.id)) ended.set(f.id, open.has(f.id) ? performance.now() : -Infinity);
  if (performance.now() - ended.get(f.id) > 12_000) return null;
  const { lost_here: lost, answers_wrong: wrong } = f.proof;
  if (lost > 0) return ["bad", `${whole(lost)} messages were lost for good. Neither recorder got them.`];
  if (f.failed || wrong) return ["bad", "Something went wrong. The history below has the details."];
  const back = f.recovered_ms ? `Recovered in ${span(f.recovered_ms)}. ` : "Recovered. ";
  return ["good", `${back}Every message was checked and none were lost.`];
}
// Faults that finished before this page opened are history, not news.
const open = new Set();

function showNow(s) {
  for (const f of s.faults) if (f.step !== "done") open.add(f.id);
  const wrong = problems(s);
  const checking = s.faults.find((f) => f.step === "checking");
  let tone = "good";
  let text = "Nothing is broken right now.";
  if (wrong.length) {
    tone = wrong.some(([t]) => t === "bad") ? "bad" : "mend";
    text = wrong.map(([, t]) => t).join(" ");
  } else if (s.busy.includes("speed") && s.rate > 2000) {
    tone = "mend";
    text = `Sending ${whole(s.rate)} messages a second.`;
  } else if (checking) {
    text = "Working again. Checking every message to see if any were lost.";
  } else {
    const end = outcome(s.faults);
    if (end) [tone, text] = end;
  }
  $("now").dataset.tone = tone;
  put($("now"), text);
  const tones = { ok: ["Working", ""], dead: ["Dead", "bad"], cut: ["Feed cut", "bad"], damage: ["Reconnecting", "bad"], drop: ["Repairing", "mend"], returning: ["Coming back", "mend"], frozen: ["Frozen", "bad"] }; // prettier-ignore
  for (const [id, key] of [["partA", "A"], ["partB", "B"], ["partEngine", "engine"]]) {
    const mending = key === "engine" && s.parts.engine === "ok" && s.busy.includes("engine") && !checking;
    const [label, color] = mending ? ["Catching up", "mend"] : tones[s.parts[key]];
    $(id).dataset.tone = color;
    put($(id).querySelector(".state"), label);
  }
}

// The history.

function title(f) {
  const feeds = f.to === "both" ? "both feeds" : `feed ${f.to}`;
  return {
    kill: `Killed ${SPOKEN[f.to]}`,
    crash: `${NAME[f.to]} stopped by itself. Nobody pressed a button.`,
    freeze: "Froze the engine",
    cut: `Cut ${feeds}`,
    drop: `Dropped 100 messages on ${feeds}`,
    damage: `Damaged a message on ${feeds}`,
    rate: `Sped up to ${whole(Number(f.to))} messages a second`,
  }[f.what];
}

function recovery(f) {
  if (f.failed) return "It did not recover within 15 seconds.";
  const time = f.recovered_ms;
  if (f.what === "rate")
    return f.step === "broken" || !f.fastest
      ? "Running now."
      : `Ran for 10 seconds. The most a recorder saved in a second was ${whole(f.fastest)}. The furthest behind we saw the engine was ${span(f.worst_ms)}.`;
  const fed = ["cut", "drop", "damage"].includes(f.what);
  if (f.what === "drop" || (fed && f.within_ms)) {
    if (!f.within_ms) return "Repairing.";
    const noticed = f.noticed_ms ? `Noticed the gap after ${span(f.noticed_ms)}. ` : "";
    const its = f.to === "both" ? "each copy" : "its copy";
    return `${noticed}The next full reading of ${its}, done ${span(f.within_ms)} after the fault, found every price list good again.`;
  }
  if (fed)
    return time ? `Reconnected and saving again after ${span(time)}.` : "Reconnecting.";
  if (!f.down_ms) return f.what === "freeze" ? "Frozen for 2 seconds." : "Restarting in 2 seconds.";
  const held = f.what === "freeze" ? "Held still" : "Left dead";
  const back = f.what === "freeze" ? "Caught up" : f.to === "engine" ? "Giving prices again" : "Saving again";
  const from = f.what === "freeze" ? "being released" : "restarting";
  if (time) return `${held} for ${span(f.down_ms)} on purpose. ${back} ${span(time)} after ${from}.`;
  // The engine is what we time a recorder with. If it was not answering, the time is only a limit.
  if (f.within_ms) return `${held} for ${span(f.down_ms)} on purpose. ${back} within ${span(f.within_ms)} of ${from}.`;
  return "Coming back.";
}

function proof(f) {
  const p = f.proof;
  if (!p) return f.step === "done" ? ["wait", "No check finished, so there is no proof for this one."] : null;
  const answers = `${whole(p.answers_checked)} answers worked out again, ${p.answers_wrong ? whole(p.answers_wrong) : "none"} wrong.`;
  if (p.lost_here > 0)
    return ["bad", `${whole(p.lost_here)} messages lost. Neither recorder got them, so no copy exists, and the check says so instead of hiding it. ${answers}`]; // prettier-ignore
  const missed = { A: p.only_b, B: p.only_a }[f.to];
  const spare = missed && f.what !== "rate" ? ` Recorder ${f.to} has missed ${about(missed)} in this run and recorder ${f.to === "A" ? "B" : "A"} had every one.` : ""; // prettier-ignore
  return [p.answers_wrong ? "bad" : "good", `Checked ${whole(p.messages)} messages. None were lost by this.${spare} ${answers}`];
}

const drawn = new Map(); // id -> what is on the page, so finished lines are left alone.
function showFaults(faults) {
  const list = $("faults");
  $("empty").hidden = faults.length > 0;
  for (const f of faults.toReversed()) {
    const key = JSON.stringify(f);
    if (drawn.get(f.id)?.key === key) continue;
    const item = document.createElement("li");
    const time = tag("time", WHEN.format(f.at * 1000));
    time.dateTime = new Date(f.at * 1000).toISOString();
    item.append(time, tag("h3", title(f)), tag("p", recovery(f)));
    const [tone, words] = proof(f) ?? ["wait", f.step === "checking" ? "Checking every message." : ""];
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

function showTally(s) {
  const t = s.total;
  if (!t || (!s.check && !t.sent)) return;
  put($("sent"), whole(t.sent));
  put($("lost"), whole(t.lost));
  put($("wrong"), whole(t.wrong));
  $("lost").dataset.tone = t.lost ? "bad" : "good";
  $("wrong").dataset.tone = t.wrong ? "bad" : "good";
  const age = s.check ? `Last checked ${s.check.age_s.toFixed(0)} s ago. ` : "";
  put($("checked"), `${age}${whole(t.answers)} answers worked out again so far.`);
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
  const old = s.parts?.engine !== "ok";
  put($("costNote"), !s.cost ? "It will not guess when it has no copy it can trust." : old ? "Old price. The engine is not running." : "Cheapest way across four pretend exchanges."); // prettier-ignore
  if (!s.check) return;
  put($("bookAge"), `Buyers and sellers on one exchange, rebuilt from the recordings ${s.check.age_s.toFixed(1)} s ago.`);
  const { bids = [], asks = [] } = s.book ?? {};
  rows($("asks"), asks.toReversed());
  rows($("bids"), bids);
  const gap = $("gap").rows[0] ?? $("gap").insertRow();
  if (!gap.cells.length) gap.insertCell().colSpan = 2;
  const between = asks.length && bids.length ? ((asks[0][0] - bids[0][0]) / 1e8).toFixed(2) : null;
  put(gap.cells[0], between ? `Sellers above, buyers below, $${between} apart` : "No copy we can trust right now");
}

const past = [];
let charted = 0;
function showDelay(s) {
  const now = performance.now();
  const known = s.behind_ms !== undefined;
  put($("behind"), known ? span(s.behind_ms) : "–");
  if (known) past.push([now, s.behind_ms]);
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
  if (latest?.phase !== "running") return "Still starting. Try again in a moment.";
  const { what, to } = button.dataset;
  const parts = what === "rate" ? ["speed"] : to === "both" ? ["A", "B"] : [to];
  if (parts.some((p) => latest.busy.includes(p))) return "That part is still recovering. Try again in a moment.";
  if (["cut", "drop", "damage"].includes(what) && latest.busy.includes("engine")) return "The engine is down. Wait for it to come back.";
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
      });
      if (!reply.ok) refuse((await reply.json()).error);
    } catch {
      refuse("The server did not answer.");
    }
  });

function show(s) {
  latest = s;
  document.body.dataset.phase = s.phase;
  showTally(s);
  showFaults(s.faults ?? []);
  for (const b of document.querySelectorAll("[data-what]")) b.setAttribute("aria-disabled", String(Boolean(blocked(b))));
  if (s.phase !== "running") {
    $("now").dataset.tone = "wait";
    put($("now"), s.phase === "full" ? "This computer is low on disk space, so nothing can start." : "Starting a fresh run.");
    return;
  }
  showNow(s);
  showBook(s);
  showDelay(s);
  put($("rate"), whole(s.rate));
  for (const b of document.querySelectorAll("[data-saving]")) put(b, s.saving ? whole(s.saving[b.dataset.saving]) : "–");
}

const live = new EventSource("/live");
live.onmessage = (event) => show(JSON.parse(event.data));
live.onerror = () => {
  latest = null;
  $("now").dataset.tone = "bad";
  put($("now"), "This page lost touch with the server, so the numbers below are old. Trying again.");
  for (const b of document.querySelectorAll("[data-what]")) b.setAttribute("aria-disabled", "true");
};
