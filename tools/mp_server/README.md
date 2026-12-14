# Relay online — LEGO Marvel Super Heroes PC

Relay WebSocket Node.js sem dependências externas. Compatível com o protocolo 3 usado por este projeto.

```powershell
node server.js
```

O serviço usa a porta `8081` por padrão (`PORT` pode mudar a porta). Health check HTTP: `http://localhost:8081`. Cliente local: `ws://localhost:8081`.

As salas são privadas por código e comportam até 16 conexões. Mensagens de estado e eventos são encaminhados aos outros membros, sem armazenamento persistente. Este servidor não cria personagens; isso cabe ao adaptador dentro do jogo.

O protocolo 3 separa estas salas das salas do mod de LEGO Dimensions, mesmo usando o mesmo formato geral de estado.
