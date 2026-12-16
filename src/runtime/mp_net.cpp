#include "runtime/mp_net.h"

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>

#include "runtime/save_files.h"
#include "runtime/steam_save_hook.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <deque>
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
std::string g_raw_url;
std::atomic<bool> g_in_session{false};
std::atomic<bool> g_end_session{false};
std::atomic<bool> g_stop{false};
std::atomic<bool> g_exiting{false};
std::thread g_net_thread;
std::mutex g_lifecycle_mutex;

// Active WinHTTP handles so Stop() can immediately unblock a 60s cold-start connect or WebSocket receive.
std::mutex g_handle_mutex;
HINTERNET g_active_request = nullptr;
HINTERNET g_active_ws = nullptr;

// Host-save sync configuration
std::atomic<bool> g_use_host_save{true};
std::atomic<bool> g_join_role{false};
std::atomic<bool> g_host_save_ready_signal{false};
std::wstring g_saves_dir;

Url g_url;
std::string g_room, g_name;
const auto g_epoch = std::chrono::steady_clock::now();

// ---- Direct connection (P2P) ----
struct Link {
    unsigned long long token = 0;
    std::vector<sockaddr_in> candidates;
    sockaddr_in addr{};
    bool has_addr = false;
    bool direct = false;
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
std::string g_stun_seen[2];               // g_mutex
double g_p2p_open_time = 0;
std::deque<ChatLine> g_chat;              // g_mutex
unsigned g_chat_seq = 0;
std::map<int, PingResult> g_pings;        // g_mutex
std::map<int, std::pair<std::string, double>> g_left; // g_mutex
unsigned g_ping_seq = 0;

std::string UpperAscii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

std::string CleanChat(std::string t) {
    std::string out;
    for (char c : t) {
        if (static_cast<unsigned char>(c) >= 32 && c != 127) out += c;
    }
    if (out.size() > 100) out.resize(100);
    return out;
}

void AddChat(int from, const std::string& name, const std::string& text, bool self) { // g_mutex
    g_chat.push_back({from, name, text, Now(), self});
    while (g_chat.size() > 60) g_chat.pop_front();
    ++g_chat_seq;
}

std::wstring Widen(const std::string& s) { return savefiles::WideUtf8(s); }
std::string Narrow(const std::wstring& value) { return savefiles::NarrowUtf8(value); }

bool ParseUrl(const std::string& text, Url* out) {
    *out = Url{};
    std::string rest;
    if (text.rfind("wss://", 0) == 0) {
        out->secure = true;
        rest = text.substr(6);
    } else if (text.rfind("ws://", 0) == 0) {
        rest = text.substr(5);
    } else if (text.rfind("https://", 0) == 0) {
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

std::string Clean(std::string s, size_t limit) {
    for (char& c : s) {
        if (c == '|' || c == '\n' || c == '\r') c = ' ';
    }
    if (s.size() > limit) s.resize(limit);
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
    SOCKET s = g_udp;
    if (s == INVALID_SOCKET) return;
    sendto(s, data.data(), static_cast<int>(data.size()), 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
}

std::string Packet(char kind, const std::string& tail) {
    return std::string("LMSHMP|") + kind + "|" + std::to_string(g_self.load()) + "|" + Hex(g_token) + "|" + tail;
}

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
    list.push_back(EpText(loop));
    std::string text;
    for (const std::string& t : list) text += (text.empty() ? "" : ",") + t;
    if (text != g_candidates) {
        g_candidates = text;
        g_announce_now = true;
    }
}

void SendStun() {
    if (g_stun_servers.empty() || g_udp == INVALID_SOCKET) return;
    unsigned char req[20] = {0x00, 0x01, 0x00, 0x00, 0x21, 0x12, 0xA4, 0x42};
    std::memcpy(req + 8, g_stun_tx, 12);
    ++g_stun_tries;
    for (const sockaddr_in& to : g_stun_servers) {
        sendto(g_udp, reinterpret_cast<const char*>(req), sizeof(req), 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
    }
}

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
            {
                std::lock_guard lock(g_mutex);
                g_public_ep = ep;
                for (size_t i = 0; i < g_stun_servers.size() && i < 2; ++i) {
                    if (SameEp(g_stun_servers[i], from)) g_stun_seen[i] = ep;
                }
                RebuildCandidates();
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
    std::string reply;
    {
        std::lock_guard lock(g_mutex);
        auto peer = g_peers.find(id);
        auto it = g_links.find(id);
        if (id == g_self || peer == g_peers.end() || it == g_links.end() || it->second.token != token || !token) return;
        Link& l = it->second;
        l.addr = from;
        l.has_addr = true;
        if (kind == 'h') {
            reply = Packet('a', f[4]);
        } else if (kind == 'a') {
            const int rtt = static_cast<int>((now - std::atof(f[4].c_str())) * 1000.0);
            if (rtt >= 0 && rtt < 5000) l.rtt_ms = l.rtt_ms ? (l.rtt_ms * 3 + rtt) / 4 : rtt;
            l.last_ack = now;
            l.direct = true;
        } else if (kind == 's' && f.size() >= 6) {
            const unsigned seq = static_cast<unsigned>(std::strtoul(f[4].c_str(), nullptr, 10));
            if (seq > l.last_seq || l.last_seq - seq > 1000000u) {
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
}

void UdpReceiver() {
    char buffer[2048];
    while (g_udp_run && !g_exiting) {
        SOCKET s = g_udp;
        if (s == INVALID_SOCKET) break;
        fd_set set;
        FD_ZERO(&set);
        FD_SET(s, &set);
        timeval tv{0, 100000};
        if (select(0, &set, nullptr, nullptr, &tv) <= 0) continue;
        sockaddr_in from{};
        int from_len = sizeof(from);
        const int n = recvfrom(s, buffer, sizeof(buffer), 0, reinterpret_cast<sockaddr*>(&from), &from_len);
        if (n > 0 && from.sin_family == AF_INET) HandleUdp(buffer, n, from);
    }
}

void P2PClose() {
    g_udp_run = false;
    if (g_udp != INVALID_SOCKET) {
        closesocket(g_udp);
        g_udp = INVALID_SOCKET;
    }
    if (g_udp_thread.joinable()) {
        if (g_exiting || g_udp_thread.get_id() == std::this_thread::get_id()) g_udp_thread.detach();
        else g_udp_thread.join();
    }
}

void P2POpen() {
    P2PClose(); // Never assign to a joinable g_udp_thread (would call std::terminate).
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
    if (g_udp == INVALID_SOCKET) return;
    BOOL no_reset = FALSE;
    DWORD ignored = 0;
    WSAIoctl(g_udp, _WSAIOW(IOC_VENDOR, 12), &no_reset, sizeof(no_reset), nullptr, 0, &ignored, nullptr, nullptr);
    sockaddr_in any{};
    any.sin_family = AF_INET;
    any.sin_addr.s_addr = htonl(INADDR_ANY);
    char port_env[16] = {};
    const DWORD port_chars = GetEnvironmentVariableA("LD_MP_P2P_PORT", port_env, static_cast<DWORD>(sizeof(port_env)));
    const int fixed_port = port_chars > 0 && port_chars < sizeof(port_env) ? std::atoi(port_env) : 0;
    any.sin_port = htons(static_cast<u_short>(fixed_port >= 1 && fixed_port <= 65535 ? fixed_port : 0));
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
        g_stun_seen[0].clear();
        g_stun_seen[1].clear();
        RebuildCandidates();
    }
    g_stun_tries = 0;
    g_last_stun = -100;
    g_p2p_open_time = Now();
    g_udp_run = true;
    g_udp_thread = std::thread(UdpReceiver);
}

void P2PTick(double now) {
    if (g_udp == INVALID_SOCKET) return;
    bool have_public = false;
    {
        std::lock_guard lock(g_mutex);
        have_public = !g_public_ep.empty();
    }
    if ((!have_public && g_stun_tries < 8 && now - g_last_stun > 1.0) || now - g_last_stun > 25.0) {
        g_last_stun = now;
        SendStun();
    }
    if (!g_p2p_on || !g_self) return;
    std::vector<std::pair<sockaddr_in, std::string>> out;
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
            if (l.direct && now - l.last_ack > 4.0) l.direct = false;
            if (l.direct) {
                if (now - l.last_hello > 1.0) {
                    l.last_hello = now;
                    out.push_back({l.addr, Packet('h', t)});
                }
                continue;
            }
            const double every = now - l.announced < 20.0 ? 0.25 : 2.0;
            if (now - l.last_punch < every) continue;
            l.last_punch = now;
            for (const sockaddr_in& c : l.candidates) out.push_back({c, Packet('h', t)});
            if (l.has_addr && std::none_of(l.candidates.begin(), l.candidates.end(),
                                           [&](const sockaddr_in& c) { return SameEp(c, l.addr); })) {
                out.push_back({l.addr, Packet('h', t)});
            }
        }
        const bool announce = g_announce_now.exchange(false) || (any_missing && now - g_last_announce > 5.0);
        if (announce && !g_candidates.empty() && g_commands.size() < 256) {
            g_last_announce = now;
            g_commands.push_back("s|!~p|" + Hex(g_token) + "|" + g_candidates);
        }
    }
    for (const auto& [to, data] : out) SendUdp(to, data);
}

void OnAnnouncement(int id, const std::string& body) {
    if (id == g_self) return;
    const std::vector<std::string> f = Split(body, '|', 2);
    if (f.size() < 2) return;
    Link& l = g_links[id];
    const unsigned long long token = std::strtoull(f[0].c_str(), nullptr, 16);
    if (l.token != token) {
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
    if (!l.direct && l.announced - g_last_announce_reply > 1.0) {
        g_last_announce_reply = l.announced;
        g_announce_now = true;
    }
}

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

std::atomic<double> g_last_rx{0.0};
std::atomic<bool> g_new_peer_joined{false};

void Handle(const std::string& msg) {
    g_last_rx = Now();
    const size_t a = msg.find('|');
    const std::string kind = msg.substr(0, a);
    const std::string rest = a == std::string::npos ? std::string() : msg.substr(a + 1);
    if (kind == "w") {
        g_self = std::atoi(rest.c_str());
        SetStatus("conectado na sala " + g_room + " (id " + std::to_string(g_self.load()) + ")");
        g_announce_now = true;
        return;
    }
    if (kind == "t") {
        const double sent = std::atof(rest.c_str());
        const int rtt = static_cast<int>((Now() - sent) * 1000.0);
        if (rtt >= 0 && rtt < 5000) {
            const int old = g_rtt_ms.load();
            g_rtt_ms = old ? (old * 3 + rtt) / 4 : rtt;
        }
        return;
    }
    if (kind == "o") {
        g_owner = std::atoi(rest.c_str());
        return;
    }
    if (kind == "L") {
        g_locked = rest == "1";
        return;
    }
    if (kind == "e") {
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
        g_announce_now = true;
        g_new_peer_joined = true;
        g_left.erase(id);
    } else if (kind == "l") {
        auto it = g_peers.find(id);
        if (it != g_peers.end()) {
            g_left[id] = {it->second.name, Now()};
            g_peers.erase(it);
        }
        g_links.erase(id);
        g_pings.erase(id);
    } else if (kind == "s" && tail.rfind("!~p|", 0) == 0) {
        OnAnnouncement(id, tail.substr(4));
    } else if (kind == "s" && tail.rfind("!~s|", 0) == 0) { // host finished uploading or updating their save
        if (id == g_owner.load() && id != g_self.load()) g_host_save_ready_signal = true;
    } else if (kind == "s" && tail.rfind("!~c|", 0) == 0) {
        auto peer = g_peers.find(id);
        const std::string text = CleanChat(tail.substr(4));
        if (!text.empty() && id != g_self) {
            const std::string name = peer == g_peers.end() ? "?" : peer->second.name;
            AddChat(id, name, text, false);
        }
    } else if (kind == "s" && tail.rfind("!~q|", 0) == 0) {
        const std::vector<std::string> f = Split(tail.substr(4), '|', 3);
        if (f.size() == 3 && std::atoi(f[0].c_str()) == g_self && g_commands.size() < 256) {
            g_commands.push_back("s|!~r|" + std::to_string(id) + "|" + f[1] + "|" + f[2]);
        }
    } else if (kind == "s" && tail.rfind("!~r|", 0) == 0) {
        const std::vector<std::string> f = Split(tail.substr(4), '|', 3);
        auto it = g_pings.find(id);
        if (f.size() == 3 && std::atoi(f[0].c_str()) == g_self && it != g_pings.end() && it->second.pending) {
            const int ms = static_cast<int>((Now() - std::atof(f[2].c_str())) * 1000.0);
            if (ms >= 0 && ms < 10000) it->second.server_ms = ms;
            it->second.pending = false;
        }
    } else if (kind == "s" && !tail.empty() && tail[0] == '!') {
        if (g_events_in.size() < 512) g_events_in.emplace_back(id, tail.substr(1));
    } else if (kind == "s") {
        auto link = g_links.find(id);
        if (link != g_links.end() && Now() - link->second.last_state_rx < 1.5) return;
        Peer& p = g_peers[id];
        p.id = id;
        p.state = tail;
        p.state_time = Now();
        ++p.seq;
    }
}

bool SendText(HINTERNET ws, const std::string& text) {
    return ws && WinHttpWebSocketSend(ws, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE, const_cast<char*>(text.data()),
                                      static_cast<DWORD>(text.size())) == NO_ERROR;
}

void Receiver(HINTERNET ws, std::atomic<bool>* alive) {
    std::string message;
    char buffer[4096];
    while (!g_stop && !g_exiting) {
        DWORD read = 0;
        WINHTTP_WEB_SOCKET_BUFFER_TYPE type{};
        if (WinHttpWebSocketReceive(ws, buffer, sizeof(buffer), &read, &type) != NO_ERROR) break;
        if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) break;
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

// Reads the local player's real newest save (prefers live ISteamRemoteStorage, falls back to disk folder).
bool ReadLocalSaveForUpload(std::wstring* cached_dir, std::string* out_path, std::string* out_data, std::string* out_key) {
    auto sanitize_path = [](std::string p) {
        for (char& c : p) {
            if (c == '\\') c = '/';
            else c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        // Guarantee compatibility with Render server's strict /^slot[0-9]{1,2}\/[A-Za-z0-9_.]{1,80}$/ check.
        if (p.rfind("slot", 0) != 0 || p.find('/') == std::string::npos) {
            p = "slot1/game1.legomarvelsuperheroessavegamedata";
        }
        return p;
    };
    if (steam_save::ReadRealNewestSave(out_path, out_data, out_key)) {
        *out_path = sanitize_path(*out_path);
        return true;
    }
    if (cached_dir->empty()) *cached_dir = savefiles::SavedGamesDir();
    savefiles::SaveFile newest;
    if (cached_dir->empty() || !savefiles::Newest(*cached_dir, &newest)) return false;
    char key[96];
    std::snprintf(key, sizeof(key), "|%08lX%08lX|%llu", newest.time.dwHighDateTime, newest.time.dwLowDateTime, newest.size);
    std::string raw_path;
    for (wchar_t c : newest.relative) raw_path += c == L'\\' ? '/' : static_cast<char>(c);
    *out_path = sanitize_path(raw_path);
    *out_key = *out_path + key;
    if (!out_data) return true;
    return savefiles::ReadAll(*cached_dir + L"\\" + newest.relative, out_data);
}

void TryPreJoinHostSaveWait() {
    if (!g_use_host_save.load() || !g_join_role.load()) return;
    const std::string want_room = UpperAscii(g_room);
    if (UpperAscii(steam_save::ActiveHostSaveRoom()) == want_room) return;

    // Wait up to ~12 s if the room does not exist yet ("sala vazia"), so a fast-loading joiner
    // never creates the room ahead of the actual host and steals owner=1.
    for (int i = 0; i < 8 && !g_stop && !g_exiting; ++i) {
        std::string rel, data, err;
        const int code = savefiles::FetchHostSaveHttp(Widen(g_raw_url), Widen(want_room), Widen(g_password), &rel, &data, &err, 8000);
        if (code == 200 && !data.empty()) {
            steam_save::SetVirtualHostSave(want_room, rel, data);
            if (!g_saves_dir.empty()) savefiles::WritePendingHostSave(g_saves_dir, want_room, rel, data);
            return;
        }
        if (code == 403) return;
        // If room exists ("o dono ainda nao enviou o save"), we can safely join WS as non-owner and fetch when !~s arrives.
        if (code == 404 && err.find("sala vazia") == std::string::npos) return;
        SetStatus("aguardando o host criar a sala " + want_room + "...");
        for (int w = 0; w < 15 && !g_stop && !g_exiting; ++w) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

void Session(HINTERNET session) {
    TryPreJoinHostSaveWait();
    if (g_stop || g_exiting) return;

    HINTERNET connect = WinHttpConnect(session, g_url.host.c_str(), g_url.port, 0);
    if (!connect) {
        SetStatus("sem conexao com o servidor");
        return;
    }
    HINTERNET request = WinHttpOpenRequest(connect, L"GET", g_url.path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES, g_url.secure ? WINHTTP_FLAG_SECURE : 0);
    {
        std::lock_guard<std::mutex> hlock(g_handle_mutex);
        g_active_request = request;
    }
    HINTERNET ws = nullptr;
    if (!g_stop && request && WinHttpSetOption(request, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0) &&
        WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) &&
        WinHttpReceiveResponse(request, nullptr)) {
        DWORD status = 0, size = sizeof(status);
        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_HEADER_NAME_BY_INDEX | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
        if (status == 101) {
            ws = WinHttpWebSocketCompleteUpgrade(request, 0);
        } else {
            SetStatus("o servidor respondeu " + std::to_string(status) + " (esperava 101)");
        }
    } else if (!g_stop) {
        SetStatus("sem conexao com o servidor (erro " + std::to_string(GetLastError()) + ")");
    }
    {
        std::lock_guard<std::mutex> hlock(g_handle_mutex);
        g_active_request = nullptr;
        g_active_ws = ws;
    }
    if (request) WinHttpCloseHandle(request);
    if (!ws || g_stop) {
        if (ws) WinHttpCloseHandle(ws);
        {
            std::lock_guard<std::mutex> hlock(g_handle_mutex);
            g_active_ws = nullptr;
        }
        WinHttpCloseHandle(connect);
        return;
    }

    const std::string room_upper = UpperAscii(g_room);
    SetStatus("entrando na sala " + room_upper + "...");
    g_end_session = false;
    g_in_session = true;
    g_last_rx = Now();
    g_host_save_ready_signal = false;
    g_new_peer_joined = false;
    SendText(ws, "j|" + room_upper + "|" + g_name + "|" + std::to_string(kProtocol) + "|" + g_password);

    std::atomic<bool> alive{true};
    std::thread receiver(Receiver, ws, &alive);
    auto last_keepalive = std::chrono::steady_clock::now();
    auto last_ping = last_keepalive - std::chrono::seconds(2);
    auto last_state = last_keepalive;
    auto last_save_upload_check = last_keepalive - std::chrono::seconds(10);
    auto last_save_fetch_check = last_keepalive - std::chrono::seconds(10);
    std::string uploaded_save_key;
    std::string fetched_save_sig;
    std::wstring saved_games_dir;

    while (!g_stop && !g_exiting && alive && !g_end_session) {
        // Watchdog against half-open dead Render proxy sockets (we send t| every 1s; 9s of total silence = dead link).
        if (Now() - g_last_rx.load() > 9.0) {
            SetStatus("conexao silenciosa; reconectando...");
            break;
        }
        P2PTick(Now());
        std::string state;
        std::vector<std::string> commands;
        const auto now = std::chrono::steady_clock::now();
        {
            std::lock_guard lock(g_mutex);
            commands.swap(g_commands);
            const size_t others = g_peers.size();
            const auto interval = std::chrono::milliseconds(others <= 3 ? 30 : others <= 7 ? 48 : 80);
            if (g_local_dirty && now - last_state >= interval) {
                state = g_local_state;
                g_local_dirty = false;
                last_state = now;
            }
        }
        if (now - last_ping > std::chrono::seconds(1)) {
            char ping[48];
            std::snprintf(ping, sizeof(ping), "t|%.4f", Now());
            if (!SendText(ws, ping)) break;
            last_ping = now;
        }
        bool sent = true;
        for (const std::string& c : commands) sent = sent && SendText(ws, c);
        if (!sent) break;

        const int self = g_self.load();
        const int owner = g_owner.load();

        // 1) OWNER: upload our real save immediately upon becoming owner (0 ms wait!), and re-upload on autosaves.
        if (self != 0 && owner == self) {
            // If we created/own this room and were not playing on another room's save, make sure real saves are active.
            if (!g_join_role.load() && steam_save::IsVirtualHostSaveActive() &&
                UpperAscii(steam_save::ActiveHostSaveRoom()) != room_upper) {
                steam_save::ClearVirtualHostSave();
            }
            const bool need_immediate = uploaded_save_key.empty();
            if (!steam_save::IsVirtualHostSaveActive() &&
                (need_immediate || now - last_save_upload_check > std::chrono::seconds(4))) {
                last_save_upload_check = now;
                std::string path, key, data;
                if (ReadLocalSaveForUpload(&saved_games_dir, &path, nullptr, &key) && key != uploaded_save_key &&
                    ReadLocalSaveForUpload(&saved_games_dir, &path, &data, &key) && !data.empty()) {
                    const std::string base64 = savefiles::Base64Encode(data);
                    constexpr std::size_t kPiece = 48000;
                    const std::size_t count = (base64.size() + kPiece - 1) / kPiece;
                    if (count >= 1 && count <= 40) {
                        for (std::size_t i = 0; i < count && sent; ++i) {
                            sent = SendText(ws, "S|" + std::to_string(i) + "|" + std::to_string(count) + "|" + path + "|" +
                                                    base64.substr(i * kPiece, kPiece));
                        }
                        if (!sent) break;
                        uploaded_save_key = key;
                        SendText(ws, "s|!~s|1"); // notify joiners immediately that /save is ready
                    }
                }
            }
            if (!uploaded_save_key.empty() && g_new_peer_joined.exchange(false)) {
                SendText(ws, "s|!~s|1");
            }
        } else {
            uploaded_save_key.clear();
        }

        // 2) JOINER: fetch the host's save in the background if we don't have it yet (or when the host signals !~s).
        if (g_use_host_save.load() && self != 0 && owner != 0 && owner != self) {
            const bool host_signaled = g_host_save_ready_signal.exchange(false);
            const bool missing_for_room = UpperAscii(steam_save::ActiveHostSaveRoom()) != room_upper;
            if ((missing_for_room && now - last_save_fetch_check > std::chrono::milliseconds(1800)) ||
                (host_signaled && missing_for_room)) {
                last_save_fetch_check = now;
                std::string rel, data;
                const int code = savefiles::FetchHostSaveHttp(Widen(g_raw_url), Widen(room_upper), Widen(g_password), &rel, &data,
                                                              nullptr, 10000);
                if (code == 200 && !data.empty()) {
                    const std::string sig = rel + "|" + std::to_string(data.size());
                    steam_save::SetVirtualHostSave(room_upper, rel, data);
                    if (!g_saves_dir.empty()) savefiles::WritePendingHostSave(g_saves_dir, room_upper, rel, data);
                    if (sig != fetched_save_sig) {
                        fetched_save_sig = sig;
                        LocalNotice("Host's save loaded in Slot 1! (If already in a level: Quit to Title Screen -> Continue)");
                    }
                }
            }
        }

        if (!state.empty() && SendStateDirect(state)) {
            if (!SendText(ws, "s|" + state)) break;
            last_keepalive = now;
        } else if (now - last_keepalive > std::chrono::seconds(5)) {
            if (!SendText(ws, "k")) break;
            last_keepalive = now;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(33));
    }

    if (!g_exiting) SendText(ws, "q");
    g_in_session = false;
    {
        std::lock_guard<std::mutex> hlock(g_handle_mutex);
        g_active_ws = nullptr;
    }
    if (!g_exiting) WinHttpWebSocketClose(ws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
    WinHttpCloseHandle(ws);
    if (receiver.joinable()) {
        if (g_exiting) receiver.detach();
        else receiver.join();
    }
    WinHttpCloseHandle(connect);
    g_self = 0;
    g_owner = 0;
    {
        std::lock_guard lock(g_mutex);
        g_peers.clear();
        g_links.clear();
        g_commands.clear();
    }
    if (!g_stop && !g_exiting) SetStatus("conexao caiu; tentando de novo");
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
    HINTERNET session = WinHttpOpen(L"LegoMarvelSuperHeroesPC-MP/2", access_type, WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        const DWORD fallback = access_type == WINHTTP_ACCESS_TYPE_NO_PROXY ? WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
                                                                           : WINHTTP_ACCESS_TYPE_DEFAULT_PROXY;
        session = WinHttpOpen(L"LegoMarvelSuperHeroesPC-MP/2", fallback, WINHTTP_NO_PROXY_NAME,
                              WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (!session) {
        SetStatus("WinHTTP indisponivel");
        return;
    }
    P2POpen();
    WinHttpSetTimeouts(session, 15000, 60000, 15000, 0);
    int wait_ms = 1500;
    while (!g_stop && !g_exiting) {
        SetStatus("conectando em " + Narrow(g_url.host) + "...");
        const auto started = std::chrono::steady_clock::now();
        Session(session);
        if (g_stop || g_exiting) break;
        {
            std::lock_guard lock(g_mutex);
            if (!g_refused.empty()) break;
        }
        if (std::chrono::steady_clock::now() - started > std::chrono::seconds(20)) wait_ms = 1500;
        for (int waited = 0; waited < wait_ms && !g_stop && !g_exiting; waited += 100) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        wait_ms = std::min(wait_ms * 2, 15000);
    }
    P2PClose();
    WinHttpCloseHandle(session);
    g_in_session = false;
}

void AbortActiveWinHttp() {
    std::lock_guard<std::mutex> hlock(g_handle_mutex);
    if (g_active_request) {
        WinHttpCloseHandle(g_active_request);
        g_active_request = nullptr;
    }
    if (g_active_ws) {
        WinHttpCloseHandle(g_active_ws);
        g_active_ws = nullptr;
    }
}

} // namespace

double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now() - g_epoch).count(); }

void ConfigureSaveSync(bool use_host_save, bool join_role, const std::wstring& saves_dir) {
    g_use_host_save = use_host_save;
    g_join_role = join_role;
    g_saves_dir = saves_dir;
}

bool Start(const std::string& url, const std::string& room, const std::string& name, const std::string& password) {
    std::lock_guard<std::mutex> life_lock(g_lifecycle_mutex);
    g_stop = true;
    AbortActiveWinHttp();
    if (g_net_thread.joinable()) {
        if (g_net_thread.get_id() == std::this_thread::get_id()) g_net_thread.detach();
        else g_net_thread.join();
    }

    Url parsed;
    if (!ParseUrl(url, &parsed) || room.empty()) {
        return false;
    }
    g_raw_url = url;
    g_url = parsed;
    g_room = UpperAscii(Clean(room, 32));
    g_name = Clean(name.empty() ? std::string("Jogador") : name, 24);
    g_password = Clean(password, 64);

    // Activate any pre-fetched host save for this room immediately, or clear stale virtual save from a different room.
    if (g_use_host_save.load() && g_join_role.load() && !g_saves_dir.empty()) {
        std::string pending_rel, pending_data;
        if (savefiles::ReadPendingHostSave(g_saves_dir, g_room, &pending_rel, &pending_data) && !pending_data.empty()) {
            steam_save::SetVirtualHostSave(g_room, pending_rel, pending_data);
        } else if (UpperAscii(steam_save::ActiveHostSaveRoom()) != g_room) {
            steam_save::ClearVirtualHostSave();
        }
    } else if (!g_use_host_save.load() || !g_join_role.load()) {
        steam_save::ClearVirtualHostSave();
    }

    g_stop = false;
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
    g_net_thread = std::thread(Run);
    static bool atexit_set = false;
    if (!atexit_set) {
        std::atexit([] { ShutdownForExit(); });
        atexit_set = true;
    }
    return true;
}

void Stop() {
    std::lock_guard<std::mutex> life_lock(g_lifecycle_mutex);
    g_stop = true;
    AbortActiveWinHttp();
    if (g_net_thread.joinable()) {
        if (g_exiting || g_net_thread.get_id() == std::this_thread::get_id()) g_net_thread.detach();
        else g_net_thread.join();
    }
}

void ShutdownForExit() {
    g_exiting = true;
    g_stop = true;
    g_udp_run = false;
    AbortActiveWinHttp();
    if (g_udp != INVALID_SOCKET) {
        closesocket(g_udp);
        g_udp = INVALID_SOCKET;
    }
    if (g_udp_thread.joinable()) g_udp_thread.detach();
    if (g_net_thread.joinable()) g_net_thread.detach();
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

std::string RoomCode() { return g_room; }
std::string RoomPassword() { return g_password; }
std::string SelfName() { return g_name; }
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
        info.nat = waited > 10.0 ? Nat::kOpen : Nat::kTesting;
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

void LocalNotice(const std::string& text) {
    std::lock_guard lock(g_mutex);
    AddChat(0, "ROOM", CleanChat(text), false);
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
    if (r.pending && Now() - r.started > 4.0) r.pending = false;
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
            return it->second.rtt_ms * 0.5e-3;
        }
    }
    return (g_rtt_ms.load() + their_server_rtt_ms) * 0.5e-3;
}

} // namespace runtime::mp_net
