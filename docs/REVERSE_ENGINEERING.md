# LEGO Marvel Super Heroes — reverse engineering notes

All addresses are VAs with the image base at 0x400000 (the mod rebases them: `module + VA − 0x400000`).

## Installed executable

- Path: `C:\Program Files (x86)\Steam\steamapps\common\LEGO Marvel Super Heroes\LEGOMARVEL.exe`
- SHA-256: `08B7018182EDF6CD0AB13EC337368FEBFAF0713E3B58BF04D2C6D87626C25856`
- Architecture: x86, PE machine `0x014C`
- `SizeOfImage`: `0x1BE9000`
- PE timestamp: June 12, 2014, 06:58:20 UTC
- ASLR: enabled; one session loaded the module at `0x00980000`. The address changes between sessions.
- Local game files: `GAME.DAT`, `GAME0.DAT` through `GAME10.DAT`.
- Input imports: `XINPUT1_3.dll` by ordinals 2, 3 and 4, plus `DINPUT8.dll` via `DirectInput8Create`. In XInput 1.3,
  ordinal 2 is `XInputGetState`, ordinal 3 is `XInputSetState` and ordinal 4 is `XInputGetCapabilities`.

## Offset compatibility

The public [Marvel-DevMenu](https://github.com/hahayeit/Marvel-DevMenu) repository shows that this game accepts x86
DLLs and documents a build with `SizeOfImage 0x1BCB000`, fingerprint
`B55B21AE3A238E33A2FABAE888D5DE119087445C2F242BE96E45B92F3BCBA477` and other offsets. The `LEGOMARVEL.exe` installed
here has a different fingerprint and PE image.

A function address documented for that build (`0x93D9E0`) points to different instructions in this copy, so the
multiplayer code does not import the DevMenu or LEGO Dimensions address tables. Many DevMenu globals do appear in
this build shifted by `+0x1BCB0`.

## First session

- The game was opened and reached the first playable level in Manhattan.
- No save file was found in the two usual locations (`%LOCALAPPDATA%\EMU\Steam\249130\remote\savedgames` and
  `%APPDATA%\Warner Bros. Interactive Entertainment\LEGO MARVEL Super Heroes\SavedGames`).
- The network layer connected the DLL to a relay at `127.0.0.1:8081` and received a test peer.

## Early approach (abandoned): remote player as P2

The first version hooked the executable's `XInputGetState`/`XInputGetCapabilities` imports and fed remote input to
controller index 1, sending a Start pulse to try to activate P2 and let the game's own co-op handle animation and
collision. The design was changed to ghosts (below), as in the LEGO Dimensions mod, and remote input is no longer
sent to P2.

## Player table (static analysis)

- DevMenu globals (build `0x1BCB000`) appear in this build shifted by `+0x1BCB0` in the `0x1993xxx` block
  (e.g. 0x19936ac → 0x19b535c, 606 code references).
- `0x1999F28`/`0x1999F2C` looked like the P1/P2 table (zeroed together at `0xFE10A1`/`0xFE13A1`), but in game it
  turned out to be a list node; the real table is below.
- Position: `+0x50` (x, y, z floats), as in DevMenu. `marvel_mp.log` prints P1/P2 and their positions every 5 s;
  if P1 stays "invalid" while in game, adjust `PlayerTableRva`/`PositionOffset` in the ini.

## Server

The public relay is the mod's own: `wss://lego-marvel-mp-server.onrender.com`, service `lego-marvel-mp-server` on
Render, created from `render.yaml` (root `tools/mp_server`, free plan). Earlier the LEGO Dimensions relay was used;
it accepts protocol 3 with separate rooms.

## Creating extra characters (ghosts, no co-op)

Goal: like LEGO Dimensions, up to 16 players as extra characters; no P2/co-op.

Static findings (dumpbin /disasm):
- `0x181D744` = character type manager (global). `0xB74A20` = `int __thiscall TypeByName(mgr, const char*)`
  (returns the type index or -1). E.g. the game asks for `"Shield_Drone"` at `0x52603D`.
- `0xE3EB10` = `void* __cdecl CreateCharacter(world, type, const float* pos, angle16, const char* name_or_0, flags=1)`.
  Used by `BoltCreatesCreature` (`0x523E08`) and 6 other callers. Two internal paths: `0xA31590`
  (returns obj, character = [obj+0x20]) and `0xA30190` (returns the character; return value = character+0x248).
- `0x7AC490` = `__thiscall` world of an object: index via vtable+0x20, global table `[0x19659B0]+i*4+0xC`, field +0x94.
- Test commands: write lines into `marvel_mp_cmd.txt` next to the DLL (`info`, `type <Name>`,
  `spawn <Name> [dx dy dz]`, `dump <hex> [hexlen]`, `write <hex> x y z`, `overlay`, ...). The game runs them on its own
  thread and the result goes to `marvel_mp.log` with a `[DEV]` prefix.

## Validated in game (Manhattan)

- **Correct player table: VA `0x1961CB8` (P1) / `0x1961CBC` (P2)**.
  Characters have vtable VA `0x11E111C`; list of live characters at `0x1999970`.
- `TypeByName` works: `Shield_Drone`=742, `SpiderMan`=90, `Hulk`=0; `IronMan`/`Iron_Man`/`Captain_America` = -1.
- `CreateCharacter(world=WorldOf(P1), type, pos, 0, 0, 1)` **created a Hulk** next to the player. Return = object+0x248;
  returns 0 when the character is not loaded in the level (SpiderMan gave 0). The new one joins the `0x1999970` list.
- Writing `+0x50` (and the copies `+0x160/+0x510/+0x520/+0x530/+0x580/+0x644`, `[+0x28]+0x50/B0/168`,
  `[+0x30]+0xA0`) does **not** teleport: the game restores it on the next frame.
- Native teleport: `0xABD900(character, float pos[4], angle16, flags)` (cdecl). Called by `0x93F6A0`
  (`__thiscall(char, pos, angle, 6 bools)`, ret 0x20) and `0x9478D0` (flags `0x59D`). The request stores pos at
  +0x80, angle at +0x90 and flags at +0x92.
- Hooks: `XInputGetState` is not called every frame without a controller, and the D3D9 `Present` of a temporary
  device's vtable is not the game's. What works: inline hook at `0x798DD0` (handler of the `ApiCharacterManager`
  stages, first instruction `cmp byte ptr [abs],0`, 7 bytes), chaining if there is already a `jmp`.
- When minimized the game pauses and no code runs.

## Level detection

- Level table: `[0x19AF76C]` (stride 0x2AC, path at +0), count at `0x19AF770` (44). 0 = `Manhattan`,
  5–15 Manhattan interiors, 16–30 story (`Story\1GrandCentral`…`Story\15Galactus`), 31+ bonus/builder.
  (= DevMenu addresses + 0x1BCB0.)
- **Current level = int at `0x19ADDD4`**, written at `0xBAEA41` from the active event:
  `[0x19AFC0C] + [0x14FA654]*0x48 + 0x3B` (signed byte). `0x14FA654` is -1 outside events; the index stays valid.
- The sent state carries `level = "index:path"` (e.g. `0:Manhattan`). The receiver only shows ghosts from the same
  level; while loading the client does not send its position. Tested: a bot in the same level appears, a bot in
  `16:Story\1GrandCentral` does not.

## Facing

- **Facing = u16 at `character+0x94`** (0x0000–0xFFFF = full turn; copy at `+0x910`; rotation matrix at
  `+0x130..+0x15C`). Found by teleporting a character with angles 0/0x4000/0x8000/0xC000 through `0xABD900`.
- The native teleport takes the angle (3rd argument, stored at `request+0x90`), and the game uses it too (`0x97BBB1`).
- The client sends `facing_x = sin(a)`, `facing_z = cos(a)`; the receiver converts back and also teleports when the
  turn exceeds 0x400 (~5.6°). Tested: the ghost's facing follows the bot.
- A character hidden at y=-10000 **leaves the active list** `0x1999970` and teleporting it throws. Reuse only takes
  hidden characters still in the list; if the teleport fails the ghost is recreated.

## Walk animation — failed attempts

- Character velocity: `+0x300` = requested velocity (stick × 2.5, recomputed and cleared every frame by the game),
  `+0x320` = actual velocity (integrated by physics). `+0x93C` goes from 0.49 (idle) to 0.79 (walking).
- There is no separate "animation state" field in the character object (30 s recording walking/idle).
- Writing `+0x300/+0x320` on the ghost does **not** animate (it keeps sliding) and, without teleports, physics
  accumulates the velocity and the character flies off. Off by default (test commands `ghostmode 0|1|2`,
  `poke <off> <float>`).
- The analog stick is not in the character object; `[p1+0x270]` holds the last movement but is not the input.
  `0x4988F0` (adds into `+0x300`) belongs to another class (target at `+0x2C0`, position at `+0x2F0`).

## Walk animation SOLVED (moving like the AI)

- Hardware breakpoint (test commands `watch <address>` / `hits`) on `P1+0x300`: the only writer is at
  `0x97231A`, inside `0x971F50` (__thiscall(controller, command*)), which turns the movement command into the
  requested velocity. Called by `0x97BE70` (__thiscall(controller, command*), ret 4; 42 callers: scripts and AI).
- AI sequence (`0x4D0790`): `0x940350(character, float v[4])` writes the requested velocity at `+0x300`;
  `0x4AC070(command, controller)` initializes the command (0x2C bytes; `+0x10..+0x18` copied from `controller+0x28`,
  `+0x20` = flags, starts at 2); `command+0x20 |= 1`; `0x97BE70(controller, &command)`.
- Character controller: `[character+0x428]` (the object has `+0x70` = character).
- The mod does this on the ghost every frame with the friend's velocity + a `2 × (target − position)` correction,
  and only teleports when the ghost is more than 1.5 m from the target. Confirmed on screen: the ghost walks with
  animation. Default mode `ghostmode 3` (0 = teleport only, 1 = write velocity, 2 = velocity without teleport).

## Jumping and flying

- Virtual buttons: the mod can add XInput buttons to controller 0 (test command `pad <hex> <ms>`); `pad 1000`
  (A) makes the player jump (height 0.38 → 1.05 m). The game only reads the controller while its window is active.
- Vertical velocity (`+0x324`) is only written by common physics (`0x96A2C6`), so it does not lead to the jump
  function.
- `[character+0x428]` is the character's **current state** (the object changes with the action), not a fixed
  controller; its `+0x28..+0x30` are state data, not buttons.
- Movement command bits (`+0x10/+0x14/+0x18/+0x20`; test command `cmdbits`): none makes the ghost jump.
  **Careful:** sweeping all bits of `+0x20` turned off a ghost's collision (it fell through the floor).
- On the ground the ghost is moved like the AI (animated). If the friend is > 0.6 m above (jump/flight) or the ghost
  is > 2 m below, height follows by teleport. Tested with the bot jumping (`MP_JUMP=3`): the ghost follows the arc
  0.38 → 1.75 → 0.4 m.

## Attacks: first findings

- `[character+0x428]` is the **current state** and is recreated on every action (new address). Classes seen on P1
  (Hulk): idle/walking = vtable `0x11E0B9C` (`+0x28..+0x30` = `00080000 00000000 00040020`); attack (X) =
  `0x120C404` (`00880146 00000300 00028000`) followed by `0x120CFB4` (`00000045 00000100 00800000`).
- `character+0x6C8` is written several times per frame (`0xC1955C/0xC19579/0xC195A5/0xE8523D`); not useful.

## Attacks: the character state machine

- **State change = `0x970800`** (__thiscall(character, type, parameter, ?, subtype), ret 0x10; 297 callers).
  Stores the new state at `+0x428`, the type at `+0x41C` and the subtype at `+0x420` (write at `0x970B2D`).
  Type −1 = default (`[character+0x708]`); type 49 (`[0x14E38B0]`) uses the subtype. Factory:
  `0x964450([0x181D764], type)` returns a descriptor whose `[+0]` is the constructor `(character, parameter)`.
- Types seen on the player: 15 idle/walking (`0x11E0B9C`), 0 attack (`0x120C404`), 226 Hulk special (`0x116DAFC`),
  16 jump (`0x11E01A4`), 19 fall/landing (`0x11E0C74`), 17 fall (`0x11E02CC`).
- `0x9716F0(parameter)` = back to default (`ChangeState([+0x708], parameter, 0, −1)`).
- **Teleporting returns the character to the default state**: `0xABDDE0` (calls `0x9716F0(6)`), `0xA8CC70`
  (if `flags & 8`) and `0xBA6630`. Do not teleport the ghost during an action.
- `ChangeState(0, 0, 0, −1)` does nothing, even on the player: the attack does not come from type 0 with parameter 0.

## Attacks and abilities SOLVED

- Capture with the player attacking (`watchx 970800 p1` + `calls`, which copies 16 bytes of the parameter):
  the normal attack comes from `0xACE960` (virtual method, no direct callers) with type `[0x14F0AE0]` (= 0) and
  parameter = a `{u16, u16, u32, target}` block on the stack; e.g. `01810172 00000000 00000000 <target>`.
  Others: Hulk special = 213 (`[0x14F0BDC]`), 212 (`[0x14FA8B4]`, with a float block), 49 with subtype
  (0x35/0x4A), 5 (`[0x138088C]`, block with a pointer: not sent).
- `ChangeState(0, &{01810172, 0, 0, 0}, 0, −1)` on P1 or on a ghost plays the full hit (~2 s).
- **Sending**: inline detour at `0x970800` (7 bytes: `push −1; push imm32`, chainable). When `ecx` is P1 and the
  type is not movement (15/16/17/19), it records `{seq, type, sub, 3rd arg, block}`; only the normal attack carries
  the block, and types with another parameter are not sent. It travels in the `area` field:
  `lmsh:seq:type:sub:extra:block:d0:d1`.
- **Receiving**: on every new `seq` it calls `0x970800` on the ghost (attack with the block and target 0, on any
  character; others only if the ghost is the same character) and does not teleport for 1.5 s.
- Validated: the bot (`MP_ACTION=0`) makes the ghost punch; 3 attacks + a P1 special reached the bot in order
  (`MP_SHOW_ACTIONS=1`). Test command `actions 0` turns replay off.

## Characters on demand

- Loading a character: script action `SAction_LoadCharacter` (`0xCD7360`) called with a built context
  (`RequestCharacterLoad`); owner = WorldOf(P1). Definition lookup: `0x707B40(name, 0)`. Validated with Magneto.
- The load is asynchronous: `CreateCharacter` already succeeds while the 3D model is still streaming, and a
  character created in that window stays invisible for good. Ghosts created within a minute of a load request are
  recreated a few times (6 s, 14 s, 30 s, 54 s).

## Broken objects and enemies SOLVED

- Breakable objects: world+0xEC = BlowUpManager (vt 0x12413C4), list at +0x6C (count +0x70), next +0x14,
  name +0x30, state +0x1C0 (1 = intact, 3 = broken), health (byte) +0x152. The real break is written at 0xDE1C2A
  inside `0xDE1B30` (hit; vtable slot +0x304, MarvelBlowUp 0x40D040).
- Calling the hit `vtable+0x304` with (0,0,0,0) breaks active objects (tested: bu_SilverHydrantL; the common
  hydrants at the same position are inactive variants and refuse, as they would refuse the player's hit).
  Events `bu|<level>|<name>|<n>`; sending and receiving validated with the bot (`MP_EVENT=bu|...`).
- Enemies: health = byte `character+0x609` (max `+0x608`, MechCharacterHealthInfo methods 0x11DF824).
  Death = `DeathContext` (vtable 0x11E014C, factory 0x968580, type at `[0x14E3838]` = 44), entered as at
  0x4D0660: `ChangeState(44, &{7,0,0,1,attacker}, 1, -1)`. With a null block it threw.
  Game characters = list 0x1999970 with vtable 0x11E111C, minus P1/P2 and ghosts (`+0x25D` does not mark enemies).
  Sent when health reaches 0 or death starts within 25 m of P1 (70 m in story levels; 1 position unit = ~22 m); the
  receiver knocks down the closest character with the same base name (without `_N`) within the same distance. Validated: local kill sent; a bot event knocked down a
  Goon_Sandman.

## Jump animation, combos and ground height

- Jump (state 16) is now sent as an action; on the ghost it does a real jump (16 -> 19/22 landing), validated with
  the bot `MP_ACTION=16`: it rises ~1.4 m on each jump.
- Action queue (`g_action_queue`): each action stays in its state for at least 120 ms, so combos arrive complete.
- Correction teleports with a height difference < 0.6 m keep the ghost's current height (before, it appeared in the
  air and switched 17/15 several times per second on ramps).

## Safety notes

- On the title screen and while loading, the game already has a "P1" (Manhattan loads in the background), but it is
  not a character in the world. Creating ghosts or loading characters then crashed the game; the mod waits until P1
  has the character vtable and a non-zero position for 2 s.
- On process exit, a still-joinable global `std::thread` aborts in its destructor (the OS already killed the
  thread); the UDP thread is detached in the `atexit` handler.
- Connection: the game can stay "connected" to an old Render instance without seeing the others; reopening fixes it.
