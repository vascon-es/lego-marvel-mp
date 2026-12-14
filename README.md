# LEGO Marvel Super Heroes — multiplayer online

Projeto para adaptar ao LEGO Marvel Super Heroes de Steam para Windows, usando como referência o mod online de LEGO Dimensions.

## Estado atual

- A camada de rede do Dimensions foi trazida para Windows x86: salas privadas, relay WebSocket, estados dos jogadores, eventos e P2P por UDP.
- O relay usa protocolo 3 para manter as salas deste projeto separadas das salas de LEGO Dimensions.
- Há um launcher Win32 que abre o jogo pelo Steam e injeta `marvel_mp.dll` no processo. A DLL lê `marvel_mp.ini`, conecta ao relay e registra estado em `marvel_mp.log`.
- O hook intercepta as importações XInput 1.3 do executável e tenta entregar os comandos remotos pelo controle nativo do P2.
- Na sessão local, o launcher injetou a DLL, conectou ao relay na porta 8081 e recebeu um peer remoto de teste.
- **A criação e o controle do P2 ainda não foram confirmados visualmente nesta build.** A janela do jogo ficou minimizada durante a etapa de confirmação. Também não há sincronização de posição, personagem, fase ou câmera; nenhum offset de Dimensions será usado no Marvel.

## Build observada

Instalação analisada: `C:\Program Files (x86)\Steam\steamapps\common\LEGO Marvel Super Heroes\LEGOMARVEL.exe`.

- PE x86 (`0x014C`), `SizeOfImage 0x1BE9000`.
- SHA-256: `08B7018182EDF6CD0AB13EC337368FEBFAF0713E3B58BF04D2C6D87626C25856`.
- ASLR está habilitado; a base carregada muda entre sessões.
- O executável difere do build coberto pelo mod público Marvel-DevMenu; os offsets publicados ali não são tratados como válidos para esta instalação.

## Servidor público

O `marvel_mp.ini` já vem com `wss://lego-marvel-mp-server.onrender.com`, o servidor próprio do mod no Render (criado pelo `render.yaml` deste repositório, a partir de `tools/mp_server`). Para hospedar o seu: no Render, New > Blueprint, escolha o seu fork e troque `Server=` no `marvel_mp.ini`. O plano grátis do Render dorme após 15 min sem jogadores; a primeira conexão pode levar até 1 minuto.

## Jogadores como fantasmas (até 16, sem co-op)

Igual ao mod do LEGO Dimensions: cada outro jogador da sala aparece no seu mundo como um personagem extra.
`src/runtime/marvel_adapter.*` lê o P1 (tabela `0x1961CB8`, posição `+0x50`), envia a posição e, na thread do jogo
(hook inline em `0x798DD0`, a atualização dos personagens), cria um personagem por jogador remoto com a função nativa
`0xE3EB10` e o move com o pedido de teleporte nativo `0xABD900`. Quem sai da sala tem o personagem escondido e
reaproveitado. O controle remoto nunca é enviado ao P2.

O fantasma é movido como a IA move um personagem (`0x940350` + `0x97BE70`), o que liga a animação de andar; o
teleporte só corrige quando ele se afasta. Ações (ataques, especiais) saem de um desvio em `0x970800` (troca de
estado) no P1 e vão no primeiro campo do estado (`lmsh:seq:tipo:sub:extra:bloco:d0:d1`); quem recebe chama a mesma
função no fantasma. Detalhes em `docs/REVERSE_ENGINEERING.md`.

Personagens que não estão carregados na fase são pedidos ao jogo pela ação de script `LoadCharacter` (`0xCD7360`,
com contexto montado pelo mod). Objetos quebráveis (BlowUpManager em `mundo+0xEC`) e personagens derrotados
(estado `DeathContext`, tipo `[0x14E3838]`) viram eventos `bu|fase|nome|n` e `en|fase|nome|x|y|z`; quem recebe
golpeia o mesmo objeto (`vtable+0x304`) ou derruba o personagem de mesmo nome mais próximo.

Teste sem segundo PC: com o jogo aberto pelo launcher numa fase, rode `node tools/mp_server/bot.mjs 3` (3 bots
andando em círculo ao seu redor na sala `MARVEL`). `MP_ACTION=0` faz os bots atacarem a cada 4 s e
`MP_SHOW_ACTIONS=1` mostra as ações recebidas de você e `MP_EVENT=<evento>` manda um evento de jogo (ex.:
`bu|0:Manhattan|bu_SilverHydrantR|0`).

## Estrutura

- `src/runtime/mp_net.*`: transporte de salas copiado do mod de Dimensions e ajustado para protocolo 3.
- `src/runtime/input_bridge.*`: hook local das importações XInput e ponte de estado para o índice 1.
- `src/runtime/player_state.*`: serialização de posição, personagem, marcha, direção e botões.
- `src/runtime/multiplayer.*`: ponte entre a rede e o adaptador do jogo.
- `src/plugin/plugin.cpp`: inicia a rede e encaminha o controle remoto enquanto o jogo está aberto.
- `src/launcher/launcher.cpp`: abre o jogo pelo Steam e injeta a DLL.
- `tools/mp_server/`: relay Node.js sem dependências externas.
- `docs/REVERSE_ENGINEERING.md`: fingerprint e achados da build instalada.

## Compilar

Com Visual Studio 2022 Build Tools:

```powershell
.\build.bat
```

O build padrão sai em `build\`. O pacote x86 pronto para uso desta sessão está em `release\` e inclui `MarvelMPLauncher.exe`, `marvel_mp.dll`, `marvel_mp.ini` e instruções. A DLL e o launcher usam runtime C++ estático.

## Iniciar uma sessão

1. Edite `release\marvel_mp.ini` nos dois PCs. Use o mesmo `Room`; `Name` pode ser diferente.
2. Configure `Server` para um relay WebSocket acessível pelos dois jogadores.
3. Execute `release\MarvelMPLauncher.exe`. Ele abre o jogo pelo Steam, injeta a DLL e cria `marvel_mp.log` ao lado dela.
4. Entre na mesma sala e veja o log para acompanhar a conexão e o estado do hook.

Para uma sessão na LAN, um PC pode executar `node tools/mp_server/server.js`; configure o outro como `ws://IP-DO-HOST:8081`. `ws://127.0.0.1:8081` só funciona quando o relay roda no mesmo computador. Pela internet, hospede o relay em endereço público com WebSocket/protocolo 3 e permita a conexão pela porta configurada.

## Relay local

Requer Node.js 18 ou mais recente:

```powershell
node tools/mp_server/server.js
```

O servidor escuta em `ws://localhost:8081`. As salas são privadas por código, não aparecem em listagens e podem ter senha.

## Limites da primeira versão

O primeiro peer remoto da sala é encaminhado ao controle local de índice 1, após um pulso de Start para tentar ativar o P2. Se os estados desse jogador param de chegar, os botões remotos são soltos após 250 ms; após 6 s, o registro de jogo é desativado até chegar um estado novo. A criação e o controle do P2 ainda dependem de confirmação dentro do jogo. Sem adaptador de jogo mapeado, a rede não verifica se os jogadores estão na mesma fase nem sincroniza localização e câmera. O relay aceita até 16 conexões, mas o adaptador atual só usa um controle remoto local.

Menu F1 (dentro do jogo): mostra a conexão, o código da sala, P2P/NAT e a lista de jogadores
(personagem, fase, P2P ou servidor, ping). Tab/setas trocam o campo; digite e Enter para trocar
de sala, nick ou senha (fica salvo no marvel_mp.ini) ou mandar mensagem no chat; Enter num
jogador mede o ping; F2 liga/desliga P2P; F3 tranca a sala e Del expulsa (só o dono); F5 copia
o convite. Com o menu aberto o personagem não recebe o teclado.
O nick de cada jogador aparece em cima do personagem dele.

Como jogar (plug and play): abra o MarvelMPLauncher.exe, escreva seu nick e escolha
- "Criar sala": o launcher gera um código (ex.: RMPGFH). Clique em "Copiar código", mande para os
  amigos e clique em "Jogar". Pode pôr uma senha, se quiser.
- "Entrar numa sala": digite o código que o amigo mandou e clique em "Entrar e jogar".
- "Continuar na última sala": volta para a sala da vez passada.
O launcher abre o jogo pela Steam e liga o multiplayer sozinho. Se o jogo já estiver aberto, ele
troca de sala na hora. Dentro do jogo, F1 abre o menu da sala.
