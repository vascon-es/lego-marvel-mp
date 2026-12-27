#include "runtime/mp_net.h"

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>

#include "runtime/save_files.h"
#include "runtime/steam_save_hook.h"

#include <algorithm>
#include <cctype>
#include <functional>
#include <atomic>
#include <chrono>
#include <cstring>
#include <cwctype>
#include <deque>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <random>
#include <thread>

namespace runtime::mp_net {
namespace {

struct Url {
    bool secure = false;
    std::wstring host, path;
    INTERNET_PORT port = 0;
};

std::mutex g_mutex;
std::map<int, Peer> g_peers;
std::string g_local_state;
bool g_local_dirty = false;
std::string g_status = "desligado";
std::atomic<int> g_self{0};
std::atomic<int> g_rtt_ms{0};
std::atomic<int> g_owner{0};
std::atomic<bool> g_locked{false};
std::string g_refused;               // code of the final refusal (g_mutex)
std::vector<std::string> g_commands; // owner L/x and game events, sent by the thread (g_mutex)
std::vector<std::pair<int, std::string>> g_events_in; // game events received (g_mutex)
std::string g_password;
std::string g_server_url; // as given to Start (ws:// or wss://): the same host answers GET /save

// Playing on the host's save. The owner uploads their newest save; everyone else downloads it in the background
// (never on the network loop, so the connection does not stall) and the game sees it as Slot 1 through the Steam hook.
std::atomic<bool> g_use_host_save{true};
std::wstring g_saves_dir;                       // set before Start
void (*g_log_fn)(const std::string&) = nullptr; // set before Start
std::atomic<bool> g_fetch_busy{false};
std::thread g_fetch_thread; // host-save download (joined before the next one; never a detached thread touching globals)
std::atomic<int> g_fetch_last_code{-100};
std::atomic<bool> g_is_host{false};      // Role=host in marvel_mp.ini (whoever created the room)
std::atomic<bool> g_save_notice{false};  // the server said the owner's save changed ("h"): fetch it now
std::atomic<int> g_fetch_wait_s{3};      // polling for the host's save backs off 3 -> 30 s (old servers send no "h")
std::atomic<long long> g_last_rx_ms{0};  // last message from the server (watchdog)
std::atomic<unsigned> g_session_gen{0}; // grows with each Start: a download for an older room is thrown away
// The network thread of the current room. Start waits for the previous one to end, so two of them never share the
// UDP socket and its thread (that aborted the game when the room was switched while the server was still answering).
std::thread g_run_thread;
std::mutex g_connect_mutex;
HINTERNET g_connecting = nullptr; // WebSocket upgrade request while it waits for the server (Stop closes it)
void NetLog(const std::string& line) {
    if (auto fn = g_log_fn) fn(line);
}
std::string UpperRoom(const std::string& room);
void StartHostSaveFetch();
std::atomic<bool> g_in_session{false}; // connected (Stop waits for the "q" to go out)
std::atomic<bool> g_end_session{false}; // the server refused: stop (Render's proxy does not forward the close)
std::atomic<bool> g_stop{false};
std::atomic<bool> g_started{false}; // the thread is detached: there is no join at process exit
Url g_url;
std::string g_room, g_name;
const auto g_epoch = std::chrono::steady_clock::now();

// ---- Direct connection (P2P) ----
// The room server still finds the players and carries the world events (reliable, in order). Each player's state
// (position, ~30 per second) goes straight from PC to PC over UDP when the NAT allows it:
//  1. each side opens a UDP socket and asks a public STUN server for its address as seen from the internet;
//  2. it sends through the room (event "~p", ignored by old versions) a secret code + its addresses
//     (internet, local network and 127.0.0.1);
//  3. both sides send "hello" to each other's addresses at the same time (opens the path in both NATs);
//  4. the link only counts as direct after a reply ("a") to our hello: the path works both ways.
// With no direct path to someone (symmetric NAT, firewall, old version), the state keeps going through the server.
// Packets: LMSHMP|h|from|code|time  LMSHMP|a|from|code|time  LMSHMP|s|from|code|seq|state
struct Link {
    unsigned long long token = 0; // the other side's code (arrived through the room)
    std::vector<sockaddr_in> candidates;
    sockaddr_in addr{};           // where their packets come from
    bool has_addr = false;
    bool direct = false;          // we got a reply to our hello recently
    double last_ack = -100, last_state_rx = -100, last_punch = -100, last_hello = -100, announced = -100;
    int rtt_ms = 0;
    unsigned last_seq = 0;
};
std::map<int, Link> g_links; // g_mutex
std::atomic<bool> g_p2p_on{true};
SOCKET g_udp = INVALID_SOCKET;
std::thread g_udp_thread;
std::atomic<bool> g_udp_run{false};
unsigned long long g_token = 0;
std::string g_candidates;    // "ip:port,ip:port" (g_mutex)
std::string g_public_ep;     // address seen by STUN (g_mutex)
std::vector<sockaddr_in> g_stun_servers;
unsigned char g_stun_tx[12] = {};
std::atomic<bool> g_announce_now{false};
double g_last_announce = -100, g_last_stun = -100, g_last_announce_reply = -100;
int g_stun_tries = 0;
unsigned g_udp_seq = 0;

// ---- Network panel: NAT diagnosis, chat, ping test, who left ----
std::string g_stun_seen[2];               // address each STUN server saw (g_mutex)
double g_p2p_open_time = 0;               // when the socket opened (to give the NAT verdict)
std::deque<ChatLine> g_chat;              // g_mutex
unsigned g_chat_seq = 0;
std::map<int, PingResult> g_pings;        // g_mutex
std::map<int, std::pair<std::string, double>> g_left; // who left: name, when (g_mutex)
unsigned g_ping_seq = 0;

// Cuts to at most `limit` bytes without leaving half of a UTF-8 character (an accent) at the end.
void CutUtf8(std::string* s, size_t limit) {
    if (s->size() <= limit) return;
    while (limit > 0 && (static_cast<unsigned char>((*s)[limit]) & 0xC0) == 0x80) --limit;
    s->resize(limit);
}

std::string CleanChat(std::string t, size_t limit = 120) { // 120 = what the F1 menu lets you type
    std::string out;
    for (char c : t) {
        if (static_cast<unsigned char>(c) >= 32 && c != 127) out += c;
    }
    CutUtf8(&out, limit);
    return out;
}

void AddChat(int from, const std::string& name, const std::string& text, bool self) { // g_mutex
    g_chat.push_back({from, name, text, Now(), self});
    while (g_chat.size() > 60) g_chat.pop_front();
    ++g_chat_seq;
}

std::wstring Widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }

std::string Narrow(const std::wstring& value) {
    if (value.empty()) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string result(static_cast<size_t>(needed), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), result.data(), needed, nullptr, nullptr) != needed) return {};
    return result;
}

bool ParseUrl(const std::string& text, Url* out) {
    std::string rest;
    if (text.rfind("wss://", 0) == 0) {
        out->secure = true;
        rest = text.substr(6);
    } else if (text.rfind("ws://", 0) == 0) {
        rest = text.substr(5);
    } else if (text.rfind("https://", 0) == 0) { // accepts the server's website address
        out->secure = true;
        rest = text.substr(8);
    } else if (text.rfind("http://", 0) == 0) {
        rest = text.substr(7);
    } else {
        out->secure = true;
        rest = text;
    }
    const size_t slash = rest.find('/');
    std::string hostport = rest.substr(0, slash);
    out->path = Widen(slash == std::string::npos ? "/" : rest.substr(slash));
    const size_t colon = hostport.rfind(':');
    out->port = out->secure ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT;
    if (colon != std::string::npos) {
        out->port = static_cast<INTERNET_PORT>(std::atoi(hostport.c_str() + colon + 1));
        hostport.resize(colon);
    }
    out->host = Widen(hostport);
    return !out->host.empty() && out->port != 0;
}

void SetStatus(const std::string& s) {
    {
        std::lock_guard lock(g_mutex);
        if (g_status == s) return;
        g_status = s;
    }
    std::printf("[MP] %s\n", s.c_str());
    std::fflush(stdout);
}

std::string Clean(std::string s, size_t limit) { // no '|' or line breaks in the fields
    for (char& c : s) {
        if (c == '|' || c == '\n' || c == '\r') c = ' ';
    }
    CutUtf8(&s, limit);
    return s;
}

// ------------------------------ P2P: helpers ------------------------------
std::string EpText(const sockaddr_in& a) {
    char ip[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, &a.sin_addr, ip, sizeof(ip));
    return std::string(ip) + ":" + std::to_string(ntohs(a.sin_port));
}

bool ParseEp(const std::string& text, sockaddr_in* out) {
    const size_t colon = text.rfind(':');
    if (colon == std::string::npos) return false;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    const int port = std::atoi(text.c_str() + colon + 1);
    if (port <= 0 || port > 65535 || inet_pton(AF_INET, text.substr(0, colon).c_str(), &a.sin_addr) != 1) return false;
    a.sin_port = htons(static_cast<u_short>(port));
    *out = a;
    return true;
}

bool SameEp(const sockaddr_in& a, const sockaddr_in& b) {
    return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
}

std::string Hex(unsigned long long v) {
    char t[24];
    std::snprintf(t, sizeof(t), "%016llx", v);
    return t;
}

void SendUdp(const sockaddr_in& to, const std::string& data) {
    if (g_udp == INVALID_SOCKET) return;
    sendto(g_udp, data.data(), static_cast<int>(data.size()), 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
}

std::string Packet(char kind, const std::string& tail) {
    return std::string("LMSHMP|") + kind + "|" + std::to_string(g_self.load()) + "|" + Hex(g_token) + "|" + tail;
}

// Addresses for the others to try: the internet one (STUN), the local network ones and the PC's own. g_mutex.
void RebuildCandidates() {
    sockaddr_in bound{};
    int len = sizeof(bound);
    if (g_udp == INVALID_SOCKET || getsockname(g_udp, reinterpret_cast<sockaddr*>(&bound), &len) != 0) return;
    const u_short port = bound.sin_port;
    std::vector<std::string> list;
    if (!g_public_ep.empty()) list.push_back(g_public_ep);
    char host[256] = {};
    if (gethostname(host, sizeof(host)) == 0) {
        addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        if (getaddrinfo(host, nullptr, &hints, &res) == 0) {
            for (addrinfo* r = res; r && list.size() < 6; r = r->ai_next) {
                sockaddr_in a = *reinterpret_cast<sockaddr_in*>(r->ai_addr);
                a.sin_port = port;
                const std::string t = EpText(a);
                if (std::find(list.begin(), list.end(), t) == list.end()) list.push_back(t);
            }
            freeaddrinfo(res);
        }
    }
    sockaddr_in loop{};
    loop.sin_family = AF_INET;
    loop.sin_port = port;
    inet_pton(AF_INET, "127.0.0.1", &loop.sin_addr);
    list.push_back(EpText(loop)); // two games on the same PC (tests)
    std::string text;
    for (const std::string& t : list) text += (text.empty() ? "" : ",") + t;
    if (text != g_candidates) {
        g_candidates = text;
        g_announce_now = true;
    }
}

// Asks both servers at the same time, from the same socket. If both see the same port, the NAT keeps the
// mapping for any destination ("cone"): opening from both sides works. Different ports = symmetric NAT
// (each destination gets a new port): direct connection almost always fails and the game stays on the server.
void SendStun() {
    if (g_stun_servers.empty()) return;
    unsigned char req[20] = {0x00, 0x01, 0x00, 0x00, 0x21, 0x12, 0xA4, 0x42};
    std::memcpy(req + 8, g_stun_tx, 12);
    ++g_stun_tries;
    for (const sockaddr_in& to : g_stun_servers) {
        sendto(g_udp, reinterpret_cast<const char*>(req), sizeof(req), 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
    }
}

// STUN reply: our address as seen from the internet (XOR-MAPPED-ADDRESS, or MAPPED-ADDRESS on old servers).
void HandleStun(const unsigned char* b, int n, const sockaddr_in& from) {
    if (n < 20 || b[0] != 0x01 || b[1] != 0x01 || b[4] != 0x21 || b[5] != 0x12 || b[6] != 0xA4 || b[7] != 0x42) return;
    if (std::memcmp(b + 8, g_stun_tx, 12) != 0) return;
    int pos = 20;
    while (pos + 4 <= n) {
        const int type = (b[pos] << 8) | b[pos + 1], len = (b[pos + 2] << 8) | b[pos + 3];
        const unsigned char* v = b + pos + 4;
        if (pos + 4 + len > n) break;
        if ((type == 0x0020 || type == 0x0001) && len >= 8 && v[1] == 0x01) {
            sockaddr_in a{};
            a.sin_family = AF_INET;
            u_short port = static_cast<u_short>((v[2] << 8) | v[3]);
            unsigned char ip[4] = {v[4], v[5], v[6], v[7]};
            if (type == 0x0020) {
                port ^= 0x2112;
                const unsigned char cookie[4] = {0x21, 0x12, 0xA4, 0x42};
                for (int i = 0; i < 4; ++i) ip[i] ^= cookie[i];
            }
            a.sin_port = htons(port);
            std::memcpy(&a.sin_addr, ip, 4);
            const std::string ep = EpText(a);
            bool changed = false;
            {
                std::lock_guard lock(g_mutex);
                changed = g_public_ep != ep;
                g_public_ep = ep;
                for (size_t i = 0; i < g_stun_servers.size() && i < 2; ++i) {
                    if (SameEp(g_stun_servers[i], from)) g_stun_seen[i] = ep;
                }
                RebuildCandidates();
            }
            if (changed) {
                std::printf("[MP] P2P: endereco na internet descoberto (STUN)\n");
                std::fflush(stdout);
            }
            return;
        }
        pos += 4 + ((len + 3) & ~3);
    }
}

std::vector<std::string> Split(const std::string& s, char sep, size_t max_parts) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (out.size() + 1 < max_parts) {
        const size_t bar = s.find(sep, pos);
        if (bar == std::string::npos) break;
        out.push_back(s.substr(pos, bar - pos));
        pos = bar + 1;
    }
    out.push_back(s.substr(pos));
    return out;
}

void HandleUdp(const char* data, int n, const sockaddr_in& from) {
    if (n >= 20 && static_cast<unsigned char>(data[0]) == 0x01) {
        HandleStun(reinterpret_cast<const unsigned char*>(data), n, from);
        return;
    }
    if (n < 8 || std::memcmp(data, "LMSHMP|", sizeof("LMSHMP|") - 1) != 0 || !g_p2p_on) return;
    const std::vector<std::string> f = Split(std::string(data, n), '|', 6);
    if (f.size() < 5 || f[1].size() != 1) return;
    const char kind = f[1][0];
    const int id = std::atoi(f[2].c_str());
    const unsigned long long token = std::strtoull(f[3].c_str(), nullptr, 16);
    const double now = Now();
    std::string reply, joined_name;
    {
        std::lock_guard lock(g_mutex);
        auto peer = g_peers.find(id);
        auto it = g_links.find(id);
        if (id == g_self || peer == g_peers.end() || it == g_links.end() || it->second.token != token || !token) return;
        Link& l = it->second;
        l.addr = from;
        l.has_addr = true;
        if (kind == 'h') {
            reply = Packet('a', f[4]); // send their time back: they measure the round trip
        } else if (kind == 'a') {
            const int rtt = static_cast<int>((now - std::atof(f[4].c_str())) * 1000.0);
            if (rtt >= 0 && rtt < 5000) l.rtt_ms = l.rtt_ms ? (l.rtt_ms * 3 + rtt) / 4 : rtt;
            l.last_ack = now;
            if (!l.direct) {
                l.direct = true;
                joined_name = peer->second.name;
            }
        } else if (kind == 's' && f.size() >= 6) {
            const unsigned seq = static_cast<unsigned>(std::strtoul(f[4].c_str(), nullptr, 10));
            if (seq > l.last_seq || l.last_seq - seq > 1000000u) { // newer (or the other side restarted its counter)
                l.last_seq = seq;
                l.last_state_rx = now;
                Peer& p = peer->second;
                p.state = f[5];
                p.state_time = now;
                ++p.seq;
            }
        }
    }
    if (!reply.empty()) SendUdp(from, reply);
    if (!joined_name.empty()) {
        std::printf("[MP] conexao direta (P2P) com %s\n", joined_name.c_str());
        std::fflush(stdout);
    }
}

void UdpReceiver() {
    char buffer[2048];
    while (g_udp_run) {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(g_udp, &set);
        timeval tv{0, 100000};
        const int ready = select(0, &set, nullptr, nullptr, &tv);
        if (ready == SOCKET_ERROR) std::this_thread::sleep_for(std::chrono::milliseconds(50)); // do not spin
        if (ready <= 0) continue;
        sockaddr_in from{};
        int from_len = sizeof(from);
        const int n = recvfrom(g_udp, buffer, sizeof(buffer), 0, reinterpret_cast<sockaddr*>(&from), &from_len);
        if (n > 0 && from.sin_family == AF_INET) HandleUdp(buffer, n, from);
    }
}

void P2POpen() {
    static bool wsa = false;
    if (!wsa) {
        WSADATA data;
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return;
        wsa = true;
    }
    if (!g_token) {
        std::random_device rd;
        g_token = (static_cast<unsigned long long>(rd()) << 32) ^ rd() ^ static_cast<unsigned long long>(GetTickCount64());
        if (!g_token) g_token = 1;
    }
    g_udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_udp == INVALID_SOCKET) {
        std::printf("[MP] P2P indisponivel (socket UDP); tudo vai pelo servidor\n");
        return;
    }
    // Without this, a "port closed" (ICMP) from an address that does not answer makes the next recvfrom fail.
    BOOL no_reset = FALSE;
    DWORD ignored = 0;
    WSAIoctl(g_udp, _WSAIOW(IOC_VENDOR, 12), &no_reset, sizeof(no_reset), nullptr, 0, &ignored, nullptr, nullptr);
    sockaddr_in any{};
    any.sin_family = AF_INET;
    any.sin_addr.s_addr = htonl(INADDR_ANY);
    char port_env[16] = {};
    const DWORD port_chars = GetEnvironmentVariableA("LD_MP_P2P_PORT", port_env, static_cast<DWORD>(sizeof(port_env)));
    const int fixed_port = port_chars > 0 && port_chars < sizeof(port_env) ? std::atoi(port_env) : 0;
    any.sin_port = htons(static_cast<u_short>(fixed_port >= 1 && fixed_port <= 65535 ? fixed_port : 0)); // optional: fixed port
    if (bind(g_udp, reinterpret_cast<sockaddr*>(&any), sizeof(any)) != 0) {
        any.sin_port = 0;
        bind(g_udp, reinterpret_cast<sockaddr*>(&any), sizeof(any));
    }
    std::random_device rd;
    for (unsigned char& c : g_stun_tx) c = static_cast<unsigned char>(rd());
    g_stun_servers.clear();
    for (const char* server : {"stun.cloudflare.com", "stun.l.google.com"}) {
        addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        const char* port = std::strcmp(server, "stun.l.google.com") == 0 ? "19302" : "3478";
        if (getaddrinfo(server, port, &hints, &res) == 0) {
            if (res) g_stun_servers.push_back(*reinterpret_cast<sockaddr_in*>(res->ai_addr));
            freeaddrinfo(res);
        }
    }
    {
        std::lock_guard lock(g_mutex);
        g_public_ep.clear();
        RebuildCandidates();
    }
    g_stun_tries = 0;
    g_last_stun = -100;
    g_stun_seen[0].clear();
    g_stun_seen[1].clear();
    g_p2p_open_time = Now();
    g_udp_run = true;
    g_udp_thread = std::thread(UdpReceiver);
}

void P2PClose() {
    g_udp_run = false;
    if (g_udp_thread.joinable()) g_udp_thread.join();
    if (g_udp != INVALID_SOCKET) closesocket(g_udp);
    g_udp = INVALID_SOCKET;
}

// Called by the connection thread every ~33 ms: STUN, announcement, "hello" to open the path and keep it alive.
void P2PTick(double now) {
    if (g_udp == INVALID_SOCKET) return;
    bool have_public = false;
    {
        std::lock_guard lock(g_mutex);
        have_public = !g_public_ep.empty();
    }
    // STUN: at first until it answers (one try per second, 8 at most); then every 25 s (the NAT changes the mapping)
    if ((!have_public && g_stun_tries < 8 && now - g_last_stun > 1.0) || now - g_last_stun > 25.0) {
        g_last_stun = now;
        SendStun();
    }
    if (!g_p2p_on || !g_self) return;
    std::vector<std::pair<sockaddr_in, std::string>> out;
    std::vector<std::string> lost;
    bool any_missing = false;
    {
        std::lock_guard lock(g_mutex);
        for (const auto& [id, p] : g_peers) {
            if (id == g_self) continue;
            auto it = g_links.find(id);
            if (it == g_links.end() || !it->second.direct) any_missing = true;
        }
        char t[32];
        std::snprintf(t, sizeof(t), "%.4f", now);
        for (auto& [id, l] : g_links) {
            if (!l.token) continue;
            if (l.direct && now - l.last_ack > 4.0) { // no reply: the path closed
                l.direct = false;
                auto peer = g_peers.find(id);
                lost.push_back(peer == g_peers.end() ? std::to_string(id) : peer->second.name);
            }
            if (l.direct) {
                if (now - l.last_hello > 1.0) { // keeps the path open and measures the round trip
                    l.last_hello = now;
                    out.push_back({l.addr, Packet('h', t)});
                }
                continue;
            }
            const double every = now - l.announced < 20.0 ? 0.25 : 2.0; // right after the announcement: insist
            if (now - l.last_punch < every) continue;
            l.last_punch = now;
            for (const sockaddr_in& c : l.candidates) out.push_back({c, Packet('h', t)});
            if (l.has_addr && std::none_of(l.candidates.begin(), l.candidates.end(),
                                           [&](const sockaddr_in& c) { return SameEp(c, l.addr); })) {
                out.push_back({l.addr, Packet('h', t)}); // the address they already talked to us from
            }
        }
        // Announcement through the room: when something changed, or every 5 s while a direct path is missing with someone
        const bool announce = g_announce_now.exchange(false) || (any_missing && now - g_last_announce > 5.0);
        if (announce && !g_candidates.empty() && g_commands.size() < 256) {
            g_last_announce = now;
            g_commands.push_back("s|!~p|" + Hex(g_token) + "|" + g_candidates);
        }
    }
    for (const auto& [to, data] : out) SendUdp(to, data);
    for (const std::string& name : lost) {
        std::printf("[MP] conexao direta com %s caiu; usando o servidor\n", name.c_str());
    }
    if (!lost.empty()) std::fflush(stdout);
}

// "~p|code|ip:port,..." arrived through the room (g_mutex held)
void OnAnnouncement(int id, const std::string& body) {
    if (id == g_self) return;
    const std::vector<std::string> f = Split(body, '|', 2);
    if (f.size() < 2) return;
    Link& l = g_links[id];
    const unsigned long long token = std::strtoull(f[0].c_str(), nullptr, 16);
    if (l.token != token) { // another game (reconnected): start from scratch
        l = Link{};
        l.token = token;
    }
    l.candidates.clear();
    for (const std::string& ep : Split(f[1], ',', 8)) {
        sockaddr_in a{};
        if (ParseEp(ep, &a)) l.candidates.push_back(a);
    }
    l.announced = Now();
    l.last_punch = -100;
    // whoever arrived later does not have ours yet: reply (at most once per second)
    if (!l.direct && l.announced - g_last_announce_reply > 1.0) {
        g_last_announce_reply = l.announced;
        g_announce_now = true;
    }
}

// State goes direct to whoever has a path; returns true if someone is still missing (then it goes via the server too).
bool SendStateDirect(const std::string& state) {
    std::vector<sockaddr_in> to;
    bool need_relay = false;
    {
        std::lock_guard lock(g_mutex);
        for (const auto& [id, p] : g_peers) {
            if (id == g_self) continue;
            auto it = g_links.find(id);
            if (g_p2p_on && it != g_links.end() && it->second.direct) {
                to.push_back(it->second.addr);
            } else {
                need_relay = true;
            }
        }
    }
    if (!to.empty()) {
        const std::string packet = Packet('s', std::to_string(++g_udp_seq) + "|" + state);
        for (const sockaddr_in& a : to) SendUdp(a, packet);
    }
    return need_relay || to.empty();
}

void Handle(const std::string& msg) {
    const size_t a = msg.find('|');
    const std::string kind = msg.substr(0, a);
    const std::string rest = a == std::string::npos ? std::string() : msg.substr(a + 1);
    if (kind == "w") {
        g_self = std::atoi(rest.c_str());
        SetStatus("conectado na sala " + g_room + " (id " + std::to_string(g_self.load()) + ")");
        g_announce_now = true;
        return;
    }
    if (kind == "t") { // our ping came back: round trip to the server
        const double sent = std::atof(rest.c_str());
        const int rtt = static_cast<int>((Now() - sent) * 1000.0);
        if (rtt >= 0 && rtt < 5000) {
            const int old = g_rtt_ms.load();
            g_rtt_ms = old ? (old * 3 + rtt) / 4 : rtt;
        }
        return;
    }
    if (kind == "o") {
        const int owner = std::atoi(rest.c_str());
        if (owner != g_owner.exchange(owner)) g_fetch_wait_s = 3; // new owner: they upload within seconds
        return;
    }
    if (kind == "h") { // the room owner's save changed on the server (servers that know it; old ones never send it)
        g_save_notice = true;
        return;
    }
    if (kind == "L") {
        g_locked = rest == "1";
        return;
    }
    if (kind == "e") { // e|code|text (the server closes the connection right after)
        const size_t bar = rest.find('|');
        const std::string code = rest.substr(0, bar);
        SetStatus("servidor recusou: " + (bar == std::string::npos ? rest : rest.substr(bar + 1)));
        g_end_session = true;
        if (code == "senha" || code == "trancada" || code == "expulso" || code == "versao" || code == "cheia") {
            std::lock_guard lock(g_mutex);
            g_refused = code;
        }
        return;
    }
    const size_t b = rest.find('|');
    const int id = std::atoi(rest.c_str());
    const std::string tail = b == std::string::npos ? std::string() : rest.substr(b + 1);
    std::lock_guard lock(g_mutex);
    if (kind == "p") {
        Peer& p = g_peers[id];
        p.id = id;
        p.name = tail;
        std::printf("[MP] %s entrou na sala\n", tail.c_str());
        g_announce_now = true; // the newcomer needs our addresses
        g_left.erase(id);
    } else if (kind == "l") {
        auto it = g_peers.find(id);
        if (it != g_peers.end()) {
            std::printf("[MP] %s saiu da sala\n", it->second.name.c_str());
            g_left[id] = {it->second.name, Now()};
            g_peers.erase(it);
        }
        g_links.erase(id);
        g_pings.erase(id);
    } else if (kind == "s" && tail.rfind("!~p|", 0) == 0) { // addresses for the direct connection
        OnAnnouncement(id, tail.substr(4));
    } else if (kind == "s" && tail.rfind("!~c|", 0) == 0) { // room chat
        auto peer = g_peers.find(id);
        const std::string text = CleanChat(tail.substr(4));
        if (!text.empty() && id != g_self) {
            const std::string name = peer == g_peers.end() ? "?" : peer->second.name;
            AddChat(id, name, text, false);
            std::printf("[MP] chat %s: %s\n", name.c_str(), text.c_str());
        }
    } else if (kind == "s" && tail.rfind("!~q|", 0) == 0) { // someone tests the ping with me (through the server)
        const std::vector<std::string> f = Split(tail.substr(4), '|', 3);
        if (f.size() == 3 && std::atoi(f[0].c_str()) == g_self && g_commands.size() < 256) {
            g_commands.push_back("s|!~r|" + std::to_string(id) + "|" + f[1] + "|" + f[2]);
        }
    } else if (kind == "s" && tail.rfind("!~r|", 0) == 0) { // reply to our ping test
        const std::vector<std::string> f = Split(tail.substr(4), '|', 3);
        auto it = g_pings.find(id);
        if (f.size() == 3 && std::atoi(f[0].c_str()) == g_self && it != g_pings.end() && it->second.pending) {
            const int ms = static_cast<int>((Now() - std::atof(f[2].c_str())) * 1000.0);
            if (ms >= 0 && ms < 10000) it->second.server_ms = ms;
            it->second.pending = false;
        }
    } else if (kind == "s" && !tail.empty() && tail[0] == '!') { // s|id|!payload: game event (broke an object...)
        if (g_events_in.size() < 512) g_events_in.emplace_back(id, tail.substr(1));
    } else if (kind == "s") {
        auto link = g_links.find(id);
        if (link != g_links.end() && Now() - link->second.last_state_rx < 1.5) return; // already arrives direct (newer)
        Peer& p = g_peers[id];
        p.id = id;
        p.state = tail;
        p.state_time = Now();
        ++p.seq;
    }
}

bool SendText(HINTERNET ws, const std::string& text) {
    return WinHttpWebSocketSend(ws, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE, const_cast<char*>(text.data()),
                                static_cast<DWORD>(text.size())) == NO_ERROR;
}

void Receiver(HINTERNET ws, std::atomic<bool>* alive) {
    std::string message;
    char buffer[4096];
    while (!g_stop) {
        DWORD read = 0;
        WINHTTP_WEB_SOCKET_BUFFER_TYPE type{};
        if (WinHttpWebSocketReceive(ws, buffer, sizeof(buffer), &read, &type) != NO_ERROR) break;
        if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) break;
        g_last_rx_ms = static_cast<long long>(Now() * 1000.0);
        message.append(buffer, read);
        if (type == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE || type == WINHTTP_WEB_SOCKET_BINARY_FRAGMENT_BUFFER_TYPE) {
            if (message.size() > (1u << 20)) message.clear();
            continue;
        }
        Handle(message);
        message.clear();
    }
    *alive = false;
}

// One connection: open, join the room, send the state ~20 Hz until it drops.
void Session(HINTERNET session) {
    HINTERNET connect = WinHttpConnect(session, g_url.host.c_str(), g_url.port, 0);
    if (!connect) {
        SetStatus("sem conexao com o servidor");
        return;
    }
    HINTERNET request = WinHttpOpenRequest(connect, L"GET", g_url.path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES, g_url.secure ? WINHTTP_FLAG_SECURE : 0);
    {
        std::lock_guard lock(g_connect_mutex);
        if (g_stop || !request) {
            if (request) WinHttpCloseHandle(request);
            WinHttpCloseHandle(connect);
            return;
        }
        g_connecting = request; // Stop closes it: a connection still waiting for the server gives up at once
    }
    HINTERNET ws = nullptr;
    if (WinHttpSetOption(request, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0) &&
        WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) &&
        WinHttpReceiveResponse(request, nullptr)) {
        DWORD status = 0, size = sizeof(status);
        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                            &status, &size, WINHTTP_NO_HEADER_INDEX);
        if (status == 101) {
            ws = WinHttpWebSocketCompleteUpgrade(request, 0);
        } else {
            SetStatus("o servidor respondeu " + std::to_string(status) + " (esperava 101)");
        }
    } else if (!g_stop) {
        SetStatus("sem conexao com o servidor (erro " + std::to_string(GetLastError()) + ")");
    }
    bool closed_by_stop = false;
    {
        std::lock_guard lock(g_connect_mutex);
        closed_by_stop = g_connecting == nullptr;
        g_connecting = nullptr;
    }
    if (!closed_by_stop) WinHttpCloseHandle(request);
    if (!ws || closed_by_stop) {
        if (ws) WinHttpCloseHandle(ws);
        WinHttpCloseHandle(connect);
        return;
    }
    SetStatus("entrando na sala " + g_room + "...");
    g_end_session = false;
    g_in_session = true;
    // The last field (h = created the room, j = joining) lets the server hand the room to the real host when a guest
    // got there first; servers that do not know it ignore it.
    g_last_rx_ms = static_cast<long long>(Now() * 1000.0);
    SendText(ws, "j|" + g_room + "|" + g_name + "|" + std::to_string(kProtocol) + "|" + g_password + "|" +
                     (g_is_host ? "h" : "j"));
    std::atomic<bool> alive{true};
    std::thread receiver(Receiver, ws, &alive);
    auto last_keepalive = std::chrono::steady_clock::now();
    auto last_ping = last_keepalive - std::chrono::seconds(2);
    auto last_state = last_keepalive;
    auto last_save_check = last_keepalive - std::chrono::seconds(10);
    auto last_fetch = last_keepalive - std::chrono::seconds(60);
    std::string uploaded_save; // which save (path + time + size) the server has from us
    std::wstring saved_games;
    bool save_missing_logged = false, guest_owner_logged = false;
    g_fetch_wait_s = 3;
    while (!g_stop && alive && !g_end_session) {
        P2PTick(Now());
        // Watchdog: the server answers our ping every second. 12 s of silence = the connection is dead even if
        // Windows has not noticed (Render's proxy does not always close it): drop it and reconnect.
        if (Now() * 1000.0 - static_cast<double>(g_last_rx_ms.load()) > 12000.0) {
            NetLog("Servidor sem responder há 12 s; reconectando.");
            break;
        }
        std::string state;
        std::vector<std::string> commands;
        const auto now = std::chrono::steady_clock::now();
        {
            std::lock_guard lock(g_mutex);
            commands.swap(g_commands);
            // up to 4 in the room: 30 per second; up to 8: 20; more: 12 (with 16, each one receives 15 x 12 = 180 per second)
            const size_t others = g_peers.size();
            const auto interval = std::chrono::milliseconds(others <= 3 ? 30 : others <= 7 ? 48 : 80);
            if (g_local_dirty && now - last_state >= interval) {
                state = g_local_state;
                g_local_dirty = false;
                last_state = now;
            }
        }
        if (now - last_ping > std::chrono::seconds(1)) { // measures latency (the server echoes the "t")
            char ping[48];
            std::snprintf(ping, sizeof(ping), "t|%.4f", Now());
            if (!SendText(ws, ping)) break;
            last_ping = now;
        }
        bool sent = true;
        for (const std::string& c : commands) sent = sent && SendText(ws, c);
        if (!sent) break;
        // Host's save: while we own the room the server keeps our newest save; whoever joins gets it (the launcher
        // before the game starts, and this loop in the background) and plays on it as Slot 1. Sent again when it changes.
        if (now - last_save_check > std::chrono::seconds(3)) {
            last_save_check = now;
            const int self = g_self, owner = g_owner;
            if (self && owner == self) {
                std::string path, data, key;
                if (runtime::steam_save::GetVirtualSave(&path, &data)) {
                    // We were playing on the previous host's save: keep the room on that save.
                    key = "virtual|" + std::to_string(data.size()) + "|" + std::to_string(std::hash<std::string>{}(data));
                } else if (!g_is_host) {
                    // Got into the room before its host (Role=join): our own save is not the room's world. Nothing is
                    // uploaded; when the host connects the server hands them the room and they upload theirs.
                    if (!guest_owner_logged) {
                        guest_owner_logged = true;
                        NetLog("Você chegou antes do host e ficou como dono da sala, mas entrou como convidado (Role=join): "
                               "seu save não é enviado. Quando o host entrar, o save dele chega para todos.");
                    }
                } else {
                    if (saved_games.empty()) saved_games = savefiles::SavedGamesDir();
                    savefiles::SaveFile newest;
                    if (!saved_games.empty() && savefiles::Newest(saved_games, &newest)) {
                        char stamp[96];
                        std::snprintf(stamp, sizeof stamp, "|%08lX%08lX|%llu", newest.time.dwHighDateTime,
                                      newest.time.dwLowDateTime, newest.size);
                        for (wchar_t c : newest.relative) path += c == L'\\' ? '/' : static_cast<char>(c);
                        key = path + stamp;
                        if (key != uploaded_save && !savefiles::ReadAll(saved_games + L"\\" + newest.relative, &data)) key.clear();
                    } else if (!save_missing_logged) {
                        save_missing_logged = true;
                        NetLog("Save do host: nenhum save encontrado na pasta da Steam (" + savefiles::NarrowUtf8(saved_games) +
                               "); quem entrar joga no próprio save.");
                    }
                }
                if (!key.empty() && key != uploaded_save && !data.empty()) {
                    const std::string base64 = savefiles::Base64Encode(data);
                    constexpr std::size_t kPiece = 48000;
                    const std::size_t count = (base64.size() + kPiece - 1) / kPiece;
                    for (std::size_t i = 0; i < count && sent; ++i)
                        sent = SendText(ws, "S|" + std::to_string(i) + "|" + std::to_string(count) + "|" + path + "|" +
                                                base64.substr(i * kPiece, kPiece));
                    if (!sent) break;
                    uploaded_save = key;
                    NetLog("Save do host enviado para a sala " + g_room + ": " + path + " (" +
                           std::to_string(data.size() / 1024) + " KB). Quem entrar joga nele.");
                }
            } else {
                uploaded_save.clear();
                guest_owner_logged = false;
                // Joiners fetch the owner's save: at once when the server says it changed and the game has not opened
                // the one we have yet; otherwise while we have none for this room, backing off 3 -> 30 s (the
                // server limits requests per address).
                const bool have = runtime::steam_save::ActiveHostSaveRoom() == UpperRoom(g_room);
                const bool notice = g_save_notice.load() && !runtime::steam_save::VirtualSaveReadSinceSet();
                const bool due = now - last_fetch >= std::chrono::seconds(g_fetch_wait_s.load());
                if (self && owner && g_use_host_save && !g_is_host && !g_fetch_busy && ((!have && due) || notice)) {
                    g_save_notice = false;
                    last_fetch = now;
                    g_fetch_wait_s = std::min(g_fetch_wait_s.load() * 2, 30);
                    StartHostSaveFetch();
                } else if (g_save_notice && have && !notice) {
                    g_save_notice = false; // the game already opened the host's save: the new copy waits for the next session
                }
            }
        }
        // direct to whoever has a P2P path; through the server only if someone is still missing
        if (!state.empty() && SendStateDirect(state)) {
            if (!SendText(ws, "s|" + state)) break;
            last_keepalive = now;
        } else if (now - last_keepalive > std::chrono::seconds(5)) {
            if (!SendText(ws, "k")) break; // outside the game (menus) or all direct: only keep the connection alive
            last_keepalive = now;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(33)); // ~30 states per second
    }
    SendText(ws, "q"); // leaving: the server removes us from the room at once (the connection close does not get through the proxy)
    g_in_session = false;
    WinHttpWebSocketClose(ws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
    WinHttpCloseHandle(ws); // unblocks Receive
    receiver.join();
    WinHttpCloseHandle(connect);
    g_self = 0;
    g_owner = 0;
    {
        std::lock_guard lock(g_mutex);
        g_peers.clear();
        g_links.clear();
        g_commands.clear();
    }
    bool refused = false;
    {
        std::lock_guard lock(g_mutex);
        refused = !g_refused.empty();
    }
    if (!g_stop && !refused) SetStatus("conexao caiu; tentando de novo"); // refused: keep the reason, there is no retry
}

std::string UpperRoom(const std::string& room) {
    std::string out = room;
    for (char& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return out;
}

// Downloads the room owner's save on its own thread and hands it to the Steam hook (Slot 1 = host's save).
void StartHostSaveFetch() {
    if (g_fetch_busy.exchange(true)) return;
    const std::wstring server = savefiles::WideUtf8(g_server_url);
    const std::string room = UpperRoom(g_room);
    const std::wstring password = savefiles::WideUtf8(g_password);
    const std::wstring saves_dir = g_saves_dir;
    const unsigned gen = g_session_gen.load();
    if (g_fetch_thread.joinable()) g_fetch_thread.join(); // the previous download already ended (g_fetch_busy was false)
    g_fetch_thread = std::thread([server, room, password, saves_dir, gen] {
        std::string rel, data, err;
        const int code = savefiles::FetchHostSaveHttp(server, savefiles::WideUtf8(room), password, &rel, &data, &err, 30000);
        const bool same_room = g_session_gen.load() == gen && !g_stop;
        if (code == 200 && !data.empty() && same_room) {
            std::string current_rel, current;
            if (runtime::steam_save::ActiveHostSaveRoom() == room && runtime::steam_save::GetVirtualSave(&current_rel, &current) &&
                current == data) {
                g_fetch_last_code = code; // same save we already have
                g_fetch_busy = false;
                return;
            }
            runtime::steam_save::SetVirtualHostSave(room, rel, data, /*announce*/ true);
            if (!saves_dir.empty()) savefiles::WritePendingHostSave(saves_dir, room, rel, data);
            LocalNotice("Save do Host recebido! Volte ao Menu Principal -> Continuar Jogo (Slot 1) para entrar no mundo do Host");
        } else if (code != g_fetch_last_code.load()) {
            NetLog("Save do host ainda não disponível na sala " + room + " (resposta " + std::to_string(code) +
                   "); tentando de novo (até a cada 30 s, ou na hora em que o host enviar).");
        }
        g_fetch_last_code = code;
        g_fetch_busy = false;
    });
}

bool IsPrivateEndpoint() {
    std::wstring host = g_url.host;
    std::transform(host.begin(), host.end(), host.begin(), [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
    if (host == L"localhost" || host == L"::1" || host == L"[::1]") return true;
    IN_ADDR address{};
    if (InetPtonW(AF_INET, host.c_str(), &address) != 1) return false;
    const unsigned long ip = ntohl(address.S_un.S_addr);
    return (ip >> 24) == 10 || (ip >> 24) == 127 || (ip >> 16) == 0xA9FE ||
           (ip >> 20) == 0xAC1 || (ip >> 16) == 0xC0A8;
}

void Run() {
    const DWORD access_type = IsPrivateEndpoint() ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY;
    HINTERNET session = WinHttpOpen(L"LegoMarvelSuperHeroesPC-MP/1", access_type, WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        const DWORD fallback = access_type == WINHTTP_ACCESS_TYPE_NO_PROXY ? WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
                                                                           : WINHTTP_ACCESS_TYPE_DEFAULT_PROXY;
        session = WinHttpOpen(L"LegoMarvelSuperHeroesPC-MP/1", fallback, WINHTTP_NO_PROXY_NAME,
                              WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (!session) {
        SetStatus("WinHTTP indisponivel");
        g_started = false;
        return;
    }
    P2POpen();
    // the free server may be "asleep": the first connection takes up to ~1 minute
    WinHttpSetTimeouts(session, 15000, 60000, 15000, 0);
    int wait_ms = 2000;
    while (!g_stop) {
        SetStatus("conectando em " + Narrow(g_url.host) + "...");
        const auto started = std::chrono::steady_clock::now();
        Session(session);
        {
            std::lock_guard lock(g_mutex);
            if (!g_refused.empty()) break; // wrong password, kicked...: retrying does not help
        }
        if (std::chrono::steady_clock::now() - started > std::chrono::seconds(30)) wait_ms = 2000;
        for (int waited = 0; waited < wait_ms && !g_stop; waited += 100) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        wait_ms = std::min(wait_ms * 2, 30000);
    }
    P2PClose();
    WinHttpCloseHandle(session);
    g_in_session = false;
    g_started = false;
}

} // namespace

double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now() - g_epoch).count(); }

bool Start(const std::string& url, const std::string& room, const std::string& name, const std::string& password) {
    Stop();
    if (g_run_thread.joinable()) g_run_thread.join(); // the previous room's thread ends within ~1 s after Stop
    if (!ParseUrl(url, &g_url) || room.empty()) {
        return false;
    }
    g_server_url = url;
    ++g_session_gen;
    {
        std::lock_guard lock(g_mutex); // the F1 menu (render thread) reads these every frame
        g_room = Clean(room, 32);
        g_name = Clean(name.empty() ? std::string("Jogador") : name, 24);
        g_password = Clean(password, 64);
    }
    g_stop = false;
    g_started = true;
    g_self = 0;
    g_owner = 0;
    g_rtt_ms = 0;
    {
        std::lock_guard lock(g_mutex);
        g_refused.clear();
        g_peers.clear();
        g_links.clear();
        g_commands.clear();
        g_left.clear();
        g_pings.clear();
    }
    g_run_thread = std::thread(Run);
    static bool atexit_set = false;
    if (!atexit_set) {
        std::atexit([] {
            Stop(); // closing the game: tell the server (otherwise the others only see us leave 12 s later)
            // When the process exits Windows has already killed the threads: the global std::thread, still "joinable", would
            // abort the game in its destructor. Detach it first.
            if (g_udp_thread.joinable()) g_udp_thread.detach();
            if (g_run_thread.joinable()) g_run_thread.detach();
            if (g_fetch_thread.joinable()) g_fetch_thread.detach();
        });
        atexit_set = true;
    }
    return true;
}

void Stop() {
    g_stop = true;
    {
        std::lock_guard lock(g_connect_mutex);
        if (g_connecting) WinHttpCloseHandle(g_connecting);
        g_connecting = nullptr;
    }
    for (int i = 0; i < 25 && (g_in_session || g_started); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20)); // the "q"
}

void SetLocalState(const std::string& state) {
    std::lock_guard lock(g_mutex);
    g_local_state = state;
    g_local_dirty = true;
}

std::vector<Peer> Peers() {
    std::lock_guard lock(g_mutex);
    std::vector<Peer> out;
    for (const auto& [id, p] : g_peers) {
        out.push_back(p);
        auto it = g_links.find(id);
        if (g_p2p_on && it != g_links.end() && it->second.direct) {
            out.back().direct = true;
            out.back().direct_rtt_ms = it->second.rtt_ms;
        }
    }
    return out;
}

int SelfId() { return g_self; }

int RttMs() { return g_rtt_ms; }

std::string StatusText() {
    std::lock_guard lock(g_mutex);
    int direct = 0, others = 0;
    for (const auto& [id, p] : g_peers) {
        if (id == g_self) continue;
        ++others;
        auto it = g_links.find(id);
        direct += g_p2p_on && it != g_links.end() && it->second.direct;
    }
    if (!others) return g_status;
    return g_status + (g_p2p_on ? " | P2P " + std::to_string(direct) + "/" + std::to_string(others) : " | P2P desligado");
}

std::string RoomCode() {
    std::lock_guard lock(g_mutex);
    return g_room;
}
std::string RoomPassword() {
    std::lock_guard lock(g_mutex);
    return g_password;
}
std::string SelfName() {
    std::lock_guard lock(g_mutex);
    return g_name;
}
int OwnerId() { return g_owner; }
bool RoomLocked() { return g_locked; }

void SetRoomLocked(bool locked) {
    g_locked = locked;
    std::lock_guard lock(g_mutex);
    g_commands.push_back(locked ? "L|1" : "L|0");
}

void SendEvent(const std::string& payload) {
    std::lock_guard lock(g_mutex);
    if (g_commands.size() < 256 && payload.size() < 560) g_commands.push_back("s|!" + payload);
}

std::vector<std::pair<int, std::string>> TakeEvents() {
    std::lock_guard lock(g_mutex);
    std::vector<std::pair<int, std::string>> out;
    out.swap(g_events_in);
    return out;
}

void Kick(int id) {
    std::lock_guard lock(g_mutex);
    g_commands.push_back("x|" + std::to_string(id));
}

std::string RefusedCode() {
    std::lock_guard lock(g_mutex);
    return g_refused;
}

void SetP2P(bool on) {
    g_p2p_on = on;
    if (!on) {
        std::lock_guard lock(g_mutex);
        for (auto& [id, l] : g_links) {
            l.direct = false;
            l.last_state_rx = -100;
        }
    } else {
        g_announce_now = true;
    }
}

bool P2PEnabled() { return g_p2p_on; }

NetInfo GetNetInfo() {
    std::lock_guard lock(g_mutex);
    NetInfo info;
    info.p2p_on = g_p2p_on;
    info.connected = g_self != 0;
    info.server_rtt_ms = g_rtt_ms;
    if (g_udp == INVALID_SOCKET) {
        info.nat = Nat::kUnavailable;
        return info;
    }
    sockaddr_in bound{};
    int len = sizeof(bound);
    if (getsockname(g_udp, reinterpret_cast<sockaddr*>(&bound), &len) == 0) info.udp_port = ntohs(bound.sin_port);
    const bool a = !g_stun_seen[0].empty(), b = !g_stun_seen[1].empty();
    const double waited = Now() - g_p2p_open_time;
    if (a && b) {
        info.nat = g_stun_seen[0] == g_stun_seen[1] ? Nat::kOpen : Nat::kSymmetric;
    } else if (a || b) {
        info.nat = waited > 10.0 ? Nat::kOpen : Nat::kTesting; // only one server answered: the mapping exists
    } else {
        info.nat = waited > 10.0 ? Nat::kBlocked : Nat::kTesting;
    }
    for (const auto& [id, p] : g_peers) {
        if (id == g_self) continue;
        ++info.peers;
        auto it = g_links.find(id);
        info.direct += g_p2p_on && it != g_links.end() && it->second.direct;
    }
    return info;
}

void SendChat(const std::string& text) {
    const std::string clean = CleanChat(text);
    if (clean.empty()) return;
    std::lock_guard lock(g_mutex);
    if (g_commands.size() < 256) g_commands.push_back("s|!~c|" + clean);
    AddChat(g_self, g_name, clean, true);
}

void SetHostSaveOptions(bool use_host_save, const std::wstring& saves_dir, void (*log)(const std::string&), bool is_host) {
    g_use_host_save = use_host_save;
    g_is_host = is_host;
    g_saves_dir = saves_dir;
    g_log_fn = log;
}

void LocalNotice(const std::string& text) {
    std::lock_guard lock(g_mutex);
    AddChat(0, "ROOM", CleanChat(text, 240), false);
}

std::vector<ChatLine> Chat() {
    std::lock_guard lock(g_mutex);
    return {g_chat.begin(), g_chat.end()};
}

unsigned ChatSeq() { return g_chat_seq; }

void PingPeer(int id) {
    std::lock_guard lock(g_mutex);
    PingResult& r = g_pings[id];
    r = PingResult{};
    r.started = Now();
    r.pending = true;
    char cmd[80];
    std::snprintf(cmd, sizeof(cmd), "s|!~q|%d|%u|%.4f", id, ++g_ping_seq, Now());
    if (g_commands.size() < 256) g_commands.push_back(cmd);
}

PingResult LastPing(int id) {
    std::lock_guard lock(g_mutex);
    auto it = g_pings.find(id);
    if (it == g_pings.end()) return {};
    PingResult r = it->second;
    r.valid = true;
    auto link = g_links.find(id);
    if (g_p2p_on && link != g_links.end() && link->second.direct) r.direct_ms = link->second.rtt_ms;
    if (r.pending && Now() - r.started > 4.0) r.pending = false; // no reply (old version or dropped)
    return r;
}

std::vector<std::pair<std::string, double>> LeftPlayers() {
    std::lock_guard lock(g_mutex);
    std::vector<std::pair<std::string, double>> out;
    for (const auto& [id, v] : g_left) out.push_back(v);
    return out;
}

double LatencySeconds(int peer, int their_server_rtt_ms) {
    {
        std::lock_guard lock(g_mutex);
        auto it = g_links.find(peer);
        if (g_p2p_on && it != g_links.end() && it->second.direct && it->second.rtt_ms > 0 &&
            Now() - it->second.last_state_rx < 1.5) {
            return it->second.rtt_ms * 0.5e-3; // direct: half of our round trip with them
        }
    }
    return (g_rtt_ms.load() + their_server_rtt_ms) * 0.5e-3; // through the server: our half + theirs
}

} // namespace runtime::mp_net


