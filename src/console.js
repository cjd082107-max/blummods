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
//       optional "group": "speedmult", "priority": 2 -> effects that change the same thing. While a stronger one
//       of the group is on, a weaker one's "on" waits; when one ends while another of the group is still on,
//       the strongest remaining one's "on" runs again instead of the "off" (freeze beats super speed).
//       optional "shared": true -> the group is one switch several effects hold (god mode for Invincible and
//       Jail): "on" runs when the first starts, "off" when the last ends.
//   "toggle": { "key": "speed", "label": "SUPER SPEED", "on": [...], "off": [...] }
//       a switch (Carter 2026-12-07): one gift turns it ON, the next gift of that action turns it OFF. With the
//       F4SE mod, io.switches(state) sends the whole state ({ on: ["speed", ...], freeze, jail }) and the mod sets
//       exact values, so nothing stacks and a lost message can't leave a buff stuck: the app sends the state again
//       whenever the mod (re)connects. Without the mod (plain console), "on" / "off" lines run instead.
//   "timeoff": { "key": "jail", "param": "seconds" }
//       takes that many seconds off a running timed effect; at 0 it ends normally (Take time off jail).
//   "gun": { "guns": [{ "weapon": "00004822", "name": "10mm", "parts": { "receiver": [...], "barrel": [...] } }], "ammo": 60 }
//       one random gun plus one random part for each of ITS slots (only parts made for that gun: forced
//       foreign parts glitched, Carter 2026-12-04). Needs io.gun({ weapon, mods, ammo }) (the F4SE mod).
//   "custom": [{ "name": "Nuke Buckshot Pistol", "weapon": "00004822", "mods": [...], "ammo": 40,
//                "tweak": { "projectile": "000E6B2F", "projectiles": 12, "speed": 0, "damage": 0 } }]
//       one of these custom modded guns, named; the mod applies the tweak and re-applies it after loads.
//       No duplicates (Carter 2026-12-08): only guns he doesn't own are picked. The mod reports what he owns
//       (setOwnedGuns); a gun given here counts as owned at once. When he owns them all, nothing is given and
//       the game shows a pop-up.
//   "ungun": true
//       "Remove modded weapon": takes one random modded gun he owns (io.removeGun(name)), so it can be given again.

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
    this.switches = new Map(); // toggle key -> label, for the switches that are ON
    this.ownedGuns = new Set(); // custom gun names he has (reported by the mod)
  }

  // The mod's report of which custom guns he has (after connect, loads, gives and removes).
  setOwnedGuns(list) { this.ownedGuns = new Set((Array.isArray(list) ? list : []).filter((x) => typeof x === 'string').slice(0, 200)); }

  // Runs one game action. Returns a short description for the feed.
  run(act, params) {
    const v = paramValues(act, params);
    const pick = act.pick && act.pick.length ? act.pick[Math.floor(this.io.random() * act.pick.length) % act.pick.length] : '';
    if (act.toggle) return this.runToggle(act.toggle, act.id);
    if (act.timed) return this.runTimed(act, v, pick);
    if (act.timeoff) return this.runTimeOff(act.timeoff, v);
    if (act.gun && act.gun.guns && act.gun.guns.length && this.io.gun) return this.runGun(act.gun);
    if (act.custom && act.custom.length && this.io.gun) return this.runCustom(act.custom);
    if (act.ungun) return this.runUngun();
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
    const pool = list.filter((x) => !this.ownedGuns.has(x.name));
    if (!pool.length) {
      try { if (this.io.notify) this.io.notify('Every modded gun is already his: Remove modded weapon frees one'); } catch { /* optional */ }
      return `nothing: he already has all ${list.length} modded guns`;
    }
    const c = pool[Math.floor(this.io.random() * pool.length) % pool.length];
    this.ownedGuns.add(c.name);
    try { this.io.gun({ weapon: c.weapon, mods: c.mods, ammo: c.ammo, name: c.name, tweak: c.tweak }); } catch (e) { this.io.log(`Modded gun failed: ${e.message}`, 'warn'); }
    return c.name;
  }

  runUngun() {
    const owned = [...this.ownedGuns];
    if (!owned.length || !this.io.removeGun) return "nothing: he has no modded guns";
    const name = owned[Math.floor(this.io.random() * owned.length) % owned.length];
    this.ownedGuns.delete(name);
    try { this.io.removeGun(name); } catch (e) { this.io.log(`Remove gun failed: ${e.message}`, 'warn'); }
    return name;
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
    const on = fill(t.on, v, pick);
    const label = String(t.label || act.label || key).toUpperCase();
    const group = t.group || '', priority = Number(t.priority) || 0;
    const entry = { until: now + ms, on, off, timer: null, label, event: t.event || '', group, priority };
    entry.timer = this.io.setTimer(() => this.endTimed(key), ms);
    // Effects in one group change the same thing (freeze and super speed both set the run speed). A stronger
    // one that is already on wins: this one's "on" waits, and runs when that one ends (see endTimed).
    // A "shared" group is one switch held by several effects (god mode: Invincible and Jail): "on" runs only
    // when the first of them starts, "off" only when the last one ends, so the tgm toggles never cancel out.
    const top = this.groupTop(group, key);
    entry.shared = !!t.shared;
    this.timed.set(key, entry);
    if (entry.shared ? !top : !top || priority >= top.priority) this.queue(on);
    this.tellEvent(entry.event, true);
    this.tellTimer(key, label, ms / 1000);
    return `on for ${Math.round(ms / 1000)}s`;
  }

  runToggle(t, id) {
    const key = t.key || id;
    const on = !this.switches.has(key);
    const label = String(t.label || key).toUpperCase();
    if (on) this.switches.set(key, label); else this.switches.delete(key);
    if (this.io.switches) this.tellSwitches();
    else this.queue(fill(on ? t.on : t.off, {}, ''));
    return on ? 'ON' : 'OFF';
  }

  // Everything the mod must match: the switches that are on, and whether he is frozen / jailed.
  state() {
    const on = [...this.switches.keys()];
    const event = (name) => [...this.timed.values()].some((e) => e.event === name);
    return { on, labels: on.map((k) => this.switches.get(k)), freeze: event('freeze'), jail: event('jail') };
  }

  tellSwitches() { try { if (this.io.switches) this.io.switches(this.state()); } catch (e) { this.io.log(`Switches failed: ${e.message}`, 'warn'); } }

  // The mod (re)connected: send it everything again (switches, freeze, jail and the countdowns).
  resync() {
    this.tellSwitches();
    const now = this.io.now();
    for (const [key, e] of this.timed) this.tellTimer(key, e.label, (e.until - now) / 1000);
  }

  // "Take time off jail": shortens a running timed effect. At 0 it ends the normal way (endTimed).
  runTimeOff(t, v) {
    const key = t.key;
    const cur = this.timed.get(key);
    if (!cur) return `nothing to shorten (${key} isn't on)`;
    const ms = clamp(v[t.param || 'seconds'], 1, 36000) * 1000;
    const now = this.io.now();
    cur.until -= ms;
    this.io.clearTimer(cur.timer);
    if (cur.until <= now) { this.endTimed(key); return `-${Math.round(ms / 1000)}s, ended`; }
    cur.timer = this.io.setTimer(() => this.endTimed(key), cur.until - now);
    this.tellTimer(key, cur.label, (cur.until - now) / 1000);
    return `-${Math.round(ms / 1000)}s (${Math.round((cur.until - now) / 1000)}s left)`;
  }

  endTimed(key) {
    const e = this.timed.get(key);
    if (!e) return;
    this.timed.delete(key);
    // Another effect of the same group is still on: give it back control instead of undoing everything
    // (2.4.2: freeze ending used to cancel a running super speed, and speed ending used to unfreeze him).
    const top = this.groupTop(e.group, key);
    if (!top) this.queue(e.off);
    else if (!e.shared && e.priority >= top.priority) this.queue(top.on);
    this.tellEvent(e.event, false);
    this.tellTimer(key, e.label, 0);
  }

  // The strongest other running effect in this group (null if none).
  groupTop(group, exceptKey) {
    if (!group) return null;
    let top = null;
    for (const [k, e] of this.timed) if (k !== exceptKey && e.group === group && (!top || e.priority > top.priority)) top = e;
    return top;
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
