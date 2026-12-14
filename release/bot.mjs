// Fake friends to test the ghosts without a second PC (Node 22+, native WebSocket).
// Each bot joins the room, reads the position of the first real player and walks in circles around them.
//   node tools/mp_server/bot.mjs [count] [character]
// Variables: MP_SERVER (default: the public Render server), MP_ROOM (default MARVEL), MP_RADIUS (default 3),
// MP_LEVEL (default: the real player's level, e.g. "0:Manhattan"; another level = the bot should not appear).
const server = process.env.MP_SERVER || 'wss://lego-marvel-mp-server.onrender.com';
const room = process.env.MP_ROOM || 'MARVEL';
const count = Math.max(1, Math.min(15, Number(process.argv[2] || 1)));
const character = process.argv[3] || '-';
const radius = Number(process.env.MP_RADIUS || 3);
const forcedLevel = process.env.MP_LEVEL || '';
const jumpEvery = Number(process.env.MP_JUMP || 0);
// MP_ACTION=<type>: every 4 s the bot performs this action (0 = normal attack; other numbers = character states).
const actionType = process.env.MP_ACTION === undefined ? -1 : Number(process.env.MP_ACTION); // seconds between 1.5 m jumps (0 = no jumping)

function startBot(index) {
  const name = `Bot${index + 1}`;
  const ws = new WebSocket(server);
  let selfId = 0;
  let center = null; // position of the real player
  const names = new Map(); // id -> name (p|id|name)
  ws.addEventListener('open', () => ws.send(`j|${room}|${name}|3|`));
  ws.addEventListener('message', (event) => {
    const text = String(event.data);
    if (text.startsWith('w|')) { selfId = Number(text.slice(2)); console.log(name, 'entrou na sala', room, 'id', selfId); return; }
    if (text.startsWith('e|')) { console.log(name, 'recusado:', text); return; }
    if (text.startsWith('p|')) { const [, id, who] = text.split('|'); names.set(Number(id), who || ''); return; }
    if (!text.startsWith('s|')) return;
    const parts = text.split('|'); // s|id|area|character|x|y|z|...
    const from = Number(parts[1]);
    if (parts[2].startsWith('!') || parts.length < 14) return;
    if (process.env.MP_SHOW_ACTIONS && index === 0 && parts[2] !== lastArea.get(from)) { // print the actions received
      lastArea.set(from, parts[2]);
      if (parts[2] !== 'lmsh') console.log('ação de', from, parts[3], parts[2]);
    }
    if ((names.get(from) || '').startsWith('Bot') || parts[13] !== '1') return; // only follow real players in the world
    // Keep following the same player; if they vanished (reconnected with a new id), follow whoever is sending now.
    if (!center || center.id === from || Date.now() - center.at > 3000) center = { id: from, at: Date.now(), x: Number(parts[4]), y: Number(parts[5]), z: Number(parts[6]), level: parts[15] };
  });
  ws.addEventListener('error', () => console.error(name, 'erro de conexão'));
  const started = Date.now();
  const lastArea = new Map();
  // Point the bot follows: chases the player at up to 7 m/s (like someone running) instead of jumping along.
  // Only snaps if the player went too far (loading screen, game teleport).
  let follow = null;
  setInterval(() => {
    if (ws.readyState !== WebSocket.OPEN || !center) return;
    if (!follow) follow = { x: center.x, y: center.y, z: center.z };
    const dx = center.x - follow.x, dy = center.y - follow.y, dz = center.z - follow.z;
    const dist = Math.hypot(dx, dy, dz);
    if (dist > 40) follow = { x: center.x, y: center.y, z: center.z };
    else if (dist > 0) {
      const step = Math.min(1, (7 * 0.05) / dist);
      follow.x += dx * step; follow.y += dy * step; follow.z += dz * step;
    }
    const angle = (Date.now() - started) / 2000 + (index * 2 * Math.PI) / count;
    const x = follow.x + Math.cos(angle) * radius;
    const z = follow.z + Math.sin(angle) * radius;
    const level = forcedLevel || center.level || '-';
    const phase = jumpEvery > 0 ? ((Date.now() - started) / 1000) % jumpEvery : 99;
    const lift = phase < 0.8 ? Math.sin((phase / 0.8) * Math.PI) * 1.5 : 0;
    // Every 4 s the bot performs an action: "lmsh:seq:type:sub:extra:block:d0:d1" in the first field.
    const actionSeq = actionType >= 0 ? Math.floor((Date.now() - started) / 4000) + 1 : 0;
    const area = actionSeq ? `lmsh:${actionSeq}:${actionType}:-1:0:${actionType === 0 ? 1 : 0}:${actionType === 0 ? '1810172' : '0'}:0` : 'lmsh';
    // MP_FIRST_CHAR: start as another character and switch after MP_FIRST_MS (forces the ghost to be recreated).
    const now = (process.env.MP_FIRST_CHAR && Date.now() - started < Number(process.env.MP_FIRST_MS || 8000)) ? process.env.MP_FIRST_CHAR : character;
    const state = [area, now, x.toFixed(3), (follow.y + lift).toFixed(3), z.toFixed(3), 1, (-Math.sin(angle) * radius / 2).toFixed(3), (Math.cos(angle) * radius / 2).toFixed(3), (-Math.sin(angle)).toFixed(3), Math.cos(angle).toFixed(3), 0, 1, 0, level, 0, 0, 0, 0, 0, 0].join('|');
    ws.send(`s|${state}`);
  }, 50);
  setInterval(() => { if (ws.readyState === WebSocket.OPEN) ws.send('t|' + Date.now()); }, 1000);
  // MP_EVENT=<text>: the first bot sends this game event 5 s after joining (e.g. bu|0:Manhattan|name|0).
  if (process.env.MP_EVENT && index === 0) setTimeout(() => { ws.send('s|!g|' + process.env.MP_EVENT); console.log(name, 'evento enviado'); }, 5000);
  process.on('SIGINT', () => { try { ws.send('q'); ws.close(); } catch { /* closed */ } process.exit(0); });
}

for (let i = 0; i < count; ++i) setTimeout(() => startBot(i), i * 300);
