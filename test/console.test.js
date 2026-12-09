// Console games (Fallout 4): lines are filled, batched into one console run, and timed effects end by themselves.
const assert = require('assert');
const path = require('path');
const { ConsoleRunner, paramValues, fill } = require('../src/console');
const modloader = require('../src/modloader');
const fo4 = require('../plugins/fallout-4/plugin.json');

function rig() {
  let t = 0; const timers = []; const runs = []; const shown = [];
  const io = {
    write: async (lines) => { runs.push(lines.slice()); },
    keys: async () => { await new Promise((r) => setImmediate(r)); },
    now: () => t, random: () => 0.99,
    setTimer: (fn, ms) => { const h = { fn, at: t + ms, live: true }; timers.push(h); return h; },
    clearTimer: (h) => { if (h) h.live = false; },
    log: () => {},
    timer: (key, label, seconds) => shown.push([key, label, seconds]),
  };
  const advance = (ms) => { t += ms; for (const h of timers) if (h.live && h.at <= t) { h.live = false; h.fn(); } };
  return { io, runs, advance, shown };
}
const settle = () => new Promise((r) => setTimeout(r, 20));
const act = (id) => fo4.actions.find((a) => a.id === id);

(async () => {
  // params: defaults, clamping, whole numbers
  assert.deepStrictEqual(paramValues(act('spawn_raider_fatman'), {}), { count: 1 });
  assert.deepStrictEqual(paramValues(act('spawn_raider_fatman'), { count: 999 }), { count: 20 });
  assert.deepStrictEqual(paramValues(act('add_caps'), { amount: 12.6 }), { amount: 13 });
  // nothing unsafe survives filling
  assert.deepStrictEqual(fill(['player.additem 0000000F {amount}', 'bad; quit', 'x {missing}'], { amount: 5 }, ''), ['player.additem 0000000F 5', 'x ']);

  // a plain spawn
  let r = rig(); let c = new ConsoleRunner(r.io);
  c.run(act('spawn_raider_fatman'), { count: 2 });
  await settle();
  assert.deepStrictEqual(r.runs, [[act('spawn_raider_fatman').commands[0].replace('{count}', '2')]]);

  // gifts arriving while the console is busy go in one run together
  r = rig(); c = new ConsoleRunner(r.io);
  c.run(act('add_caps'), { amount: 1 }); c.run(act('add_caps'), { amount: 2 }); c.run(act('nuke_small'), {});
  await settle();
  assert.deepStrictEqual(r.runs, [['player.additem 0000000F 1'], ['player.additem 0000000F 2', 'player.placeatme 001A7FF2']]);

  // pick and choices
  r = rig(); c = new ConsoleRunner(r.io);
  c.run(act('spawn_random_deathclaw'), {});
  await settle();
  const all = r.runs.flat();
  assert.ok(all.includes('player.placeatme 001423AD 1 300 0'), 'random deathclaw uses the last pick with random 0.99');

  // merged spawns: one action per kind picks at random, and old ids still find it
  for (const [id, n] of [['spawn_random_deathclaw', 7], ['spawn_pa_enemy', 3], ['spawn_behemoth', 3], ['spawn_yaoguai', 2]]) assert.strictEqual(act(id).pick.length, n, id);
  for (const old of ['spawn_deathclaw_alpha', 'spawn_deathclaw_matriarch', 'spawn_raider_pa', 'spawn_gunner_boss_pa', 'spawn_behemoth_epic', 'spawn_yaoguai_rabid', 'nuke_big']) {
    assert.ok(!act(old), old + ' is merged away'); assert.ok(fo4.actions.some((a) => (a.aliases || []).includes(old)), old + ' has a new home');
  }
  assert.strictEqual(act('spawn_random_deathclaw').label, 'Spawn Deathclaw');
  // the buffs are switches (Carter 2026-12-07): a gift turns one ON, the same gift again turns it OFF
  const SW = { super_speed: 'speed', infinite_stamina: 'stamina', super_strength: 'strength', invincible: 'god' };
  for (const [id, key] of Object.entries(SW)) { const a = act(id); assert.ok(a.toggle && a.toggle.key === key && a.toggle.label && !a.timed && !a.params.length, id); assert.ok(!/{seconds}/.test(a.popup.text), id); }
  r = rig(); const states = []; r.io.switches = (st) => states.push(JSON.parse(JSON.stringify(st))); c = new ConsoleRunner(r.io);
  assert.strictEqual(c.run(act('super_speed'), {}), 'ON');
  assert.strictEqual(c.run(act('invincible'), {}), 'ON');
  assert.strictEqual(c.run(act('super_speed'), {}), 'OFF');
  await settle();
  assert.deepStrictEqual(states.map((x) => x.on), [['speed'], ['speed', 'god'], ['god']]);
  assert.deepStrictEqual(states[1].labels, ['SUPER SPEED', 'INVINCIBLE']);
  assert.deepStrictEqual(r.runs, [], 'switches send the state, never console lines (nothing to stack or toggle)');
  // switches don't time out
  r.advance(36000000); await settle(); assert.deepStrictEqual(c.state().on, ['god']);
  // the state carries freeze and jail too, and a reconnect sends everything again (switches + countdowns)
  r.io.event = () => {};
  c.run(act('freeze'), { seconds: 10 }); c.run(act('jail'), { seconds: 30 });
  assert.deepStrictEqual([c.state().freeze, c.state().jail], [true, true]);
  states.length = 0; r.shown.length = 0; r.advance(5000); c.resync();
  assert.deepStrictEqual(states, [{ on: ['god'], labels: ['INVINCIBLE'], freeze: true, jail: true }]);
  assert.deepStrictEqual(r.shown, [['freeze', 'FROZEN', 5], ['jail', 'JAIL', 25]]);
  r.advance(5000); assert.strictEqual(c.state().freeze, false, 'freeze still ends by itself');
  // toggling twice puts everything back exactly (the mod sets exact values from this state)
  c.run(act('infinite_stamina'), {}); c.run(act('infinite_stamina'), {});
  assert.deepStrictEqual(c.state().on, ['god']);
  // without the mod (plain console) a toggle runs its on / off lines, if it has any
  r = rig(); c = new ConsoleRunner(r.io);
  c.run({ id: 'x', toggle: { key: 'x', on: ['tgm'], off: ['tgm'] } }, {}); c.run({ id: 'x', toggle: { key: 'x', on: ['tgm'], off: ['tgm'] } }, {}); await settle();
  assert.deepStrictEqual(r.runs.flat(), ['tgm', 'tgm']);
  // no zoomed recon / night vision / thermal scopes: modded guns use iron sights (Carter 2026-12-04)
  const zoom = new Set(['00169B5E']);
  for (const cg of act('random_big_gun').custom) assert.strictEqual(cg.mods.filter((x) => zoom.has(x)).length, 0);
  // death rays no longer use Liberty Prime's laser (too bright on stream)
  assert.ok(!act('random_big_gun').custom.some((g) => g.tweak.projectile === '0018558D'));

  r = rig(); const ev = []; r.io.event = (n, on) => ev.push([n, on]); c = new ConsoleRunner(r.io);
  c.run(act('jail'), { seconds: 20 }); r.advance(10000); c.run(act('jail'), { seconds: 20 }); await settle();
  assert.deepStrictEqual(ev, [['jail', true]]);
  r.advance(29000); await settle(); assert.deepStrictEqual(ev, [['jail', true]], 'still jailed at 39 s');
  r.advance(1000); await settle(); assert.deepStrictEqual(ev, [['jail', true], ['jail', false]]);
  assert.deepStrictEqual(r.shown, [['jail', 'JAIL', 20], ['jail', 'JAIL', 30], ['jail', 'JAIL', 0]]);
  assert.deepStrictEqual(r.runs, [], 'no console lines: the mod puts god mode on while he is jailed');
  assert.ok(act('random_big_gun').custom.length >= 25);

  // freeze is still timed, and the mod sets the speed itself (exact values, so no stacking with super speed)
  r = rig(); const fev = []; r.io.event = (n, on) => fev.push([n, on]); c = new ConsoleRunner(r.io);
  c.run(act('freeze'), { seconds: 3 }); c.run(act('freeze'), { seconds: 3 }); await settle();
  r.advance(5999); assert.deepStrictEqual(fev, [['freeze', true]]);
  r.advance(1); await settle(); assert.deepStrictEqual(fev, [['freeze', true], ['freeze', false]]);
  assert.deepStrictEqual(r.runs, []);
  // the jail is built where he stands: no teleport
  // jail teleports to the cave, with the cage-where-he-stands fallback; no raider camp any more
  assert.ok(/cage in a hidden cave/.test(act('jail').desc) && /cage is built right where he stands/.test(act('jail').desc) && !/raider/i.test(act('jail').desc));
  assert.ok(!act('jail').timed.on.length && !act('jail').timed.off.length && !act('jail').timed.group);
  const tgms = (runs) => runs.flat().filter((l) => l === 'tgm').length;

  // take time off jail: shortens the timer and the HUD countdown; at 0 he is released the normal way
  r = rig(); const jev = []; r.io.event = (n, on) => jev.push([n, on]); c = new ConsoleRunner(r.io);
  const off = act('reduce_jail');
  assert.strictEqual(off.label, 'Take time off jail'); assert.strictEqual(off.popup.text, '-{seconds}s JAIL'); assert.strictEqual(off.params[0].default, 60);
  assert.match(c.run(off, { seconds: 60 }), /isn't on/, 'nothing happens out of jail');
  c.run(act('jail'), { seconds: 2400 }); await settle(); // 40 minutes
  r.advance(100000); c.run(off, { seconds: 600 }); await settle();
  assert.deepStrictEqual(r.shown.slice(-1)[0], ['jail', 'JAIL', 1700], 'HUD shows the shorter time');
  r.advance(1699000); await settle();
  assert.deepStrictEqual(jev, [['jail', true]], 'still jailed just before the new end');
  r.advance(1000); await settle();
  assert.deepStrictEqual(jev, [['jail', true], ['jail', false]], 'released at the new end');
  // paying off everything that is left releases him straight away, through the normal end
  r = rig(); jev.length = 0; r.io.event = (n, on) => jev.push([n, on]); c = new ConsoleRunner(r.io);
  c.run(act('jail'), { seconds: 40 }); await settle();
  r.advance(10000); assert.match(c.run(off, { seconds: 60 }), /ended/); await settle();
  assert.deepStrictEqual(jev, [['jail', true], ['jail', false]]);
  assert.deepStrictEqual(r.shown.slice(-1)[0], ['jail', 'JAIL', 0]);
  assert.strictEqual(tgms(r.runs), 0, 'no tgm typed: the mod does god mode');
  assert.strictEqual(c.timed.size, 0);
  r.advance(60000); await settle(); assert.strictEqual(jev.length, 2, 'the old timer does not fire later');

  // every Fallout 4 action fills to safe lines
  r = rig(); c = new ConsoleRunner(r.io);
  for (const a of fo4.actions) { if (!a.timed && !a.custom && !a.timeoff && !a.toggle && !a.ungun) assert.ok(fill([...(a.commands || []), ...((a.choices || [])[0] || [])], paramValues(a, {}), (a.pick || [''])[0]).length, a.id); }

  // random gun: one gun plus one part for each of ITS slots (only parts made for it), sent to the mod
  r = rig(); const guns = []; r.io.gun = (g) => guns.push(g); c = new ConsoleRunner(r.io);
  const rg = act('random_gun');
  assert.ok(rg.gun.guns.length >= 29, 'every gun, big guns included');
  for (const id of ['0001F669', '000E27BC', '000BD56F', '0003F6F8']) assert.ok(rg.gun.guns.some((g) => g.weapon === id), 'big gun ' + id + ' is in the normal pool');
  const ids = (g) => Object.values(g.parts).flat();
  for (const g of rg.gun.guns) assert.ok(ids(g).every((id) => /^[0-9A-F]{8}$/.test(id)), g.name);
  // no part is shared between two different base guns (each part belongs to one gun)
  const owner = new Map();
  for (const g of rg.gun.guns) for (const id of ids(g)) { if (owner.has(id) && owner.get(id) !== g.weapon) assert.fail(id + ' used by two guns'); owner.set(id, g.weapon); }
  c.run(rg, {}); await settle();
  assert.strictEqual(guns.length, 1); assert.strictEqual(r.runs.length, 0, 'no console lines for the gun');
  const last = rg.gun.guns[rg.gun.guns.length - 1];
  assert.strictEqual(guns[0].weapon, last.weapon);
  assert.strictEqual(guns[0].mods.length, Object.keys(last.parts).length);
  assert.ok(guns[0].mods.every((m) => ids(last).includes(m)), 'only its own parts');
  // modded gun: a named custom gun with tweaks, never a plain big gun
  const mg = act('random_big_gun');
  assert.ok(!mg.choices && mg.custom.length >= 10);
  for (const cg of mg.custom) assert.ok(cg.name && cg.mods.length && cg.tweak && /^[0-9A-F]{8}$/.test(cg.weapon), cg.name);
  // nuke guns stay small (2026-12-06 crashes after mass nukes): at most 2 nukes a shot (MIRV 1), fire rate at most 0.15x
  for (const cg of mg.custom) if (['000E6B2F', '001C6BFE', '0017FCE4', '0010A33F'].includes(cg.tweak.projectile)) assert.ok((cg.tweak.projectiles || 1) <= (cg.tweak.projectile === '001C6BFE' ? 1 : 2) && (!cg.tweak.speed || cg.tweak.speed <= 0.15), cg.name);
  assert.ok(mg.custom.some((cg) => cg.name === 'Nuke Buckshot Pistol' && cg.tweak.projectile === '000E6B2F' && cg.tweak.projectiles >= 1 && cg.tweak.projectiles <= 2));
  guns.length = 0; c.run(mg, {}); await settle();
  assert.strictEqual(guns.length, 1); assert.strictEqual(guns[0].name, mg.custom[mg.custom.length - 1].name); assert.ok(guns[0].tweak);
  // no duplicate modded guns (Carter 2026-12-08): only guns he doesn't own; Remove modded weapon frees one
  r = rig(); const given = [], removed = [], notes = []; r.io.gun = (g) => given.push(g.name); r.io.removeGun = (n) => removed.push(n); r.io.notify = (t) => notes.push(t);
  r.io.random = Math.random; c = new ConsoleRunner(r.io);
  const N = mg.custom.length;
  c.setOwnedGuns([mg.custom[0].name]); // the mod says he already has the first one
  for (let i = 0; i < N - 1; i++) c.run(mg, {});
  assert.strictEqual(new Set(given).size, N - 1, 'every gift a different gun'); assert.ok(!given.includes(mg.custom[0].name), 'never one he has');
  assert.match(c.run(mg, {}), /already has all/); assert.strictEqual(given.length, N - 1, 'nothing given when he owns them all'); assert.strictEqual(notes.length, 1, 'pop-up says so');
  const ug = act('remove_modded_gun');
  assert.ok(ug && ug.ungun && ug.label === 'Remove modded weapon');
  for (let i = 0; i < 5; i++) c.run(ug, {});
  assert.strictEqual(new Set(removed).size, 5, '5 removes take 5 different guns'); assert.strictEqual(c.ownedGuns.size, N - 5);
  c.run(mg, {}); assert.ok(removed.includes(given[given.length - 1]), 'a removed gun can be given again');
  c.setOwnedGuns([]); assert.match(c.run(ug, {}), /no modded guns/);
  // without the mod (console mode) the old lines still run
  r = rig(); c = new ConsoleRunner(r.io); c.run(rg, {}); await settle();
  assert.ok(r.runs.flat().some((l) => l.startsWith('player.additem 000673')));

  // Fallout 4 runs through its F4SE mod
  const game = { exe: path.join(require('os').tmpdir(), 'blummods-no-f4se', 'Fallout4.exe'), engine: 'Other' }; // a folder without F4SE
  // an F4SE game without F4SE installed asks for it
  const st = modloader.status(game, { games: [fo4] });
  assert.strictEqual(st.kind, 'f4se'); assert.strictEqual(st.state, 'none'); assert.strictEqual(st.f4se, false); assert.strictEqual(st.pluginLatest, fo4.version);
  assert.strictEqual(fo4.actions.find((a) => a.id === 'random_gun').label, 'Give random gun');
  assert.strictEqual(fo4.actions.find((a) => a.id === 'random_big_gun').label, 'Give random modded gun');

  console.log('console tests passed');
})().catch((e) => { console.error(e); process.exit(1); });
