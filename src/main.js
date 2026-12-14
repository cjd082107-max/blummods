const { app, BrowserWindow, ipcMain, dialog, shell, net } = require('electron');
const path = require('path');
const fs = require('fs');
const http = require('http');
const { spawn } = require('child_process');
const { pathToFileURL } = require('url');
const { WebSocketServer } = require('ws');
const { RuleEngine, fillTemplate } = require('./rules');
const { KeySender, KEY_CHOICES } = require('./keys');
const { Updater } = require('./updater');
const { toTikFinity } = require('./feed');
const { Dispatcher } = require('./dispatch');
const { ConsoleRunner, SAFE_LINE } = require('./console');
const modloader = require('./modloader');
const autoadd = require('./autoadd');
const { ResetTimer } = require('./resettimer');
const { steamAppId, isRunning, steamOpenedByGame } = require('./steam');
const tte = require('./tiktok-events');
const { trackUsage } = require('./analytics');

app.setName('BlumMods');
if (process.platform === 'win32') app.setAppUserModelId('com.blummods.app');
if (!app.requestSingleInstanceLock()) app.quit();

// ---------- storage ----------
const DATA_FILE = () => path.join(app.getPath('userData'), 'blummods-data.json');
const DEFAULT_DATA = {
  settings: { username: '', signApiKey: '', autoReconnect: true, dedupeFollows: true, port: 21777, keyGapMs: 60, feedOn: true, feedPort: 21213, keysOn: true },
  activeGameId: null,
  games: [],
  rules: [],
  autoAdded: [], // exe names the app added by itself once; if he removes one, it is never added again
};
let data = structuredClone(DEFAULT_DATA);
// Everything that becomes app data (saved file, restored backup, what the window sends) is cleaned here first.
const TRIGGER_TYPES = ['gift', 'follow', 'like', 'share', 'chat', 'join'];
const ACTION_KINDS = ['game', 'key', 'mod', 'alert', 'sound', 'wait'];
const str = (v, max = 300) => (typeof v === 'string' ? v.slice(0, max) : '');
const num = (v, d, min, max) => { const n = Number(v); return Number.isFinite(n) ? Math.min(max, Math.max(min, n)) : d; };
function cleanAction(a) {
  if (!a || !ACTION_KINDS.includes(a.kind)) return null;
  switch (a.kind) {
    case 'game': return { kind: 'game', action: str(a.action, 60).replace(/[^\w.-]/g, ''), params: Object.fromEntries(Object.entries(a.params && typeof a.params === 'object' ? a.params : {}).slice(0, 12).map(([k, v]) => [str(k, 40).replace(/[^\w]/g, ''), num(v, 0, -1e15, 1e15)])) };
    case 'key': return { kind: 'key', key: str(a.key, 40), holdMs: num(a.holdMs, 80, 20, 10000), repeat: num(a.repeat, 1, 1, 50) };
    case 'mod': return { kind: 'mod', command: str(a.command, 100), args: str(a.args, 300) };
    case 'alert': return { kind: 'alert', text: str(a.text, 300), color: /^#[0-9a-f]{6}$/i.test(a.color) ? a.color : '#25f4ee', seconds: num(a.seconds, 4, 1, 60) };
    case 'sound': return { kind: 'sound', file: str(a.file, 500), volume: num(a.volume, 80, 0, 100), seconds: num(a.seconds, 0, 0, 600) };
    case 'wait': return { kind: 'wait', ms: num(a.ms, 500, 0, 60000) };
  }
  return null;
}
function cleanData(d) {
  d = d && typeof d === 'object' ? d : {};
  const s = d.settings && typeof d.settings === 'object' ? d.settings : {};
  const games = (Array.isArray(d.games) ? d.games : []).slice(0, 500).filter((g) => g && typeof g === 'object' && g.id && g.exe).map((g) => ({
    id: str(g.id, 40), name: str(g.name, 120) || 'Game', exe: str(g.exe, 500), launchArgs: str(g.launchArgs, 300),
    icon: /^data:image\//.test(g.icon || '') ? String(g.icon).slice(0, 400000) : '', cover: /^file:/.test(g.cover || '') ? str(g.cover, 600) : '',
    engine: str(g.engine, 40), moddable: str(g.moddable, 20), addedAt: num(g.addedAt, 0, 0, 1e14),
  }));
  const ids = new Set(games.map((g) => g.id));
  const rules = (Array.isArray(d.rules) ? d.rules : []).slice(0, 2000).filter((r) => r && typeof r === 'object' && r.id && TRIGGER_TYPES.includes(r.trigger?.type)).map((r) => ({
    id: str(r.id, 40), gameId: ids.has(r.gameId) ? r.gameId : null, name: str(r.name, 120) || 'Trigger', enabled: r.enabled !== false,
    trigger: { type: r.trigger.type, giftName: str(r.trigger.giftName, 80), minDiamonds: num(r.trigger.minDiamonds, 0, 0, 1e9), likeEvery: num(r.trigger.likeEvery, 100, 1, 1e9), command: str(r.trigger.command, 80) },
    repeatPerGift: !!r.repeatPerGift, cooldownSec: num(r.cooldownSec, 0, 0, 86400),
    actions: (Array.isArray(r.actions) ? r.actions : []).slice(0, 20).map(cleanAction).filter(Boolean),
  }));
  return {
    settings: {
      username: str(s.username, 60).replace(/[^\w.]/g, ''), signApiKey: str(s.signApiKey, 200),
      autoReconnect: s.autoReconnect !== false, dedupeFollows: s.dedupeFollows !== false,
      port: num(s.port, 21777, 1024, 65535), keyGapMs: num(s.keyGapMs, 60, 0, 5000),
      shareUsage: s.shareUsage === true,
      feedOn: s.feedOn !== false, feedPort: num(s.feedPort, 21213, 1024, 65535), keysOn: s.keysOn !== false,
    },
    activeGameId: ids.has(d.activeGameId) ? d.activeGameId : null, games, rules,
    autoAdded: (Array.isArray(d.autoAdded) ? d.autoAdded : []).slice(0, 500).map((e) => str(e, 120).toLowerCase()).filter(Boolean),
  };
}
function load() {
  try { data = cleanData(JSON.parse(fs.readFileSync(DATA_FILE(), 'utf8'))); } catch { /* first run */ }
}
function save() {
  fs.mkdirSync(path.dirname(DATA_FILE()), { recursive: true });
  const tmp = DATA_FILE() + '.tmp';
  fs.writeFileSync(tmp, JSON.stringify(data, null, 2));
  fs.renameSync(tmp, DATA_FILE());
}

// ---------- gift catalog (pulled from TikTok, cached so it works offline) ----------
const GIFTS_FILE = () => path.join(app.getPath('userData'), 'gifts.json');
let giftCatalog = [];
function normalizeGifts(list) {
  const seen = new Set(); const out = [];
  for (const g of Array.isArray(list) ? list : []) {
    const name = String(g?.name || '').trim();
    const key = name.toLowerCase() + '|' + (Number(g?.diamond_count ?? g?.diamonds ?? 0) || 0); // same name can exist at several prices
    if (!name || seen.has(key)) continue;
    seen.add(key);
    out.push({
      id: g.id, name, diamonds: Number(g.diamond_count ?? g.diamonds ?? 0) || 0,
      image: g.image?.url_list?.[0] || g.icon?.url_list?.[0] || g.image?.url?.[0] || (typeof g.image === 'string' ? g.image : '') || '',
    });
  }
  return out;
}
function loadGifts() { try { giftCatalog = normalizeGifts(JSON.parse(fs.readFileSync(GIFTS_FILE(), 'utf8'))); } catch { giftCatalog = []; } }
function setGifts(list) {
  const next = normalizeGifts(list);
  if (!next.length) return 0;
  giftCatalog = next;
  try { fs.writeFileSync(GIFTS_FILE(), JSON.stringify(giftCatalog)); } catch { /* cache is optional */ }
  send('gift-list', giftCatalog);
  return giftCatalog.length;
}

// TikTok's public gift list: no login, no room and no going live needed.
const GIFT_LIST_URL = 'https://webcast.tiktok.com/webcast/gift/list/?aid=1988&app_name=tiktok_web&device_platform=web_pc&app_language=en-US&webcast_language=en-US&region=US&priority_region=US';
async function fetchGiftsDirect() {
  const res = await net.fetch(GIFT_LIST_URL, { headers: { Accept: 'application/json' } });
  if (!res.ok) throw new Error(`TikTok answered ${res.status}`);
  const json = await res.json();
  const n = setGifts(json?.data?.gifts);
  if (!n) throw new Error('TikTok sent back an empty gift list');
  return n;
}
function giftsAreStale() {
  try { return Date.now() - fs.statSync(GIFTS_FILE()).mtimeMs > 7 * 24 * 60 * 60 * 1000; } catch { return true; }
}

// ---------- window ----------
let win;
const send = (ch, payload) => { if (win && !win.isDestroyed()) win.webContents.send(ch, payload); };
const log = (msg, level = 'info') => { send('log', { msg, level, t: Date.now() }); diag(`${level === 'info' ? 'note' : level.toUpperCase()} ${msg}`); };

// ---------- event log: every gift that arrived and what it set off, so "it didn't register" can be traced ----------
// Written to BlumMods-events.log in the active game's BepInEx folder when it has one (next to the mod's own log),
// otherwise in the app's data folder. Kept under about 4 MB; the previous one is kept as .old.
let diagBuf = [];
function diag(line) { if (diagBuf.length < 20000) diagBuf.push(`${new Date().toISOString().replace('T', ' ').slice(0, 23)} ${line}`); }
function diagFile() {
  try {
    const g = data.games.find((x) => x.id === data.activeGameId);
    const dir = g && path.join(path.dirname(g.exe), 'BepInEx');
    if (dir && fs.existsSync(dir)) return path.join(dir, 'BlumMods-events.log');
  } catch { /* fall through */ }
  return path.join(app.getPath('userData'), 'BlumMods-events.log');
}
function diagFlush() {
  if (!diagBuf.length) return;
  const text = diagBuf.join('\n') + '\n'; diagBuf = [];
  try {
    const file = diagFile();
    try { if (fs.statSync(file).size > 4 * 1024 * 1024) fs.renameSync(file, file + '.old'); } catch { /* no file yet */ }
    fs.appendFile(file, text, () => {});
  } catch { /* the log is a convenience, never a reason to fail */ }
}
setInterval(diagFlush, 2000);
const who = (ev) => ev.user?.uniqueId || ev.user?.nickname || '?';

function createWindow() {
  win = new BrowserWindow({
    width: 1280, height: 820, minWidth: 980, minHeight: 640,
    backgroundColor: '#0b0b12',
    title: 'BlumMods',
    icon: path.join(__dirname, '..', 'build', 'icon.png'),
    titleBarStyle: 'hidden',
    titleBarOverlay: { color: '#0b0b12', symbolColor: '#c9c9d6', height: 40 },
    webPreferences: { preload: path.join(__dirname, 'preload.js'), contextIsolation: true, nodeIntegration: false, sandbox: true, webviewTag: false },
  });
  win.removeMenu();
  win.webContents.on('will-navigate', (e) => e.preventDefault());
  win.webContents.setWindowOpenHandler(() => ({ action: 'deny' }));
  win.webContents.on('will-attach-webview', (e) => e.preventDefault());
  win.loadFile(path.join(__dirname, 'renderer', 'index.html'));
}
app.on('second-instance', () => { if (win) { if (win.isMinimized()) win.restore(); win.focus(); } });

// ---------- local server: game mods + stream overlay ----------
// Games, plugins and local overlay pages may connect. A website open in a browser may not.
// (Programs send no Origin; browsers always do, and it names the site the page came from.)
function localOrigin(origin) {
  if (!origin || origin === 'null' || origin.startsWith('file:')) return true;
  try { return ['127.0.0.1', 'localhost', '[::1]'].includes(new URL(origin).hostname) || /^(app|absolute|obs):/.test(origin); } catch { return false; }
}
function modOrigin(origin) {
  if (!origin) return true;
  try { const u = new URL(origin); return /^https?:$/.test(u.protocol) && ['127.0.0.1', 'localhost', '[::1]'].includes(u.hostname); } catch { return false; }
}
let server, modWss, overlayWss;
const mods = new Map(); // ws -> { game }
let lastModHello = 0;
function modsStatus() { send('mods', [...mods.values()]); }
function startServer() {
  const port = Number(data.settings.port) || 21777;
  server = http.createServer((req, res) => {
    if (req.url.startsWith('/overlay')) {
      res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8' });
      res.end(fs.readFileSync(path.join(__dirname, 'overlay.html')));
    } else { res.writeHead(200, { 'Content-Type': 'text/plain' }); res.end('BlumMods is running'); }
  });
  modWss = new WebSocketServer({ noServer: true, maxPayload: 64 * 1024 });
  overlayWss = new WebSocketServer({ noServer: true, maxPayload: 4 * 1024 });
  server.on('upgrade', (req, sock, head) => {
    const target = req.url.startsWith('/overlay') ? overlayWss : req.url.startsWith('/mods') || req.url === '/' ? modWss : null;
    // Game mods are programs: no Origin at all (or a page on this PC). "null" and file: are refused there, because a
    // website can send Origin "null" from a sandboxed frame and would then get the gift feed and a mod slot.
    if (!(target === modWss ? modOrigin(req.headers.origin) : localOrigin(req.headers.origin))) return sock.destroy();
    if (!target) return sock.destroy();
    target.handleUpgrade(req, sock, head, (ws) => target.emit('connection', ws, req));
  });
  modWss.on('connection', (ws) => {
    if (mods.size >= 16) return ws.close();
    mods.set(ws, { game: 'Unknown mod' });
    modsStatus();
    ws.on('message', (m) => {
      try {
        const msg = JSON.parse(m.toString());
        if (msg.type === 'hello') { lastModHello = Date.now(); mods.set(ws, { game: String(msg.game || 'Mod').slice(0, 60) }); modsStatus(); log(`${msg.game} connected${msg.plugin ? ` (plugin v${msg.plugin})` : ''}`, 'good'); resyncMod(ws); }
        else if (msg.type === 'log') log(`[${mods.get(ws)?.game}] ${String(msg.text || '').slice(0, 300)}`);
        else if (msg.type === 'jail') jailBox(ws, msg);
        else if (msg.type === 'ownedguns' && consoleRunner) consoleRunner.setOwnedGuns(msg.owned);
      } catch { /* ignore */ }
    });
    ws.on('close', () => { mods.delete(ws); modsStatus(); });
  });
  server.on('error', (e) => log(`Mod server error on port ${port}: ${e.message}`, 'bad'));
  server.listen(port, '127.0.0.1', () => log(`Mod server ready on ws://127.0.0.1:${port}/mods`));
}
// ---------- TikFinity-style feed: games with built-in TikFinity support connect here ----------
let feedWss = null;
const feedStatus = () => send('feed', { on: !!feedWss, port: Number(data.settings.feedPort) || 21213, clients: feedWss ? feedWss.clients.size : 0 });
function stopFeed() { if (feedWss) { try { for (const c of feedWss.clients) c.terminate(); feedWss.close(); } catch {} feedWss = null; } feedStatus(); }
function startFeed() {
  stopFeed();
  if (!data.settings.feedOn) return;
  const port = Number(data.settings.feedPort) || 21213;
  const wss = new WebSocketServer({ host: '127.0.0.1', port, maxPayload: 4 * 1024, verifyClient: (info) => localOrigin(info.origin) });
  wss.on('listening', () => { feedWss = wss; feedStatus(); log(`Game feed ready on port ${port} (games that support TikFinity connect to this)`); });
  wss.on('error', (e) => {
    if (feedWss === wss) feedWss = null;
    log(e.code === 'EADDRINUSE' ? `Game feed couldn't start: port ${port} is taken. Close TikFinity (it uses the same port), then turn the feed off and on in Settings.` : `Game feed error: ${e.message}`, 'warn');
    feedStatus();
  });
  wss.on('connection', (ws) => {
    log('A game connected to the game feed', 'good'); feedStatus();
    ws.on('close', () => { log('A game disconnected from the game feed'); feedStatus(); });
    ws.on('error', () => {});
  });
}
function feedEvent(ev) {
  if (!feedWss || !feedWss.clients.size) return;
  const msg = toTikFinity(ev);
  if (msg) broadcast(feedWss, msg);
}

function broadcast(wss, obj) {
  const s = JSON.stringify(obj);
  for (const c of wss.clients) if (c.readyState === 1) c.send(s);
}

// ---------- actions ----------
let keys;
const engine = new RuleEngine();
const giftStreaks = new tte.GiftStreaks();
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const stats = { gifts: 0, diamonds: 0, follows: 0, likes: 0, shares: 0, fired: 0 };

async function runAction(a, ev) {
  switch (a.kind) {
    case 'key': {
      const n = Math.max(1, Math.min(50, Number(a.repeat) || 1));
      for (let i = 0; i < n; i++) {
        await keys.press(a.key, Number(a.holdMs) || 80);
        await sleep(Number(data.settings.keyGapMs) || 60);
      }
      break;
    }
    case 'mod':
      broadcast(modWss, {
        type: 'command', command: fillTemplate(a.command, ev), args: fillTemplate(a.args || '', ev),
        event: ev.type, user: ev.user?.uniqueId || '', nickname: ev.user?.nickname || '',
        gift: ev.gift?.name || '', count: ev.gift?.count || 1, coins: ev.gift?.diamonds || 0, diamonds: ev.gift?.diamonds || 0, comment: ev.comment || '',
      });
      if (!mods.size) log(`Mod command "${a.command}" sent, but no game mod is connected`, 'warn');
      break;
    case 'game': {
      // The reset timer runs here in the app; the game is only sent the box picture and, at zero, save_reset.
      if (a.action === 'reset_timer') { await startResetTimer(a, ev); break; }
      if (a.action === 'save_from_reset') { resetTimer.save(ev.user?.nickname || ev.user?.uniqueId || 'Someone'); break; }
      const params = a.params || {};
      const cg = data.games.find((x) => x.id === data.activeGameId);
      const centry = cg && modloader.pluginFor(cg, pluginManifest);
      if (centry?.type === 'console' || centry?.type === 'f4se') {
        const act = centry.actions.find((x) => x.id === a.action) || centry.actions.find((x) => (x.aliases || []).includes(a.action));
        if (!act) { log(`${cg.name} has no action "${a.action}". Update BlumMods.`, 'warn'); break; }
        const what = consoleRunnerFor(cg, centry).run(act, params);
        log(`${cg.name}: ${act.label} (${ev.user?.nickname || ev.user?.uniqueId || 'test'}) → ${what}`);
        break;
      }
      const flat = Object.fromEntries(Object.entries(params).map(([k, v]) => ['p_' + k, Number(v) || 0]));
      broadcast(modWss, {
        type: 'command', command: a.action, params, ...flat,
        event: ev.type, user: ev.user?.uniqueId || '', nickname: ev.user?.nickname || '',
        gift: ev.gift?.name || '', count: ev.gift?.count || 1, coins: ev.gift?.diamonds || 0, comment: ev.comment || '',
      });
      showPopup(a, ev);
      if (!mods.size) log(`Game action "${a.action}" sent, but the game isn't connected. Launch it from BlumMods and wait for the green "connected" line.`, 'warn');
      break;
    }
    case 'sound':
      if (a.file && /\.(mp3|wav|ogg|m4a)$/i.test(a.file) && fs.existsSync(a.file)) send('play-sound', { url: pathToFileURL(a.file).href, volume: (Number(a.volume) || 0) / 100, seconds: Number(a.seconds) || 0 });
      break;
    case 'alert': {
      const alert = { text: fillTemplate(a.text || '{nickname}', ev), color: a.color || '#25f4ee', seconds: Number(a.seconds) || 4 };
      send('alert', alert);
      broadcast(overlayWss, { type: 'alert', ...alert });
      break;
    }
    case 'wait':
      await sleep(Math.min(60000, Number(a.ms) || 500));
      break;
  }
}
// ---------- console games (Fallout 4...): write the lines to a .txt, then "bat" it from the game's console ----------
let consoleRunner = null, consoleGameId = null;
// Fallout 4 gun pools. Hex form IDs only.
const hexIds = (list, n) => (Array.isArray(list) ? list : []).slice(0, n).map(String).filter((x) => /^[0-9A-Fa-f]{8}$/.test(x));
const isHex = (x) => /^[0-9A-Fa-f]{8}$/.test(String(x || ''));
// "Random gun": each gun with only the parts made for it, by slot (Carter, 2026-12-04: compatible parts only).
function cleanGun(g) {
  if (!g || typeof g !== 'object') return null;
  const guns = (Array.isArray(g.guns) ? g.guns : []).slice(0, 200).filter((x) => x && isHex(x.weapon)).map((x) => {
    const parts = {};
    for (const [k, v] of Object.entries(x.parts && typeof x.parts === 'object' ? x.parts : {}).slice(0, 12)) if (/^[a-z_]{1,20}$/i.test(k)) { const l = hexIds(v, 500); if (l.length) parts[k] = l; }
    return { weapon: x.weapon, name: str(x.name, 60), parts };
  });
  if (!guns.length) return null;
  return { guns, ammo: Math.round(Math.min(1000, Math.max(0, Number(g.ammo) || 60))) };
}
// "Random modded gun": fixed custom guns. tweak = what the mod changes on top of the parts.
function cleanCustom(list) {
  const n = (v, max) => Math.min(max, Math.max(0, Number(v) || 0));
  const out = (Array.isArray(list) ? list : []).slice(0, 50).filter((c) => c && isHex(c.weapon) && /^[\w .'-]{1,40}$/.test(c.name || '')).map((c) => ({
    name: c.name, weapon: c.weapon, mods: hexIds(c.mods, 20), ammo: Math.round(n(c.ammo, 1000)),
    tweak: { projectile: isHex(c.tweak?.projectile) ? c.tweak.projectile : '', projectiles: Math.round(n(c.tweak?.projectiles, 30)), speed: n(c.tweak?.speed, 10), damage: Math.round(n(c.tweak?.damage, 2000)) },
  }));
  return out.length ? out : null;
}

// A game mod (re)connected (game restart, reload, app restart): it gets the whole state again, so a switch, freeze or
// jail that changed while it was away can't stay stuck (Carter 2026-12-07: buffs stayed on after a game restart).
function resyncMod(ws) {
  // The custom gun names, so the mod can say which ones he already has (no duplicate modded guns).
  const cg = data.games.find((x) => x.id === data.activeGameId);
  const centry = cg && modloader.pluginFor(cg, pluginManifest);
  if (centry?.type === 'f4se') {
    const runner = consoleRunnerFor(cg, centry);
    const names = [...new Set(centry.actions.flatMap((a) => (a.custom || []).map((c) => c.name)))];
    try { ws.send(JSON.stringify({ type: 'ownedguns', names })); } catch { /* closed */ }
    return runner.resync();
  }
  if (consoleRunner && consoleRunner.io.switches) return consoleRunner.resync();
  try { ws.send(JSON.stringify({ type: 'buffs', on: [], labels: [], freeze: 0, jail: 0 })); } catch { /* closed */ }
}

function consoleRunnerFor(game, entry) {
  if (consoleRunner && consoleGameId === game.id) return consoleRunner;
  if (consoleRunner) consoleRunner.clearTimed();
  consoleGameId = game.id;
  if (entry.type === 'f4se') {
    // Fallout 4 with the BlumMods F4SE mod: send the lines to the mod, which runs them inside the game.
    const toMod = (msg) => { if (!mods.size) { log(`${game.name}: the BlumMods mod isn't connected. Launch the game from BlumMods (it starts through F4SE).`, 'warn'); return; } broadcast(modWss, msg); };
    consoleRunner = new ConsoleRunner({
      write: async (lines) => toMod({ type: 'lines', lines }),
      timer: (key, label, seconds) => { if (mods.size) broadcast(modWss, { type: 'timer', key, label, seconds }); },
      event: (name, on) => toMod({ type: name, on: on ? 1 : 0 }),
      switches: (st) => toMod({ type: 'buffs', on: st.on, labels: st.labels, freeze: st.freeze ? 1 : 0, jail: st.jail ? 1 : 0 }),
      removeGun: (name) => toMod({ type: 'removegun', name }),
      notify: (text) => toMod({ type: 'notify', text }),
      gun: (g) => toMod({ type: 'gun', weapon: g.weapon, mods: g.mods, ammo: g.ammo, name: g.name || '', tweak: g.tweak || null }),
      now: () => Date.now(), setTimer: (fn, ms) => setTimeout(fn, ms), clearTimer: (h) => clearTimeout(h),
      random: Math.random, log,
    });
    return consoleRunner;
  }
  const bat = entry.console?.bat || 'blum';
  const conKey = entry.console?.key || '`';
  const tap = async (k) => { await keys.press(k, 25); await sleep(20); };
  consoleRunner = new ConsoleRunner({
    write: async (lines) => fs.writeFileSync(path.join(path.dirname(game.exe), bat + '.txt'), lines.join('\r\n') + '\r\n'),
    keys: async () => {
      await tap(conKey); await sleep(250); // console opens
      for (const ch of ('bat ' + bat).toUpperCase()) await tap(ch === ' ' ? 'Space' : ch);
      await tap('Enter'); await sleep(350); // let the lines run
      await tap(conKey); await sleep(150);
    },
    now: () => Date.now(), setTimer: (fn, ms) => setTimeout(fn, ms), clearTimer: (h) => clearTimeout(h),
    random: Math.random, log,
  });
  return consoleRunner;
}
// Key-press jobs go one at a time; everything else starts at once (see dispatch.js).
const dispatcher = new Dispatcher({
  run: async (job) => { for (const a of job.actions) await runAction(a, job.ev); },
  onCount: (n) => send('queue', n),
  onDrop: (job, why) => { log(`"${job.name}" was skipped: ${why}`, 'warn'); },
});
// step: which gift of a combo this is (0 = first). Combo steps are spaced out by the combo gap.
function enqueue(name, actions, ev, gap = 0, step = 0) {
  dispatcher.add({ name, actions, ev }, { gap, delay: step * gap });
}
// ---------- drop-down popups: "-$25,000 CASH" with the viewer's name, drawn here and shown at the top of the game ----------
const popupNumber = (n) => { const v = Number(n) || 0; return Math.abs(v) >= 1e6 ? (v / 1e6).toLocaleString('en-US', { maximumFractionDigits: 2 }) + 'M' : v.toLocaleString('en-US', { maximumFractionDigits: 2 }); };
function popupFor(a) {
  const g = data.games.find((x) => x.id === data.activeGameId);
  const act = g && modloader.pluginFor(g, pluginManifest)?.actions?.find((x) => x.id === a.action);
  if (!act?.popup) return null;
  const params = a.params || {};
  const def = Object.fromEntries((act.params || []).map((p) => [p.id, p.default]));
  const text = act.popup.text.replace(/\{(\w+)\}/g, (_, k) => popupNumber(params[k] ?? def[k] ?? 0));
  const tone = act.popup.tone === 'multiplier' ? (Number(params.multiplier ?? def.multiplier) < 1 ? 'bad' : 'good') : act.popup.tone;
  return { text, tone, icon: act.icon || '' };
}
async function showPopup(a, ev) {
  try {
    if (!mods.size || !win || win.isDestroyed()) return;
    const p = popupFor(a);
    if (!p) return;
    p.name = ev.user?.nickname || ev.user?.uniqueId || 'Someone';
    const url = await win.webContents.executeJavaScript(`window.drawPopup(${JSON.stringify(p)})`, true);
    if (typeof url === 'string') broadcast(modWss, { type: 'popup', png: url.replace(/^data:image\/png;base64,/, '') });
  } catch (e) { log('Popup could not be drawn: ' + e.message, 'warn'); }
}

// ---------- reset timer (see resettimer.js) ----------
const giftPictures = new Map(); // gift image url -> data: url, so the box can be drawn (a canvas can't export a picture from TikTok's site)
async function giftPicture(url) {
  if (!/^https:/.test(url || '')) return '';
  if (giftPictures.has(url)) return giftPictures.get(url);
  try {
    const res = await net.fetch(url);
    if (!res.ok) throw new Error('HTTP ' + res.status);
    const buf = Buffer.from(await res.arrayBuffer());
    if (buf.length > 2e6) throw new Error('too big');
    const type = (res.headers.get('content-type') || 'image/png').split(';')[0];
    const out = `data:${type};base64,${buf.toString('base64')}`;
    giftPictures.set(url, out);
    return out;
  } catch (e) { log(`Could not load the save gift picture (${e.message}). The box shows its name instead.`, 'warn'); return ''; }
}
// Jail timer: the mod sends {"type":"jail","left":N,"total":T} each second while he is jailed (left 0 when he is out).
// The box is drawn here, like the reset box, and sent back to that game only.
const jailSeq = new WeakMap(); // newest jail message per game, so a slow drawing never lands after "hide"
async function jailBox(ws, msg) {
  const left = num(msg.left, 0, 0, 36000), total = num(msg.total, left, 0, 36000);
  const seq = (jailSeq.get(ws) || 0) + 1; jailSeq.set(ws, seq);
  const reply = (o) => { if (ws.readyState === 1 && jailSeq.get(ws) === seq) ws.send(JSON.stringify(o)); };
  if (!left) return reply({ type: 'jailbox', hide: true });
  if (!win || win.isDestroyed()) return;
  try {
    const url = await win.webContents.executeJavaScript(`window.drawJailBox(${JSON.stringify({ left, total })})`, true);
    if (typeof url === 'string') reply({ type: 'jailbox', png: url.replace(/^data:image\/png;base64,/, '') });
  } catch (e) { log(`Jail timer couldn't be drawn: ${e.message}`, 'warn'); }
}
// The save gift is whichever gift triggers a "Save from reset" step for the game being played.
function saveGift() {
  const r = activeRules().find((x) => x.trigger.type === 'gift' && x.trigger.giftName && x.actions.some((a) => a.kind === 'game' && a.action === 'save_from_reset'));
  if (!r) return null;
  const g = giftCatalog.find((x) => x.name.toLowerCase() === r.trigger.giftName.trim().toLowerCase());
  return { name: g?.name || r.trigger.giftName, url: g?.image || '' };
}
const resetTimer = new ResetTimer({
  draw: async (st) => {
    if (!win || win.isDestroyed()) return '';
    const url = await win.webContents.executeJavaScript(`window.drawResetBox(${JSON.stringify(st)})`, true);
    return typeof url === 'string' ? url.replace(/^data:image\/png;base64,/, '') : '';
  },
  show: (png) => broadcast(modWss, { type: 'resetbox', png }),
  hide: () => broadcast(modWss, { type: 'resetbox', hide: true }),
  reset: (who) => {
    broadcast(modWss, { type: 'command', command: 'save_reset', params: {}, event: 'reset_timer', user: '', nickname: who });
    if (!mods.size) log('The reset timer ran out, but the game is not connected, so nothing was reset.', 'warn');
  },
  log,
});
async function startResetTimer(a, ev) {
  const who = ev.user?.nickname || ev.user?.uniqueId || 'Someone';
  if (resetTimer.active) { resetTimer.start({ who }); return; } // only logs that one is already counting down
  if (!mods.size) { log('Reset timer sent, but the game is not connected, so it was not started.', 'warn'); return; }
  const g = saveGift();
  const gift = g ? { name: g.name, image: await giftPicture(g.url) } : null;
  resetTimer.start({ seconds: num(a.params?.seconds, 60, 5, 3600), who, gift });
}

function activeRules() {
  // Game triggers belong to one game; key-press triggers (no game) are universal and share one master switch.
  return data.rules.filter((r) => r.enabled && (r.gameId ? r.gameId === data.activeGameId : data.settings.keysOn !== false));
}

function handleEvent(ev) {
  if (ev.type === 'gift') { stats.gifts += ev.gift.count; stats.diamonds += ev.gift.diamonds * ev.gift.count; }
  if (ev.type === 'follow') stats.follows++;
  if (ev.type === 'share') stats.shares++;
  const fired = engine.match(ev, activeRules(), { dedupeFollows: data.settings.dedupeFollows });
  feedEvent(ev);
  if (ev.type === 'like') stats.likes = engine.likeTotal;
  for (const f of fired) {
    stats.fired += f.times;
    // Gifts that fire once per gift are spaced out a little, so 10 Roses are 10 things happening, not one blur.
    const gap = f.ev.type === 'gift' && f.rule.repeatPerGift ? num(data.settings.comboGapMs, 250, 0, 2000) : 0;
    for (let i = 0; i < f.times; i++) enqueue(f.rule.name, f.rule.actions || [], f.ev, gap, i);
  }
  if (ev.type === 'gift') diag(`GIFT ${who(ev)} ${ev.gift.name} x${ev.gift.count} (${ev.gift.diamonds} coins each) -> ${fired.length ? fired.map((f) => `${f.rule.name} x${f.times}`).join(', ') : 'NO TRIGGER MATCHED'}`);
  else if (fired.length || ev.type === 'follow' || ev.type === 'share') diag(`${ev.type.toUpperCase()} ${who(ev)} -> ${fired.length ? fired.map((f) => `${f.rule.name} x${f.times}`).join(', ') : 'no trigger'}`);
  send('event', { ev, fired: fired.map((f) => ({ name: f.rule.name, times: f.times })) });
  send('stats', stats);
}

// ---------- TikTok ----------
let tt = null; // { connection }
let wantConnected = false;
let lastRoomId = '';
let reconnectTimer = null;
let goLiveAt = 0; // when Go Live was last clicked
let status = { state: 'offline', text: 'Not connected' };
const setStatus = (state, text) => { status = { state, text }; send('status', status); };

async function connectTikTok() {
  const username = String(data.settings.username || '').trim().replace(/^@/, '');
  if (!username) { setStatus('offline', 'Enter your TikTok username first'); return; }
  wantConnected = true;
  clearTimeout(reconnectTimer);
  if (tt) { try { await tt.disconnect(); } catch {} tt = null; }
  setStatus('connecting', `Connecting to @${username}…`);
  let lib;
  try { lib = await import('tiktok-live-connector'); }
  catch (e) { setStatus('error', 'TikTok library failed to load: ' + e.message); return; }
  const { TikTokLiveConnection, WebcastEvent, ControlEvent } = lib;
  // No enableExtendedGiftInfo: since 2026-11 that gift-list request needs a paid Euler Stream plan and made every
  // connect fail ("requires a Business plan"). Gift messages still carry name, coins and picture without it.
  const opts = { enableExtendedGiftInfo: false };
  if (data.settings.signApiKey) opts.signApiKey = data.settings.signApiKey;
  const c = new TikTokLiveConnection(username, opts);
  tt = c;

  // tiktok-events.js reads both the library's current and older field names.
  c.on(WebcastEvent.GIFT, (d) => {
    const ev = giftStreaks.event(d, giftCatalog);
    // the raw message as TikTok sent it, so a missing gift can be told apart from a gift that never arrived
    diag(`tiktok gift-msg ${d.user?.uniqueId || d.user?.displayId || '?'} gift=${d.gift?.name || d.giftDetails?.giftName || d.giftId || d.gift?.id} count=${d.repeatCount ?? d.comboCount ?? 1} end=${Number(d.repeatEnd) || 0} group=${d.groupId || '-'} -> ${ev ? `+${ev.gift.count}` : 'nothing new'}`);
    if (ev) handleEvent(ev);
  });
  c.on(WebcastEvent.FOLLOW, (d) => handleEvent(tte.simpleEvent('follow', d)));
  c.on(WebcastEvent.SHARE, (d) => handleEvent(tte.simpleEvent('share', d)));
  c.on(WebcastEvent.LIKE, (d) => handleEvent(tte.likeEvent(d)));
  c.on(WebcastEvent.CHAT, (d) => handleEvent(tte.chatEvent(d)));
  c.on(WebcastEvent.MEMBER, (d) => handleEvent(tte.simpleEvent('join', d)));
  c.on(WebcastEvent.STREAM_END, () => { log('Your stream ended'); wantConnected = false; setStatus('offline', 'Stream ended'); });
  c.on(ControlEvent.DISCONNECTED, () => {
    if (tt !== c) return;
    if (wantConnected && data.settings.autoReconnect) scheduleReconnect('Disconnected — reconnecting in 10s…', 10000);
    else setStatus('offline', 'Disconnected');
  });
  c.on(ControlEvent.ERROR, ({ info } = {}) => { if (info) log('TikTok: ' + info, 'warn'); });

  try {
    const state = await c.connect();
    if (state.roomId !== lastRoomId) { // a new stream, not a reconnect to the same one
      lastRoomId = state.roomId;
      engine.reset();
      Object.keys(stats).forEach((k) => (stats[k] = 0));
      send('stats', stats);
    }
    setStatus('live', `Live as @${username}`);
    log(`Connected to @${username}'s LIVE (room ${state.roomId})`, 'good');
    try {
      const gifts = c.availableGifts || (await c.fetchAvailableGifts());
      const n = setGifts(gifts);
      if (n) log(`Loaded ${n} gifts from TikTok`);
    } catch { /* optional */ }
  } catch (e) {
    const msg = String(e?.message || e);
    const offline = /offline|not live|UserOffline/i.test(msg + (e?.name || ''));
    // Right after Go Live, TikTok often takes a few seconds to show the live, so check every 5 s for 2 minutes, then every 30 s.
    const fresh = Date.now() - goLiveAt < 120000;
    const wait = fresh ? 5 : 30;
    if (wantConnected && (data.settings.autoReconnect || fresh)) {
      scheduleReconnect(offline ? `@${username} isn't live yet — checking again in ${wait}s…` : `Couldn't connect (${msg}) — retrying in ${wait}s…`, wait * 1000);
    } else setStatus('error', offline ? `@${username} isn't live right now` : `Couldn't connect: ${msg}`);
  }
}
function scheduleReconnect(text, ms) {
  setStatus('waiting', text);
  clearTimeout(reconnectTimer);
  reconnectTimer = setTimeout(() => { if (wantConnected) connectTikTok(); }, ms);
}
async function disconnectTikTok() {
  wantConnected = false;
  clearTimeout(reconnectTimer);
  if (tt) { const c = tt; tt = null; try { await c.disconnect(); } catch {} }
  setStatus('offline', 'Not connected');
}

// ---------- games ----------
function detectEngine(exe) {
  try {
    const dir = path.dirname(exe);
    const base = path.basename(exe, path.extname(exe));
    const dataDir = path.join(dir, base + '_Data');
    const bep = fs.existsSync(path.join(dir, 'BepInEx'));
    if (fs.existsSync(dataDir) || fs.existsSync(path.join(dir, 'UnityPlayer.dll'))) {
      if (fs.existsSync(path.join(dir, 'GameAssembly.dll'))) return { engine: 'Unity (IL2CPP)', moddable: 'harder', bepinex: bep };
      if (fs.existsSync(path.join(dataDir, 'Managed', 'Assembly-CSharp.dll'))) return { engine: 'Unity (Mono)', moddable: 'easy', bepinex: bep };
      return { engine: 'Unity', moddable: 'unknown', bepinex: bep };
    }
    return { engine: 'Other', moddable: 'keys only', bepinex: bep };
  } catch { return { engine: 'Unknown', moddable: 'unknown', bepinex: false }; }
}
async function exeIcon(exe) {
  try { const img = await app.getFileIcon(exe, { size: 'large' }); return img.toDataURL(); } catch { return ''; }
}
function copyToStore(file, sub) {
  const dir = path.join(app.getPath('userData'), sub);
  fs.mkdirSync(dir, { recursive: true });
  const dest = path.join(dir, Date.now() + '-' + path.basename(file));
  fs.copyFileSync(file, dest);
  return dest;
}

// ---------- game plugins (the in-game half of BlumMods) ----------
const MANIFEST_FILE = () => path.join(app.getPath('userData'), 'plugins.json');
let pluginManifest = { games: [] };
function cleanManifest(m) {
  // A plugin is either a DLL for the game's mod loader, or (type "console") a list of console lines: no download.
  // "f4se" (Fallout 4): a native mod DLL that runs the same lines inside the game, without the console.
  const isConsole = (g) => g && (g.type === 'console' || g.type === 'f4se');
  const isLinesDll = (g) => g && g.type === 'f4se';
  const lines = (a, n = 20) => (Array.isArray(a) ? a : []).slice(0, n).map((l) => str(l, 160)).filter((l) => SAFE_LINE.test(l));
  const games = (Array.isArray(m?.games) ? m.games : []).slice(0, 200).filter((g) => (isConsole(g) && !isLinesDll(g)) || (g && /^[\w.-]+\.dll$/i.test(g.file || '') && /^[0-9a-f]{64}$/i.test(g.sha256 || ''))).map((g) => ({
    id: str(g.id, 60), name: str(g.name, 120), exe: (Array.isArray(g.exe) ? g.exe : []).slice(0, 10).map((e) => str(e, 120)), version: str(g.version, 20).replace(/[^\w.-]/g, ''),
    ...(isLinesDll(g) ? { type: 'f4se', file: g.file, sha256: g.sha256.toLowerCase() } : isConsole(g)
      ? { type: 'console', console: { bat: /^\w{1,20}$/.test(g.console?.bat || '') ? g.console.bat : 'blum', key: /^[`~\w]{1,10}$/.test(g.console?.key || '') ? g.console.key : '`' } }
      : { file: g.file, sha256: g.sha256.toLowerCase() }),
    actions: (Array.isArray(g.actions) ? g.actions : []).slice(0, 300).filter((a) => a && /^[\w.-]{1,60}$/.test(a.id || '')).map((a) => ({
      id: a.id, label: str(a.label, 80) || a.id, category: str(a.category, 40), icon: str(a.icon, 8), desc: str(a.desc, 400),
      aliases: (Array.isArray(a.aliases) ? a.aliases : []).slice(0, 30).filter((x) => typeof x === 'string' && /^[A-Za-z0-9_.-]{1,60}$/.test(x)),
      popup: a.popup && typeof a.popup.text === 'string' ? { text: str(a.popup.text, 80), tone: ['good', 'bad', 'multiplier'].includes(a.popup.tone) ? a.popup.tone : 'good' } : null,
      ...(isConsole(g) ? {
        commands: lines(a.commands), choices: (Array.isArray(a.choices) ? a.choices : []).slice(0, 50).map((c) => lines(c)).filter((c) => c.length), pick: (Array.isArray(a.pick) ? a.pick : []).slice(0, 100).map((x) => str(x, 40)).filter((x) => /^[\w.]{1,40}$/.test(x)),
        timed: a.timed && typeof a.timed === 'object' ? { param: /^\w{1,40}$/.test(a.timed.param || '') ? a.timed.param : 'seconds', label: str(a.timed.label, 40), key: str(a.timed.key, 40).replace(/[^\w]/g, '') || a.id, on: lines(a.timed.on), off: lines(a.timed.off), event: /^[a-z_]{1,20}$/i.test(a.timed.event || '') ? a.timed.event : '', group: str(a.timed.group, 20).replace(/[^\w]/g, ''), priority: num(a.timed.priority, 0, 0, 100), shared: a.timed.shared === true } : null,
        toggle: a.toggle && typeof a.toggle === 'object' && /^\w{1,40}$/.test(a.toggle.key || '') ? { key: a.toggle.key, label: str(a.toggle.label, 40), on: lines(a.toggle.on), off: lines(a.toggle.off) } : null,
        timeoff: a.timeoff && typeof a.timeoff === 'object' && /^\w{1,40}$/.test(a.timeoff.key || '') ? { key: a.timeoff.key, param: /^\w{1,40}$/.test(a.timeoff.param || '') ? a.timeoff.param : 'seconds' } : null,
        gun: cleanGun(a.gun), custom: cleanCustom(a.custom), ungun: a.ungun === true,
      } : {}),
      params: (Array.isArray(a.params) ? a.params : []).slice(0, 12).filter((p) => p && /^\w{1,40}$/.test(p.id || '')).map((p) => ({ id: p.id, name: str(p.name, 40), label: str(p.label, 40), default: num(p.default, 0, -1e15, 1e15), min: num(p.min, 0, -1e15, 1e15), max: num(p.max, 1e15, -1e15, 1e15), step: num(p.step, 1, 0.0001, 1e12) })),
    })),
  }));
  return { games };
}
function loadManifest() { try { pluginManifest = cleanManifest(JSON.parse(fs.readFileSync(MANIFEST_FILE(), 'utf8'))); } catch { /* none yet */ } migrateAliases(); }
// An action that was merged into another (e.g. the seven deathclaws into "Spawn Deathclaw") lists the old ids as aliases.
// Saved rules that still use an old id are moved to the new action, and renamed when the name was the automatic "Gift → Action".
function migrateAliases() {
  let changed = false;
  for (const r of Array.isArray(data.rules) ? data.rules : []) {
    if (!r || !Array.isArray(r.actions)) continue;
    const g = (data.games || []).find((x) => x.id === r.gameId);
    const acts = (g && modloader.pluginFor(g, pluginManifest)?.actions) || [];
    for (const a of r.actions) {
      if (!a || a.kind !== 'game' || acts.some((x) => x.id === a.action)) continue;
      const to = acts.find((x) => (x.aliases || []).includes(a.action));
      if (!to) continue;
      a.action = to.id; changed = true;
      const known = new Set((to.params || []).map((p) => p.id));
      a.params = Object.fromEntries(Object.entries(a.params || {}).filter(([k]) => known.has(k)));
      if (r.actions.length === 1 && typeof r.name === 'string' && r.name.includes(' → ')) r.name = r.name.split(' → ')[0] + ' → ' + to.label;
    }
  }
  if (changed) { try { save(); } catch { /* next time */ } }
}
const modStatuses = () => Object.fromEntries(data.games.map((g) => [g.id, modloader.status(g, pluginManifest)]));
// Fetches the newest plugin list. Returns true when it got one. 2026-12-04: a failed refresh used to be silent,
// so Carter's game kept the old Fallout 4 plugin (2.4.0) and nobody could tell why. Now each try has a time
// limit, it tries 3 times, and a failure is logged (once per kind of error, so it doesn't flood the feed).
let lastManifestError = '';
async function refreshManifest() {
  let why = '';
  for (let attempt = 1; attempt <= 3; attempt++) {
    try {
      const res = await net.fetch(modloader.PLUGINS_BASE + 'plugins.json?t=' + Date.now(), { cache: 'no-store', signal: AbortSignal.timeout(15000) });
      if (!res.ok) throw new Error(res.status === 404 ? 'the plugin list is being republished (404)' : `HTTP ${res.status}`);
      const m = await res.json();
      if (!Array.isArray(m?.games)) throw new Error('the plugin list looks wrong');
      pluginManifest = cleanManifest(m);
      fs.writeFileSync(MANIFEST_FILE(), JSON.stringify(m));
      try { migrateAliases(); } catch (e) { log(`Couldn't move old triggers to merged actions (${e.message})`, 'warn'); }
      send('plugins', { manifest: pluginManifest, statuses: modStatuses() });
      if (lastManifestError) log('Got the newest game plugin list again', 'good');
      lastManifestError = '';
      return true;
    } catch (e) {
      why = e?.name === 'TimeoutError' ? 'timed out' : e?.message || String(e);
      if (attempt < 3) await sleep(attempt * 2000);
    }
  }
  if (why !== lastManifestError) log(`Couldn't get the newest game plugin list (${why}). Using the saved one; trying again later.`, 'warn');
  lastManifestError = why;
  return false;
}
// Put the newest plugin into every game that has the mod loader and a plugin available.
async function syncPlugins() {
  for (const g of data.games) {
    const st = modloader.status(g, pluginManifest);
    if (!st.hasActions || st.state === 'none' || st.state === 'unsupported' || st.plugin === st.pluginLatest) continue;
    try {
      await modloader.installPlugin(g, modloader.pluginFor(g, pluginManifest), (u) => net.fetch(u, { cache: 'no-store' }));
      log(`${g.name}: BlumMods plugin v${st.pluginLatest} installed${st.plugin ? ' (updated)' : ''}`, 'good');
    } catch (e) { log(`${g.name}: couldn't install the BlumMods plugin (${e.message})`, 'warn'); }
  }
  send('plugins', { manifest: pluginManifest, statuses: modStatuses() });
}
// Every game that has a BlumMods plugin and is installed in Steam gets a card by itself (once).
const pendingAuto = new Set(); // ids the window hasn't confirmed yet, so a save from it can't drop them
async function autoAddGames() {
  let found = [];
  try { found = autoadd.gamesToAdd(pluginManifest.games, data.games, data.autoAdded, autoadd.steamLibraries()); } catch (e) { log(`Couldn't look for modded games in Steam (${e.message})`, 'warn'); return; }
  if (!found.length) return;
  const added = [];
  for (const { entry, exe } of found) {
    const g = { id: Math.random().toString(36).slice(2, 10), name: entry.name || path.basename(exe, '.exe'), exe, launchArgs: '', icon: await exeIcon(exe), cover: '', ...detectEngine(exe), addedAt: Date.now() };
    delete g.bepinex;
    data.games.push(g); added.push(g); pendingAuto.add(g.id);
    data.autoAdded.push(...(entry.exe || []).map((e) => String(e).toLowerCase()));
    log(`${g.name} has a BlumMods mod, so it was added to your games`, 'good');
  }
  data = cleanData(data); save();
  send('games-added', { games: data.games.filter((g) => pendingAuto.has(g.id)), autoAdded: data.autoAdded });
}
// BLUM_NO_SYNC (dev screenshots only): never touch real game folders from a test run.
const refreshPlugins = async () => { if (process.env.BLUM_NO_SYNC) return; await refreshManifest(); await autoAddGames(); await syncPlugins(); };

// ---------- updates ----------
let updater = null;
let updateInfo = null;
let updateState = { state: 'idle' };
const setUpdate = (s) => { updateState = s; send('update', s); };
function initUpdater() {
  const repo = require('../package.json').blummods?.updateRepo;
  if (!repo) return;
  const dev = !app.isPackaged; // the BLUM_UPDATE_* test switches do nothing in the installed app
  const resourcesDir = app.isPackaged ? process.resourcesPath : process.env.BLUM_UPDATE_RESOURCES || null;
  if (!resourcesDir) return; // running from source: nothing to swap
  updater = new Updater({
    repo, currentVersion: app.getVersion(), resourcesDir, workDir: path.join(app.getPath('userData'), 'updates'),
    ...(dev && process.env.BLUM_UPDATE_API ? { apiBase: process.env.BLUM_UPDATE_API } : {}),
  });
  updater.cleanup();
  setTimeout(() => checkForUpdate(false), 4000);
  setInterval(() => checkForUpdate(false), 3 * 60 * 60 * 1000);
}
async function checkForUpdate(manual) {
  if (!updater) { if (manual) setUpdate({ state: 'none', manual, text: 'Updates only work in the installed app.' }); return; }
  if (['downloading', 'restarting'].includes(updateState.state)) return;
  try {
    const info = await updater.check();
    if (info) { updateInfo = info; setUpdate({ state: 'available', version: info.version, notes: info.notes }); }
    else if (manual) setUpdate({ state: 'none', manual, text: `You're on the latest version (v${app.getVersion()}).` });
  } catch (e) { if (manual) setUpdate({ state: 'error', manual, text: String(e.message || e) }); }
}
async function installUpdate() {
  if (!updater || !updateInfo || updateState.state === 'downloading') return;
  const info = updateInfo;
  try {
    setUpdate({ state: 'downloading', version: info.version, pct: 0 });
    const file = await updater.download(info, (pct) => setUpdate({ state: 'downloading', version: info.version, pct }));
    updater.stage(file, info);
    setUpdate({ state: 'restarting', version: info.version });
    keys?.stop();
    try { updater.apply(); }
    catch (e) {
      if (process.platform !== 'win32') throw e;
      // Windows wouldn't let go of the folder while we're running: swap it right after we close.
      const cmd = path.join(app.getPath('userData'), 'updates', 'swap.cmd');
      fs.writeFileSync(cmd, ['@echo off', 'cd /d "%~1"', 'for /l %%i in (1,1,30) do (', '  move /y app app-old >nul 2>&1 && goto swapped', '  timeout /t 1 /nobreak >nul', ')', 'goto launch', ':swapped', 'move /y app-new app >nul 2>&1 || move /y app-old app >nul 2>&1', ':launch', 'start "" "%~2"', ''].join('\r\n'));
      fs.rmSync(updater.oldDir, { recursive: true, force: true });
      spawn('cmd.exe', ['/c', cmd, updater.resourcesDir, process.execPath], { detached: true, stdio: 'ignore', windowsHide: true }).unref();
      setTimeout(() => app.exit(0), 300);
      return;
    }
    setTimeout(() => { app.relaunch(); app.exit(0); }, 900);
  } catch (e) {
    setUpdate({ state: 'error', version: info.version, text: `Update failed: ${String(e.message || e)}` });
  }
}

// ---------- IPC ----------
const APP_PAGE = pathToFileURL(path.join(__dirname, 'renderer', 'index.html')).href;
function wireIpc() {
  // Refuse commands from anything that is not BlumMods' own page.
  const realHandle = ipcMain.handle.bind(ipcMain);
  ipcMain.handle = (channel, fn) => realHandle(channel, (e, ...args) => {
    const from = e.senderFrame ? e.senderFrame.url : '';
    if (from.split(/[?#]/)[0] !== APP_PAGE) throw new Error('blocked');
    return fn(e, ...args);
  });
  ipcMain.handle('mod-status', () => modStatuses());
  ipcMain.handle('plugins-refresh', async () => { await refreshPlugins(); return { manifest: pluginManifest, statuses: modStatuses() }; });
  ipcMain.handle('mod-install', async (_e, id) => {
    const g = data.games.find((x) => x.id === id);
    if (!g) return { ok: false, error: 'Game not found' };
    try {
      log(`Installing the mod loader for ${g.name}…`);
      await modloader.install(g, (u) => net.fetch(u), (pct) => send('mod-progress', { id, pct }));
      log(`Mod loader installed for ${g.name}. Launch the game once and let it reach the main menu to finish setup.`, 'good');
      await syncPlugins();
      return { ok: true, statuses: modStatuses() };
    } catch (e) { log(`Mod loader install failed: ${e.message}`, 'bad'); return { ok: false, error: String(e.message || e), statuses: modStatuses() }; }
  });
  ipcMain.handle('mod-remove', (_e, id) => {
    const g = data.games.find((x) => x.id === id);
    if (!g) return { ok: false };
    try { modloader.uninstall(g); log(`Mod loader removed from ${g.name}`); return { ok: true, statuses: modStatuses() }; }
    catch (e) { return { ok: false, error: /EPERM|EBUSY|EACCES/.test(e.code || '') ? 'Close the game first.' : String(e.message || e), statuses: modStatuses() }; }
  });
  ipcMain.handle('update-check', () => checkForUpdate(true));
  ipcMain.handle('update-install', () => installUpdate());
  ipcMain.handle('get-init', () => ({ manifest: pluginManifest, feed: { on: !!feedWss, port: Number(data.settings.feedPort) || 21213, clients: feedWss ? feedWss.clients.size : 0 }, update: updateState, gifts: giftCatalog, data, status, stats, keyChoices: KEY_CHOICES, mods: [...mods.values()], userData: app.getPath('userData'), version: app.getVersion() }));
  ipcMain.handle('save', (_e, next) => {
    const portChanged = next.settings?.port !== data.settings.port;
    const feedChanged = next.settings?.feedOn !== data.settings.feedOn || next.settings?.feedPort !== data.settings.feedPort;
    const fresh = cleanData(next);
    // A save sent before the window heard about auto-added games must not wipe them out.
    for (const id of [...pendingAuto]) {
      if (fresh.games.some((g) => g.id === id)) pendingAuto.delete(id);
      else { const g = data.games.find((x) => x.id === id); if (g) fresh.games.push(g); }
    }
    fresh.autoAdded = [...new Set([...fresh.autoAdded, ...data.autoAdded])];
    data = fresh; save();
    if (feedChanged) startFeed();
    if (portChanged) { try { server.close(); } catch {} startServer(); }
    return true;
  });
  ipcMain.handle('connect', () => {
    if (data.settings.shareUsage) trackUsage('live_connection_requested', app.getVersion());
    goLiveAt = Date.now();
    return connectTikTok();
  });
  ipcMain.handle('refresh-gifts', async () => {
    try { return { ok: true, count: await fetchGiftsDirect() }; } catch { /* fall back to asking through the live room */ }
    try {
      let c = tt;
      if (!c || !c.roomId) {
        const username = String(data.settings.username || '').trim().replace(/^@/, '');
        if (!username) return { ok: false, error: 'Type your TikTok username at the top first.' };
        const { TikTokLiveConnection } = await import('tiktok-live-connector');
        c = new TikTokLiveConnection(username, data.settings.signApiKey ? { signApiKey: data.settings.signApiKey } : {});
        await c.fetchRoomId();
      }
      const n = setGifts(await c.fetchAvailableGifts());
      return n ? { ok: true, count: n } : { ok: false, error: 'TikTok sent back an empty gift list.' };
    } catch (e) { return { ok: false, error: String(e?.message || e) }; }
  });
  ipcMain.handle('disconnect', () => disconnectTikTok());
  ipcMain.handle('simulate', (_e, ev) => {
    if (!ev || !TRIGGER_TYPES.includes(ev.type)) return;
    const u = ev.user || {};
    handleEvent({
      type: ev.type, user: { uniqueId: str(u.uniqueId, 60) || 'test_viewer', nickname: str(u.nickname, 60) || 'test_viewer', avatar: '' },
      gift: ev.type === 'gift' ? { name: str(ev.gift?.name, 80) || 'Rose', image: /^https:/.test(ev.gift?.image || '') ? str(ev.gift.image, 600) : '', diamonds: num(ev.gift?.diamonds, 1, 0, 1e9), count: num(ev.gift?.count, 1, 1, 9999) } : undefined,
      likeCount: num(ev.likeCount, 1, 1, 1e6), comment: str(ev.comment, 300),
    });
  });
  ipcMain.handle('test-actions', (_e, { name, actions } = {}) => enqueue(str(name, 120) || 'Test', (Array.isArray(actions) ? actions : []).slice(0, 20).map(cleanAction).filter(Boolean), {
    type: 'gift', user: { uniqueId: 'test_viewer', nickname: 'Test Viewer' }, gift: { name: 'Rose', diamonds: 1, count: 1 }, comment: '', likeCount: 1,
  }));
  ipcMain.handle('clear-queue', () => dispatcher.clear());
  ipcMain.handle('reset-session', () => { engine.reset(); Object.keys(stats).forEach((k) => (stats[k] = 0)); send('stats', stats); });
  ipcMain.handle('pick-exe', async () => {
    const r = await dialog.showOpenDialog(win, { title: 'Pick the game .exe', properties: ['openFile'], filters: [{ name: 'Games', extensions: ['exe', 'lnk', 'url'] }, { name: 'All files', extensions: ['*'] }] });
    if (r.canceled || !r.filePaths[0]) return null;
    const exe = r.filePaths[0];
    return { exe, name: path.basename(exe, path.extname(exe)), icon: await exeIcon(exe), ...detectEngine(exe) };
  });
  ipcMain.handle('pick-image', async () => {
    const r = await dialog.showOpenDialog(win, { title: 'Pick cover art', properties: ['openFile'], filters: [{ name: 'Images', extensions: ['png', 'jpg', 'jpeg', 'webp', 'gif'] }] });
    if (r.canceled || !r.filePaths[0]) return null;
    return pathToFileURL(copyToStore(r.filePaths[0], 'covers')).href;
  });
  ipcMain.handle('pick-sound', async () => {
    const r = await dialog.showOpenDialog(win, { title: 'Pick a sound', properties: ['openFile'], filters: [{ name: 'Audio', extensions: ['mp3', 'wav', 'ogg', 'm4a'] }] });
    if (r.canceled || !r.filePaths[0]) return null;
    return copyToStore(r.filePaths[0], 'sounds');
  });
  ipcMain.handle('launch-game', async (_e, id) => {
    const g = data.games.find((x) => x.id === id);
    if (!g) return false;
    if (!fs.existsSync(g.exe) || !fs.statSync(g.exe).isFile()) { log(`Can't find ${g.name} at ${g.exe}. Edit the game and pick its file again.`, 'bad'); return false; }
    data.activeGameId = id; save();
    const fresh = await refreshManifest(); // pick up mod updates published since BlumMods started (it used to need an app restart)
    await syncPlugins();
    const appId = /\.exe$/i.test(g.exe) ? steamAppId(g.exe) : '';
    const st = modloader.status(g, pluginManifest);
    const modded = st.hasActions && st.state !== 'none' && st.state !== 'unsupported' && st.kind !== 'console';
    if (modded) log(`${g.name}: BlumMods plugin installed v${st.plugin || 'none'}, newest v${st.pluginLatest}${fresh ? '' : ' (saved list, the newest may be missing)'}`);
    if (/\.exe$/i.test(g.exe) && await isRunning(g.exe)) {
      if (modded && st.plugin !== st.pluginLatest) log(`${g.name} is running with the old BlumMods plugin v${st.plugin || 'none'}. Close the game and press Launch again to get v${st.pluginLatest}.`, 'warn');
      else log(`${g.name} is already running, so it wasn't started again. Its triggers are active.`, 'good');
      return true;
    }
    // A newer plugin is published but couldn't be installed: don't start the game with the old one.
    if (modded && st.plugin !== st.pluginLatest) {
      log(`${g.name} wasn't started: its BlumMods plugin v${st.pluginLatest} couldn't be installed (it still has v${st.plugin || 'none'}). See the line above for why, fix it, then press Launch again.`, 'bad');
      return false;
    }
    const f4seLoader = modloader.pluginFor(g, pluginManifest)?.type === 'f4se' ? path.join(path.dirname(g.exe), 'f4se_loader.exe') : '';
    if (f4seLoader && fs.existsSync(f4seLoader)) {
      // F4SE games must start through f4se_loader.exe, or the mod doesn't load. Steam just has to be running.
      try { spawn(f4seLoader, [], { cwd: path.dirname(g.exe), detached: true, stdio: 'ignore' }).unref(); }
      catch (e) { log(`Couldn't start ${g.name} through F4SE: ${e.message}`, 'bad'); return false; }
    } else if (f4seLoader) {
      log(`${g.name} needs F4SE for its BlumMods mod. Install F4SE and the Address Library first (see the game card).`, 'bad');
      return false;
    } else if (/\.(lnk|url)$/i.test(g.exe)) { const err = await shell.openPath(g.exe); if (err) log(err, 'bad'); }
    else if (appId) {
      if (modloader.pluginFor(g, pluginManifest) && await steamOpenedByGame()) {
        log(`Steam was opened by a game, so ${g.name} would start WITHOUT its mod. Fix: right-click the Steam icon in the tray → Exit, open Steam again, then press Launch again.`, 'bad');
        send('alert', { text: 'Restart Steam first: tray icon → Exit, then open Steam and Launch again', color: '#ff4d6a', seconds: 10 });
        return false;
      }
      // Through Steam, so the game never has to restart itself (see steam.js for why that breaks mods).
      const url = g.launchArgs ? `steam://run/${appId}//${encodeURIComponent(g.launchArgs)}/` : `steam://rungameid/${appId}`;
      try { await shell.openExternal(url); } catch (e) { log(`Couldn't ask Steam to start ${g.name}: ${e.message}`, 'bad'); return false; }
    } else {
      try { spawn(g.exe, g.launchArgs ? g.launchArgs.split(' ') : [], { cwd: path.dirname(g.exe), detached: true, stdio: 'ignore' }).unref(); }
      catch (e) { log(`Couldn't launch ${g.name}: ${e.message}`, 'bad'); return false; }
    }
    log(`Launched ${g.name}${f4seLoader ? ' through F4SE' : appId ? ' through Steam' : ''} — its triggers are now active`, 'good');
    // A modded game says hello within a minute or two. If it doesn't, the likely reason is a Steam that a game opened.
    if (modloader.pluginFor(g, pluginManifest)) {
      const launchedAt = Date.now();
      setTimeout(() => {
        if (lastModHello >= launchedAt) return;
        log(`${g.name} started, but its BlumMods mod hasn't connected. Fix: close the game, fully quit Steam (right-click its tray icon → Exit), open Steam again, then launch from BlumMods.`, 'warn');
      }, 120000);
    }
    return true;
  });
  ipcMain.handle('open-folder', (_e, p) => {
    try {
      let dir = path.resolve(String(p || ''));
      if (fs.statSync(dir).isFile()) dir = path.dirname(dir);
      if (fs.statSync(dir).isDirectory()) return shell.openPath(dir);
    } catch { /* not there */ }
    return '';
  });
  ipcMain.handle('open-url', (_e, u) => { if (/^https?:\/\//.test(u)) shell.openExternal(u); });
  ipcMain.handle('export-data', async () => {
    const r = await dialog.showSaveDialog(win, { title: 'Back up BlumMods setup', defaultPath: 'blummods-backup.json' });
    if (r.canceled || !r.filePath) return false;
    fs.writeFileSync(r.filePath, JSON.stringify(data, null, 2)); return true;
  });
  ipcMain.handle('import-data', async () => {
    const r = await dialog.showOpenDialog(win, { title: 'Restore BlumMods backup', properties: ['openFile'], filters: [{ name: 'JSON', extensions: ['json'] }] });
    if (r.canceled || !r.filePaths[0]) return null;
    let d;
    try { d = JSON.parse(fs.readFileSync(r.filePaths[0], 'utf8')); } catch { log('That file is not a BlumMods backup', 'bad'); return null; }
    data = cleanData(d); save(); startFeed();
    return data;
  });
}

app.whenReady().then(() => {
  load();
  if (data.settings.shareUsage) trackUsage('app_opened', app.getVersion());
  loadGifts();
  loadManifest();
  keys = new KeySender(app.getPath('userData'), log);
  if (process.platform === 'win32') setTimeout(() => keys.ensure(), 1500); // warm up so the first press isn't cut short
  wireIpc();
  createWindow();
  startServer();
  startFeed();
  initUpdater();
  setTimeout(refreshPlugins, 3000);
  // Keep the plugin list fresh while BlumMods stays open (a failed refresh tries again here; Launch installs).
  setInterval(() => { if (!process.env.BLUM_NO_SYNC) refreshManifest().catch(() => {}); }, 10 * 60 * 1000);
  if (!giftCatalog.length || giftsAreStale()) setTimeout(() => fetchGiftsDirect().then((n) => log(`Loaded ${n} gifts from TikTok`)).catch(() => {}), 2500);
});
app.on('window-all-closed', () => {
  diagFlush(); keys?.stop(); app.quit(); });
