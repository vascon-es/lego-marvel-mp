# LEGO Marvel Super Heroes — online multiplayer

An online multiplayer mod for the Steam (Windows, x86) version of LEGO Marvel Super Heroes. Up to 16 players per room.
It is **not** co-op or split screen: everyone plays their own game, and the other players in the room appear in
your world as extra characters ("ghosts") that move, jump and fight in real time.

## How to play (plug and play)

1. Download this repository (Code > Download ZIP) and extract the `release` folder anywhere.
2. Open `MarvelMPLauncher.exe`, type your nickname and choose:
   - **Create room**: the launcher generates a room code (e.g. `RMPGFH`). Click "Copy code", send it to your
     friends and click "Play". An optional password can be set.
   - **Join a room**: type the code a friend sent you and click "Join and play".
   - **Continue in the last room**: goes back to the room you used last time.
3. The launcher starts the game through Steam and turns the multiplayer on by itself. If the game is already
   running, it switches rooms immediately.

The launcher, the in-game menu and the log are currently in Portuguese.

## In-game F1 menu

F1 opens the room menu: connection and ping, room code and password, P2P/NAT status and the player list
(character, level, P2P or relay, ping, room owner).

- Tab / arrows: change field. Type and press Enter to change room, nickname or password (saved to
  `marvel_mp.ini`) or to send a chat message. Enter on a player measures the ping.
- F2: toggle P2P. F3: lock the room (owner only). Del: kick the selected player (owner only). F5: copy the room code.
- While the menu is open the game does not receive the keyboard.

Every player's nickname is drawn above their character.

## What is synchronized

- Position, facing, walking animation, jumps and flight height (only players in the same level are shown).
- Attacks and abilities (specials included), hit by hit.
- The friend's character: if it is not loaded in your level, the mod asks the game to load it and shows the
  `GhostCharacter` from the ini (Hulk by default) meanwhile.
- Breakable objects (mailboxes, barriers, hydrants...) broken by one player break for everyone.
- Enemies and characters defeated by one player fall for everyone (same enemy type, closest to where it fell).

The game only updates while its window is active; when minimized it pauses.

## Server

`marvel_mp.ini` points to `wss://lego-marvel-mp-server.onrender.com`, the mod's own relay on Render, created from the
`render.yaml` in this repository (root `tools/mp_server`). To host your own: on Render choose New > Blueprint, pick
your fork and change `Server=` in `marvel_mp.ini`. Render's free plan sleeps after 15 minutes without players, so
the first connection can take up to a minute.

For a LAN session, run `node tools/mp_server/server.js` on one PC (Node.js 18+) and set `Server=ws://HOST-IP:8081`
on every PC. Rooms are private (joined by code, never listed) and can have a password.

## How it works

`src/runtime/marvel_adapter.*` reads P1 (table `0x1961CB8`, position `+0x50`) and sends its state. On the game thread
(inline hook at `0x798DD0`, the character update) it creates one character per remote player with the native
function `0xE3EB10` and moves it the way the AI moves characters (`0x940350` + `0x97BE70`), which plays the walk
animation; the native teleport `0xABD900` only corrects it when it drifts away. Players who leave have their
character hidden and reused. Remote input is never sent to P2.

Actions (attacks, specials) come from a detour at `0x970800` (state change) on P1 and travel in the first field of
the state (`lmsh:seq:type:sub:extra:block:d0:d1`); the receiver calls the same function on the ghost.

Characters missing from the level are requested through the script action `LoadCharacter` (`0xCD7360`, with a
context built by the mod). Broken objects (BlowUpManager at `world+0xEC`) and defeated characters
(`DeathContext` state, type `[0x14E3838]`) become the events `bu|level|name|n` and `en|level|name|x|y|z`; the receiver
hits the same object (`vtable+0x304`) or knocks down the closest character with the same name.

The F1 menu and nametags (`src/runtime/overlay.*`) are drawn with Direct3D 9 through inline detours on the device's
Present/Reset/SetVertexShaderConstantF; the camera matrix is picked from the vertex shader constants.

More details in `docs/REVERSE_ENGINEERING.md`.

## Tested build

`C:\Program Files (x86)\Steam\steamapps\common\LEGO Marvel Super Heroes\LEGOMARVEL.exe`

- PE x86 (`0x014C`), `SizeOfImage 0x1BE9000`.
- SHA-256: `08B7018182EDF6CD0AB13EC337368FEBFAF0713E3B58BF04D2C6D87626C25856`.
- ASLR is enabled; the load base changes between sessions.

Other builds will most likely need new addresses.

## Testing without a second PC

With the game opened by the launcher and inside a level, run `node tools/mp_server/bot.mjs 3` to add 3 bots that
walk in circles around you in room `MARVEL` (`MP_ROOM=<code>` for another room).

- `MP_ACTION=0`: the bots attack every 4 s.
- `MP_SHOW_ACTIONS=1`: print the actions received from you.
- `MP_EVENT=<event>`: send a game event (e.g. `bu|0:Manhattan|bu_SilverHydrantR|0`).
- `MP_FIRST_CHAR=<name>`: start as another character and switch after `MP_FIRST_MS` ms.

## Layout

- `src/runtime/mp_net.*`: rooms, WebSocket relay client and UDP P2P.
- `src/runtime/marvel_adapter.*`: everything that touches the game (ghosts, actions, objects, enemies).
- `src/runtime/overlay.*`: F1 menu and nametags (Direct3D 9).
- `src/runtime/frame_hook.*`: hook on the game's character update.
- `src/runtime/player_state.*`: state serialization.
- `src/runtime/multiplayer.*`: bridge between the network and the game adapter.
- `src/runtime/input_bridge.*`: XInput import hook.
- `src/plugin/plugin.cpp`: DLL entry point, settings and the worker thread.
- `src/launcher/launcher.cpp`: the launcher (UI, starts the game through Steam and injects the DLL).
- `tools/mp_server/`: Node.js relay with no external dependencies, plus the test bot.
- `docs/REVERSE_ENGINEERING.md`: notes on the installed build.

## Building

With Visual Studio 2022 Build Tools:

```powershell
.\build.bat
```

Output goes to `build\`. The ready-to-use package is in `release\` (`MarvelMPLauncher.exe`, `marvel_mp.dll`,
`marvel_mp.ini`). Both the DLL and the launcher use the static C++ runtime.

## License

GPL-2.0, see `LICENSE`.
