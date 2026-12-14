#pragma once

#include "runtime/player_state.h"
#include <functional>
#include <string>
#include <vector>

namespace runtime::multiplayer {

struct RemotePlayer {
    int id = 0;
    std::string name;
    PlayerState state;
    double state_time = 0.0;
};

// O código específico do jogo deve preencher esses callbacks depois que
// posição, jogador 1 e criação do P2 estiverem mapeados para a build instalada.
struct GameAdapter {
    std::function<bool(PlayerState&)> capture_local;
    std::function<void(const RemotePlayer&, bool first_update)> update_remote;
    std::function<void(int peer_id)> remove_remote;
    // Capture eventos novos do jogo para replicar progresso, transicoes e interacoes.
    // Cada payload e prefixado com "g|" e deve ter ate 557 bytes.
    std::function<std::vector<std::string>()> capture_events;
    // Aplica um evento recebido de outro jogador no thread do jogo.
    std::function<void(int peer_id, const std::string& payload)> apply_remote_event;
};

void SetGameAdapter(GameAdapter adapter); // chamada no thread principal, antes de Connect
bool Connect(const std::string& server, const std::string& room, const std::string& name, const std::string& password = {});
void Disconnect();
bool Connected();
void Tick(); // chamar uma vez por quadro no thread principal do jogo
std::string StatusText();
int SelfId();
std::vector<RemotePlayer> RemotePlayers();

} // namespace runtime::multiplayer
