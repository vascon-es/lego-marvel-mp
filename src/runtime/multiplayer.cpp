#include "runtime/multiplayer.h"

#include <atomic>
#include <chrono>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <utility>

#include "runtime/input_bridge.h"
#include "runtime/mp_net.h"

namespace runtime::multiplayer {
namespace {
struct RemoteRecord {
    unsigned seq = 0;
    double received = 0.0;
    bool active = false;
    RemotePlayer player;
};
GameAdapter g_adapter;
std::mutex g_remote_mutex;
std::map<int, RemoteRecord> g_remote;
std::atomic<bool> g_connected{false};
constexpr double kStateTimeoutSeconds = 6.0;
} // namespace

void SetGameAdapter(GameAdapter adapter) { g_adapter = std::move(adapter); }

bool Connect(const std::string& server, const std::string& room, const std::string& name, const std::string& password) {
    Disconnect();
    const bool ok = runtime::mp_net::Start(server, room, name, password);
    g_connected = ok;
    if (ok) {
        runtime::multiplayer::input_bridge::Install();
        runtime::multiplayer::input_bridge::SetEnabled(false);
    }
    return ok;
}

void Disconnect() {
    if (g_connected.exchange(false)) runtime::mp_net::Stop();
    runtime::multiplayer::input_bridge::SetEnabled(false);
    runtime::multiplayer::input_bridge::ClearRemoteInput();

    std::vector<int> to_remove;
    {
        std::lock_guard<std::mutex> lock(g_remote_mutex);
        for (const auto& [id, rec] : g_remote) {
            if (rec.active) to_remove.push_back(id);
        }
        g_remote.clear();
    }
    if (g_adapter.remove_remote) {
        for (int id : to_remove) g_adapter.remove_remote(id);
    }
}

bool Connected() { return g_connected.load(); }
std::string StatusText() { return runtime::mp_net::StatusText(); }
int SelfId() { return runtime::mp_net::SelfId(); }

std::vector<RemotePlayer> RemotePlayers() {
    std::lock_guard<std::mutex> lock(g_remote_mutex);
    std::vector<RemotePlayer> players;
    players.reserve(g_remote.size());
    for (const auto& entry : g_remote) {
        if (entry.second.active) players.push_back(entry.second.player);
    }
    return players;
}

void Tick() {
    if (!g_connected.load()) return;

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
        runtime::mp_net::TakeEvents();
    }

    const double now = runtime::mp_net::Now();
    const auto peers = runtime::mp_net::Peers();
    std::set<int> present;
    std::vector<std::pair<RemotePlayer, bool>> updates;
    std::vector<int> deactivated;

    {
        std::lock_guard<std::mutex> lock(g_remote_mutex);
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
                    updates.emplace_back(record.player, first_update);
                }
            } else {
                record.player.name = peer.name;
            }
            if (record.active && now - record.received > kStateTimeoutSeconds) {
                record.active = false;
                deactivated.push_back(record.player.id);
            }
        }
        for (auto it = g_remote.begin(); it != g_remote.end();) {
            if (!present.count(it->first)) {
                if (it->second.active) deactivated.push_back(it->first);
                it = g_remote.erase(it);
            } else {
                ++it;
            }
        }
    }

    if (g_adapter.update_remote) {
        for (const auto& [player, first] : updates) g_adapter.update_remote(player, first);
    }
    if (g_adapter.remove_remote) {
        for (int id : deactivated) g_adapter.remove_remote(id);
    }

    // Campaign together: the engine has no safe "load level N" call (a level change needs a door object of the world),
    // so a guest is told where the room owner went instead of being pulled there blindly. Once per new owner level,
    // after both have been in different levels for 3 s (level changes pass through short loading levels).
    {
        static std::string told_level, pending_level;
        static double pending_since = 0;
        const int owner = runtime::mp_net::OwnerId(), self = runtime::mp_net::SelfId();
        std::string owner_level;
        if (owner && self && owner != self) {
            std::lock_guard<std::mutex> lock(g_remote_mutex);
            const auto it = g_remote.find(owner);
            if (it != g_remote.end() && it->second.active && it->second.player.state.in_world) owner_level = it->second.player.state.level;
        }
        const bool differs = !owner_level.empty() && owner_level != "-" && local.in_world && local.level != "-" &&
                             owner_level != local.level;
        if (!differs) {
            pending_level.clear();
            if (!owner_level.empty() && owner_level == local.level) told_level = owner_level; // together again
        } else if (owner_level != pending_level) {
            pending_level = owner_level;
            pending_since = now;
        } else if (now - pending_since > 3.0 && told_level != owner_level) {
            told_level = owner_level;
            const std::size_t colon = owner_level.find(':');
            const std::string name = colon == std::string::npos ? owner_level : owner_level.substr(colon + 1);
            runtime::mp_net::LocalNotice("O dono da sala está em " + name + ": vá até lá para jogar a campanha junto.");
        }
    }

    runtime::multiplayer::input_bridge::ClearRemoteInput();
}

} // namespace runtime::multiplayer
