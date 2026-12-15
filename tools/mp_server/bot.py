# Fake friend to test the ghosts without a second PC (Python 3, standard library only; same as bot.mjs).
# Joins the room, reads the position of the first real player and walks in circles around them.
#   python tools/mp_server/bot.py [character]
# Variables: MP_SERVER (default: the public Render server), MP_ROOM (default MARVEL), MP_RADIUS (default 0.06 position units, ~1.3 m),
# MP_NAME (default Bot1), MP_LEVEL (default: the real player's level).
import base64, math, os, socket, ssl, struct, sys, threading, time
from urllib.parse import urlparse

server = os.environ.get('MP_SERVER', 'wss://lego-marvel-mp-server.onrender.com')
room = os.environ.get('MP_ROOM', 'MARVEL')
name = os.environ.get('MP_NAME', 'Bot1')
character = sys.argv[1] if len(sys.argv) > 1 else '-'
# Position units are ~22x velocity units (about metres): radius 0.06 = ~1.3 m around the player.
VEL_PER_UNIT = 22.0
radius = float(os.environ.get('MP_RADIUS', '0.06'))
forced_level = os.environ.get('MP_LEVEL', '')


class WebSocket:
    def __init__(self, url):
        u = urlparse(url)
        port = u.port or (443 if u.scheme == 'wss' else 80)
        sock = socket.create_connection((u.hostname, port), timeout=30)
        if u.scheme == 'wss':
            sock = ssl.create_default_context().wrap_socket(sock, server_hostname=u.hostname)
        key = base64.b64encode(os.urandom(16)).decode()
        sock.sendall((f'GET {u.path or "/"} HTTP/1.1\r\nHost: {u.hostname}\r\nUpgrade: websocket\r\n'
                      f'Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n').encode())
        head = b''
        while b'\r\n\r\n' not in head:
            chunk = sock.recv(1)
            if not chunk:
                raise ConnectionError('handshake failed')
            head += chunk
        if b' 101 ' not in head.split(b'\r\n')[0]:
            raise ConnectionError(head.split(b'\r\n')[0].decode())
        sock.settimeout(None)
        self.sock = sock
        self.lock = threading.Lock()

    def send(self, text):
        data = text.encode()
        mask = os.urandom(4)
        n = len(data)
        header = bytes([0x81]) + (bytes([0x80 | n]) if n < 126 else bytes([0x80 | 126]) + struct.pack('>H', n)
                                  if n < 65536 else bytes([0x80 | 127]) + struct.pack('>Q', n))
        with self.lock:
            self.sock.sendall(header + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

    def _exact(self, n):
        out = b''
        while len(out) < n:
            chunk = self.sock.recv(n - len(out))
            if not chunk:
                raise ConnectionError('closed')
            out += chunk
        return out

    def recv(self):
        while True:
            b0, b1 = self._exact(2)
            n = b1 & 0x7F
            if n == 126:
                n = struct.unpack('>H', self._exact(2))[0]
            elif n == 127:
                n = struct.unpack('>Q', self._exact(8))[0]
            mask = self._exact(4) if b1 & 0x80 else None
            data = self._exact(n)
            if mask:
                data = bytes(b ^ mask[i % 4] for i, b in enumerate(data))
            op = b0 & 0x0F
            if op == 0x8:
                raise ConnectionError('closed by server')
            if op == 0x9:  # ping -> pong
                with self.lock:
                    m = os.urandom(4)
                    self.sock.sendall(bytes([0x8A, 0x80 | len(data)]) + m + bytes(b ^ m[i % 4] for i, b in enumerate(data)))
                continue
            if op in (0x1, 0x2):
                return data.decode(errors='replace')


center = None
names = {}
ws = None


def reader(conn):
    global center
    try:
        while True:
            text = conn.recv()
            if text.startswith('w|'):
                print(name, 'joined room', room, 'id', text[2:], flush=True)
            elif text.startswith('e|'):
                print(name, 'refused:', text, flush=True)
            elif text.startswith('p|'):
                parts = text.split('|')
                names[parts[1]] = parts[2] if len(parts) > 2 else ''
            elif text.startswith('s|'):
                parts = text.split('|')
                if parts[2].startswith('!') or len(parts) < 16:
                    continue
                if names.get(parts[1], '').startswith('Bot') or parts[13] != '1':
                    continue
                now = time.time()
                if not center or center['id'] == parts[1] or now - center['at'] > 3:
                    center = {'id': parts[1], 'at': now, 'x': float(parts[4]), 'y': float(parts[5]),
                              'z': float(parts[6]), 'level': parts[15]}
    except Exception as error:
        print(name, 'disconnected:', error, flush=True)


def connect():
    global ws
    ws = WebSocket(server)
    ws.send(f'j|{room}|{name}|3|')
    threading.Thread(target=reader, args=(ws,), daemon=True).start()


connect()
started = time.time()
follow = None
last_ping = 0
while True:
    time.sleep(0.05)
    try:
        if time.time() - last_ping > 1:  # keepalive, also while nobody is in the room
            last_ping = time.time()
            ws.send(f't|{int(time.time() * 1000)}')
        if not center:
            continue
        if not follow:
            follow = dict(x=center['x'], y=center['y'], z=center['z'])
        dx, dy, dz = center['x'] - follow['x'], center['y'] - follow['y'], center['z'] - follow['z']
        dist = math.sqrt(dx * dx + dy * dy + dz * dz)
        if dist > 2:
            follow = dict(x=center['x'], y=center['y'], z=center['z'])
        elif dist > 0:
            step = min(1.0, (7 / VEL_PER_UNIT) * 0.05 / dist)  # chases at ~7 m/s
            follow['x'] += dx * step; follow['y'] += dy * step; follow['z'] += dz * step
        angle = (time.time() - started) / 2
        x = follow['x'] + math.cos(angle) * radius
        z = follow['z'] + math.sin(angle) * radius
        level = forced_level or center['level'] or '-'
        state = ['lmsh', character, f'{x:.3f}', f'{follow["y"]:.3f}', f'{z:.3f}', 1,
                 f'{-math.sin(angle) * radius / 2 * VEL_PER_UNIT:.3f}', f'{math.cos(angle) * radius / 2 * VEL_PER_UNIT:.3f}',
                 f'{-math.sin(angle):.3f}', f'{math.cos(angle):.3f}', 0, 1, 0, level, 0, 0, 0, 0, 0, 0]
        ws.send('s|' + '|'.join(str(v) for v in state))
    except Exception as error:
        print(name, 'reconnecting:', error, flush=True)
        time.sleep(2)
        try:
            connect()
        except Exception as again:
            print(name, 'reconnect failed:', again, flush=True)
