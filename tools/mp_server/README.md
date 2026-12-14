# Online relay — LEGO Marvel Super Heroes PC

Node.js WebSocket relay with no external dependencies, speaking the protocol 3 used by this project.

```powershell
node server.js
```

It listens on port `8081` by default (`PORT` changes it). HTTP health check: `http://localhost:8081`. Local client:
`ws://localhost:8081`.

Rooms are private (joined by code) and hold up to 16 connections. State messages and events are forwarded to the
other members, with nothing stored. The server does not create characters; that is done by the adapter inside the
game.

Protocol 3 keeps these rooms separate from the LEGO Dimensions mod's rooms, even though the general state format is
the same.

Deploy on Render with the `render.yaml` at the repository root (New > Blueprint).

`bot.mjs` adds test players: `node bot.mjs <count> [character]` (see the main README for its options).
