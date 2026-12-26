// Shows what the server found out. A missing number stays a dash: nothing here fills one in.
const $ = (id) => document.getElementById(id);
const whole = (n) => Math.round(n).toLocaleString("en-US");
const seconds = (ms) => (ms < 9950 ? `${(ms / 1000).toFixed(2)} s` : `${(ms / 1000).toFixed(1)} s`);
const time = (t) => t?.replace(/^0/, "") ?? "–";
function put(node, text) {
  if (node.textContent !== text) node.textContent = text;
}
function tag(name, text, cls) {
  const node = document.createElement(name);
  node.textContent = text;
  if (cls) node.className = cls;
  return node;
}
const upper = (s) => s[0].toUpperCase() + s.slice(1);

let latest = null;

// The three numbers at the top.

function tally(id, value, rest, tone, note) {
  const node = $(id);
  if (node.dataset.shown !== value + rest) {
    node.dataset.shown = value + rest;
    node.replaceChildren(value, ...(rest ? [tag("span", ` ${rest}`)] : []));
  }
  node.dataset.tone = tone;
  put($(`${id}Note`), note);
}
// "good" from the server means: checked after the last fault, and not long ago.
const AGE = { good: "", part: "", old: ". This check is old", before: ". Not checked since the last fault" };
const WHAT = { answers: "answers", prices: "prices", logs: "both logs" };
const BEHIND = { logs: "One copy was away, so the two logs only up to", prices: "Prices only up to" };
const named = (parts) => upper(parts.map((k) => WHAT[k]).join(", ") || "–");
function showTally(s) {
  const { lost, stops, checked, broken } = s;
  const wait = s.real ? "Checked at the end of the day" : "Not checked yet";
  const tone = (c) => (c.sure === "good" && !broken ? "good" : "old");
  if (lost) tally("lost", whole(lost.orders), `of ${whole(lost.of)}`, lost.orders ? "bad" : tone(lost), `Up to ${time(lost.upto)}${AGE[lost.sure]}`);
  else tally("lost", "–", "", "", wait);
  if (stops && checked) {
    const some = stops.count === 1 ? "1 stop" : `${stops.count} stops`;
    const age = AGE[stops.sure];
    // A stop that goes on is longer than anything the checker can know.
    if (s.phase === "playing" && s.silent_ms > Math.max(150, stops.longest_ms)) tally("stop", seconds(s.silent_ms), "so far", s.silent_ms > s.allow_ms ? "bad" : "old", "Going on right now");
    else if (stops.count) tally("stop", seconds(stops.longest_ms), "", stops.longest_ms > s.allow_ms ? "bad" : tone(stops), `${some} so far. From the last answer to the next${age}`);
    else tally("stop", "None", "", tone(stops), `Up to ${time(checked.upto)}${age}`);
    const behind = checked.behind ?? {};
    const parts = Object.keys(WHAT).filter((k) => checked[k] && !behind[k]);
    const notes = Object.entries(behind).map(([k, t]) => `. ${BEHIND[k]} ${time(t)}`);
    tally("checked", broken ? "A mistake" : named(parts), "", broken ? "bad" : parts.length === 3 ? tone(checked) : "old", broken ?? `Up to ${time(checked.upto)}${age}${notes.join("")}`);
  } else {
    tally("stop", "–", "", "", wait);
    tally("checked", broken ? "A mistake" : "–", "", broken ? "bad" : "", broken ?? wait);
  }
}
function showFinal(s) {
  const v = s.verdict;
  if (v.of === undefined) return;
  const known = v.word === "KEPT" || v.word === "STOPPED";
  tally("lost", whole(v.lost), `of ${whole(v.of)}`, v.lost ? "bad" : known ? "good" : "old", "The whole day");
  const some = v.stops === 1 ? "1 stop" : `${v.stops} stops`;
  tally("stop", v.stops ? seconds(v.longest_ms) : "None", "", v.longest_ms > s.allow_ms ? "bad" : known ? "good" : "old", `${some}. This day allows ${seconds(s.allow_ms)}`);
  tally("checked", named(Object.keys(WHAT).filter((k) => v[k])), "", v.word === "BROKEN" ? "bad" : known ? "good" : "old", `${whole(v.answers)} messages to traders and ${whole(v.prices)} price changes`);
}

// The bars.

const MARK = { kill: "killed", freeze: "frozen" };
let drawn = null;
function showBars(b, asked) {
  if (!b || !b.counts.length) return;
  drawn = b;
  const last = b.marks.length > 0;
  put($("chartTitle"), last ? "Answers to orders, around the last fault" : "Answers to orders, just now");
  const box = $("bars");
  const w = box.clientWidth;
  const h = box.clientHeight;
  const each = w / b.of;
  // The orders that had to wait are all answered at once. That bar would flatten all others, so it is cut and says so.
  const some = b.counts.filter((n) => n > 0).sort((x, y) => x - y);
  const top = Math.max(4, (some[Math.floor(some.length / 2)] ?? 1) * 4);
  const cut = b.counts.some((n) => n > top);
  const waited = b.marks.some((m) => m.what === "again") ? " After a stop, that is orders that had waited, answered at once." : "";
  put($("chartNote"), `Each bar is ${b.step_ms} ms.${cut ? ` A bar in the other color is too tall to draw in full.${waited}` : ""}`);
  let out = "";
  b.counts.forEach((n, i) => {
    if (!n) return;
    const high = Math.max(2, (Math.min(n, top) / top) * (h - 6));
    out += `<rect class="${n > top ? "over" : ""}" x="${(i * each).toFixed(2)}" y="${(h - high).toFixed(1)}" width="${Math.max(1, each - (each > 5 ? 2 : 1)).toFixed(2)}" height="${high.toFixed(1)}"/>`;
  });
  box.innerHTML = out; // Numbers only. Nothing from outside reaches this.
  const label = (m) => (m.what === "again" ? "answers again" : `${m.to} ${MARK[m.what]}`);
  $("marks").replaceChildren(
    ...b.marks.map((m, i) => {
      const node = tag("span", label(m));
      const at = (m.at_ms / b.step_ms) * each;
      const near = (o) => o && Math.abs(m.at_ms - o.at_ms) < b.of * b.step_ms * (w < 600 ? 0.42 : 0.16);
      const right = at > w * 0.6 || (at > 88 && near(b.marks[i + 1])); // Two close together point away from each other.
      if (right) node.className = "left";
      node.style[right ? "right" : "left"] = `${right ? w - at : at}px`;
      if (near(b.marks[i - 1])) node.classList.add("lower");
      return node;
    }),
  );
  box.setAttribute("aria-label", asked ?? `${whole(b.counts.reduce((x, y) => x + y, 0))} answers in ${b.counts.length} bars of ${b.step_ms} ms. ${b.marks.map(label).join(", then ")}`);
}
$("plot").addEventListener("pointermove", (e) => {
  if (!drawn) return;
  const box = $("bars").getBoundingClientRect();
  const i = Math.floor(((e.clientX - box.left) / box.width) * drawn.of);
  const n = drawn.counts[i];
  $("tip").hidden = n === undefined;
  if (n === undefined) return;
  const zero = drawn.marks[0]?.at_ms;
  const from = zero === undefined ? "" : `${whole(i * drawn.step_ms - zero)} ms from the fault: `;
  put($("tip"), `${from}${n === 1 ? "1 answer" : `${n} answers`}`);
  const x = Math.min(e.clientX - box.left + 10, box.width - $("tip").offsetWidth);
  $("tip").style.left = `${Math.max(0, x)}px`;
});
$("plot").addEventListener("pointerleave", () => ($("tip").hidden = true));

// Who is alive, and the line that says what is going on.

const STATE = {
  leading: ["Leading", "good"], alone: ["Leading, alone", "mend"], following: ["Following", "good"], returning: ["Catching up", "mend"], waiting: ["Waiting, nobody leads", "mend"],
  dead: ["Dead", "bad"], frozen: ["Frozen", "bad"], working: ["Working", "good"], starting: ["Starting", "mend"], off: ["Not running", ""],
}; // prettier-ignore
function showParts(parts) {
  parts.forEach((state, i) => {
    const [label, tone] = STATE[state];
    $(`part${i}`).dataset.tone = tone;
    put($(`part${i}`).querySelector(".state"), label);
  });
}
const NAMES = ["Copy 0", "Copy 1", "The witness"];
function now(s) {
  const { parts, silent_ms: silent } = s;
  const gone = NAMES.filter((_, i) => parts[i] === "dead" || parts[i] === "frozen");
  const is = (i) => (parts[i] === "dead" ? "dead" : "frozen");
  const says = NAMES.map((name, i) => (gone.includes(name) ? `${name} is ${is(i)}.` : "")).filter(Boolean).join(" ");
  if (silent > 150 && gone.length) {
    const both = gone.length > 1 && gone.includes("The witness");
    return ["bad", `${says} Nobody has been answered for ${seconds(silent)}.${both ? " The copy that is left cannot know if it may go on alone, so it waits." : ""}`];
  }
  const leads = parts.findIndex((p) => p === "leading" || p === "alone");
  if (gone.length && leads >= 0) return ["mend", `${says} ${NAMES[leads]} answers the orders.`];
  if (gone.length) return ["mend", says];
  if (parts.includes("returning")) return ["mend", "A copy is catching up with the log."];
  if (silent > 1000) return ["mend", `All three work, but nobody has been answered for ${seconds(silent)}.`];
  const losing = s.faults?.find((f) => f.what === "lose" && f.came && !f.over);
  if (losing) return ["mend", `All three work. Some ${losing.to} are being thrown away on their way out.`];
  const last = s.faults?.find((f) => f.came);
  if (!last) return ["good", "Everything works. Break something."];
  if (last.what === "kill" && last.again_ms) return ["good", `All three work again. After the last kill, the next answer came in ${seconds(last.again_ms)}.`];
  return ["good", "All three work."];
}

// What was broken, and the proof from outside.

const DONE = { kill: "Killed", freeze: "Froze", lose: "Lost" };
const TRIED = { kill: "Tried to kill", freeze: "Tried to freeze", lose: "Tried to lose" };
function showFaults(faults) {
  $("empty").hidden = faults.length > 0;
  $("faults").replaceChildren(
    ...faults.slice(0, 12).map((f) => {
      const item = document.createElement("li");
      item.append(tag("time", time(f.clock)), tag("b", `${(f.came ? DONE : TRIED)[f.what]} ${f.to}${f.planned ? ", planned" : ""}`));
      const parts = [f.proof ? upper(f.proof) : !f.came ? `No proof: ${f.why ?? "nothing shows that it happened"}` : "Going on"];
      if (f.again_ms) parts.push(`the next answer from a new leader came after ${seconds(f.again_ms)}`);
      item.append(tag("p", `${parts.join(". Then ")}.`, f.came ? "" : "bad"));
      return item;
    }),
    ...(faults.length > 12 ? [tag("li", `And ${faults.length - 12} before that. All of them are in the file.`)] : []),
  );
}

// The last word.

const MEANS = {
  KEPT: ["good", "Every promise was checked, and every one held."],
  STOPPED: ["mend", "Nothing untrue was said and nothing was lost. But trading stood still for longer than this day allows."],
  BROKEN: ["bad", "A promise did not hold."],
  "NOT KNOWN": ["mend", "Something could not be checked, so nobody can say how this went."],
};
function showVerdict(v) {
  $("verdict").hidden = !v;
  if (!v) return;
  const [tone, means] = v.began ? MEANS[v.word] : ["mend", "This day did not begin, so nothing was broken and nothing checked."];
  $("verdict").dataset.tone = tone;
  put($("word"), v.began ? v.word : "Not started");
  $("why").replaceChildren(tag("p", means), ...(v.word === "KEPT" ? [] : v.why.map((w) => tag("p", `${upper(w)}.`))));
}

// Pressing things.

let hush;
function refuse(text) {
  clearTimeout(hush);
  $("refused").textContent = text;
  hush = setTimeout(() => ($("refused").textContent = ""), 5000);
}
function blocked(button) {
  if (!latest) return "This page has no live connection yet. Try again in a moment.";
  const { what } = button.dataset;
  if (what === "again") return "";
  if (latest.phase === "over" || latest.phase === "failed") return "This day is over. Start one above.";
  if (latest.phase !== "playing" || !latest.clock) return "Nothing is being played yet. Try again in a moment.";
  if (what !== "lose" && (latest.busy || latest.parts.some((p) => !["leading", "following", "working"].includes(p)))) return "The exchange is still recovering from the last one. Try again in a moment.";
  return "";
}
const showBlocked = () => document.querySelectorAll("[data-what]").forEach((b) => b.setAttribute("aria-disabled", String(Boolean(blocked(b)))));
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

function setNow([tone, text]) {
  $("now").dataset.tone = tone;
  put($("now"), text);
}
function show(s) {
  latest = s;
  document.body.dataset.phase = s.phase;
  showBlocked();
  put($("day"), s.day ?? "–");
  $("real").hidden = !s.real;
  put($("whose"), s.real ? "the recorded orders of a real one" : "the orders of a made-up trading day");
  put($("clock"), time(s.clock));
  $("part").firstElementChild.style.width = `${(s.part ?? 0) * 100}%`;
  put($("speed"), s.speed ? `Market time, until ${time(s.to)}. Speed asked ${s.speed.toFixed(1)}, reached ${s.reached?.toFixed(1) ?? "–"}` : "Market time");
  const running = s.phase === "playing" && s.clock;
  showParts(running || s.phase === "judging" ? s.parts : ["off", "off", "off"]);
  showFaults(s.faults ?? []);
  put($("scenario"), s.scenario ?? "");
  showVerdict(s.verdict);
  showTally(s);
  showBars(s.bars);
  if (running) return setNow(now(s));
  if (s.phase === "judging") return setNow(["wait", "The day is over. The checker goes through all of it once more."]);
  if (s.verdict) {
    showFinal(s);
    return setNow([MEANS[s.verdict.word][0], s.verdict.began ? `The day is over: ${s.verdict.word}.` : "The day did not begin."]);
  }
  setNow(["wait", "Writing the day and starting the exchange. This takes a few seconds."]);
}

let live;
let heard = performance.now();
function lostTouch(why) {
  if (latest) {
    showParts(["off", "off", "off"]);
    for (const id of ["lost", "stop", "checked"]) if ($(id).dataset.tone === "good") $(id).dataset.tone = "old";
  }
  latest = null; // No button works until we hear from the server again.
  showBlocked();
  setNow(["bad", `${why} What you see is old. Trying again.`]);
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
  if (latest?.phase === "playing" && performance.now() - heard > 3000) lostTouch("The server has gone quiet.");
}, 1000);
// A hidden tab gives its connection back, so six open tabs cannot block the buttons.
document.addEventListener("visibilitychange", () => {
  live?.close();
  if (!document.hidden) connect();
});
addEventListener("resize", () => showBars(drawn));
if (!document.hidden) connect();
