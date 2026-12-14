// Amigos falsos para testar os fantasmas sem um segundo PC (Node 22+, WebSocket nativo).
// Cada bot entra na sala, lê a posição do primeiro jogador de verdade e anda em círculo ao redor dele.
//   node tools/mp_server/bot.mjs [quantidade] [personagem]
// Variáveis: MP_SERVER (padrão: servidor público do Render), MP_ROOM (padrão MARVEL), MP_RADIUS (padrão 3),
// MP_LEVEL (padrão: a mesma fase do jogador real, ex. "0:Manhattan"; outra fase = o bot não deve aparecer).
const server = process.env.MP_SERVER || 'wss://lego-dimensions-mp-server.onrender.com';
const room = process.env.MP_ROOM || 'MARVEL';
const count = Math.max(1, Math.min(15, Number(process.argv[2] || 1)));
const character = process.argv[3] || '-';
const radius = Number(process.env.MP_RADIUS || 3);
const forcedLevel = process.env.MP_LEVEL || '';
const jumpEvery = Number(process.env.MP_JUMP || 0);
// MP_ACTION=<tipo>: a cada 4 s o bot faz essa ação (0 = ataque comum; outros números = estados do personagem).
const actionType = process.env.MP_ACTION === undefined ? -1 : Number(process.env.MP_ACTION); // segundos entre pulos de 1,5 m (0 = não pula)

function startBot(index) {
  const name = `Bot${index + 1}`;
  const ws = new WebSocket(server);
  let selfId = 0;
  let center = null; // posição do jogador de verdade
  const names = new Map(); // id -> nome (p|id|nome)
  ws.addEventListener('open', () => ws.send(`j|${room}|${name}|3|`));
  ws.addEventListener('message', (event) => {
    const text = String(event.data);
    if (text.startsWith('w|')) { selfId = Number(text.slice(2)); console.log(name, 'entrou na sala', room, 'id', selfId); return; }
    if (text.startsWith('e|')) { console.log(name, 'recusado:', text); return; }
    if (text.startsWith('p|')) { const [, id, who] = text.split('|'); names.set(Number(id), who || ''); return; }
    if (!text.startsWith('s|')) return;
    const parts = text.split('|'); // s|id|area|personagem|x|y|z|...
    const from = Number(parts[1]);
    if (parts[2].startsWith('!') || parts.length < 14) return;
    if (process.env.MP_SHOW_ACTIONS && index === 0 && parts[2] !== lastArea.get(from)) { // mostra as ações recebidas
      lastArea.set(from, parts[2]);
      if (parts[2] !== 'lmsh') console.log('ação de', from, parts[3], parts[2]);
    }
    if ((names.get(from) || '').startsWith('Bot') || parts[13] !== '1') return; // segue só jogadores reais no mundo
    if (!center || center.id === from) center = { id: from, x: Number(parts[4]), y: Number(parts[5]), z: Number(parts[6]), level: parts[15] };
  });
  ws.addEventListener('error', () => console.error(name, 'erro de conexão'));
  const started = Date.now();
  const lastArea = new Map();
  setInterval(() => {
    if (ws.readyState !== WebSocket.OPEN || !center) return;
    const angle = (Date.now() - started) / 2000 + (index * 2 * Math.PI) / count;
    const x = center.x + Math.cos(angle) * radius;
    const z = center.z + Math.sin(angle) * radius;
    const level = forcedLevel || center.level || '-';
    const phase = jumpEvery > 0 ? ((Date.now() - started) / 1000) % jumpEvery : 99;
    const lift = phase < 0.8 ? Math.sin((phase / 0.8) * Math.PI) * 1.5 : 0;
    // A cada 4 s o bot faz uma ação: "lmsh:seq:tipo:sub:extra:bloco:d0:d1" no primeiro campo.
    const actionSeq = actionType >= 0 ? Math.floor((Date.now() - started) / 4000) + 1 : 0;
    const area = actionSeq ? `lmsh:${actionSeq}:${actionType}:-1:0:${actionType === 0 ? 1 : 0}:${actionType === 0 ? '1810172' : '0'}:0` : 'lmsh';
    const state = [area, character, x.toFixed(3), (center.y + lift).toFixed(3), z.toFixed(3), 1, (-Math.sin(angle) * radius / 2).toFixed(3), (Math.cos(angle) * radius / 2).toFixed(3), (-Math.sin(angle)).toFixed(3), Math.cos(angle).toFixed(3), 0, 1, 0, level, 0, 0, 0, 0, 0, 0].join('|');
    ws.send(`s|${state}`);
  }, 50);
  setInterval(() => { if (ws.readyState === WebSocket.OPEN) ws.send('t|' + Date.now()); }, 1000);
  // MP_EVENT=<texto>: o primeiro bot manda esse evento de jogo 5 s depois de entrar (ex.: bu|0:Manhattan|nome|0).
  if (process.env.MP_EVENT && index === 0) setTimeout(() => { ws.send('s|!g|' + process.env.MP_EVENT); console.log(name, 'evento enviado'); }, 5000);
  process.on('SIGINT', () => { try { ws.send('q'); ws.close(); } catch { /* fechada */ } process.exit(0); });
}

for (let i = 0; i < count; ++i) setTimeout(() => startBot(i), i * 300);
