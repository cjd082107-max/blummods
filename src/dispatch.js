// Runs the jobs that triggers fire.
// Jobs that press keys share one line, because there is one keyboard. Every other job (game actions, alerts,
// sounds) starts on its own at once, so one viewer's long combo never holds back another viewer's gift.
// Before 1.16 everything shared the one line with a 250 ms gap per combo step: a busy stream fell seconds
// behind, and past 400 waiting jobs new gifts were thrown away (Carter, 2026-11-28: "some gifts didn't register").
const wait = (ms) => new Promise((r) => setTimeout(r, ms));

class Dispatcher {
  constructor({ run, onCount = () => {}, onDrop = () => {}, sleep = wait, maxLine = 400, maxLive = 5000 }) {
    Object.assign(this, { run, onCount, onDrop, sleep, maxLine, maxLive });
    this.line = []; this.running = false; this.live = new Set();
  }
  get pending() { return this.line.length + this.live.size; }
  static needsLine(actions) { return (actions || []).some((a) => a.kind === 'key'); }

  // job: { name, actions, ev }. gap: pause after it when it is on the key line. delay: start later (combo spacing).
  add(job, { gap = 0, delay = 0 } = {}) {
    if (Dispatcher.needsLine(job.actions)) {
      if (this.line.length >= this.maxLine) { this.onDrop(job, 'the key-press line is full'); return false; }
      this.line.push({ ...job, gap });
      this.onCount(this.pending);
      this.pump();
      return true;
    }
    if (this.live.size >= this.maxLive) { this.onDrop(job, 'too many actions are running at once'); return false; }
    const entry = { timer: null };
    this.live.add(entry);
    this.onCount(this.pending);
    entry.timer = setTimeout(async () => {
      entry.timer = null;
      try { await this.run(job); } catch (e) { this.onDrop(job, 'it failed: ' + e.message); }
      this.live.delete(entry);
      this.onCount(this.pending);
    }, Math.max(0, delay));
    return true;
  }

  async pump() {
    if (this.running) return;
    this.running = true;
    while (this.line.length) {
      const job = this.line.shift();
      this.onCount(this.pending);
      try { await this.run(job); } catch (e) { this.onDrop(job, 'it failed: ' + e.message); }
      if (job.gap && this.line.length) await this.sleep(job.gap);
    }
    this.running = false;
    this.onCount(this.pending);
  }

  // "Stop queued actions": drops everything that hasn't started yet.
  clear() {
    this.line.length = 0;
    for (const e of [...this.live]) if (e.timer) { clearTimeout(e.timer); this.live.delete(e); }
    this.onCount(this.pending);
  }
}

module.exports = { Dispatcher };
