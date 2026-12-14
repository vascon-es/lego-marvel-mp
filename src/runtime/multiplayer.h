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

// The game-specific code fills these callbacks once position, player 1
// and character creation are mapped for the installed build.
struct GameAdapter {
    std::function<bool(PlayerState&)> capture_local;
    std::function<void(const RemotePlayer&, bool first_update)> update_remote;
    std::function<void(int peer_id)> remove_remote;
    // Captures new game events to replicate progress, transitions and interactions.
    // Each payload is prefixed with "g|" and must be at most 557 bytes.
    std::function<std::vector<std::string>()> capture_events;
    // Applies an event received from another player on the game thread.
    std::function<void(int peer_id, const std::string& payload)> apply_remote_event;
};

void SetGameAdapter(GameAdapter adapter); // called on the main thread, before Connect
bool Connect(const std::string& server, const std::string& room, const std::string& name, const std::string& password = {});
void Disconnect();
bool Connected();
void Tick(); // call once per frame on the game's main thread
std::string StatusText();
int SelfId();
std::vector<RemotePlayer> RemotePlayers();

} // namespace runtime::multiplayer
