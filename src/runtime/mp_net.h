#pragma once
// Client for the online multiplayer room server (WebSocket via WinHTTP, own thread).
// Text protocol, fields separated by '|':
//   client -> server: j|room|name|version|password   s|state   L|1/0 (owner: lock)   x|id (owner: kick)
//   server -> client: w|id   p|id|name   l|id   s|id|state   o|id (owner)   L|0/1   e|code|text
#include <string>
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

// url = ws://host[:port][/path] or wss://...  Returns false if the url is unusable.
// password: only applies to whoever CREATES the room (the others need the same one); empty = no password.
bool Start(const std::string& url, const std::string& room, const std::string& name, const std::string& password = {});
void Stop();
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
// Direct connection (P2P) over UDP. The server still finds the players and carries the events; each player's
// state goes direct when the NAT allows it (STUN + opening from both sides), otherwise it stays on the server.
void SetP2P(bool on);
bool P2PEnabled();
// Delay of a state from this player to us (seconds): direct = half the round trip with them; server = both halves.
double LatencySeconds(int peer, int their_server_rtt_ms);

// Network panel
enum class Nat {
    kTesting,     // asking the STUN servers
    kOpen,        // same port for any destination: direct connection usually works
    kSymmetric,   // one port per destination: direct connection almost always fails (stays on the server)
    kBlocked,     // no UDP reply: firewall or a network that blocks UDP
    kUnavailable, // no UDP socket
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
void SendChat(const std::string& text);   // goes through the room (old versions ignore it)
// Host's save: on = whoever is not the room owner plays on the owner's save (downloaded in the background).
// saves_dir: where the downloaded save is kept for the next start; log: the mod's log (may be null). Call before Start.
// is_host: Role=host (created the room). Only the host uploads their own save; a guest that owns the room only
// passes on the host's save it is playing on. Takes effect on the next Start.
void SetHostSaveOptions(bool use_host_save, const std::wstring& saves_dir, void (*log)(const std::string&), bool is_host);
void LocalNotice(const std::string& text); // notice only in this game, in the chat (name "ROOM")
std::vector<ChatLine> Chat();             // last 60 messages
unsigned ChatSeq();                       // grows with each new message (for the on-screen notice)
struct PingResult {
    bool valid = false, pending = false;  // pending: waiting for the reply through the server (up to 4 s)
    int direct_ms = -1, server_ms = -1;   // -1 = no direct link / no reply
    double started = 0;
};
void PingPeer(int id);                    // test: round trip through the server (+ the direct one, if any)
PingResult LastPing(int id);
std::vector<std::pair<std::string, double>> LeftPlayers(); // who left the room in this session (name, when)

} // namespace runtime::mp_net


