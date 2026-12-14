# LEGO Marvel Super Heroes — estado da análise

## Executável instalado

- Caminho: `C:\Program Files (x86)\Steam\steamapps\common\LEGO Marvel Super Heroes\LEGOMARVEL.exe`
- SHA-256: `08B7018182EDF6CD0AB13EC337368FEBFAF0713E3B58BF04D2C6D87626C25856`
- Arquitetura: x86, máquina PE `0x014C`
- `SizeOfImage`: `0x1BE9000`
- Timestamp PE: 12 de junho de 2014, 06:58:20 UTC
- ASLR: habilitado; uma sessão observada carregou o módulo em `0x00980000`. Esse endereço muda entre sessões.
- Arquivos locais do jogo: `GAME.DAT`, `GAME0.DAT` até `GAME10.DAT`.
- Imports de controle: `XINPUT1_3.dll` por ordinal 2, 3 e 4, além de `DINPUT8.dll` por `DirectInput8Create`. Na XInput 1.3, ordinal 2 é `XInputGetState`, ordinal 3 é `XInputSetState` e ordinal 4 é `XInputGetCapabilities`.

## Compatibilidade de offsets

O repositório público [Marvel-DevMenu](https://github.com/hahayeit/Marvel-DevMenu) mostra que este jogo aceita DLLs x86 e documenta uma build com `SizeOfImage 0x1BCB000`, fingerprint `B55B21AE3A238E33A2FABAE888D5DE119087445C2F242BE96E45B92F3BCBA477` e outros offsets. O `LEGOMARVEL.exe` instalado aqui tem outro fingerprint e outra imagem PE.

Um endereço de função documentado para aquela build (`0x93D9E0`) aponta para instruções diferentes nesta cópia. Por isso o código multiplayer não importa as tabelas de endereços do DevMenu nem as do LEGO Dimensions. Antes de qualquer escrita será necessária uma assinatura específica desta build e uma validação de ponteiros em runtime.

## Observação da sessão

- O jogo foi aberto com autorização e chegou à primeira fase jogável em Manhattan.
- Nenhum arquivo de save foi encontrado nos dois caminhos comuns consultados (`%LOCALAPPDATA%\EMU\Steam\249130\remote\savedgames` e `%APPDATA%\Warner Bros. Interactive Entertainment\LEGO MARVEL Super Heroes\SavedGames`).
- A sessão local de rede conectou a DLL ao relay em `127.0.0.1:8081` e recebeu um peer de teste.
- A janela minimizou antes da verificação do segundo jogador. A criação e o controle visual do P2 ainda não foram confirmados.
- No menu, os endereços da tabela de jogador referenciados pelo DevMenu estavam zerados, então ainda não havia um personagem de campanha para observar.

## Dados que faltam para o adaptador

1. Raiz da cena/área atual e estado de carregamento.
2. Ponteiro e posição do P1, além do setter nativo de movimento/transform.
3. Caminho suportado para ativar/criar o personagem remoto como P2, sem depender de um controle físico extra.
4. Estrutura de entrada de P2 para movimento, pulo e ataque, e controle da divisão de tela.
5. Criação e remoção seguras de P2 ao entrar/sair da sala ou mudar de cena.

## Rota de controle implementada, ainda não validada no jogo

O plugin intercepta as importações `XInputGetState` e `XInputGetCapabilities` no executável e entrega os comandos recebidos no índice 1. Ao primeiro estado remoto, envia um pulso de Start para tentar ativar o P2. Isso visa usar a entrada nativa do co-op, deixando o jogo simular animações, colisões e ações. O jogo consulta índices XInput de 0 a 3; esse intervalo é documentado pela [Microsoft](https://learn.microsoft.com/en-us/windows/win32/api/xinput/nf-xinput-xinputgetstate). Ainda falta validar se esta build ativa o P2 por essa rota e aceita o Start virtual sem controle físico.

Por enquanto, quando não há adaptador de jogo, o código encaminha o primeiro jogador remoto da sala ao controle local de P2 sem verificar área/fase. O relay comporta até 16 conexões, mas o jogo recebe apenas um controle remoto local nesta versão. Sincronização de fase, posição e câmera continua pendente.

O procedimento preferido é usar a rotina nativa de controle do jogo e reservar escritas diretas para telemetria ou correções validadas.

## 2026-12-14 — tabela de jogadores nesta build (análise estática)

- Os globais do DevMenu (build `0x1BCB000`) aparecem nesta build com deslocamento de dados `+0x1BCB0` no bloco
  `0x1993xxx` (ex.: 0x19936ac → 0x19b535c, 606 referências no código).
- Tabela de jogadores: **VA `0x1999F28` (P1) e `0x1999F2C` (P2)**, RVA `0x1599F28`. 8 referências cada; em
  `0xFE10A1`/`0xFE13A1` o jogo zera os dois em sequência (reset da tabela), e o objeto é lido em `+0x40`.
- Posição: `+0x50` (x,y,z float), herdado do DevMenu. **Falta confirmar em jogo**: o `marvel_mp.log` agora
  mostra P1/P2 e as posições a cada 5 s. Se P1 ficar "inválido" com o personagem em jogo, ajuste
  `PlayerTableRva`/`PositionOffset` no ini.
- `src/runtime/marvel_adapter.*`: envia a posição do P1; no receptor, o P2 (dirigido pelo controle remoto via XInput)
  é teleportado para a posição do amigo quando se afasta mais que `SnapDistance`.

## Servidor

O relay público é o mesmo do LEGO Dimensions (`wss://lego-dimensions-mp-server.onrender.com`, repositório privado
vascon-es/lego-dimensions-mp-server, auto-deploy no push). Desde o commit 877242b ele aceita o protocolo 3 e guarda as
salas do Marvel com prefixo próprio, então o mesmo código de sala não mistura os dois jogos. Testado no Render com
dois clientes protocolo 3.

## 2026-12-14 — criar personagens extras (fantasmas, sem co-op)

Pedido do usuário: igual ao LEGO Dimensions, até 16 jogadores como personagens extras; nada de P2/co-op.
O encaminhamento do controle remoto para o P2 foi desligado.

Achado estático (dumpbin /disasm), VAs com base 0x400000:
- `0x181D744` = gerenciador de tipos de personagem (global). `0xB74A20` = `int __thiscall TypeByName(mgr, const char*)`
  (devolve o índice do tipo ou -1). Ex.: o jogo pede `"Shield_Drone"` em `0x52603D`.
- `0xE3EB10` = `void* __cdecl CreateCharacter(mundo, tipo, const float* pos, angulo16, const char* nome_ou_0, flags=1)`.
  Usado pelo `BoltCreatesCreature` (`0x523E08`) e por 6 outros chamadores. Dois caminhos internos: `0xA31590`
  (devolve obj, personagem = [obj+0x20]) e `0xA30190` (devolve personagem; retorno = personagem+0x248).
- `0x7AC490` = `__thiscall` mundo do objeto: índice via vtable+0x20, tabela global `[0x19659B0]+i*4+0xC`, campo +0x94.
- Comandos de teste: escreva linhas em `marvel_mp_cmd.txt` ao lado da DLL (`info`, `type <Nome>`,
  `spawn <Nome> [dx dy dz]`, `dump <hex> [hexlen]`, `write <hex> x y z`). O jogo executa na própria thread (hook do
  XInputGetState do controle 0) e o resultado sai no `marvel_mp.log` com prefixo `[DEV]`.

## 2026-12-14 — validado com o jogo aberto (Manhattan)

- **Tabela de jogadores correta: VA `0x1961CB8` (P1) / `0x1961CBC` (P2)**; `0x1999F28` era outra coisa (nó de lista).
  Personagens têm vtable VA `0x11E111C`; lista de personagens vivos em `0x1999970`.
- `TypeByName` funciona: `Shield_Drone`=742, `SpiderMan`=90, `Hulk`=0; `IronMan`/`Iron_Man`/`Captain_America` = -1.
- `CreateCharacter(mundo=WorldOf(P1), tipo, pos, 0, 0, 1)` **criou um Hulk** ao lado do jogador. Retorno = objeto+0x248;
  devolve 0 quando o personagem não está carregado na fase (SpiderMan deu 0). O novo entra na lista `0x1999970`.
- Escrever em `+0x50` (e nas cópias `+0x160/+0x510/+0x520/+0x530/+0x580/+0x644`, `[+0x28]+0x50/B0/168`,
  `[+0x30]+0xA0`) **não** teleporta: o jogo restaura no quadro seguinte.
- Teleporte nativo: `0xABD900(personagem, float pos[4], angulo16, flags)` (cdecl). Chamado por `0x93F6A0`
  (`__thiscall(pers, pos, angulo, 6 bools)`, ret 0x20) e `0x9478D0` (flags `0x59D`). O pedido guarda pos em +0x80,
  ângulo em +0x90 e flags em +0x92. **Ainda não testado em jogo** (o jogo fechou antes).
- Hooks: `XInputGetState` não é chamado todo quadro sem controle conectado e o `Present` do D3D9 (vtable do
  dispositivo temporário) não é a do jogo. Funciona: hook inline em `0x798DD0` (tratador das etapas do
  `ApiCharacterManager`, 1ª instrução `cmp byte ptr [abs],0` de 7 bytes), que encadeia se já houver um `jmp`.
- Minimizado, o jogo pausa e nenhum código roda.

## 2026-12-14 — detecção de fase

- Tabela de fases: `[0x19AF76C]` (passo 0x2AC, caminho em +0), quantidade em `0x19AF770` (44). 0 = `Manhattan`,
  5–15 interiores de Manhattan, 16–30 história (`Story\1GrandCentral`…`Story\15Galactus`), 31+ bônus/builder.
  (= endereços do DevMenu + 0x1BCB0.)
- **Fase atual = int em `0x19ADDD4`**, escrito em `0xBAEA41` a partir do evento ativo:
  `[0x19AFC0C] + [0x14FA654]*0x48 + 0x3B` (byte com sinal). `0x14FA654` fica -1 fora de evento; o índice continua válido.
- O estado enviado leva `level = "índice:caminho"` (ex. `0:Manhattan`). O receptor só mostra fantasmas da mesma fase;
  durante carregamento o cliente não envia posição. Testado: bot na mesma fase aparece, bot em
  `16:Story\1GrandCentral` não aparece.

## 2026-12-14 — direção do personagem

- **Direção = u16 em `personagem+0x94`** (0x0000–0xFFFF = volta completa; cópia em `+0x910`; matriz de rotação em
  `+0x130..+0x15C`). Achado teleportando um personagem com ângulos 0/0x4000/0x8000/0xC000 pelo `0xABD900`.
- O teleporte nativo aceita o ângulo (3º argumento, guardado em `pedido+0x90`), e o jogo também o usa (`0x97BBB1`).
- O cliente envia `facing_x = sin(a)`, `facing_z = cos(a)`; o receptor converte de volta e teleporta também quando o
  giro passa de 0x400 (~5,6°). Testado: direção do fantasma acompanha a do bot.
- Personagem escondido em y=-10000 **sai da lista de ativos** `0x1999970` e o teleporte dele lança exceção.
  O reaproveitamento só usa escondidos ainda presentes na lista; se o teleporte falhar, o fantasma é recriado.

## 2026-12-14 — animação de andar (ainda não resolvida)

- Velocidade do personagem: `+0x300` = velocidade pedida (controle × 2,5, recalculada e zerada todo quadro pelo jogo),
  `+0x320` = velocidade real (integrada pela física). `+0x93C` vai de 0,49 (parado) a 0,79 (andando).
- Não existe campo de "estado de animação" separado no objeto do personagem (gravação de 30 s andando/parado).
- Escrever `+0x300/+0x320` no fantasma **não** anima (continua deslizando) e, sem teleporte, a física acumula a
  velocidade e o personagem sai voando. Desligado por padrão (comando de teste `ghostmode 0|1|2`, `poke <off> <float>`).
- O analógico não está no objeto do personagem; `[p1+0x270]` guarda o último movimento mas não é a entrada.
  `0x4988F0` (soma em `+0x300`) é de outra classe (alvo em `+0x2C0`, posição em `+0x2F0`).
- Próximo caminho: achar como a IA (parceiro que segue o jogador) move personagens com animação e usar isso.

## 2026-12-14 — animação de andar RESOLVIDA (movimento como a IA)

- Ponto de parada de hardware (comando de teste `watch <endereço>` / `hits`) em `P1+0x300`: único escritor em
  `0x97231A`, dentro de `0x971F50` (__thiscall(controlador, comando*)), que transforma o comando de movimento em
  velocidade pedida. Chamado por `0x97BE70` (__thiscall(controlador, comando*), ret 4; 42 chamadores: scripts e IA).
- Sequência da IA (`0x4D0790`): `0x940350(personagem, float v[4])` grava a velocidade pedida em `+0x300`;
  `0x4AC070(comando, controlador)` inicializa o comando (0x2C bytes; `+0x10..+0x18` copiado de `controlador+0x28`,
  `+0x20` = flags, inicia em 2); `comando+0x20 |= 1`; `0x97BE70(controlador, &comando)`.
- Controlador do personagem: `[personagem+0x428]` (o objeto tem `+0x70` = personagem).
- O mod faz isso no fantasma todo quadro com a velocidade do amigo + correção `2 × (alvo − posição)`, e só teleporta
  quando o fantasma passa de 1,5 m do alvo. Confirmado na tela pelo usuário: o fantasma anda com animação.
  Modo padrão `ghostmode 3` (0 = só teleporte, 1 = escrever velocidade, 2 = velocidade sem teleporte).

## 2026-12-14 — pulo e voo

- Botões virtuais: o mod pode somar botões XInput ao controle 0 (comando de teste `pad <hex> <ms>`); `pad 1000`
  (A) faz o jogador pular (altura 0,38 → 1,05 m). O jogo só lê o controle com a janela ativa.
- A velocidade vertical (`+0x324`) é escrita só pela física comum (`0x96A2C6`), então ela não leva à função de pulo.
- `[personagem+0x428]` é o **estado atual** do personagem (muda de objeto conforme a ação), não um controle fixo;
  `+0x28..+0x30` dele são dados do estado, não botões.
- Bits do comando de movimento (`+0x10/+0x14/+0x18/+0x20`; comando de teste `cmdbits`): nenhum faz o fantasma pular.
  **Cuidado:** a varredura de todos os bits de `+0x20` desligou a colisão de um fantasma (caiu pelo chão).
- Solução atual: no chão o fantasma é movido como a IA (animado). Se o amigo estiver > 0,6 m acima (pulo/voo) ou o
  fantasma > 2 m abaixo, a altura segue por teleporte. Testado com o bot pulando (`MP_JUMP=3`): o fantasma acompanha
  o arco 0,38 → 1,75 → 0,4 m.
- Falta: animação de pulo/voo, ataques e habilidades (precisa achar a função de ação/pulo chamada pela entrada do
  jogador), objetos quebrados e inimigos.

## 2026-12-14 — ataques e habilidades (em andamento)

- `[personagem+0x428]` é o **estado atual** e é recriado a cada ação (endereço novo). Classes vistas no P1 (Hulk):
  parado/andando = vtable `0x11E0B9C` (`+0x28..+0x30` = `00080000 00000000 00040020`); ataque (X) = `0x120C404`
  (`00880146 00000300 00028000`) seguido de `0x120CFB4` (`00000045 00000100 00800000`).
- `+0x6C8` do personagem é escrito várias vezes por quadro (`0xC1955C/0xC19579/0xC195A5/0xE8523D`), não serve.
- Ponto de parada em `personagem+0x428` (todas as threads, comando `watch`) não registrou escrita até agora; os
  testes ficaram pouco confiáveis com muitas DLLs de teste no mesmo jogo e com o jogo pausando sem foco.
- Próximo: com o jogo reiniciado e uma DLL só, repetir o `watch` em `+0x428` durante `pad 4000` para achar a função
  que cria o estado de ataque, e chamá-la no fantasma quando o amigo atacar.

## 2026-12-14 — ataques: máquina de estados do personagem

- **Troca de estado = `0x970800`** (__thiscall(personagem, tipo, parâmetro, ?, subtipo), ret 0x10; 297 chamadores).
  Grava o estado novo em `+0x428`, o tipo em `+0x41C` e o subtipo em `+0x420` (escrita em `0x970B2D`).
  Tipo −1 = padrão (`[personagem+0x708]`); tipo 49 (`[0x14E38B0]`) usa o subtipo. Fábrica: `0x964450([0x181D764], tipo)`
  devolve um descritor cujo `[+0]` é o construtor `(personagem, parâmetro)`.
- Tipos vistos no jogador: 15 parado/andando (`0x11E0B9C`), 0 ataque (`0x120C404`), 226 especial do Hulk (`0x116DAFC`),
  16 pulo (`0x11E01A4`), 19 queda/pouso (`0x11E0C74`), 17 queda (`0x11E02CC`).
- `0x9716F0(parâmetro)` = voltar ao padrão (`TrocarEstado([+0x708], parâmetro, 0, −1)`).
- **O teleporte devolve o personagem ao estado padrão**: `0xABDDE0` (chama `0x9716F0(6)`), `0xA8CC70`
  (se `flags & 8`) e `0xBA6630`. Não teleportar o fantasma durante uma ação.
- `TrocarEstado(0, 0, 0, −1)` não faz nada, nem no próprio jogador: o ataque não nasce do tipo 0 com parâmetro 0.
  Próximo passo: capturar os argumentos reais (`watchx 970800 <personagem>` + `calls`) durante um ataque do jogador.
  Nas últimas tentativas o ataque virtual (`pad 4000`) parou de acontecer, então não foi possível capturar.
- Envio: o campo `buttons` do estado leva a ação (tipo nos 16 bits baixos, subtipo nos altos); o `multiplayer.cpp`
  não sobrescreve mais `buttons` com o XInput. A repetição no fantasma está **desligada por padrão** (`actions 1`
  liga para teste). Bot: `MP_ACTION=<tipo>`.
- Ferramentas de teste novas na DLL: `watch` (todas as threads), `watchx <função> [this]` (ponto de execução que
  grava quem chama), `calls`, `state <personagem> <tipo> [sub]`, `actions 0|1`.

## 2026-12-14 — ataques e habilidades RESOLVIDOS

- Captura com o jogador atacando (`watchx 970800 p1` + `calls`, que agora copia 16 bytes do parâmetro):
  o ataque comum vem de `0xACE960` (método virtual, sem chamadores diretos) com tipo `[0x14F0AE0]` (= 0) e
  parâmetro = bloco `{u16, u16, u32, alvo}` na pilha; ex.: `01810172 00000000 00000000 <alvo>`.
  Outros: especial do Hulk = 213 (`[0x14F0BDC]`), 212 (`[0x14FA8B4]`, com bloco de floats), 49 com subtipo
  (0x35/0x4A), 5 (`[0x138088C]`, bloco com ponteiro: não é enviado).
- `TrocarEstado(0, &{01810172, 0, 0, 0}, 0, −1)` no P1 ou num fantasma faz o golpe completo (~2 s).
- **Envio**: desvio inline em `0x970800` (7 bytes: `push −1; push imm32`, encadeável). Quando `ecx` é o P1 e o tipo
  não é movimento (15/16/17/19), grava `{seq, tipo, sub, 3º arg, bloco}`; só o ataque comum leva o bloco e tipos com
  outro parâmetro não são enviados. Vai no campo `area`: `lmsh:seq:tipo:sub:extra:bloco:d0:d1`.
- **Recepção**: a cada `seq` novo chama `0x970800` no fantasma (ataque com o bloco e alvo 0, em qualquer
  personagem; os outros só se o fantasma for o mesmo personagem) e não teleporta por 1,5 s.
- Validado: o bot (`MP_ACTION=0`) faz o fantasma socar; 3 ataques + especial do P1 chegaram em sequência ao bot
  (`MP_SHOW_ACTIONS=1`). Comando `actions 0` desliga a repetição.

## 2026-12-14 — personagens sob demanda (RESOLVIDO) e objetos quebrados (EM ANDAMENTO)

- Carregar personagem: ação de script `SAction_LoadCharacter` (`0xCD7360`) chamada com contexto montado
  (`RequestCharacterLoad`); dono = WorldOf(P1). Busca da definição: `0x707B40(nome, 0)`. Validado com Magneto.
- Objetos quebráveis: mundo+0xEC = BlowUpManager (vt 0x12413C4), lista em +0x6C (qtd +0x70), próximo +0x14,
  nome +0x30, estado +0x1C0 (1 = inteiro, 3 = quebrado), vida (byte) +0x152. Quebra real gravada em 0xDE1C2A
  dentro de `0xDE1B30` (golpe; slot de vtable +0x304, MarvelBlowUp 0x40D040). Envio/recepção por evento
  `bu|<fase>|<nome>|<n>` já implementados (UpdateBlowUps/ApplyRemoteBlowUp), mas chamar o golpe com
  (0,0,0,0) ainda NÃO quebra (testado em ibu_AguamentiR): falta o atacante/dados do 1º argumento.
- Inimigos: não iniciado.

## 2026-12-14 — objetos quebrados e inimigos RESOLVIDOS

- Objetos: o golpe `vtable+0x304` com (0,0,0,0) quebra os objetos ativos (testado: bu_SilverHydrantL; os
  hidrantes comuns na mesma posição são variantes inativas e recusam, como recusariam o golpe do jogador).
  Envio validado ("quebrados enviados 1") e recepção validada com o bot (`MP_EVENT=bu|...` -> "recebidos 1").
- Inimigos: vida = byte `personagem+0x609` (máximo `+0x608`, métodos de MechCharacterHealthInfo 0x11DF824).
  Morte = `DeathContext` (vtable 0x11E014C, fábrica 0x968580, tipo em `[0x14E3838]` = 44), entrado como em
  0x4D0660: `TrocarEstado(44, &{7,0,0,1,atacante}, 1, -1)`. `kill` mata sem exceção (com bloco nulo dava exceção).
  Personagens do jogo = lista 0x1999970 com vtable 0x11E111C, menos P1/P2 e fantasmas (`+0x25D` não marca inimigos).
  Envio quando a vida chega a 0 ou entra em morte a até 25 m do P1; recepção derruba o de mesmo nome base
  (sem `_N`) mais próximo, até 6 m. Validado: kill local enviado; evento do bot derrubou um Goon_Sandman.

## 2026-12-14 — pulo com animação, golpes seguidos e altura no chão

- Pulo (estado 16) agora é enviado como ação; no fantasma ele faz o pulo de verdade (16 -> 19/22 pouso), validado
  com o bot `MP_ACTION=16`: sobe até ~1,4 m a cada pulo.
- Fila de ações (`g_action_queue`): cada ação fica no estado por pelo menos 120 ms, para combos chegarem inteiros.
- Teleporte de correção com diferença de altura < 0,6 m mantém a altura atual do fantasma (antes ele aparecia no ar
  e alternava 17/15 várias vezes por segundo em rampas).
- Conexão: o jogo pode ficar "conectado" numa instância antiga do Render sem ver os outros; reabrir resolve.
