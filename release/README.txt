LEGO Marvel Super Heroes Multiplayer

HOW TO PLAY (plug and play)
Open MarvelMPLauncher.exe, type your nickname and choose:
- "Create room": the launcher generates a code (e.g. RMPGFH). Click "Copy code", send it to your
  friends and click "Play". You can set a password if you want.
- "Join a room": type the code your friend sent and click "Join and play".
- "Continue in the last room": goes back to the room you used last time.
The launcher starts the game through Steam and turns multiplayer on automatically. If the game is
already running, it switches rooms right away. In game, F1 opens the room menu.

PLAYING ON THE HOST'S SAVE (automatic & safe)
When you join someone's room (UseHostSave=1 in marvel_mp.ini, on by default):
- The mod downloads the room owner's save and serves it in Slot 1 directly in memory through
  Steamworks (ISteamRemoteStorage), so "Continue" or "Load Game -> Slot 1" opens the host's save.
- While you play on the host's save, your own real saves on disk and in Steam Cloud are NEVER
  overwritten or modified, even if the game autosaves or closes unexpectedly.
- If the host's save arrives while you are already inside a level (you joined via F1 or the
  launcher, or the host connected after you), a red banner at the top of the screen tells you:
  return to the Title Screen and click "Continue" (Slot 1) to load into the host's world. Until
  you do, you are still in your own world and it keeps saving to your own save.
- Only the player who created the room (Role=host) sends their own save. If a guest gets into the
  room first, the room is handed to the host as soon as they connect.
- Changing room with F1 joins that room as a guest (your own room stays yours). To create a new
  room as its host, use "Create room" in the launcher.

WHAT YOU GET
Up to 16 players per room. The other players appear in your world as extra characters created by
the mod (no co-op, no split screen):
- they use your friend's character; if it is not loaded in your level, the mod streams its 3D model
  in the background (meanwhile GhostCharacter from the ini is shown, Hulk by default);
- they only appear when you are in the same level; they face the same way, walk/run with animations
  and follow the height of jumps and flights smoothly;
- they repeat jumps, attacks and abilities (specials included), hit by hit;
- objects a player breaks (mailboxes, barriers, hydrants...) also break in everyone else's game;
- enemies and characters a player defeats also fall in everyone else's game (the same enemy type,
  the closest one to where it fell).

The game only updates the other players while its window is active: when minimized, it pauses.

F1 MENU (in game)
Shows the connection, room code, whether Host Save or Own Save is active, P2P/NAT and the player
list (character, level, P2P or server, ping). Tab/arrows change the field; type and press Enter to
change room, nickname or password (saved to marvel_mp.ini) or to send a chat message; Enter on a
player measures the ping; F2 toggles P2P; F3 locks the room and Del kicks (owner only); F5 copies
the room code. While the menu is open your character does not receive the keyboard.
Every player's nickname is shown above their character.

MANUAL SETUP / LAN
marvel_mp.ini:
- Server: relay URL. Default: the mod's public server. For a LAN game run
  "node tools/mp_server/server.js" on one PC (Node.js 18+) and use ws://HOST-IP:8081.
- Room: the same code for everyone. Name: your nickname. Password: same password, if set.
- UseHostSave: 1 (play on the room owner's save when joining) or 0 (keep playing on your own save).
marvel_mp.log next to the DLL shows the connection and the other players.
