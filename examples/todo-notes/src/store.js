// The durable store: one JSON document on disk, rewritten per mutation.
// If you outgrow it, pikodb (see test/vendor/) is the
// next rung — atomic write+rename+fsync lives there, not here.
//
// This class is also the demo's tour of Mikro's class tier: instance fields,
// a static field stamped by a static block, and a computed generator method
// implementing the well-known @@iterator protocol.

import { existsSync, readFileSync, writeFileSync, mkdirSync } from "node:fs";
import { dirname } from "node:path";

const SEEN_CAP = 500; // webhook idempotency window, persisted with the doc

export class Store {
  static SCHEMA_VERSION;
  static {
    // Runs once at class creation — interleaved with static elements in
    // source order, `this` bound to the class. The static-block shape.
    this.SCHEMA_VERSION = 1;
  }

  seq = 0;
  todos = [];
  seen = [];

  constructor(file) {
    this.file = file;
    this.load();
  }

  *[Symbol.iterator]() {
    for (const todo of this.todos) yield todo;
  }

  load() {
    if (!existsSync(this.file)) return;
    let raw;
    try {
      raw = JSON.parse(readFileSync(this.file, "utf8"));
    } catch (err) {
      throw new Error(`todo-notes: cannot parse data file ${this.file}: ${err.message}`);
    }
    this.seq = Number.isInteger(raw.seq) ? raw.seq : 0;
    this.todos = Array.isArray(raw.todos) ? raw.todos : [];
    this.seen = Array.isArray(raw.seen) ? raw.seen : [];
  }

  save() {
    mkdirSync(dirname(this.file), { recursive: true });
    writeFileSync(
      this.file,
      JSON.stringify({ seq: this.seq, todos: this.todos, seen: this.seen.slice(-SEEN_CAP) })
    );
  }

  add(source, text) {
    this.seq += 1;
    const todo = { id: this.seq, source, text, done: false };
    this.todos.push(todo);
    this.save();
    return todo;
  }

  markDone(id) {
    const todo = this.todos.find((entry) => entry.id === id);
    if (!todo) return undefined;
    if (!todo.done) {
      todo.done = true;
      this.save();
    }
    return todo;
  }

  seenBefore(key) {
    return this.seen.includes(key);
  }

  remember(key) {
    this.seen.push(key);
    if (this.seen.length > SEEN_CAP) this.seen = this.seen.slice(-SEEN_CAP);
  }
}
