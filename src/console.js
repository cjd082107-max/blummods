// "Console" games: games with a developer console that runs batch files (Fallout 4, Skyrim...).
// No mod is installed. For each game action BlumMods writes the console lines to <game folder>\<bat>.txt,
// then opens the console, types "bat <bat>", presses Enter and closes it (Carter, 2026-12-03).
//
// A console action in plugin.json looks like:
//   { "id": "spawn_mythic", "params": [{ "id": "count", ... }],
//     "commands": ["player.placeatme 001423AD {count}"] }
// Optional:
//   "pick": ["001423A7", "001423A8"]     -> {pick} is one of these at random
//   "choices": [["line", "line"], ["line"]] -> one of these groups of lines, at random, runs after "commands"
//   "timed": { "param": "seconds", "key": "god", "label": "INVINCIBILITY", "on": ["tgm"], "off": ["tgm"] }
//       optional "event": "jail" -> io.event("jail", true) at the start and io.event("jail", false) at the end
//       io.timer(key, label, seconds) is told when it starts, gets more time, and ends (seconds 0), so the game
//       can show a countdown (Carter, 2026-12-04: every timed event gets an on-screen timer).
//       on runs once when the effect starts, off when the time is up; more gifts add more time.
//   "gun": { "guns": [{ "weapon": "00004822", "name": "10mm", "parts": { "receiver": [...], "barrel": [...] } }], "ammo": 60 }
//       one random gun plus one random part for each of ITS slots (only parts made for that gun: forced
//       foreign parts glitched, Carter 2026-12-04). Needs io.gun({ weapon, mods, ammo }) (the F4SE mod).
//   "custom": [{ "name": "Nuke Buckshot Pistol", "weapon": "00004822", "mods": [...], "ammo": 40,
//                "tweak": { "projectile": "000E6B2F", "projectiles": 12, "speed": 0, "damage": 0 } }]
//       one of these custom modded guns, named; the mod applies the tweak and re-applies it after loads.

const SAFE_LINE = /^[\w .:{}+-]{1,160}$/;

function clamp(v, min, max) { v = Number(v); if (!Number.isFinite(v)) v = min; return Math.min(max, Math.max(min, v)); }

// The value of every param, clamped to its range, defaults filled in. Whole numbers only.
function paramValues(act, params = {}) {
  const out = {};
  for (const p of act.params || []) out[p.id] = Math.round(clamp(params[p.id] ?? p.default, p.min ?? 0, p.max ?? 1e9));
  return out;
}

// Fill {param} and {pick}; drop any line that isn't plain console text afterwards.
function fill(lines, values, pick) {
  return (lines || []).map((l) => String(l).replace(/\{(\w+)\}/g, (_, k) => (k === 'pick' ? pick : values[k] ?? ''))).filter((l) => SAFE_LINE.test(l) && !/[{}]/.test(l));
}

class ConsoleRunner {
  // io: { write(lines) -> Promise, keys(seq) -> Promise, now() -> ms, setTimer(fn, ms) -> handle, clearTimer(h), random() -> 0..1, log(text, level) }
  constructor(io) {
    this.io = io;
    this.pending = [];
    this.busy = false;
    this.timed = new Map(); // key -> { until, timer, off }
  }

  // Runs one game action. Returns a short description for the feed.
  run(act, params) {
    const v = paramValues(act, params);
    const pick = act.pick && act.pick.length ? act.pick[Math.floor(this.io.random() * act.pick.length) % act.pick.length] : '';
    if (act.timed) return this.runTimed(act, v, pick);
    if (act.gun && act.gun.guns && act.gun.guns.length && this.io.gun) return this.runGun(act.gun);
    if (act.custom && act.custom.length && this.io.gun) return this.runCustom(act.custom);
    const group = act.choices && act.choices.length ? act.choices[Math.floor(this.io.random() * act.choices.length) % act.choices.length] : [];
    const lines = fill([...(act.commands || []), ...group], v, pick);
    if (!lines.length) return 'nothing to run';
    this.queue(lines);
    return lines.join(' ; ');
  }

  // One random gun, then one random part for every slot that gun has (only parts made for it).
  runGun(g) {
    const one = (list) => list[Math.floor(this.io.random() * list.length) % list.length];
    const gun = one(g.guns);
    const mods = Object.values(gun.parts || {}).filter((l) => l && l.length).map(one);
    try { this.io.gun({ weapon: gun.weapon, mods, ammo: g.ammo ?? 60 }); } catch (e) { this.io.log(`Random gun failed: ${e.message}`, 'warn'); }
    return `${gun.name || gun.weapon} + ${mods.length} parts`;
  }

  // One of the custom modded guns (named, with the mod's tweaks on top of its parts).
  runCustom(list) {
    const c = list[Math.floor(this.io.random() * list.length) % list.length];
    try { this.io.gun({ weapon: c.weapon, mods: c.mods, ammo: c.ammo, name: c.name, tweak: c.tweak }); } catch (e) { this.io.log(`Modded gun failed: ${e.message}`, 'warn'); }
    return c.name;
  }

  runTimed(act, v, pick) {
    const t = act.timed;
    const key = t.key || act.id;
    const ms = clamp(v[t.param || 'seconds'], 1, 3600) * 1000;
    const now = this.io.now();
    const cur = this.timed.get(key);
    if (cur) { // already on: add time
      cur.until += ms;
      this.io.clearTimer(cur.timer);
      cur.timer = this.io.setTimer(() => this.endTimed(key), cur.until - now);
      this.tellTimer(key, cur.label, (cur.until - now) / 1000);
      return `+${Math.round(ms / 1000)}s (${Math.round((cur.until - now) / 1000)}s left)`;
    }
    const off = fill(t.off, v, pick);
    const label = String(t.label || act.label || key).toUpperCase();
    const entry = { until: now + ms, off, timer: null, label, event: t.event || '' };
    entry.timer = this.io.setTimer(() => this.endTimed(key), ms);
    this.timed.set(key, entry);
    this.queue(fill(t.on, v, pick));
    this.tellEvent(entry.event, true);
    this.tellTimer(key, label, ms / 1000);
    return `on for ${Math.round(ms / 1000)}s`;
  }

  endTimed(key) {
    const e = this.timed.get(key);
    if (!e) return;
    this.timed.delete(key);
    this.queue(e.off);
    this.tellEvent(e.event, false);
    this.tellTimer(key, e.label, 0);
  }

  // A timed effect the mod runs itself ("event": "jail"): told on at the start, off at the end.
  tellEvent(name, on) { if (!name) return; try { if (this.io.event) this.io.event(name, on); } catch (e) { this.io.log(`${name} failed: ${e.message}`, 'warn'); } }

  tellTimer(key, label, seconds) { try { if (this.io.timer) this.io.timer(key, label, Math.max(0, Math.round(seconds))); } catch { /* the display is optional */ } }

  // Ends every timed effect now (the game was closed or another game was picked).
  clearTimed() { for (const [, e] of this.timed) this.io.clearTimer(e.timer); this.timed.clear(); }

  queue(lines) {
    if (!lines.length) return;
    this.pending.push(...lines);
    this.flush();
  }

  // Everything that arrived while the console was busy goes in the next single run.
  async flush() {
    if (this.busy || !this.pending.length) return;
    this.busy = true;
    try {
      while (this.pending.length) {
        const lines = this.pending.splice(0, 200);
        try { await this.io.write(lines); if (this.io.keys) await this.io.keys(lines); }
        catch (e) { this.io.log(`Console run failed: ${e.message}`, 'warn'); }
      }
    } finally { this.busy = false; }
  }
}

module.exports = { ConsoleRunner, paramValues, fill, SAFE_LINE };
