// Runs page.js without a browser and prints what a visitor would read.
//   node live/page_words.mjs < steps
// Each line is a step: a state from the server, a number of milliseconds to wait, or "gone" for a
// lost connection. tests/live.py uses this. It cannot check how anything looks.
import { readFileSync } from "node:fs";

// Just enough of a page for page.js.
class Box {
  textContent = "";
  dataset = {};
  children = [];
  style = { setProperty() {} };
  #found = {};
  constructor(parent) {
    this.parentNode = parent;
  }
  get rows() {
    return this.children;
  }
  get cells() {
    return this.children;
  }
  get tBodies() {
    return [this.querySelector("tbody")];
  }
  set innerHTML(html) {
    this.children = [...html.matchAll(/<\w/g)].map(() => new Box(this));
  }
  appendChild(box) {
    this.children.push(box);
    return box;
  }
  insertRow() {
    return this.appendChild(new Box(this));
  }
  insertCell() {
    return this.insertRow();
  }
  querySelector(what) {
    return (this.#found[what] ??= new Box(this));
  }
}
const page = new Box();
globalThis.document = {
  body: new Box(),
  getElementById: (id) => page.querySelector(id),
  querySelector: (what) => page.querySelector(what),
  createElement: () => new Box(),
  addEventListener() {},
};
let line;
globalThis.EventSource = class {
  constructor() {
    line = this;
  }
};
await import("./page.js");

const text = (id) => page.querySelector(id).textContent;
const table = (id) => page.querySelector(id).tBodies[0].rows.map((row) => row.cells.map((cell) => cell.textContent));
const parts = (id) => page.querySelector(id).children.map((part) => [part.dataset.tone, ...part.children.map((x) => x.textContent)]);
const moment = (id) => [page.querySelector(id).dataset.tone, ...["b", "p"].map((x) => page.querySelector(id).querySelector(x).textContent)];
for (const step of readFileSync(0, "utf8").trim().split("\n").map((x) => JSON.parse(x))) {
  if (step === "gone") line.onerror();
  else if (typeof step === "number") await new Promise((done) => setTimeout(done, step));
  else line.onmessage({ data: JSON.stringify(step) });
  const read = { phase: document.body.dataset.phase, venues: table("venues"), book: table("book"), trades: table("trades") };
  for (const id of ["status", "cost", "delay-half", "delay-most", "messages", "checked", "wrong", "took-half", "took-most", "orders"]) read[id] = text(id);
  read.alarm = page.dataset.tone === "bad"; // In this small page the line about wrong answers sits in the page itself.
  for (const side of ["recorder", "leader"]) read[side] = { parts: parts(`${side}-parts`), moment: moment(`${side}-moment`) };
  console.log(JSON.stringify(read));
}
process.exit(); // A timer of the page may still run.
