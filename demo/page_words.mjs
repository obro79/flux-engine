// Runs page.js without a browser and prints what a visitor would read.
//   node demo/page_words.mjs < states
// One state from the server per line. A line saying "gone" means the connection was lost.
// tests/demo.py uses this to check the wording. It cannot check how anything looks.
import { readFileSync } from "node:fs";

// Just enough of a page for page.js: nested boxes with text in them.
class Box {
  kids = [];
  dataset = {};
  words = "";
  clientWidth = 300;
  clientHeight = 96;
  get textContent() {
    return this.words + this.kids.map((k) => k.textContent).join(" ");
  }
  set textContent(words) {
    this.words = String(words);
    this.kids = [];
  }
  get rows() {
    return this.kids;
  }
  get cells() {
    return this.kids;
  }
  append(...boxes) {
    this.kids.push(...boxes);
    for (const b of boxes) b.parent = this;
  }
  prepend(box) {
    this.kids.unshift(box);
    box.parent = this;
  }
  insertRow() {
    this.append(new Box());
    return this.kids.at(-1);
  }
  insertCell() {
    return this.insertRow();
  }
  deleteRow() {
    this.kids.pop();
  }
  replaceWith(box) {
    this.parent.kids[this.parent.kids.indexOf(this)] = box;
    box.parent = this.parent;
  }
  remove() {
    this.parent.kids.splice(this.parent.kids.indexOf(this), 1);
  }
  querySelector() {
    return (this.state ??= new Box()); // The page only ever asks for a part's ".state".
  }
  setAttribute() {}
  addEventListener() {}
}
const boxes = {};
const box = (id) => (boxes[id] ??= new Box());
const saving = [new Box(), new Box()];
saving.forEach((b, i) => (b.dataset.saving = i));
globalThis.document = {
  body: new Box(),
  getElementById: box,
  createElement: () => new Box(),
  querySelectorAll: (what) => (what === "[data-saving]" ? saving : []),
  addEventListener() {},
};
globalThis.matchMedia = () => ({ matches: false });
globalThis.setInterval = () => {};
let line;
globalThis.EventSource = class {
  static CLOSED = 2;
  constructor() {
    line = this;
  }
  close() {}
};

await import("./page.js");
const toned = (id) => [box(id).textContent, box(id).dataset.tone];
for (const state of readFileSync(0, "utf8").trim().split("\n")) {
  if (state === "gone") line.onerror();
  else line.onmessage({ data: state });
  const read = { now: toned("now"), sent: toned("sent"), lost: toned("lost"), wrong: toned("wrong"), cost: toned("cost") };
  for (const part of ["partA", "partB", "partEngine"]) read[part] = box(part).querySelector().textContent;
  for (const id of ["checked", "behind", "rate", "costNote", "bookAge"]) read[id] = box(id).textContent;
  console.log(JSON.stringify({ ...read, saving: saving.map((b) => b.textContent), lines: box("faults").kids.map((k) => k.textContent) }));
}
