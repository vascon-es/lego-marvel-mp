LEGO Marvel Super Heroes Multiplayer

HOW TO PLAY (plug and play)
Open MarvelMPLauncher.exe, type your nickname and choose:
- "Criar sala" (create room): the launcher generates a code (e.g. RMPGFH). Click "Copiar codigo"
  (copy code), send it to your friends and click "Jogar" (play). You can set a password if you want.
- "Entrar numa sala" (join a room): type the code your friend sent and click "Entrar e jogar".
- "Continuar na ultima sala" (continue): goes back to the room you used last time.
The launcher starts the game through Steam and turns the multiplayer on by itself. If the game is
already running, it switches rooms right away. In game, F1 opens the room menu.
(The launcher and the in-game menu are in Portuguese for now.)

WHAT YOU GET
Up to 16 players per room. The other players appear in your world as extra characters created by
the mod (no co-op, no split screen):
- they use your friend's character; if it is not loaded in your level, the mod asks the game to
  load it (meanwhile the GhostCharacter from the ini is shown, Hulk by default);
- they only appear when you are in the same level; they face the same way, walk with animation
  and follow the height of jumps and flights;
- they repeat jumps (with animation), attacks and abilities (specials included), hit by hit;
- objects a player breaks (mailboxes, barriers, hydrants...) also break in everyone else's game;
- enemies and characters a player defeats also fall in everyone else's game (the same enemy type,
  the closest one to where it fell).

The game only updates the other players while its window is active: when minimized, it pauses.
If a friend does not show up even though you are in the same room and level, close the game and
open it again through the launcher.

F1 MENU (in game)
Shows the connection, room code, P2P/NAT and the player list (character, level, P2P or server,
ping). Tab/arrows change the field; type and press Enter to change room, nickname or password
(saved to marvel_mp.ini) or to send a chat message; Enter on a player measures the ping;
F2 toggles P2P; F3 locks the room and Del kicks (owner only); F5 copies the room code.
While the menu is open your character does not receive the keyboard.
Every player's nickname is shown above their character.

MANUAL SETUP / LAN
marvel_mp.ini:
- Server: relay URL. Default: the mod's public server. For a LAN game run
  "node tools/mp_server/server.js" on one PC (Node.js 18+) and use ws://HOST-IP:8081.
- Room: the same code for everyone. Name: your nickname. Password: same password, if set.
marvel_mp.log next to the DLL shows the connection and the other players.
