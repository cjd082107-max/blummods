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
  // new timed helpers, each with a HUD countdown label and an off that undoes the on
  for (const id of ['super_speed', 'infinite_stamina', 'super_strength']) { const t = act(id).timed; assert.ok(t && t.label && t.on.length && t.off.length, id); }
  r = rig(); c = new ConsoleRunner(r.io); c.run(act('super_strength'), { seconds: 5 }); await settle(); r.advance(5000); await settle();
  assert.ok(r.runs[0].includes('player.modav carryweight 100000') && r.runs[1].includes('player.modav carryweight -100000'));
  assert.deepStrictEqual(r.shown.map((x) => x[1]), ['SUPER STRENGTH', 'SUPER STRENGTH']);
  // no zoomed recon / night vision / thermal scopes: modded guns use iron sights (Carter 2026-12-04)
  const zoom = new Set(['00169B5E']);
  for (const cg of act('random_big_gun').custom) assert.strictEqual(cg.mods.filter((x) => zoom.has(x)).length, 0);
  // death rays no longer use Liberty Prime's laser (too bright on stream)
  assert.ok(!act('random_big_gun').custom.some((g) => g.tweak.projectile === '0018558D'));

  // invincible: on once, more gifts add time, off once at the end
  r = rig(); c = new ConsoleRunner(r.io);
  c.run(act('invincible'), { seconds: 10 });
  r.advance(5000); c.run(act('invincible'), { seconds: 10 }); // 15 s left
  await settle();
  assert.deepStrictEqual(r.runs, [['tgm']]);
  r.advance(14000); await settle();
  assert.deepStrictEqual(r.runs, [['tgm']], 'still on after 19 s');
  r.advance(1000); await settle();
  assert.deepStrictEqual(r.runs, [['tgm'], ['tgm']], 'off at 20 s');
  assert.strictEqual(c.timed.size, 0);
  // the game is told to show, extend and remove the countdown
  assert.deepStrictEqual(r.shown, [['god', 'INVINCIBILITY', 10], ['god', 'INVINCIBILITY', 15], ['god', 'INVINCIBILITY', 0]]);

  // jail: the mod is told on once, more gifts add time, off once at the end, with the JAIL countdown
  r = rig(); const ev = []; r.io.event = (n, on) => ev.push([n, on]); c = new ConsoleRunner(r.io);
  c.run(act('jail'), { seconds: 20 }); r.advance(10000); c.run(act('jail'), { seconds: 20 }); await settle();
  assert.deepStrictEqual(ev, [['jail', true]]);
  r.advance(29000); await settle(); assert.deepStrictEqual(ev, [['jail', true]], 'still jailed at 39 s');
  r.advance(1000); await settle(); assert.deepStrictEqual(ev, [['jail', true], ['jail', false]]);
  assert.deepStrictEqual(r.shown, [['jail', 'JAIL', 20], ['jail', 'JAIL', 30], ['jail', 'JAIL', 0]]);
  assert.deepStrictEqual(r.runs, [['tgm'], ['tgm']], 'only god mode on and off');
  assert.ok(act('random_big_gun').custom.length >= 25);

  // freeze turns speed back to 100
  r = rig(); c = new ConsoleRunner(r.io);
  c.run(act('freeze'), { seconds: 3 }); await settle(); r.advance(3000); await settle();
  assert.strictEqual(r.runs[0][0], 'player.setav speedmult 0');
  assert.strictEqual(r.runs[1][0], 'player.setav speedmult 100');

  // freeze during super speed: frozen at once, and when the freeze ends he is fast again (not back to 100)
  const speeds = (runs) => runs.flat().filter((l) => l.startsWith('player.setav speedmult'));
  r = rig(); c = new ConsoleRunner(r.io);
  c.run(act('super_speed'), { seconds: 20 }); await settle();
  r.advance(2000); c.run(act('freeze'), { seconds: 5 }); await settle();
  r.advance(5000); await settle();
  assert.deepStrictEqual(speeds(r.runs), ['player.setav speedmult 250', 'player.setav speedmult 0', 'player.setav speedmult 250']);
  r.advance(13000); await settle();
  assert.deepStrictEqual(speeds(r.runs).slice(-1), ['player.setav speedmult 100'], 'normal when speed ends too');
  // super speed during a freeze: he stays frozen; speed ending doesn't unfreeze him; the freeze ending lets speed work
  r = rig(); c = new ConsoleRunner(r.io);
  c.run(act('freeze'), { seconds: 10 }); await settle();
  r.advance(1000); c.run(act('super_speed'), { seconds: 3 }); await settle();
  r.advance(3000); await settle();
  assert.deepStrictEqual(speeds(r.runs), ['player.setav speedmult 0'], 'still frozen');
  r.advance(6000); await settle();
  assert.deepStrictEqual(speeds(r.runs), ['player.setav speedmult 0', 'player.setav speedmult 100']);
  // the jail is built where he stands: no teleport
  // jail teleports to the cave, with the cage-where-he-stands fallback; no raider camp any more
  assert.ok(/cage in a hidden cave/.test(act('jail').desc) && /cage is built right where he stands/.test(act('jail').desc) && !/raider/i.test(act('jail').desc));
  assert.deepStrictEqual([act('jail').timed.group, act('jail').timed.shared, act('invincible').timed.group, act('invincible').timed.shared], ['god', true, 'god', true]);

  // god mode is shared by Jail and Invincible: one tgm when the first starts, one when the last ends
  const tgms = (runs) => runs.flat().filter((l) => l === 'tgm').length;
  r = rig(); r.io.event = () => {}; c = new ConsoleRunner(r.io);
  c.run(act('jail'), { seconds: 30 }); await settle();
  assert.strictEqual(tgms(r.runs), 1, 'jail turns god mode on');
  r.advance(5000); c.run(act('invincible'), { seconds: 10 }); await settle();
  assert.strictEqual(tgms(r.runs), 1, 'invincible during jail does not toggle it off');
  r.advance(10000); await settle();
  assert.strictEqual(tgms(r.runs), 1, 'invincible ending during jail keeps god mode on');
  r.advance(15000); await settle();
  assert.strictEqual(tgms(r.runs), 2, 'off when the jail ends');
  // ...and the other way round: invincible outlasts the jail
  r = rig(); r.io.event = () => {}; c = new ConsoleRunner(r.io);
  c.run(act('invincible'), { seconds: 60 }); c.run(act('jail'), { seconds: 10 }); await settle();
  r.advance(10000); await settle();
  assert.strictEqual(tgms(r.runs), 1, 'jail ending leaves invincible on');
  r.advance(50000); await settle();
  assert.strictEqual(tgms(r.runs), 2);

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
  assert.strictEqual(tgms(r.runs), 2, 'god mode off again');
  assert.strictEqual(c.timed.size, 0);
  r.advance(60000); await settle(); assert.strictEqual(jev.length, 2, 'the old timer does not fire later');

  // every Fallout 4 action fills to safe lines
  r = rig(); c = new ConsoleRunner(r.io);
  for (const a of fo4.actions) { if (!a.timed && !a.custom && !a.timeoff) assert.ok(fill([...(a.commands || []), ...((a.choices || [])[0] || [])], paramValues(a, {}), (a.pick || [''])[0]).length, a.id); }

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
  assert.ok(mg.custom.some((cg) => cg.name === 'Nuke Buckshot Pistol' && cg.tweak.projectile === '000E6B2F' && cg.tweak.projectiles >= 10));
  guns.length = 0; c.run(mg, {}); await settle();
  assert.strictEqual(guns.length, 1); assert.strictEqual(guns[0].name, mg.custom[mg.custom.length - 1].name); assert.ok(guns[0].tweak);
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
