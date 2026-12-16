#pragma once
// Client for the online multiplayer room server (WebSocket via WinHTTP, own thread).
// Text protocol, fields separated by '|':
//   client -> server: j|room|name|version|password   s|state   L|1/0 (owner: lock)   x|id (owner: kick)
//   server -> client: w|id   p|id|name   l|id   s|id|state   o|id (owner)   L|0/1   e|code|text
#include <string>
#include <utility>
#include <vector>

namespace runtime::mp_net {

constexpr int kProtocol = 3; // LEGO Marvel Super Heroes PC's own protocol

struct Peer {
    int id = 0;
    std::string name;
    std::string state;      // last state received (game text)
    double state_time = 0;  // when it arrived (seconds, local clock)
    unsigned seq = 0;       // counts received states (so the game knows it is new)
    bool direct = false;    // direct link (P2P) working with this player
    int direct_rtt_ms = 0;  // direct round trip (0 = not measured yet)
};

// Configures host-save syncing before Start().
// join_role = true when the player explicitly joined someone else's room (wait briefly for the host to create it first).
void ConfigureSaveSync(bool use_host_save, bool join_role, const std::wstring& saves_dir);

// url = ws://host[:port][/path] or wss://...  Returns false if the url is unusable.
// password: only applies to whoever CREATES the room (the others need the same one); empty = no password.
bool Start(const std::string& url, const std::string& room, const std::string& name, const std::string& password = {});
void Stop();
void ShutdownForExit();
// Local player state (last one wins); the thread sends it ~30 times per second.
void SetLocalState(const std::string& state);
std::vector<Peer> Peers();
int SelfId();             // 0 until connected
int RttMs();              // round trip to the server (average), 0 = not measured yet
std::string StatusText(); // for the log
std::string RoomCode();
std::string RoomPassword(); // password of the current room (for the invite)
std::string SelfName();
int OwnerId();            // room owner (0 = unknown yet)
bool RoomLocked();
void SetRoomLocked(bool locked); // owner only (the server ignores the others)
void Kick(int id);               // owner only; the kicked player cannot come back to this room
// Final refusal from the server ("senha", "trancada", "expulso", "versao", "cheia"): no retry. Empty = none.
std::string RefusedCode();
// Game events (what a player did in their world, e.g. broke an object) for the others in the room.
void SendEvent(const std::string& payload);                // travels inside "s" ("s|!payload"): the server only forwards it
std::vector<std::pair<int, std::string>> TakeEvents();     // (sender id, payload) received since the last call
double Now();
// Direct connection (P2P) over UDP.
void SetP2P(bool on);
bool P2PEnabled();
double LatencySeconds(int peer, int their_server_rtt_ms);

// Network panel
enum class Nat {
    kTesting,
    kOpen,
    kSymmetric,
    kBlocked,
    kUnavailable,
};
struct NetInfo {
    Nat nat = Nat::kTesting;
    bool p2p_on = true, connected = false;
    int server_rtt_ms = 0, udp_port = 0, peers = 0, direct = 0;
};
NetInfo GetNetInfo();
struct ChatLine {
    int from = 0;
    std::string name, text;
    double time = 0;
    bool self = false;
};
void SendChat(const std::string& text);
void LocalNotice(const std::string& text);
std::vector<ChatLine> Chat();
unsigned ChatSeq();
struct PingResult {
    bool valid = false, pending = false;
    int direct_ms = -1, server_ms = -1;
    double started = 0;
};
void PingPeer(int id);
PingResult LastPing(int id);
std::vector<std::pair<std::string, double>> LeftPlayers();

} // namespace runtime::mp_net
