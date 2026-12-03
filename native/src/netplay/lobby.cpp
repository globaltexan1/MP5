// See lobby.h.

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#endif

#include "build_id.h"
#include "netplay/lobby.h"
#include "netplay/netplay.h"

#include "netplay/mini_json.h"
#include "player_folder.h"
#include "runtime_log.h"

#include <algorithm>
#include <cmath>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <thread>

#ifdef _WIN32
#include <winhttp.h>
#endif

namespace netplay::lobby {
namespace {

using Clock = std::chrono::steady_clock;

constexpr uint32_t MAGIC = 0x4C35504Du;  // "MP5L"
constexpr uint16_t VERSION = 1;
constexpr uint16_t FIRST_PORT = 52100;   // discovery: one port per game on a PC
constexpr int PORT_COUNT = 8;
// The match (netplay.h) reuses this game's lobby socket port: the way through the routers that
// the lobby opened stays open for it.
// Input delay of a match, in frames: LAN 3; across the internet picked from the lobby's ping
// (match_delay below), up to 8.
constexpr unsigned MATCH_DELAY = 3;
constexpr unsigned MATCH_DELAY_MAX = 8;
// With rollback (netplay::rollback_window): never below 2, and 3 frames of the trip are guessed.
constexpr unsigned ROLLBACK_DELAY_MIN = 2;
constexpr unsigned ROLLBACK_COVER = 3;
constexpr unsigned MAX_PLAYERS = 4;
constexpr auto PRESENCE_EVERY = std::chrono::milliseconds(1000);
constexpr auto SEEN_FOR = std::chrono::milliseconds(3500);
constexpr auto LOBBY_EVERY = std::chrono::milliseconds(300);
constexpr auto MEMBER_GONE_AFTER = std::chrono::seconds(8);
constexpr auto CHECK_IN_EVERY = std::chrono::seconds(15);
constexpr auto CHECK_IN_BUSY = std::chrono::seconds(2);  // while a lobby is open or joining
constexpr auto INTERNET_SEEN_FOR = std::chrono::seconds(40);
constexpr auto STUN_EVERY = std::chrono::seconds(25);
// A join that has heard nothing from the host for this long gives up (with a reason).
constexpr auto JOIN_GIVE_UP = std::chrono::seconds(20);
constexpr const wchar_t* DEFAULT_SERVER_HOST = L"mp5-lobby.mp5-lobby.workers.dev";
constexpr const char* GAME_ID = "mp5";

enum Type : uint8_t { PRESENCE = 1, JOIN_REQUEST, JOIN_REFUSED, LOBBY_STATE, MEMBER_ALIVE, LEAVE, PING, PONG };

struct Writer {
    std::vector<uint8_t> b;
    explicit Writer(Type t) { u32(MAGIC); u16(VERSION); u8(t); }
    void u8(uint8_t v) { b.push_back(v); }
    void u16(uint16_t v) { raw(&v, 2); }
    void u32(uint32_t v) { raw(&v, 4); }
    void u64(uint64_t v) { raw(&v, 8); }
    void raw(const void* p, size_t n) { auto* c = static_cast<const uint8_t*>(p); b.insert(b.end(), c, c + n); }
    void str(const std::string& s) { u8(static_cast<uint8_t>(std::min<size_t>(s.size(), 255))); raw(s.data(), std::min<size_t>(s.size(), 255)); }
};

struct Reader {
    const uint8_t* p;
    const uint8_t* e;
    bool ok = true;
    Reader(const uint8_t* d, size_t n) : p(d), e(d + n) {}
    void take(void* o, size_t n) {
        if (static_cast<size_t>(e - p) < n) { ok = false; std::memset(o, 0, n); return; }
        std::memcpy(o, p, n); p += n;
    }
    uint8_t u8() { uint8_t v; take(&v, 1); return v; }
    uint16_t u16() { uint16_t v; take(&v, 2); return v; }
    uint32_t u32() { uint32_t v; take(&v, 4); return v; }
    uint64_t u64() { uint64_t v; take(&v, 8); return v; }
    std::string str() { const uint8_t n = u8(); std::string s(n, '\0'); take(s.data(), n); return s; }
};

uint64_t build_id() { return ::build_id::get(); }  // build_id.h: the same on every PC with this release

// ---------------------------------------------------------------- lobby.log
// Every step of finding friends, opening a lobby and joining one, with times, appended to
// <player folder>/Netplay/lobby.log (netplay.log is the match's; it starts over each match). Also
// in the game log. Kept under ~1 MB: started over when bigger.
std::mutex g_log_mutex;
std::FILE* g_log = nullptr;

void open_log() {
    std::lock_guard lock(g_log_mutex);
    if (g_log != nullptr) return;
    std::error_code error;
    const auto folder = player_folder::path() / "Netplay";
    std::filesystem::create_directories(folder, error);
    const auto path = folder / "lobby.log";
    const bool big = std::filesystem::file_size(path, error) > 1024 * 1024 && !error;
    g_log = std::fopen(path.string().c_str(), big ? "w" : "a");
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 1, 2)))
#endif
void log_line(const char* format, ...) {
    char text[1024];
    va_list arguments;
    va_start(arguments, format);
    std::vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    runtime_log::info("online", "%s", text);
    std::lock_guard lock(g_log_mutex);
    if (g_log == nullptr) return;
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    const int ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000);
    std::tm local{};
    localtime_s(&local, &t);
    char stamp[32];
    std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &local);
    std::fprintf(g_log, "%s.%03d  %s\n", stamp, ms, text);
    std::fflush(g_log);
}

long long ms_since(Clock::time_point t) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count();
}

// ---------------------------------------------------------------- state (g_mutex)

struct SeenEntry {
    Seen seen;
    Clock::time_point at;
};

struct MemberEntry {
    Member member;
    sockaddr_in address{};
    Clock::time_point heard;
};

struct State {
    bool started = false;
    std::string name;
    std::string code;
    std::vector<Friend> friends;
    std::map<std::string, SeenEntry> seen;  // by code
    Role role = Role::NONE;
    // Hosting: the members after the host. Joined: the host's list (host first).
    std::vector<MemberEntry> members;
    std::string host_code;
    std::string host_name;
    sockaddr_in host_address{};
    Clock::time_point host_heard;
    std::string notice;
    bool restart_pending = false;
    std::string restart_options;
    // Internet (lobby server + STUN).
    std::map<std::string, SeenEntry> internet;  // friends online elsewhere, by code
    std::string public_address;                  // this lobby socket as the internet sees it
    std::string server_state = "Not checked in yet";
    std::string join_via_server;                 // a code to ask the server to join
    bool want_bye = false;
    bool internet_wake = false;                  // run_internet: check in now (a wake can't be missed)
    // Joining: when it began, how, and whether the host has been heard at all (lobby.log).
    Clock::time_point join_started;
    std::string join_route;                      // "this network", "internet", "address"
    bool join_heard_host = false;
    // Hosting: when the server first told us about each player asking to join (lobby.log).
    std::map<std::string, Clock::time_point> join_asked;
};
State g;
std::mutex g_mutex;
std::condition_variable g_internet_wake;

#ifdef _WIN32
SOCKET g_socket = INVALID_SOCKET;
uint16_t g_port = 0;
bool g_loopback_only = false;
#endif

std::filesystem::path file() { return player_folder::path() / "online.ini"; }

void save_locked() {
    std::ofstream out(file(), std::ios::trunc);
    out << "# Mario Party 5 PC online: your name, friend code and friends (PC Settings -> Online)\n"
        << "name=" << g.name << "\n"
        << "code=" << g.code << "\n";
    for (const auto& f : g.friends) out << "friend=" << f.code << "|" << f.name << "\n";
}

std::string make_code() {
    // No 0/O or 1/I: codes are read aloud and typed.
    static const char ALPHABET[] = "23456789ABCDEFGHJKLMNPQRSTUVWXYZ";
    std::random_device device;
    std::mt19937 random(device());
    std::string code = "MP5-";
    for (int i = 0; i < 8; ++i) {
        if (i == 4) code += '-';
        code += ALPHABET[random() % 32];
    }
    return code;
}

void load_locked() {
    std::ifstream in(file());
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto eq = line.find('=');
        if (eq == std::string::npos || line[0] == '#') continue;
        const std::string key = line.substr(0, eq), value = line.substr(eq + 1);
        if (key == "name") g.name = value;
        else if (key == "code") g.code = normalise_code(value);
        else if (key == "friend") {
            const auto bar = value.find('|');
            const std::string code = normalise_code(value.substr(0, bar));
            if (!code.empty()) g.friends.push_back({code, bar == std::string::npos ? "" : value.substr(bar + 1)});
        }
    }
    bool changed = false;
    if (g.code.empty()) {
        g.code = make_code();
        changed = true;
    }
    if (g.name.empty()) {
        g.name = "Player " + g.code.substr(4, 4);
        changed = true;
    }
    if (changed) save_locked();
}

// ---------------------------------------------------------------- sending

#ifdef _WIN32
void send_to(const Writer& w, const sockaddr_in& to) {
    sendto(g_socket, reinterpret_cast<const char*>(w.b.data()), static_cast<int>(w.b.size()), 0,
           reinterpret_cast<const sockaddr*>(&to), sizeof(to));
}

sockaddr_in address(uint32_t host_order_ip, uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(host_order_ip);
    return a;
}

// To every discovery port on this network and on this PC (copies of the game on one PC).
void send_everywhere(const Writer& w) {
    // MP5_LAN_DISCOVERY=0: not on this network (tests of the internet path on one PC).
    static const bool off = [] {
        const char* v = std::getenv("MP5_LAN_DISCOVERY");
        return v != nullptr && v[0] == '0';
    }();
    if (off) return;
    for (int i = 0; i < PORT_COUNT; ++i) {
        const uint16_t port = static_cast<uint16_t>(FIRST_PORT + i);
        if (port != g_port) send_to(w, address(INADDR_LOOPBACK, port));
        if (!g_loopback_only) send_to(w, address(INADDR_BROADCAST, port));
    }
}

Writer presence_locked() {
    Writer w(PRESENCE);
    w.str(g.code);
    w.str(g.name);
    w.u64(build_id());
    w.u8(g.role == Role::HOSTING ? 1 : 0);
    w.u8(static_cast<uint8_t>(g.role == Role::HOSTING ? 1 + g.members.size() : 0));
    return w;
}

// The match's input delay from the members' round trips to the host (g_mutex held): every input
// must reach every PC within the delay, plus 2 frames for jitter; never below the LAN's 3. Guests'
// inputs go through the host, so between two guests it takes half of each one's trip. 2 players,
// 80 ms -> 5; guests at 80 and 60 ms -> 7.
unsigned match_delay() {
    int worst = -1, second = -1;
    for (const auto& m : g.members) {
        const int ping = m.member.ping_ms;
        if (ping > worst) {
            second = worst;
            worst = ping;
        } else if (ping > second) {
            second = ping;
        }
    }
    if (worst < 0) return MATCH_DELAY;
    const double one_way = (worst + std::max(second, 0)) / 2.0;
    const unsigned frames = static_cast<unsigned>(std::ceil(one_way / (1000.0 / 60))) + 2;
    if (netplay::rollback_window() != 0) {
        // Rollback covers up to ROLLBACK_COVER frames of the trip by guessing (a deeper replay
        // costs ~3 ms a frame, so not all of its window): LAN 2, 80 ms -> 2, 160 ms -> 4.
        const unsigned covered = frames > ROLLBACK_COVER ? frames - ROLLBACK_COVER : 0;
        return std::clamp(covered, ROLLBACK_DELAY_MIN, MATCH_DELAY_MAX);
    }
    return std::clamp(frames, MATCH_DELAY, MATCH_DELAY_MAX);
}

Writer lobby_state_locked(bool started) {
    Writer w(LOBBY_STATE);
    w.str(g.code);
    w.str(g.name);
    w.u8(static_cast<uint8_t>(g.members.size()));
    for (const auto& m : g.members) {
        w.str(m.member.code);
        w.str(m.member.name);
        w.u16(static_cast<uint16_t>(m.member.ping_ms < 0 ? 0xFFFF : m.member.ping_ms));
    }
    w.u8(started ? 1 : 0);
    w.u16(g_port);  // (unused by guests now: they reply to where this came from)
    w.u8(static_cast<uint8_t>(match_delay()));
    return w;
}

uint32_t now_ms() {
    return static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count());
}

std::string ip_text(const sockaddr_in& a) {
    char text[32] = "?";
    inet_ntop(AF_INET, &a.sin_addr, text, sizeof(text));
    return text;
}

// ---------------------------------------------------------------- receiving

// A STUN "binding success" answer: this socket's address as the internet sees it.
bool handle_stun(const uint8_t* d, int size) {
    if (size < 20 || d[0] != 0x01 || d[1] != 0x01 || d[4] != 0x21 || d[5] != 0x12 || d[6] != 0xA4 || d[7] != 0x42) {
        return false;
    }
    for (int at = 20; at + 4 <= size;) {
        const int type = (d[at] << 8) | d[at + 1];
        const int len = (d[at + 2] << 8) | d[at + 3];
        if (at + 4 + len > size) break;
        if (type == 0x0020 && len >= 8 && d[at + 5] == 0x01) {  // XOR-MAPPED-ADDRESS, IPv4
            const int port = ((d[at + 6] << 8) | d[at + 7]) ^ 0x2112;
            char text[32];
            std::snprintf(text, sizeof(text), "%u.%u.%u.%u:%d", d[at + 8] ^ 0x21, d[at + 9] ^ 0x12,
                          d[at + 10] ^ 0xA4, d[at + 11] ^ 0x42, port);
            std::lock_guard lock(g_mutex);
            if (g.public_address != text) log_line("internet address of the lobby socket (STUN): %s", text);
            g.public_address = text;
            return true;
        }
        at += 4 + ((len + 3) & ~3);
    }
    return true;
}

void handle(const uint8_t* data, int size, const sockaddr_in& from) {
    if (handle_stun(data, size)) return;
    Reader r(data, size);
    if (r.u32() != MAGIC || r.u16() != VERSION) return;
    const Type type = static_cast<Type>(r.u8());
    std::lock_guard lock(g_mutex);
    if (g.role == Role::JOINING && !g.join_heard_host && from.sin_addr.s_addr == g.host_address.sin_addr.s_addr) {
        g.join_heard_host = true;
        log_line("join: first packet from the host after %lld ms (type %u, from %s:%u; we send to port %u)",
                 ms_since(g.join_started), static_cast<unsigned>(type), ip_text(from).c_str(), ntohs(from.sin_port),
                 ntohs(g.host_address.sin_port));
    }
    switch (type) {
        case PRESENCE: {
            Seen s;
            s.code = r.str();
            s.name = r.str();
            s.same_build = r.u64() == build_id();
            s.lobby_open = r.u8() != 0;
            s.lobby_players = r.u8();
            s.address = ip_text(from);
            s.port = ntohs(from.sin_port);
            if (!r.ok || s.code == g.code) return;
            g.seen[s.code] = {s, Clock::now()};
            // A friend's name follows what they call themselves, unless renamed here.
            for (auto& f : g.friends) {
                if (f.code == s.code && f.name.empty()) f.name = s.name;
            }
            return;
        }
        case JOIN_REQUEST: {
            const std::string code = r.str(), name = r.str();
            const bool same_build = r.u64() == build_id();
            if (!r.ok || g.role != Role::HOSTING) return;
            auto it = std::find_if(g.members.begin(), g.members.end(), [&](auto& m) { return m.member.code == code; });
            if (it == g.members.end()) {
                Writer no(JOIN_REFUSED);
                if (!same_build) {
                    log_line("host: refused %s (%s): different build", name.c_str(), code.c_str());
                    no.str("Different version of the game: everyone needs the same update.");
                    send_to(no, from);
                    return;
                }
                if (1 + g.members.size() >= MAX_PLAYERS) {
                    no.str("The lobby is full (4 players).");
                    send_to(no, from);
                    return;
                }
                g.members.push_back({{code, name, -1}, from, Clock::now()});
                g.notice = name + " joined";
                const auto asked = g.join_asked.find(code);
                if (asked != g.join_asked.end()) {
                    log_line("host: %s (%s) joined from %s:%u, %lld ms after the server told us", name.c_str(),
                             code.c_str(), ip_text(from).c_str(), ntohs(from.sin_port), ms_since(asked->second));
                    g.join_asked.erase(asked);
                } else {
                    log_line("host: %s (%s) joined from %s:%u (directly)", name.c_str(), code.c_str(),
                             ip_text(from).c_str(), ntohs(from.sin_port));
                }
            } else {
                it->address = from;
                it->heard = Clock::now();
            }
            send_to(lobby_state_locked(false), from);
            return;
        }
        case JOIN_REFUSED: {
            if (g.role == Role::JOINING) {
                g.role = Role::NONE;
                g.notice = r.str();
                log_line("join: refused by the host: %s", g.notice.c_str());
            }
            return;
        }
        case LOBBY_STATE: {
            const std::string host_code = r.str(), host_name = r.str();
            if (g.role != Role::JOINING && g.role != Role::JOINED) return;
            // Joined by address: the host's code is learned from its first answer.
            if (g.host_code.empty() && g.role == Role::JOINING) g.host_code = host_code;
            if (host_code != g.host_code) return;
            std::vector<MemberEntry> members;
            members.push_back({{host_code, host_name, -1}, from, Clock::now()});
            bool me_in = false;
            const unsigned count = r.u8();
            for (unsigned i = 0; i < count && r.ok; ++i) {
                MemberEntry m;
                m.member.code = r.str();
                m.member.name = r.str();
                const uint16_t ping = r.u16();
                m.member.ping_ms = ping == 0xFFFF ? -1 : ping;
                me_in |= m.member.code == g.code;
                members.push_back(m);
            }
            const bool started = r.u8() != 0;
            r.u16();  // (was the match port: the match now uses the lobby ports)
            r.u8();
            if (!r.ok) return;
            if (!me_in) {  // the host let us go (or closed the lobby)
                g.role = Role::NONE;
                g.members.clear();
                g.notice = "You left " + host_name + "'s lobby";
                return;
            }
            // Our own ping to the host is measured here (PONG), keep it.
            const int my_ping = g.members.size() > 0 ? g.members[0].member.ping_ms : -1;
            members[0].member.ping_ms = my_ping;
            g.members = members;
            g.host_name = host_name;
            g.host_address = from;
            g.host_heard = Clock::now();
            if (g.role == Role::JOINING) {
                g.notice = "Joined " + host_name + "'s lobby";
                log_line("join: in %s's lobby after %lld ms (%s, host at %s:%u)", host_name.c_str(),
                         ms_since(g.join_started), g.join_route.c_str(), ip_text(from).c_str(), ntohs(from.sin_port));
            }
            g.role = Role::JOINED;
            if (started && !g.restart_pending) {
                g.restart_pending = true;
                // The host's lobby socket as this game sees it (through its router, for the
                // internet), from this game's own lobby port (the opening the two share).
                g.restart_options = "--host 0 --join " + ip_text(from) + ":" + std::to_string(ntohs(from.sin_port)) +
                                    " --bind " + std::to_string(g_port);
                log_line("the host started the match: restarting into it (%s)", g.restart_options.c_str());
            }
            return;
        }
        case MEMBER_ALIVE: {
            const std::string code = r.str();
            for (auto& m : g.members) {
                if (m.member.code == code) m.heard = Clock::now();
            }
            return;
        }
        case LEAVE: {
            const std::string code = r.str();
            if (g.role == Role::HOSTING) {
                const auto before = g.members.size();
                std::erase_if(g.members, [&](auto& m) {
                    if (m.member.code == code) {
                        g.notice = m.member.name + " left";
                        log_line("host: %s left the lobby", m.member.name.c_str());
                    }
                    return m.member.code == code;
                });
                (void)before;
            } else if (code == g.host_code && g.role != Role::NONE) {
                g.role = Role::NONE;
                g.members.clear();
                g.notice = g.host_name + " closed the lobby";
                log_line("%s", g.notice.c_str());
            }
            return;
        }
        case PING: {
            Writer w(PONG);
            w.str(g.code);
            w.u32(r.u32());
            send_to(w, from);
            return;
        }
        case PONG: {
            const std::string code = r.str();
            const int ms = static_cast<int>(now_ms() - r.u32());
            for (auto& m : g.members) {
                if (m.member.code == code) m.member.ping_ms = ms;
            }
            return;
        }
    }
}

void run() {
    std::array<uint8_t, 2048> buffer;
    Clock::time_point presence_at{}, lobby_at{};
    for (;;) {
        for (;;) {
            sockaddr_in from{};
            int from_size = sizeof(from);
            const int n = recvfrom(g_socket, reinterpret_cast<char*>(buffer.data()), static_cast<int>(buffer.size()), 0,
                                   reinterpret_cast<sockaddr*>(&from), &from_size);
            if (n <= 0) break;
            handle(buffer.data(), n, from);
        }
        const auto now = Clock::now();
        {
            std::lock_guard lock(g_mutex);
            if (now - presence_at > PRESENCE_EVERY) {
                presence_at = now;
                send_everywhere(presence_locked());
            }
            std::erase_if(g.seen, [&](auto& kv) { return now - kv.second.at > SEEN_FOR; });
            if (now - lobby_at > LOBBY_EVERY) {
                lobby_at = now;
                if (g.role == Role::HOSTING) {
                    std::erase_if(g.members, [&](auto& m) {
                        const bool gone = now - m.heard > MEMBER_GONE_AFTER;
                        if (gone) {
                            g.notice = m.member.name + " lost the connection";
                            log_line("host: %s lost the connection (nothing for 8 s)", m.member.name.c_str());
                        }
                        return gone;
                    });
                    const Writer state = lobby_state_locked(g.restart_pending);
                    for (const auto& m : g.members) {
                        send_to(state, m.address);
                        Writer ping(PING);
                        ping.u32(now_ms());
                        send_to(ping, m.address);
                    }
                } else if (g.role == Role::JOINING || g.role == Role::JOINED) {
                    if (g.role == Role::JOINED && now - g.host_heard > MEMBER_GONE_AFTER) {
                        g.role = Role::NONE;
                        g.members.clear();
                        g.notice = "Lost the connection to " + g.host_name;
                        log_line("%s (nothing for 8 s)", g.notice.c_str());
                    } else if (g.role == Role::JOINING && now - g.join_started > JOIN_GIVE_UP) {
                        g.role = Role::NONE;
                        g.members.clear();
                        const std::string who = g.host_name.empty() ? ip_text(g.host_address) : g.host_name;
                        g.notice = g.join_heard_host
                                       ? "Could not join " + who + "'s lobby: the host stopped answering"
                                       : "Could not reach " + who + "'s lobby (no answer in 20 s)";
                        log_line("join: gave up after %lld ms (%s): %s; sent to %s:%u", ms_since(g.join_started),
                                 g.join_route.c_str(), g.join_heard_host ? "heard the host, never got the lobby"
                                                                         : "not a single packet from the host",
                                 ip_text(g.host_address).c_str(), ntohs(g.host_address.sin_port));
                    } else {
                        Writer join(JOIN_REQUEST);
                        join.str(g.code);
                        join.str(g.name);
                        join.u64(build_id());
                        send_to(join, g.host_address);
                        Writer alive(MEMBER_ALIVE);
                        alive.str(g.code);
                        send_to(alive, g.host_address);
                        Writer ping(PING);
                        ping.u32(now_ms());
                        send_to(ping, g.host_address);
                    }
                }
            }
        }
        // Sleep until a packet comes (answered at once: the ping is measured right) or 20 ms pass.
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(g_socket, &readable);
        timeval wait{0, 20000};
        select(0, &readable, nullptr, nullptr, &wait);
    }
}
#endif


#ifdef _WIN32
// ---------------------------------------------------------------- internet (lobby server, STUN)

std::wstring server_host() {
    if (const char* v = std::getenv("MP5_LOBBY_SERVER"); v != nullptr && *v != 0) {
        std::string s = v;
        if (s.rfind("https://", 0) == 0) s = s.substr(8);
        if (const auto slash = s.find('/'); slash != std::string::npos) s = s.substr(0, slash);
        return std::wstring(s.begin(), s.end());
    }
    return DEFAULT_SERVER_HOST;
}

bool server_off() {
    const char* v = std::getenv("MP5_LOBBY_SERVER");
    return v != nullptr && std::strcmp(v, "off") == 0;
}

// POST `body` (JSON) to https://<server><path>; the answer's text, or "" if it failed.
std::string post(const wchar_t* path, const std::string& body) {
    static HINTERNET session = WinHttpOpen(L"MarioParty5-PC/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                           WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return "";
    WinHttpSetTimeouts(session, 5000, 5000, 5000, 5000);
    const std::wstring host = server_host();
    HINTERNET connection = WinHttpConnect(session, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
    HINTERNET request = connection ? WinHttpOpenRequest(connection, L"POST", path, nullptr, WINHTTP_NO_REFERER,
                                                        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
                                   : nullptr;
    std::string answer;
    if (request && WinHttpSendRequest(request, L"Content-Type: application/json\r\n", static_cast<DWORD>(-1L),
                                      const_cast<char*>(body.data()), static_cast<DWORD>(body.size()),
                                      static_cast<DWORD>(body.size()), 0) &&
        WinHttpReceiveResponse(request, nullptr)) {
        char buffer[4096];
        DWORD read = 0;
        while (WinHttpReadData(request, buffer, sizeof(buffer), &read) && read > 0) answer.append(buffer, read);
    }
    if (request) WinHttpCloseHandle(request);
    if (connection) WinHttpCloseHandle(connection);
    return answer;
}

// This PC's address on its home network (where a friend in the same house reaches it).
std::string local_address() {
    if (g_loopback_only) return "127.0.0.1:" + std::to_string(g_port);
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in route_to = address(0x08080808u, 53);  // no packet is sent: this only picks the route
    sockaddr_in mine{};
    int size = sizeof(mine);
    std::string text;
    if (connect(s, reinterpret_cast<sockaddr*>(&route_to), sizeof(route_to)) == 0 &&
        getsockname(s, reinterpret_cast<sockaddr*>(&mine), &size) == 0) {
        text = ip_text(mine) + ":" + std::to_string(g_port);
    }
    closesocket(s);
    return text;
}

bool parse_address(const std::string& text, sockaddr_in& out) {
    const auto colon = text.rfind(':');
    if (colon == std::string::npos) return false;
    out = {};
    out.sin_family = AF_INET;
    out.sin_port = htons(static_cast<uint16_t>(std::atoi(text.c_str() + colon + 1)));
    return inet_pton(AF_INET, text.substr(0, colon).c_str(), &out.sin_addr) == 1;
}

void send_stun() {
    if (g_loopback_only) return;
    static sockaddr_in stun{};
    static bool resolved = false;
    if (!resolved) {
        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        addrinfo* found = nullptr;
        if (getaddrinfo("stun.l.google.com", "19302", &hints, &found) != 0 || !found) return;
        std::memcpy(&stun, found->ai_addr, sizeof(stun));
        freeaddrinfo(found);
        resolved = true;
    }
    uint8_t request[20] = {0x00, 0x01, 0x00, 0x00, 0x21, 0x12, 0xA4, 0x42};
    static std::mt19937 random(std::random_device{}());
    for (int i = 8; i < 20; ++i) request[i] = static_cast<uint8_t>(random());
    sendto(g_socket, reinterpret_cast<const char*>(request), sizeof(request), 0, reinterpret_cast<const sockaddr*>(&stun),
           sizeof(stun));
}

void run_internet() {
    if (server_off()) return;
    Clock::time_point stun_at{};
    for (;;) {
        if (Clock::now() - stun_at > STUN_EVERY) {
            stun_at = Clock::now();
            send_stun();
            std::this_thread::sleep_for(std::chrono::milliseconds(300));  // the answer, before checking in
        }
        std::string body, join_code;
        bool busy;
        {
            std::lock_guard lock(g_mutex);
            if (g.want_bye) {
                body = "{\"game\":\"" + std::string(GAME_ID) + "\",\"code\":" + mini_json::quote(g.code) + "}";
            } else {
                body = "{\"game\":\"" + std::string(GAME_ID) + "\",\"code\":" + mini_json::quote(g.code) +
                       ",\"name\":" + mini_json::quote(g.name) + ",\"build\":\"" + std::to_string(build_id()) +
                       "\",\"lobby\":" + (g.role == Role::HOSTING ? "true" : "false") +
                       ",\"players\":" + std::to_string(g.role == Role::HOSTING ? 1 + g.members.size() : 0) +
                       ",\"addr\":" + mini_json::quote(g.public_address) + ",\"local\":" + mini_json::quote(local_address()) +
                       ",\"ask\":[";
                for (size_t i = 0; i < g.friends.size(); ++i) body += (i ? "," : "") + mini_json::quote(g.friends[i].code);
                body += "]}";
            }
            join_code = g.join_via_server;
            busy = g.role != Role::NONE || !join_code.empty();
        }
        if (body.find("\"name\"") == std::string::npos) {  // goodbye
            post(L"/v1/bye", body);
            return;
        }
        const auto hello_at = Clock::now();
        const std::string answer = post(L"/v1/hello", body);
        const long long hello_ms = ms_since(hello_at);
        const mini_json::Value reply = mini_json::parse(answer);
        if (hello_ms > 1500) log_line("server: check-in took %lld ms", hello_ms);
        std::vector<sockaddr_in> punch;
        {
            std::lock_guard lock(g_mutex);
            const std::string before = g.server_state;
            if (reply.kind != mini_json::Value::Kind::OBJECT) {
                g.server_state = "Online server not reachable";
                if (before != g.server_state) {
                    log_line("server: not reachable (%lld ms, answer: %.80s)", hello_ms, answer.c_str());
                }
            } else {
                g.server_state = "Connected to the online server";
                if (before != g.server_state) {
                    log_line("server: connected (%lld ms); our addresses: internet %s, home %s", hello_ms,
                             g.public_address.empty() ? "(unknown yet: STUN has not answered)" : g.public_address.c_str(),
                             local_address().c_str());
                }
                const auto now = Clock::now();
                for (const auto& f : reply["friends"].items) {
                    Seen s;
                    s.code = f["code"].str();
                    s.name = f["name"].str();
                    s.same_build = f["build"].str() == std::to_string(build_id());
                    s.lobby_open = f["lobby"].truthy();
                    s.lobby_players = static_cast<unsigned>(f["players"].integer());
                    s.internet = true;
                    // Same house: the home-network address; otherwise the internet one.
                    const std::string where = !f["local"].str().empty() ? f["local"].str() : f["addr"].str();
                    sockaddr_in a{};
                    if (!parse_address(where, a)) continue;
                    s.address = ip_text(a);
                    s.port = ntohs(a.sin_port);
                    g.internet[s.code] = {s, now};
                    for (auto& fr : g.friends) {
                        if (fr.code == s.code && fr.name.empty()) fr.name = s.name;
                    }
                }
                // Players asking to join this lobby: send to them now (opens this side's router).
                if (g.role == Role::HOSTING) {
                    for (const auto& j : reply["joins"].items) {
                        sockaddr_in a{};
                        const std::string where = !j["local"].str().empty() ? j["local"].str() : j["addr"].str();
                        const std::string jcode = j["code"].str();
                        if (!g.join_asked.count(jcode)) {
                            g.join_asked[jcode] = Clock::now();
                            log_line("host: the server says %s (%s) wants to join, at %s%s", j["name"].str().c_str(),
                                     jcode.c_str(), where.empty() ? "(no address!)" : where.c_str(),
                                     j["local"].str().empty() ? "" : " (same home network)");
                        }
                        if (parse_address(where, a)) punch.push_back(a);
                    }
                }
            }
            std::erase_if(g.internet, [](auto& kv) { return Clock::now() - kv.second.at > INTERNET_SEEN_FOR; });
        }
        for (const auto& a : punch) {
            std::lock_guard lock(g_mutex);
            for (int i = 0; i < 3; ++i) send_to(presence_locked(), a);
        }
        if (!join_code.empty()) {
            const auto join_at = Clock::now();
            const std::string answer2 = post(L"/v1/join", "{\"game\":\"" + std::string(GAME_ID) + "\",\"code\":" +
                                                              mini_json::quote(g.code) + ",\"to\":" +
                                                              mini_json::quote(join_code) + "}");
            const mini_json::Value j = mini_json::parse(answer2);
            std::lock_guard lock(g_mutex);
            g.join_via_server.clear();
            const auto& host = j["host"];
            sockaddr_in a{};
            const std::string where = !host["local"].str().empty() ? host["local"].str() : host["addr"].str();
            if (host.kind == mini_json::Value::Kind::OBJECT && parse_address(where, a)) {
                g.host_address = a;  // JOIN_REQUESTs go there (run()), which also punches through
                log_line("join: the server answered in %lld ms (%lld ms after Join): host %s at %s%s; we told it "
                         "our address %s", ms_since(join_at), ms_since(g.join_started), host["name"].str().c_str(),
                         where.c_str(), host["local"].str().empty() ? "" : " (same home network)",
                         g.public_address.empty() ? "(unknown: STUN has not answered)" : g.public_address.c_str());
            } else {
                g.role = Role::NONE;
                g.notice = "Could not join: " + (j["error"].str().empty() ? std::string("no answer") : j["error"].str());
                log_line("join: the server refused after %lld ms: %s", ms_since(join_at), g.notice.c_str());
            }
        }
        std::unique_lock lock(g_mutex);
        // A wake that came while this thread was talking to the server is kept, not lost.
        g_internet_wake.wait_for(lock, busy ? CHECK_IN_BUSY : CHECK_IN_EVERY, [] { return g.internet_wake; });
        g.internet_wake = false;
    }
}
#endif
}  // namespace

std::string normalise_code(const std::string& text) {
    std::string letters;
    for (char c : text) {
        if (std::isalnum(static_cast<unsigned char>(c))) letters += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    if (letters.rfind("MP5", 0) == 0) letters = letters.substr(3);
    if (letters.size() != 8) return "";
    return "MP5-" + letters.substr(0, 4) + "-" + letters.substr(4);
}

void start() {
    std::lock_guard lock(g_mutex);
    if (g.started) return;
    g.started = true;
    load_locked();
#ifdef _WIN32
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
    g_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    u_long nonblocking = 1;
    ioctlsocket(g_socket, FIONBIO, &nonblocking);
    BOOL yes = TRUE;
    setsockopt(g_socket, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&yes), sizeof(yes));
    // MP5_NETPLAY_BIND=127.0.0.1: this PC only (tests; no firewall question).
    const char* bind_to = std::getenv("MP5_NETPLAY_BIND");
    g_loopback_only = bind_to != nullptr && std::strcmp(bind_to, "127.0.0.1") == 0;
    for (int i = 0; i < PORT_COUNT; ++i) {
        sockaddr_in local = address(g_loopback_only ? INADDR_LOOPBACK : INADDR_ANY, static_cast<uint16_t>(FIRST_PORT + i));
        if (bind(g_socket, reinterpret_cast<sockaddr*>(&local), sizeof(local)) == 0) {
            g_port = static_cast<uint16_t>(FIRST_PORT + i);
            break;
        }
    }
    if (g_port == 0) {
        g.notice = "Could not start online play (ports 52100-52107 busy)";
        runtime_log::warning("online", "no free discovery port");
        return;
    }
    open_log();
    log_line("---- online service started on UDP port %u: %s (%s), build %016llx, home address %s", g_port,
             g.name.c_str(), g.code.c_str(), static_cast<unsigned long long>(build_id()), local_address().c_str());
    std::thread(run).detach();
    std::thread(run_internet).detach();
#endif
}

View view() {
    std::lock_guard lock(g_mutex);
    View v;
    v.my_name = g.name;
    v.my_code = g.code;
    v.friends = g.friends;
    for (const auto& [code, entry] : g.seen) v.seen.push_back(entry.seen);
    for (const auto& [code, entry] : g.internet) {
        if (!g.seen.count(code)) v.seen.push_back(entry.seen);  // this network wins
    }
    v.role = g.role;
    v.lobby_host_name = g.host_name;
    if (g.role == Role::HOSTING) v.members.push_back({g.code, g.name, -1});
    for (const auto& m : g.members) v.members.push_back(m.member);
    v.notice = g.notice;
    v.server_state = g.server_state;
    return v;
}

void set_name(const std::string& name) {
    std::lock_guard lock(g_mutex);
    if (name.empty()) return;
    g.name = name.substr(0, 20);
    save_locked();
}

bool add_friend(const std::string& text, const std::string& name) {
    const std::string code = normalise_code(text);
    std::lock_guard lock(g_mutex);
    if (code.empty() || code == g.code) return false;
    for (const auto& f : g.friends) {
        if (f.code == code) return true;
    }
    std::string chosen = name;
    if (chosen.empty()) {
        if (auto it = g.seen.find(code); it != g.seen.end()) chosen = it->second.seen.name;
    }
    g.friends.push_back({code, chosen});
    g.notice = "Added " + (chosen.empty() ? code : chosen);
    save_locked();
    return true;
}

void remove_friend(const std::string& code) {
    std::lock_guard lock(g_mutex);
    std::erase_if(g.friends, [&](auto& f) { return f.code == code; });
    save_locked();
}

void host_lobby() {
    std::lock_guard lock(g_mutex);
    if (g.role != Role::NONE) return;
    g.role = Role::HOSTING;
    g.members.clear();
    g.notice = "Your lobby is open";
    g.join_asked.clear();
    log_line("host: lobby opened (internet address %s, home %s)",
             g.public_address.empty() ? "unknown yet" : g.public_address.c_str(), local_address().c_str());
    g.internet_wake = true;
    g_internet_wake.notify_all();  // friends see it at once
}

void close_lobby() {
#ifdef _WIN32
    std::lock_guard lock(g_mutex);
    if (g.role != Role::HOSTING) return;
    Writer bye(LEAVE);
    bye.str(g.code);
    for (const auto& m : g.members) send_to(bye, m.address);
    g.members.clear();
    g.role = Role::NONE;
    g.notice = "Lobby closed";
    log_line("host: lobby closed");
#endif
}

void join(const std::string& code) {
#ifdef _WIN32
    std::lock_guard lock(g_mutex);
    auto it = g.seen.find(code);
    const bool internet = it == g.seen.end();
    if (internet) it = g.internet.find(code);
    if (g.role != Role::NONE || it == g.internet.end() || !it->second.seen.lobby_open) return;
    if (!it->second.seen.same_build) {
        g.notice = "Their game is a different version: everyone needs the same update.";
        return;
    }
    g.role = Role::JOINING;
    g.host_code = code;
    g.host_name = it->second.seen.name;
    inet_pton(AF_INET, it->second.seen.address.c_str(), &g.host_address.sin_addr);
    g.host_address.sin_family = AF_INET;
    g.host_address.sin_port = htons(it->second.seen.port);  // its presence came from there
    g.host_heard = Clock::now();
    g.members.clear();
    g.notice = "Joining " + g.host_name + "'s lobby...";
    g.join_started = Clock::now();
    g.join_heard_host = false;
    g.join_route = internet ? "internet" : "this network";
    log_line("join: asked to join %s (%s) over %s, sending to %s:%u", g.host_name.c_str(), code.c_str(),
             g.join_route.c_str(), it->second.seen.address.c_str(), it->second.seen.port);
    if (internet) {  // ask the server (the host learns our address and sends to it too)
        g.join_via_server = code;
        g.internet_wake = true;
        g_internet_wake.notify_all();
    }
#endif
}

std::string join_address(const std::string& typed) {
#ifdef _WIN32
    // "100.101.102.103", "100.101.102.103:52101" or a name (Tailscale MagicDNS, a LAN PC's name).
    std::string text;
    for (char c : typed) {
        if (c != ' ') text += c;
    }
    std::string host = text;
    uint16_t port = FIRST_PORT;
    if (const auto colon = text.rfind(':'); colon != std::string::npos) {
        host = text.substr(0, colon);
        const int p = std::atoi(text.c_str() + colon + 1);
        if (p <= 0 || p > 65535) return "Not an address (the port must be 1-65535)";
        port = static_cast<uint16_t>(p);
    }
    if (host.empty()) return "Type the host's address, like 100.101.102.103";
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(port);
    if (inet_pton(AF_INET, host.c_str(), &to.sin_addr) != 1) {
        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        addrinfo* found = nullptr;
        if (getaddrinfo(host.c_str(), nullptr, &hints, &found) != 0 || found == nullptr) {
            log_line("join by address: could not find \"%s\"", host.c_str());
            return "Could not find \"" + host + "\"";
        }
        to.sin_addr = reinterpret_cast<sockaddr_in*>(found->ai_addr)->sin_addr;
        freeaddrinfo(found);
    }
    std::lock_guard lock(g_mutex);
    if (!g.started || g_port == 0) return "Online play is not running";
    if (g.role != Role::NONE) return "Leave or close your lobby first";
    g.role = Role::JOINING;
    g.host_code.clear();  // learned from the host's first answer
    g.host_name.clear();
    g.host_address = to;
    g.host_heard = Clock::now();
    g.members.clear();
    g.join_started = Clock::now();
    g.join_heard_host = false;
    g.join_route = "address";
    g.notice = "Joining the lobby at " + ip_text(to) + ":" + std::to_string(port) + "...";
    log_line("join: asked to join by address \"%s\" -> %s:%u", text.c_str(), ip_text(to).c_str(), port);
    return "";
#else
    (void)typed;
    return "Not available";
#endif
}

std::string my_addresses() {
#ifdef _WIN32
    // Every IPv4 address of this PC (Tailscale's 100.x first), with the lobby port. The menu asks
    // every frame: looked up again at most every 3 s.
    static std::mutex cache_mutex;
    static std::string cached;
    static Clock::time_point cached_at{};
    {
        std::lock_guard lock(cache_mutex);
        if (cached_at != Clock::time_point{} && Clock::now() - cached_at < std::chrono::seconds(3)) return cached;
    }
    std::vector<std::string> found;
    char name[256] = {};
    if (gethostname(name, sizeof(name)) == 0) {
        addrinfo hints{};
        hints.ai_family = AF_INET;
        addrinfo* list = nullptr;
        if (getaddrinfo(name, nullptr, &hints, &list) == 0) {
            for (addrinfo* a = list; a != nullptr; a = a->ai_next) {
                const std::string ip = ip_text(*reinterpret_cast<sockaddr_in*>(a->ai_addr));
                if (ip.rfind("127.", 0) == 0 || ip.rfind("169.254.", 0) == 0) continue;
                if (std::find(found.begin(), found.end(), ip) != found.end()) continue;
                const uint32_t v = ntohl(reinterpret_cast<sockaddr_in*>(a->ai_addr)->sin_addr.s_addr);
                const bool tailscale = (v & 0xFFC00000u) == 0x64400000u;  // 100.64.0.0/10
                if (tailscale) found.insert(found.begin(), ip);
                else found.push_back(ip);
            }
            freeaddrinfo(list);
        }
    }
    std::string text;
    for (const auto& ip : found) text += (text.empty() ? "" : ", ") + ip;
    uint16_t port;
    {
        std::lock_guard lock(g_mutex);
        port = g_port;
    }
    if (port != 0 && port != FIRST_PORT) text += "  (port " + std::to_string(port) + ")";
    std::lock_guard lock(cache_mutex);
    cached = text;
    cached_at = Clock::now();
    return text;
#else
    return "";
#endif
}

void leave() {
#ifdef _WIN32
    std::lock_guard lock(g_mutex);
    if (g.role != Role::JOINED && g.role != Role::JOINING) return;
    Writer bye(LEAVE);
    bye.str(g.code);
    send_to(bye, g.host_address);
    g.role = Role::NONE;
    g.members.clear();
    g.notice = "You left the lobby";
    log_line("left the lobby");
#endif
}

bool start_match() {
    std::lock_guard lock(g_mutex);
    if (g.role != Role::HOSTING || g.members.empty() || g.restart_pending) return false;
    g.restart_pending = true;  // the next lobby states say "started"; this game restarts shortly
    g.restart_options = "--join - --host " + std::to_string(g_port) + " --delay " + std::to_string(match_delay());
    for (const auto& m : g.members) g.restart_options += " --peer " + ip_text(m.address) + ":" + std::to_string(ntohs(m.address.sin_port));
    log_line("host: starting the match with %zu player(s): %s", 1 + g.members.size(), g.restart_options.c_str());
    return true;
}

void stop() {
    std::lock_guard lock(g_mutex);
    if (!g.started) return;
    g.want_bye = true;
    g.internet_wake = true;
    g_internet_wake.notify_all();
}

void test_frame() {
    // MP5_LOBBY_TEST=host | join:<address> (tests only): opens a lobby / joins one by address a few
    // seconds after boot, as if chosen in the Online tab.
    static const char* test = std::getenv("MP5_LOBBY_TEST");
    static unsigned frames = 0;
    if (test == nullptr || *test == 0) return;
    ++frames;
    if (frames == 120) start();
    if (frames == 240 && std::strcmp(test, "host") == 0) host_lobby();
    if (frames == 360 && std::strncmp(test, "join:", 5) == 0) {
        const std::string why = join_address(test + 5);
        if (!why.empty()) log_line("test join by address failed to begin: %s", why.c_str());
    }
}

bool take_restart(std::string& extra_options) {
    static Clock::time_point pending_since{};
    std::lock_guard lock(g_mutex);
    if (!g.restart_pending) return false;
    // The host keeps telling its guests for a moment before it restarts.
    if (pending_since == Clock::time_point{}) pending_since = Clock::now();
    if (g.role == Role::HOSTING && Clock::now() - pending_since < std::chrono::milliseconds(800)) return false;
    // Once: the caller restarts the game and closes this one (a second restart would start a
    // third game that cannot open the port).
    static bool taken = false;
    if (taken) return false;
    taken = true;
    extra_options = g.restart_options;
    return true;
}

}  // namespace netplay::lobby
