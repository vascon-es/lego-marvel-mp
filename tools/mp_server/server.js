// Room server for the LEGO Marvel Super Heroes PC online multiplayer.
// Plain Node.js (no dependencies): `node server.js` (port = PORT or 8081). Runs on Render as a "Web Service".
// It only forwards messages: each game sends its player's state and receives the others' in the same room.
//   client -> server: j|room|name|version|password[|h or j]   s|state   k (keep alive)   t|time (ping)   q (leaving)
//                     (h = created the room: if a guest got in first, the room is handed to them)
//                     L|1 or L|0 (owner: lock/unlock)   x|id (owner: kick)
//                     S|index|count|path|base64 (owner: their save file, in pieces; kept while they own the room)
//   HTTP GET /save?room=CODE (header x-room-pass if the room has one): "path\nbase64" of the owner's save, or 404.
//   The launcher of whoever joins downloads it before the game loads, so everyone plays on the host's save.
//   server -> client: w|id   p|id|name   l|id   s|id|state   o|id (owner)   L|0/1 (locked)   e|code|text
//                     h|time (the owner's save changed: fetch GET /save again; old clients ignore it)
// Rooms: nobody lists rooms; whoever knows the code (and the password, if the creator set one) gets in. The first
// one in is the owner; if they leave, the oldest becomes owner. Kicked players cannot rejoin (by IP) while it exists.
// Against code/password guessing: join and error limits per IP.
'use strict';
const http = require('http');
const crypto = require('crypto');

const PORT = Number(process.env.PORT || 8081);
const MAX_PLAYERS = 16;
const PROTOCOLS = new Set([3]); // 3 = LEGO Marvel Super Heroes PC protocol
const MAX_SOCKETS_PER_IP = 32;     // a whole LAN behind the same IP fits
const JOINS_PER_MINUTE = 20;       // join attempts per IP
const SAVES_PER_MINUTE = 60;       // GET /save per IP (each launcher asks up to 9 times while the host is still uploading)
const MAX_MESSAGE = 128 * 1024;    // a message in several frames
const FAILS_TO_BLOCK = 8;          // errors (password, locked, kicked) in 10 min -> IP blocked for 10 min
const rooms = new Map(); // room -> { next, clients: Map(id -> client), owner, locked, pass, banned: Set(ip) }
const ips = new Map();   // ip -> { sockets, joins: [times], saves: [times], fails: [times], blockedUntil }

function frame(text) {
  const data = Buffer.from(text, 'utf8');
  let head;
  if (data.length < 126) {
    head = Buffer.from([0x81, data.length]);
  } else if (data.length < 65536) {
    head = Buffer.alloc(4);
    head[0] = 0x81; head[1] = 126; head.writeUInt16BE(data.length, 2);
  } else {
    head = Buffer.alloc(10);
    head[0] = 0x81; head[1] = 127; head.writeBigUInt64BE(BigInt(data.length), 2);
  }
  return Buffer.concat([head, data]);
}

function send(client, text) {
  if (!client.closed) client.socket.write(frame(text));
}

function broadcast(room, from, text) {
  for (const c of room.clients.values()) if (c !== from) send(c, text);
}

function clean(s, n) { return String(s || '').replace(/[|\r\n]/g, ' ').slice(0, n); }

function ipInfo(ip) {
  let info = ips.get(ip);
  if (!info) { info = { sockets: 0, joins: [], saves: [], fails: [], blockedUntil: 0 }; ips.set(ip, info); }
  return info;
}

function recent(list, ms) {
  const now = Date.now();
  while (list.length && now - list[0] > ms) list.shift();
  return list.length;
}

function hashPass(pass) { return crypto.createHash('sha256').update('lmshpc-mp-v3|' + pass).digest(); }

// Refuses the join; the errors of someone guessing count towards blocking the IP.
function refuse(client, code, text, counts) {
  if (counts) {
    const info = ipInfo(client.ip);
    info.fails.push(Date.now());
    if (recent(info.fails, 10 * 60000) >= FAILS_TO_BLOCK) info.blockedUntil = Date.now() + 10 * 60000;
  }
  send(client, 'e|' + code + '|' + text);
  setTimeout(() => leave(client), 200); // gives the message time to arrive
}

function setOwner(room, id) {
  if (room.owner !== id) room.save = null; // the new owner uploads theirs
  room.owner = id;
  for (const c of room.clients.values()) send(c, 'o|' + id);
}

function leave(client) {
  if (client.closed) return;
  client.closed = true;
  const info = ips.get(client.ip);
  if (info && --info.sockets <= 0 && !info.fails.length && !info.joins.length && !info.saves.length && info.blockedUntil < Date.now()) ips.delete(client.ip);
  const room = client.room && rooms.get(client.room);
  if (room && room.clients.get(client.id) === client) {
    room.clients.delete(client.id);
    broadcast(room, client, 'l|' + client.id);
    if (room.clients.size === 0) {
      rooms.delete(client.room);
    } else if (room.owner === client.id || !room.clients.has(room.owner)) {
      const remaining = [...room.clients.keys()];
      if (remaining.length > 0) {
        const hosts = remaining.filter((id) => room.clients.get(id).host);
        setOwner(room, Math.min(...(hosts.length ? hosts : remaining))); // the oldest (a host first) becomes owner
      }
    }
  }
  // close the WebSocket way (close frame): Render's proxy only forwards the end of the connection like this; without
  // it the other side only noticed ~20 s later
  try { client.socket.end(Buffer.from([0x88, 0x02, 0x03, 0xe8])); } catch (e) { /* already closed */ }
  setTimeout(() => client.socket.destroy(), 1000);
}

function join(client, text) {
  const [, roomName, name, version, pass = '', role = ''] = text.split('|');
  if (!PROTOCOLS.has(Number(version))) { refuse(client, 'versao', 'versao diferente do servidor', false); return; }
  const info = ipInfo(client.ip);
  if (info.blockedUntil > Date.now()) { refuse(client, 'limite', 'muitas tentativas; espere 10 minutos', false); return; }
  info.joins.push(Date.now());
  if (recent(info.joins, 60000) > JOINS_PER_MINUTE) { refuse(client, 'limite', 'muitas tentativas; espere um minuto', true); return; }
  const key = clean(roomName, 32).trim().toUpperCase();
  if (!key) { refuse(client, 'sala', 'sala vazia', false); return; }
  const secret = clean(pass, 64);
  let room = rooms.get(key);
  if (!room) { // whoever creates the room picks the password (empty = none)
    room = { next: 1, clients: new Map(), owner: 0, locked: false, pass: secret ? hashPass(secret) : null, banned: new Set(), save: null };
    rooms.set(key, room);
  } else {
    if (room.banned.has(client.ip)) { refuse(client, 'expulso', 'voce foi expulso desta sala', true); return; }
    if (room.locked) { refuse(client, 'trancada', 'a sala esta trancada', true); return; }
    if (room.pass && !crypto.timingSafeEqual(room.pass, hashPass(secret))) { refuse(client, 'senha', 'senha errada', true); return; }
    if (room.clients.size >= MAX_PLAYERS) { refuse(client, 'cheia', 'sala cheia (16)', false); return; }
  }
  client.room = key;
  client.id = room.next++;
  client.name = clean(name, 24) || 'Jogador';
  client.host = role === 'h';
  send(client, 'w|' + client.id);
  for (const other of room.clients.values()) send(client, 'p|' + other.id + '|' + other.name);
  room.clients.set(client.id, client);
  broadcast(room, client, 'p|' + client.id + '|' + client.name);
  const owner = room.clients.get(room.owner);
  if (!room.owner || !owner || room.clients.size === 1) {
    setOwner(room, client.id);
  } else if (client.host && !owner.host) {
    // the one who created the room arrives after a guest who got in first: the room (and its save) is theirs
    setOwner(room, client.id);
  } else {
    send(client, 'o|' + room.owner);
  }
  send(client, 'L|' + (room.locked ? 1 : 0));
  console.log(new Date().toISOString(), 'sala +', client.name, '(' + room.clients.size + ')'); // the code is not logged
}

function onMessage(client, text) {
  client.last = Date.now();
  const kind = text[0];
  if (kind === 't') { send(client, text.slice(0, 40)); return; } // ping: goes back to the sender (latency)
  if (kind === 'q') { leave(client); return; } // leaving (Render's proxy does not forward the connection close)
  if (kind === 'j') { if (!client.room) join(client, text); return; }
  const room = client.room && rooms.get(client.room);
  if (!room) return;
  if (!room.owner || !room.clients.has(room.owner)) {
    const keys = [...room.clients.keys()];
    if (keys.length > 0) setOwner(room, Math.min(...keys));
  }
  if (kind === 'o') {
    send(client, 'o|' + (room.owner || client.id));
    return;
  }
  if (kind === 's') {
    if (text.length > 600) return;
    broadcast(room, client, 's|' + client.id + '|' + text.slice(2));
  } else if (kind === 'L' && room.owner === client.id) {
    room.locked = text[2] === '1';
    for (const c of room.clients.values()) send(c, 'L|' + (room.locked ? 1 : 0));
  } else if (kind === 'S' && room.owner === client.id) {
    // S|index|count|path|base64: the owner's save, in pieces (one WebSocket message is at most 64 KB)
    const parts = text.split('|');
    if (parts.length !== 5) return;
    const index = Number(parts[1]), count = Number(parts[2]), path = parts[3], data = parts[4];
    if (!Number.isInteger(index) || !Number.isInteger(count) || count < 1 || count > 40 || index < 0 || index >= count) return;
    if (!/^slot[0-9]{1,2}[\\/][A-Za-z0-9_.-]{1,80}$/i.test(path) || !/^[A-Za-z0-9+/=]*$/.test(data)) return;
    if (index === 0) client.upload = { path, count, pieces: [] };
    const up = client.upload;
    if (!up || up.path !== path || up.count !== count || up.pieces.length !== index) { client.upload = null; return; }
    up.pieces.push(data);
    if (up.pieces.length === count) {
      const base64 = up.pieces.join('');
      client.upload = null;
      if (base64.length > 2 * 1024 * 1024) return;
      room.save = { path, base64, at: Date.now() };
      broadcast(room, client, 'h|' + room.save.at); // the others fetch it now (instead of waiting to poll)
      console.log(new Date().toISOString(), 'save do dono recebido', Math.round(base64.length * 3 / 4 / 1024), 'KB');
    }
  } else if (kind === 'x' && room.owner === client.id) {
    const target = room.clients.get(Number(text.slice(2)));
    if (!target || target === client) return;
    room.banned.add(target.ip);
    send(target, 'e|expulso|o dono da sala te expulsou');
    setTimeout(() => leave(target), 200);
  }
}

function onData(client, chunk) {
  if (client.closed) return; // refused or left: what still arrives must not put it back in a room
  client.buffer = Buffer.concat([client.buffer, chunk]);
  while (!client.closed) {
    const b = client.buffer;
    if (b.length < 2) return;
    const opcode = b[0] & 0x0f;
    const masked = (b[1] & 0x80) !== 0;
    let length = b[1] & 0x7f;
    let offset = 2;
    if (length === 126) { if (b.length < 4) return; length = b.readUInt16BE(2); offset = 4; }
    else if (length === 127) { if (b.length < 10) return; length = Number(b.readBigUInt64BE(2)); offset = 10; }
    if (length > 65536) { leave(client); return; }
    const maskOffset = offset;
    if (masked) offset += 4;
    if (b.length < offset + length) return;
    const payload = Buffer.from(b.subarray(offset, offset + length));
    if (masked) for (let i = 0; i < payload.length; i++) payload[i] ^= b[maskOffset + (i & 3)];
    client.buffer = b.subarray(offset + length);
    if (opcode === 0x8) { leave(client); return; }
    if (opcode === 0x9) { // ping -> pong
      if (payload.length > 125) { leave(client); return; } // not a valid control frame
      client.socket.write(Buffer.concat([Buffer.from([0x8a, payload.length]), payload]));
      continue;
    }
    if (opcode === 0x1 || opcode === 0x0) {
      client.parts.push(payload);
      client.partsSize += payload.length;
      if (client.partsSize > MAX_MESSAGE) { leave(client); return; }
      if (b[0] & 0x80) {
        const message = Buffer.concat(client.parts).toString('utf8');
        client.parts = [];
        client.partsSize = 0;
        onMessage(client, message);
      }
    }
    if (opcode === 0xa) client.last = Date.now();
  }
}

// client IP: on Render it comes from the proxy (first entry of x-forwarded-for)
function clientIp(req) {
  const fwd = String(req.headers['x-forwarded-for'] || '').split(',')[0].trim();
  return fwd || req.socket.remoteAddress || '?';
}

// Room password of GET /save: plain in x-room-pass, or percent-encoded UTF-8 (accents) in x-room-pass-utf8.
function headerPass(req) {
  const encoded = req.headers['x-room-pass-utf8'];
  if (encoded === undefined) return req.headers['x-room-pass'];
  try { return decodeURIComponent(String(encoded)); } catch (e) { return ''; }
}

const server = http.createServer((req, res) => {
  let url;
  try { url = new URL(req.url || '/', 'http://x'); } catch (e) { // e.g. "//": without this the whole server went down
    res.writeHead(400, { 'content-type': 'text/plain; charset=utf-8' });
    res.end('endereco invalido');
    return;
  }
  if (url.pathname === '/save') { // the host's save for whoever is joining (launcher)
    const info = ipInfo(clientIp(req));
    const answer = (code, body) => { res.writeHead(code, { 'content-type': 'text/plain; charset=utf-8' }); res.end(body); };
    if (info.blockedUntil > Date.now()) return answer(429, 'muitas tentativas');
    info.saves.push(Date.now()); // counted apart: friends in the same house waiting for the save could not join the room
    if (recent(info.saves, 60000) > SAVES_PER_MINUTE) return answer(429, 'muitas tentativas');
    const room = rooms.get(clean(url.searchParams.get('room'), 32).trim().toUpperCase());
    if (!room) return answer(404, 'sala vazia');
    const secret = clean(headerPass(req), 64);
    if (room.pass && !crypto.timingSafeEqual(room.pass, hashPass(secret))) {
      info.fails.push(Date.now());
      if (recent(info.fails, 10 * 60000) >= FAILS_TO_BLOCK) info.blockedUntil = Date.now() + 10 * 60000;
      return answer(403, 'senha errada');
    }
    if (room.banned.has(clientIp(req))) return answer(403, 'expulso');
    if (!room.save) return answer(404, 'o dono ainda nao enviou o save');
    return answer(200, room.save.path + '\n' + room.save.base64);
  }
  let players = 0;
  for (const r of rooms.values()) players += r.clients.size;
  res.writeHead(200, { 'content-type': 'text/plain; charset=utf-8' });
  res.end('LEGO Marvel Super Heroes PC - servidor do multiplayer online\nsalas: ' + rooms.size + ', jogadores: ' + players + '\n');
});

server.on('upgrade', (req, socket) => {
  const key = req.headers['sec-websocket-key'];
  if (!key || String(req.headers.upgrade).toLowerCase() !== 'websocket') { socket.destroy(); return; }
  const ip = clientIp(req);
  const info = ipInfo(ip);
  if (info.sockets >= MAX_SOCKETS_PER_IP) { socket.destroy(); return; }
  info.sockets++;
  const accept = crypto.createHash('sha1').update(key + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').digest('base64');
  socket.write('HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n' +
               'Sec-WebSocket-Accept: ' + accept + '\r\n\r\n');
  socket.setNoDelay(true);
  const client = { socket, ip, buffer: Buffer.alloc(0), parts: [], partsSize: 0, room: null, id: 0, name: '', closed: false, last: Date.now() };
  socket.on('data', (chunk) => onData(client, chunk));
  socket.on('close', () => leave(client));
  socket.on('error', () => leave(client));
  setTimeout(() => { if (!client.room && !client.closed) leave(client); }, 30000); // connected but never joined a room
});

// Who vanished: Render's proxy does not report dropped connections, so silence counts. The game sends a ping every
// second (and its state 30 times per second); 12 s with nothing = left.
setInterval(() => {
  const now = Date.now();
  for (const room of rooms.values()) {
    for (const c of room.clients.values()) if (now - c.last > 12000) leave(c);
  }
}, 3000);

setInterval(() => { // ping (Render's proxy closes idle connections)
  const now = Date.now();
  for (const room of rooms.values()) {
    for (const c of room.clients.values()) c.socket.write(Buffer.from([0x89, 0]));
  }
  for (const [ip, info] of ips) { // forget idle IPs
    recent(info.joins, 60000);
    recent(info.saves, 60000);
    recent(info.fails, 10 * 60000);
    if (!info.sockets && !info.joins.length && !info.saves.length && !info.fails.length && info.blockedUntil < now) ips.delete(ip);
  }
}, 20000);

server.listen(PORT, () => console.log('multiplayer: porta', PORT));

