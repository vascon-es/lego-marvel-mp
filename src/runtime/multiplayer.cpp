#include "runtime/multiplayer.h"

#include <chrono>

#include "runtime/input_bridge.h"
#include "runtime/mp_net.h"
#include <map>
#include <set>
#include <iterator>
#include <utility>

namespace runtime::multiplayer {
namespace {
struct RemoteRecord {
    unsigned seq = 0;
    double received = 0.0;
    bool active = false;
    RemotePlayer player;
};
GameAdapter g_adapter;
std::map<int, RemoteRecord> g_remote;
bool g_connected = false;
constexpr double kStateTimeoutSeconds = 6.0;

void Deactivate(RemoteRecord& record) {
    if (record.active && g_adapter.remove_remote) g_adapter.remove_remote(record.player.id);
    record.active = false;
}

void Remove(int id) {
    auto it = g_remote.find(id);
    if (it == g_remote.end()) return;
    Deactivate(it->second);
    g_remote.erase(it);
}
} // namespace

void SetGameAdapter(GameAdapter adapter) { g_adapter = std::move(adapter); }

bool Connect(const std::string& server, const std::string& room, const std::string& name, const std::string& password) {
    Disconnect();
    g_connected = runtime::mp_net::Start(server, room, name, password);
    if (g_connected) {
        // The XInput hook only reads the local controller and hands the game frame to the adapter.
        runtime::multiplayer::input_bridge::Install();
        runtime::multiplayer::input_bridge::SetEnabled(false);
    }
    return g_connected;
}

void Disconnect() {
    if (g_connected) runtime::mp_net::Stop();
    g_connected = false;
    runtime::multiplayer::input_bridge::SetEnabled(false);
    runtime::multiplayer::input_bridge::ClearRemoteInput();
    while (!g_remote.empty()) Remove(g_remote.begin()->first);
}

bool Connected() { return g_connected; }
std::string StatusText() { return runtime::mp_net::StatusText(); }
int SelfId() { return runtime::mp_net::SelfId(); }

std::vector<RemotePlayer> RemotePlayers() {
    std::vector<RemotePlayer> players;
    players.reserve(g_remote.size());
    for (const auto& entry : g_remote) {
        if (entry.second.active) players.push_back(entry.second.player);
    }
    return players;
}

void Tick() {
    if (!g_connected) return;

    PlayerState local;
    const bool have_local_state = g_adapter.capture_local && g_adapter.capture_local(local);
    if (!have_local_state) {
        local.area = "-";
        local.character = "-";
        local.level = "-";
        local.in_world = false;
    }
    runtime::multiplayer::input_bridge::ControllerInput local_input;
    if (runtime::multiplayer::input_bridge::GetLocalInput(&local_input)) {
        // buttons carries the character's action (filled by the adapter), not the XInput buttons.
        local.left_trigger = local_input.left_trigger;
        local.right_trigger = local_input.right_trigger;
        local.left_x = local_input.left_x;
        local.left_y = local_input.left_y;
        local.right_x = local_input.right_x;
        local.right_y = local_input.right_y;
    }
    local.rtt_ms = runtime::mp_net::RttMs();
    local.time_ms = static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    runtime::mp_net::SetLocalState(EncodeState(local));

    if (g_adapter.capture_events) {
        for (const std::string& event : g_adapter.capture_events()) {
            if (event.size() <= 557) runtime::mp_net::SendEvent("g|" + event);
        }
    }
    if (g_adapter.apply_remote_event) {
        for (const auto& [peer_id, payload] : runtime::mp_net::TakeEvents()) {
            if (payload.rfind("g|", 0) == 0) g_adapter.apply_remote_event(peer_id, payload.substr(2));
        }
    } else {
        // Drain the buffer even without an adapter, so old events are not applied when one is set later.
        runtime::mp_net::TakeEvents();
    }

    const double now = runtime::mp_net::Now();
    const auto peers = runtime::mp_net::Peers();
    std::set<int> present;
    for (const auto& peer : peers) {
        present.insert(peer.id);
        if (peer.state.empty()) continue;
        auto& record = g_remote[peer.id];
        if (peer.seq != record.seq) {
            PlayerState state;
            if (DecodeState(peer.state, &state)) {
                const bool first_update = !record.active;
                record.seq = peer.seq;
                record.received = peer.state_time;
                record.active = true;
                record.player = {peer.id, peer.name, std::move(state), peer.state_time};
                if (g_adapter.update_remote) g_adapter.update_remote(record.player, first_update);
            }
        } else {
            record.player.name = peer.name;
        }
        if (record.active && now - record.received > kStateTimeoutSeconds) Deactivate(record);
    }
    for (auto it = g_remote.begin(); it != g_remote.end();) {
        if (!present.count(it->first)) {
            const int id = it->first;
            ++it;
            Remove(id);
        } else {
            ++it;
        }
    }

    // No co-op: the other players appear as extra characters created by the adapter,
    // never as the game's P2. The virtual P2 controller always stays disconnected.
    runtime::multiplayer::input_bridge::ClearRemoteInput();
}

} // namespace runtime::multiplayer
