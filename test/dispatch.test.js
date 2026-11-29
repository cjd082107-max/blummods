const assert = require('assert'); const { Dispatcher } = require('../src/dispatch');
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
(async () => {
  const log = []; const drops = [];
  const d = new Dispatcher({ run: async (job) => { log.push('start ' + job.name); await sleep(job.ms || 0); log.push('end ' + job.name); }, onDrop: (j, why) => drops.push(j.name + ': ' + why), maxLine: 2, maxLive: 3 });
  const key = [{ kind: 'key', key: 'A' }], game = [{ kind: 'game', action: 'jail' }];
  // a slow key job must not hold back a game job that arrives after it
  d.add({ name: 'key1', actions: key, ms: 60 }); d.add({ name: 'key2', actions: key, ms: 10 }); d.add({ name: 'game1', actions: game });
  await sleep(20);
  assert.deepEqual(log, ['start key1', 'start game1', 'end game1']);
  await sleep(90);
  assert.deepEqual(log.slice(3), ['end key1', 'start key2', 'end key2']); // key jobs still go one at a time, in order
  // game jobs run side by side, and a combo is spaced by its delays
  log.length = 0;
  d.add({ name: 'g1', actions: game, ms: 40 }); d.add({ name: 'g2', actions: game, ms: 40 }, { delay: 15 });
  await sleep(5); assert.deepEqual(log, ['start g1']);
  await sleep(20); assert.deepEqual(log, ['start g1', 'start g2']);
  await sleep(60); assert.equal(d.pending, 0);
  // limits drop with a reason instead of silently
  for (let i = 0; i < 5; i++) d.add({ name: 'x' + i, actions: game, ms: 30 });
  assert.deepEqual(drops, ['x3: too many actions are running at once', 'x4: too many actions are running at once']);
  await sleep(50); drops.length = 0;
  d.add({ name: 'k1', actions: key, ms: 30 }); d.add({ name: 'k2', actions: key }); d.add({ name: 'k3', actions: key }); d.add({ name: 'k4', actions: key });
  assert.deepEqual(drops, ['k4: the key-press line is full']);
  // clear drops what hasn't started
  d.add({ name: 'later', actions: game }, { delay: 50 }); d.clear();
  await sleep(80); assert.ok(!log.includes('start later')); assert.ok(!log.includes('start k2')); assert.equal(d.pending, 0);
  // a failing job is reported and doesn't stop the next one
  const d2 = new Dispatcher({ run: async (j) => { if (j.name === 'bad') throw new Error('boom'); log.push('ok ' + j.name); }, onDrop: (j, why) => drops.push(why) });
  d2.add({ name: 'bad', actions: key }); d2.add({ name: 'good', actions: key }); await sleep(10);
  assert.ok(drops.includes('it failed: boom')); assert.ok(log.includes('ok good'));
  console.log('all dispatch tests passed');
})().catch((e) => { console.error(e); process.exit(1); });
