// See netplay.h.

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#endif

#include "build_id.h"
#include "netplay/netplay.h"

#include "netplay/game_hash.h"

#include "game_clock.h"
#include "graphics/aurora_host.h"
#include "save_state.h"
#include "hardware/processor_interface.h"
#include "guest_memory.h"
#include "player_folder.h"
#include "runtime_log.h"

#include <SDL3/SDL_events.h>
#include <xxhash.h>

#include <algorithm>
#include <array>
#include <iterator>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <random>
#include <thread>
#include <vector>

namespace netplay {
namespace {

using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

constexpr uint32_t MAGIC = 0x4E35504Du;  // "MP5N"
constexpr uint16_t PROTOCOL_VERSION = 5;  // 3: round-trip timing; 4: frame advantage; 5: up to 4 players (host relays)
constexpr unsigned MAX_PLAYERS = 4;
constexpr unsigned INPUTS_PER_PACKET = 8;     // each input packet repeats the frames before it
constexpr uint64_t HASH_EVERY_FRAMES = 8;
constexpr size_t CARD_CHUNK = 1024;
constexpr auto RESEND_EVERY = std::chrono::milliseconds(30);
constexpr auto DISCONNECT_AFTER = std::chrono::seconds(6);
constexpr auto HANDSHAKE_TIMEOUT = std::chrono::seconds(30);

enum Type : uint8_t {
    HELLO = 1, WELCOME, REFUSE, CARD, CARD_ACK, READY, START, INPUT, BYE,
};

// ---------------------------------------------------------------- packets

struct Writer {
    std::vector<uint8_t> bytes;
    explicit Writer(Type type) {
        u32(MAGIC);
        u16(PROTOCOL_VERSION);
        u8(type);
    }
    void u8(uint8_t v) { bytes.push_back(v); }
    void u16(uint16_t v) { raw(&v, 2); }
    void u32(uint32_t v) { raw(&v, 4); }
    void u64(uint64_t v) { raw(&v, 8); }
    void raw(const void* p, size_t n) {
        const auto* b = static_cast<const uint8_t*>(p);
        bytes.insert(bytes.end(), b, b + n);
    }
    void str(const std::string& s) {
        u16(static_cast<uint16_t>(s.size()));
        raw(s.data(), s.size());
    }
};

struct Reader {
    const uint8_t* p;
    const uint8_t* end;
    bool ok = true;
    Reader(const uint8_t* data, size_t size) : p(data), end(data + size) {}
    bool take(void* out, size_t n) {
        if (static_cast<size_t>(end - p) < n) {
            ok = false;
            std::memset(out, 0, n);
            return false;
        }
        std::memcpy(out, p, n);
        p += n;
        return true;
    }
    uint8_t u8() { uint8_t v; take(&v, 1); return v; }
    uint16_t u16() { uint16_t v; take(&v, 2); return v; }
    uint32_t u32() { uint32_t v; take(&v, 4); return v; }
    uint64_t u64() { uint64_t v; take(&v, 8); return v; }
    std::string str() {
        const uint16_t n = u16();
        std::string s(n, '\0');
        take(s.data(), n);
        return s;
    }
};

// A controller status on the wire: 12 bytes, field by field.
void put_status(Writer& w, const PADStatus& s) {
    w.u16(s.button);
    w.u8(static_cast<uint8_t>(s.stickX));
    w.u8(static_cast<uint8_t>(s.stickY));
    w.u8(static_cast<uint8_t>(s.substickX));
    w.u8(static_cast<uint8_t>(s.substickY));
    w.u8(s.triggerL);
    w.u8(s.triggerR);
    w.u8(s.analogA);
    w.u8(s.analogB);
    w.u8(static_cast<uint8_t>(s.err));
}

PADStatus get_status(Reader& r) {
    PADStatus s{};
    s.button = r.u16();
    s.stickX = static_cast<s8>(r.u8());
    s.stickY = static_cast<s8>(r.u8());
    s.substickX = static_cast<s8>(r.u8());
    s.substickY = static_cast<s8>(r.u8());
    s.triggerL = r.u8();
    s.triggerR = r.u8();
    s.analogA = r.u8();
    s.analogB = r.u8();
    s.err = static_cast<s8>(r.u8());
    return s;
}

// ---------------------------------------------------------------- socket

#ifdef _WIN32
struct Socket {
    SOCKET s = INVALID_SOCKET;
    sockaddr_storage peer{};
    int peer_size = 0;

    bool open(uint16_t port) {
        WSADATA data;
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return false;
        s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) return false;
        u_long nonblocking = 1;
        ioctlsocket(s, FIONBIO, &nonblocking);
        int buffer = 1 << 20;
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&buffer), sizeof(buffer));
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_port = htons(port);
        // MP5_NETPLAY_BIND=127.0.0.1: this PC only (tests: no firewall question); otherwise every
        // network the PC is on.
        local.sin_addr.s_addr = htonl(INADDR_ANY);
        if (const char* bind_to = std::getenv("MP5_NETPLAY_BIND"); bind_to != nullptr && *bind_to != 0) {
            inet_pton(AF_INET, bind_to, &local.sin_addr);
        }
        // The game that ran before this one (a restart into the match) may still hold the port for
        // a moment.
        for (int attempt = 0; attempt < 50; ++attempt) {
            if (bind(s, reinterpret_cast<sockaddr*>(&local), sizeof(local)) == 0) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        return false;
    }

    bool set_peer(const std::string& address, uint16_t port) {
        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        addrinfo* found = nullptr;
        if (getaddrinfo(address.c_str(), std::to_string(port).c_str(), &hints, &found) != 0 || !found) return false;
        std::memcpy(&peer, found->ai_addr, found->ai_addrlen);
        peer_size = static_cast<int>(found->ai_addrlen);
        freeaddrinfo(found);
        return true;
    }

    void send(const Writer& w) const { send_to(w, peer, peer_size); }

    void send_to(const Writer& w, const sockaddr_storage& to, int to_size) const {
        if (to_size == 0) return;
        if (simulated_send(w.bytes, to, to_size)) return;
        raw_send(w.bytes, to, to_size);
    }

    void raw_send(const std::vector<uint8_t>& bytes, const sockaddr_storage& to, int to_size) const {
        sendto(s, reinterpret_cast<const char*>(bytes.data()), static_cast<int>(bytes.size()), 0,
               reinterpret_cast<const sockaddr*>(&to), to_size);
    }

    // MP5_NETPLAY_TEST_LAG=<delay ms>,<jitter ms>,<loss %>: what this PC sends is held back by
    // delay + 0..jitter ms (packets may overtake each other) and some are dropped, like a bad Wi-Fi.
    struct Held {
        Clock::time_point due;
        std::vector<uint8_t> bytes;
        sockaddr_storage to;
        int to_size;
    };
    mutable std::vector<Held> held;
    bool simulated_send(const std::vector<uint8_t>& bytes, const sockaddr_storage& to, int to_size) const {
        static const auto lag = [] {
            std::array<double, 3> v{0, 0, 0};
            if (const char* t = std::getenv("MP5_NETPLAY_TEST_LAG")) std::sscanf(t, "%lf,%lf,%lf", &v[0], &v[1], &v[2]);
            return v;
        }();
        if (lag[0] <= 0 && lag[1] <= 0 && lag[2] <= 0) return false;
        static std::mt19937 random(12345);
        if (std::uniform_real_distribution<double>(0, 100)(random) < lag[2]) return true;  // lost
        const double ms = lag[0] + std::uniform_real_distribution<double>(0, lag[1])(random);
        held.push_back({Clock::now() + std::chrono::microseconds(static_cast<int64_t>(ms * 1000)), bytes, to, to_size});
        return true;
    }
    void pump_held() const {
        const auto now = Clock::now();
        for (size_t i = 0; i < held.size();) {
            if (held[i].due <= now) {
                raw_send(held[i].bytes, held[i].to, held[i].to_size);
                held[i] = std::move(held.back());
                held.pop_back();
            } else {
                ++i;
            }
        }
    }

    // One packet of ours, or 0. `from` gets the sender (the host learns its guest this way).
    int receive(uint8_t* buffer, int size, sockaddr_storage* from, int* from_size) const {
        pump_held();  // the simulated network sends what is due (handshake included)
        *from_size = sizeof(sockaddr_storage);
        const int n = recvfrom(s, reinterpret_cast<char*>(buffer), size, 0, reinterpret_cast<sockaddr*>(from),
                               from_size);
        return n > 0 ? n : 0;
    }
};
#endif

std::string describe(const sockaddr_storage& a) {
#ifdef _WIN32
    char text[64] = "?";
    const auto* in = reinterpret_cast<const sockaddr_in*>(&a);
    inet_ntop(AF_INET, &in->sin_addr, text, sizeof(text));
    return std::string(text) + ":" + std::to_string(ntohs(in->sin_port));
#else
    return "?";
#endif
}

// The build every player must run (build_id.h: the same on every PC with this release).
uint64_t build_id() { return ::build_id::get(); }

// ---------------------------------------------------------------- state

// One connection: on the host, one per guest; on a guest, only the host. Players talk only to the
// host, which passes every player's input on to the others (the ways through the routers that the
// lobby opened are between host and guests only).
struct Link {
    sockaddr_storage address{};
    int address_size = 0;
    unsigned player = 0;  // the player at the other end (a guest's link: 0, the host)
    bool gone = false;    // left or stopped answering
    bool paused = false;  // in the PC Settings menu
    Clock::time_point last_heard = Clock::now();
    // Timing: their newest frame, the round trip, and when their newest send time came.
    uint64_t frame = 0;
    uint32_t sent_ms = 0;
    Clock::time_point sent_heard{};
    double rtt_ms = -1;
    // Time sync (GGPO-style): how many frames each end is ahead of the other, smoothed. Half the
    // difference is how far this PC really is ahead (the network's own delays cancel out, even
    // when one direction is slower).
    double advantage = 0;         // this PC's view
    double remote_advantage = 0;  // theirs, from their packets
    bool advantage_known = false;
    double stats_advantage = 0;
    // Their newest memory hash, for the desync check.
    uint64_t hash_frame = 0;
    uint64_t hash = 0;
    bool desync_reported = false;
    // Handshake (host): the card sent so far, and whether they are ready.
    size_t card_offset = 0;
    size_t card_chunk = 0;  // length of the chunk in flight
    bool card_done = false;
    bool ready = false;
    Clock::time_point card_sent{};
    unsigned order = 0;  // host: its place in the lobby (the --peer order), else after them by arrival
};

struct State {
    bool connected = false;
    unsigned local = 0;    // player number of this PC (0 = host)
    unsigned players = 2;  // in the match (2-4); ports beyond are unplugged
    unsigned delay = 3;
    Socket socket;
    std::vector<Link> links;
    // Inputs by frame (1 = the game's first PADRead), per player.
    std::map<uint64_t, PADStatus> inputs[MAX_PLAYERS];
    uint64_t newest[MAX_PLAYERS] = {};     // every frame up to here has arrived
    uint64_t end_frame[MAX_PLAYERS] = {};  // a player who left: their last frame (later ones: idle)
    bool player_paused[MAX_PLAYERS] = {};  // as the host last told (guests) or knows (host)
    uint64_t frame = 0;
    std::map<uint64_t, uint64_t> my_hashes;
    bool relay_due = false;  // host: new input arrived that the other guests need
    Clock::time_point last_sent{};
    // The end of the match for this PC: the host is gone (guests) or everyone left (host).
    bool over = false;
    bool over_told = false;
    bool over_left = false;  // they said goodbye (rather than going silent)
    unsigned over_player = 1;
    // A short message on screen ("Player 3 left the match").
    std::string message;
    Clock::time_point message_at{};
    // Stats, written each second to <player>/Netplay/netplay.log (stalls = waits for the others).
    std::FILE* log = nullptr;
    Clock::time_point stats_since = Clock::now();
    unsigned stats_frames = 0, stats_stalls = 0;
    double stats_stall_ms = 0, stats_max_stall_ms = 0, stats_max_frame_ms = 0, stats_held_ms = 0;
    double last_wait_ms = 0;  // how long the last frame waited for the others
    Clock::time_point last_exchange{};
};
State g;

uint32_t now_ms() {
    return static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count());
}

void log_line(const char* format, ...) {
    if (g.log == nullptr) return;
    va_list args;
    va_start(args, format);
    std::vfprintf(g.log, format, args);
    va_end(args);
    std::fputc('\n', g.log);
    std::fflush(g.log);
}

void set_message(std::string text) {
    g.message = std::move(text);
    g.message_at = Clock::now();
}

bool is_host() { return g.local == 0; }

bool our_packet(Reader& r, Type& type) {
    if (r.u32() != MAGIC || r.u16() != PROTOCOL_VERSION) return false;
    type = static_cast<Type>(r.u8());
    return r.ok;
}

bool same_address(const sockaddr_storage& a, const sockaddr_storage& b) {
    const auto* x = reinterpret_cast<const sockaddr_in*>(&a);
    const auto* y = reinterpret_cast<const sockaddr_in*>(&b);
    return x->sin_port == y->sin_port && x->sin_addr.s_addr == y->sin_addr.s_addr;
}

Link* link_from(const sockaddr_storage& from) {
    for (auto& l : g.links) {
        if (same_address(l.address, from)) return &l;
    }
    return nullptr;
}

void send_to(Link& l, const Writer& w) { g.socket.send_to(w, l.address, l.address_size); }

void pump_window() { SDL_PumpEvents(); }  // keep Windows from calling the window frozen

void nap() { std::this_thread::sleep_for(std::chrono::microseconds(300)); }

// ---------------------------------------------------------------- card blob

std::vector<uint8_t> pack_card(const fs::path& folder) {
    Writer w(CARD);  // only used as a byte builder: the header is dropped below
    w.bytes.clear();
    std::error_code error;
    std::vector<fs::path> files;
    for (const auto& e : fs::directory_iterator(folder, error)) {
        if (e.path().extension() == ".gci") files.push_back(e.path());
    }
    w.u16(static_cast<uint16_t>(files.size()));
    for (const auto& f : files) {
        std::ifstream in(f, std::ios::binary);
        std::vector<char> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        w.str(f.filename().string());
        w.u32(static_cast<uint32_t>(data.size()));
        w.raw(data.data(), data.size());
    }
    return w.bytes;
}

bool unpack_card(const std::vector<uint8_t>& blob, const fs::path& folder) {
    std::error_code error;
    fs::remove_all(folder, error);
    fs::create_directories(folder, error);
    Reader r(blob.data(), blob.size());
    const uint16_t count = r.u16();
    for (uint16_t i = 0; i < count && r.ok; ++i) {
        const std::string name = r.str();
        const uint32_t size = r.u32();
        std::vector<uint8_t> data(size);
        if (!r.take(data.data(), size) || name.find_first_of("/\\:") != std::string::npos) return false;
        std::ofstream out(folder / name, std::ios::binary);
        out.write(reinterpret_cast<const char*>(data.data()), size);
    }
    return r.ok;
}

// ---------------------------------------------------------------- handshake

// The host waits for its guests: each says HELLO, gets WELCOME and the host's memory card (chunk by
// chunk, every guest at once), then says READY. When every expected guest is ready (or, started
// from the lobby, 30 s have passed and at least one is), START tells each its final player number
// and how many play.
bool host_handshake(const ConnectOptions& o, session::Settings& settings, const fs::path& card_folder) {
    std::vector<sockaddr_in> peers;
    for (const auto& p : o.peers) {
        const auto colon = p.rfind(':');
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(static_cast<uint16_t>(std::atoi(p.c_str() + colon + 1)));
        if (colon != std::string::npos && inet_pton(AF_INET, p.substr(0, colon).c_str(), &a.sin_addr) == 1) peers.push_back(a);
    }
    const unsigned expected = o.players >= 2 ? std::min(o.players, MAX_PLAYERS) - 1
                              : !peers.empty() ? std::min<unsigned>(static_cast<unsigned>(peers.size()), MAX_PLAYERS - 1)
                                               : 1;
    runtime_log::info("netplay", "hosting on UDP port %u: waiting for %u player(s) to join...", o.port, expected);
    Clock::time_point punched{};
    const std::vector<uint8_t> card = pack_card(card_folder);
    std::array<uint8_t, 2048> buffer;
    sockaddr_storage from{};
    int from_size = 0;
    const auto started = Clock::now();
    auto send_chunk = [&](Link& l) {
        if (l.card_offset == 0) {
            Writer welcome(WELCOME);
            welcome.u8(settings.fast_board_movement ? 1 : 0);
            welcome.u64(settings.boot_date);
            welcome.u8(static_cast<uint8_t>(l.player));
            welcome.u8(static_cast<uint8_t>(g.delay));
            welcome.u32(static_cast<uint32_t>(card.size()));
            send_to(l, welcome);
        }
        l.card_chunk = std::min(CARD_CHUNK, card.size() - l.card_offset);  // the last one is empty
        Writer chunk(CARD);
        chunk.u32(static_cast<uint32_t>(l.card_offset));
        chunk.u16(static_cast<uint16_t>(l.card_chunk));
        chunk.raw(card.data() + l.card_offset, l.card_chunk);
        send_to(l, chunk);
        l.card_sent = Clock::now();
    };
    for (;;) {
        pump_window();
        unsigned ready = 0;
        for (const auto& l : g.links) ready += l.ready ? 1 : 0;
        const bool all = ready >= expected;
        const bool enough_waited = !peers.empty() && ready > 0 && Clock::now() - started > HANDSHAKE_TIMEOUT;
        if (all || enough_waited) break;
        // Guests behind a router: send to them while waiting (opens this side's router for them).
        if (!peers.empty() && Clock::now() - punched > std::chrono::milliseconds(200)) {
            punched = Clock::now();
            const Writer hello_back(START);  // ignored by a guest before its welcome; opens the way
            for (const auto& a : peers) {
                sendto(g.socket.s, reinterpret_cast<const char*>(hello_back.bytes.data()),
                       static_cast<int>(hello_back.bytes.size()), 0, reinterpret_cast<const sockaddr*>(&a), sizeof(a));
            }
        }
        for (auto& l : g.links) {
            if (!l.card_done && Clock::now() - l.card_sent > std::chrono::milliseconds(200)) send_chunk(l);
        }
        const int n = g.socket.receive(buffer.data(), static_cast<int>(buffer.size()), &from, &from_size);
        if (n == 0) {
            nap();
            continue;
        }
        Reader r(buffer.data(), n);
        Type type;
        if (!our_packet(r, type)) continue;
        Link* l = link_from(from);
        if (type == HELLO && l == nullptr) {
            const uint64_t their_build = r.u64();
            const std::string their_disc = r.str();
            const char* why = their_build != build_id() ? "a different build of the game (everyone needs the same update)"
                              : their_disc != o.disc_id ? "a different game disc"
                              : g.links.size() >= expected ? "the match is full"
                                                           : nullptr;
            if (why != nullptr) {
                Writer w(REFUSE);
                w.str(why);
                g.socket.send_to(w, from, from_size);
                runtime_log::warning("netplay", "refused %s: %s", describe(from).c_str(), why);
                continue;
            }
            Link added;
            added.address = from;
            added.address_size = from_size;
            added.player = static_cast<unsigned>(g.links.size()) + 1;
            // The lobby's numbering: the guest's place in the --peer list (the same address and
            // port: the match uses the lobby's socket).
            added.order = 100 + static_cast<unsigned>(g.links.size());
            const auto* in = reinterpret_cast<const sockaddr_in*>(&from);
            for (size_t i = 0; i < peers.size(); ++i) {
                if (peers[i].sin_port == in->sin_port && peers[i].sin_addr.s_addr == in->sin_addr.s_addr) {
                    added.order = static_cast<unsigned>(i);
                }
            }
            g.links.push_back(added);
            runtime_log::info("netplay", "a player joined from %s", describe(from).c_str());
            send_chunk(g.links.back());
        } else if (type == CARD_ACK && l != nullptr && !l->card_done && r.u32() == l->card_offset) {
            if (l->card_chunk == 0) {
                l->card_done = true;  // the empty last chunk marks the end
            } else {
                l->card_offset += l->card_chunk;
                send_chunk(*l);
            }
        } else if (type == READY && l != nullptr && l->card_done && !l->ready) {
            l->ready = true;
            runtime_log::info("netplay", "player %u is ready", l->player + 1);
        }
    }
    // Only the ready guests play, numbered 2, 3, 4 in the lobby's order (else the order they came).
    std::erase_if(g.links, [](const Link& l) { return !l.ready; });
    std::stable_sort(g.links.begin(), g.links.end(), [](const Link& a, const Link& b) { return a.order < b.order; });
    g.players = 1 + static_cast<unsigned>(g.links.size());
    for (size_t i = 0; i < g.links.size(); ++i) {
        g.links[i].player = static_cast<unsigned>(i) + 1;
        g.links[i].last_heard = Clock::now();
    }
    for (int i = 0; i < 5; ++i) {
        for (auto& l : g.links) {
            Writer start(START);
            start.u8(static_cast<uint8_t>(g.players));
            start.u8(static_cast<uint8_t>(l.player));
            send_to(l, start);
        }
    }
    return true;
}

bool guest_handshake(const ConnectOptions& o, session::Settings& settings, fs::path& card_folder) {
    runtime_log::info("netplay", "joining %s:%u ...", o.address.c_str(), o.port);
    if (!g.socket.set_peer(o.address, o.port)) {
        runtime_log::error("netplay", "unknown address %s", o.address.c_str());
        return false;
    }
    Link host;
    host.address = g.socket.peer;
    host.address_size = g.socket.peer_size;
    host.player = 0;
    g.links.push_back(host);
    Writer hello(HELLO);
    hello.u64(build_id());
    hello.str(o.disc_id);
    std::array<uint8_t, 2048> buffer;
    sockaddr_storage from{};
    int from_size = 0;
    std::vector<uint8_t> card;
    uint32_t card_size = 0;
    bool welcomed = false;
    bool card_done = false;
    const auto started = Clock::now();
    Clock::time_point sent{};
    for (;;) {
        pump_window();
        // Once ready, the others may still be loading the card: wait longer.
        if (Clock::now() - started > HANDSHAKE_TIMEOUT * (card_done ? 3 : 1)) {
            runtime_log::error("netplay", "no answer from %s:%u (is the host running and the address right?)",
                               o.address.c_str(), o.port);
            return false;
        }
        if (Clock::now() - sent > std::chrono::milliseconds(300)) {
            if (!welcomed) g.socket.send(hello);
            if (card_done) g.socket.send(Writer(READY));
            sent = Clock::now();
        }
        const int n = g.socket.receive(buffer.data(), static_cast<int>(buffer.size()), &from, &from_size);
        if (n == 0) {
            nap();
            continue;
        }
        Reader r(buffer.data(), n);
        Type type;
        if (!our_packet(r, type)) continue;
        if (type == REFUSE) {
            runtime_log::error("netplay", "the host refused: %s", r.str().c_str());
            return false;
        }
        if (type == WELCOME && !welcomed) {
            settings.fast_board_movement = r.u8() != 0;
            settings.boot_date = r.u64();
            g.local = r.u8();
            g.delay = r.u8();
            card_size = r.u32();
            welcomed = r.ok;
            runtime_log::info("netplay", "welcomed (input delay %u frames, card %u bytes)", g.delay, card_size);
        } else if (type == CARD && welcomed) {
            const uint32_t offset = r.u32();
            const uint16_t len = r.u16();
            if (offset == card.size() && r.ok && !card_done) {  // the next chunk (repeats are only acknowledged)
                std::vector<uint8_t> data(len);
                r.take(data.data(), len);
                card.insert(card.end(), data.begin(), data.end());
                if (len == 0) {
                    card_done = card.size() == card_size;
                    card_folder = session::folder().parent_path() / "Received" / "USA" / "Card A";
                    if (!card_done || !unpack_card(card, card_folder)) {
                        runtime_log::error("netplay", "the host's memory card arrived damaged");
                        return false;
                    }
                    g.socket.send(Writer(READY));
                }
            }
            if (offset <= card.size()) {
                Writer ack(CARD_ACK);
                ack.u32(offset);
                g.socket.send(ack);
            }
        } else if ((type == START || type == INPUT) && card_done) {
            unsigned players, me;
            if (type == START) {
                players = r.u8();
                me = r.u8();
            } else {
                r.u8();  // sender
                me = r.u8();
                players = r.u8();
            }
            // (An empty START is only the host opening its router.)
            if (!r.ok || players < 2 || players > MAX_PLAYERS || me == 0 || me >= players) continue;
            g.players = players;
            g.local = me;
            return true;
        }
    }
}

// ---------------------------------------------------------------- lockstep

// Test: MP5_NETPLAY_ONE_WAY_SYNC=1 = only the PC ahead corrects (the first time sync), to compare.

// ---- Rollback (MP5_NETPLAY_ROLLBACK=<frames>, docs/NETPLAY_PLAN.md "Rollback") ----
// Instead of waiting for another player's input, the game plays on with a guess (their last
// known input) for up to <frames> frames. When their real input arrives and differs from the
// guess, the game goes back to a frame boundary before it (save_state's rollback ring) and plays
// the frames again silently with the real inputs. Every PC still ends with the same frames.
struct Rollback {
    unsigned max = 0;  // 0: off (lockstep)
    std::map<uint64_t, PADStatus> used[MAX_PLAYERS];  // what the game got for each remote player
    uint64_t checked[MAX_PLAYERS] = {};               // frames compared with the real input so far
    uint64_t boundary = 0;                            // frame boundaries (present_frame) so far
    std::map<uint64_t, uint64_t> frame_at;            // boundary -> g.frame there
    uint64_t resim_target = 0;                        // replaying until g.frame reaches this
    bool just_loaded = false;
    uint64_t verify_wrong = 0;  // MP5_NETPLAY_ROLLBACK_VERIFY: the frame the last rollback fixed
    // Stats (per second in netplay.log)
    unsigned rollbacks = 0, replayed = 0, deepest = 0, too_deep = 0, predicted = 0;
};
Rollback rb;

bool same_input(PADStatus a, PADStatus b) {
    a.err = b.err = PAD_ERR_NONE;
    return a.button == b.button && a.stickX == b.stickX && a.stickY == b.stickY && a.substickX == b.substickX &&
           a.substickY == b.substickY && a.triggerL == b.triggerL && a.triggerR == b.triggerR &&
           a.analogA == b.analogA && a.analogB == b.analogB;
}

// Every frame up to here has every player's real input (no guesses left before it).
uint64_t confirmed_through() {
    uint64_t through = g.frame;
    for (unsigned p = 0; p < g.players; ++p) {
        if (p == g.local) continue;
        if (g.end_frame[p] != 0 && g.newest[p] >= g.end_frame[p]) continue;
        through = std::min(through, g.newest[p]);
    }
    return through;
}

// Player p's input for frame f as the game should get it now: the real one, or the guess.
PADStatus input_for(unsigned p, uint64_t f) {
    if (g.end_frame[p] != 0 && f > g.end_frame[p]) return PADStatus{};
    if (const auto it = g.inputs[p].find(f); it != g.inputs[p].end()) return it->second;
    ++rb.predicted;
    // The guess: their newest real input (buttons held stay held, the stick stays where it was).
    if (const auto it = g.inputs[p].find(g.newest[p]); it != g.inputs[p].end()) return it->second;
    return PADStatus{};
}

bool one_way_sync() {
    static const bool on = [] {
        const char* v = std::getenv("MP5_NETPLAY_ONE_WAY_SYNC");
        return v != nullptr && v[0] == '1';
    }();
    return on;
}

// The newest frame this PC can send for player p: its own scheduled input, or what has arrived.
uint64_t newest_known(unsigned p) { return p == g.local ? g.frame + g.delay : g.newest[p]; }

// INPUT: sender, receiver, players, paused players (bits), then blocks of inputs (player, the
// frame they left or 0, first frame, count, statuses: the last 8 frames again each time), the
// sender's newest memory hash, and the timing of this link.
void send_inputs_to(Link& l, bool paused) {
    Writer w(INPUT);
    w.u8(static_cast<uint8_t>(g.local));
    w.u8(static_cast<uint8_t>(l.player));
    w.u8(static_cast<uint8_t>(g.players));
    uint8_t paused_mask = paused ? static_cast<uint8_t>(1u << g.local) : 0;
    for (unsigned p = 0; p < g.players; ++p) {
        if (p != g.local && g.player_paused[p]) paused_mask |= static_cast<uint8_t>(1u << p);
    }
    w.u8(paused_mask);
    // A guest sends its own input; the host sends everyone's but the receiver's.
    std::vector<unsigned> blocks;
    if (is_host()) {
        for (unsigned p = 0; p < g.players; ++p) {
            if (p != l.player) blocks.push_back(p);
        }
    } else {
        blocks.push_back(g.local);
    }
    w.u8(static_cast<uint8_t>(blocks.size()));
    for (const unsigned p : blocks) {
        const uint64_t newest = newest_known(p);
        const uint64_t first = newest >= INPUTS_PER_PACKET ? newest - INPUTS_PER_PACKET + 1 : 1;
        w.u8(static_cast<uint8_t>(p));
        w.u32(static_cast<uint32_t>(g.end_frame[p]));
        w.u32(static_cast<uint32_t>(first));
        w.u8(static_cast<uint8_t>(newest >= first ? newest - first + 1 : 0));
        for (uint64_t f = first; f <= newest; ++f) {
            const auto it = g.inputs[p].find(f);
            put_status(w, it != g.inputs[p].end() ? it->second : PADStatus{});
        }
    }
    // The newest hash of a frame played with real inputs only (a guessed frame may still change).
    auto latest = g.my_hashes.upper_bound(confirmed_through());
    latest = latest == g.my_hashes.begin() ? g.my_hashes.end() : std::prev(latest);
    w.u32(latest != g.my_hashes.end() ? static_cast<uint32_t>(latest->first) : 0);
    w.u64(latest != g.my_hashes.end() ? latest->second : 0);
    // Timing: our frame, when this leaves, and their newest send time with how long ago it arrived
    // (they get the round trip from it), and our frame advantage over them.
    w.u32(static_cast<uint32_t>(g.frame));
    w.u32(now_ms());
    w.u32(l.sent_ms);
    const auto held_for = l.sent_heard == Clock::time_point{}
                              ? 0
                              : std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - l.sent_heard).count();
    w.u16(static_cast<uint16_t>(std::min<int64_t>(held_for, 60000)));
    w.u16(static_cast<uint16_t>(static_cast<int16_t>(std::clamp(l.advantage * 100.0, -30000.0, 30000.0))));
    send_to(l, w);
}

void send_inputs(bool paused) {
    for (auto& l : g.links) {
        if (!l.gone) send_inputs_to(l, paused);
    }
    g.last_sent = Clock::now();
    g.relay_due = false;
}

void check_desync() {
    for (auto& l : g.links) {
        if (l.desync_reported || l.hash_frame == 0 || l.hash_frame > confirmed_through()) continue;
        const auto it = g.my_hashes.find(l.hash_frame);
        if (it == g.my_hashes.end()) continue;
        if (it->second != l.hash) {
            l.desync_reported = true;
            runtime_log::error("netplay", "DESYNC: game memory differs from player %u's at frame %llu", l.player + 1,
                               static_cast<unsigned long long>(l.hash_frame));
            // Also where a player's PC keeps it (the console is not saved by a normal install) and
            // on screen, so a real-network test shows whether the games stayed the same.
            log_line("DESYNC: game memory differs from player %u's at frame %llu", l.player + 1,
                     static_cast<unsigned long long>(l.hash_frame));
            set_message("Out of sync with Player " + std::to_string(l.player + 1));
        }
    }
}

// Player p plays no more: their input ends at `last` (every PC uses the same frame: the host
// decides it and tells the guests).
void end_player(unsigned p, uint64_t last, bool said_goodbye) {
    if (p >= g.players || p == g.local || g.end_frame[p] != 0) return;
    g.end_frame[p] = std::max<uint64_t>(last, 1);
    runtime_log::warning("netplay", "player %u is out of the match (%s; their input ends at frame %llu)", p + 1,
                         said_goodbye ? "left" : "stopped answering", static_cast<unsigned long long>(g.end_frame[p]));
    set_message("Player " + std::to_string(p + 1) + (said_goodbye ? " left the match" : " lost the connection"));
}

// A link went quiet or said goodbye.
void link_gone(Link& l, bool said_goodbye) {
    if (l.gone) return;
    l.gone = true;
    if (is_host()) {
        end_player(l.player, g.newest[l.player], said_goodbye);
        g.relay_due = true;  // the others learn the frame it ends at
        bool anyone = false;
        for (const auto& other : g.links) anyone |= !other.gone;
        if (!anyone) {
            g.over = true;
            g.over_left = said_goodbye;
            g.over_player = l.player;
        }
    } else {
        // Without the host nothing more arrives: everyone else's input ends where it is.
        for (unsigned p = 0; p < g.players; ++p) {
            if (p != g.local && g.end_frame[p] == 0) g.end_frame[p] = std::max<uint64_t>(g.newest[p], 1);
        }
        runtime_log::warning("netplay", "the host %s", said_goodbye ? "left the match" : "stopped answering");
        g.over = true;
        g.over_left = said_goodbye;
        g.over_player = 0;
    }
}

void receive_all() {
    g.socket.pump_held();
    std::array<uint8_t, 2048> buffer;
    sockaddr_storage from{};
    int from_size = 0;
    for (;;) {
        const int n = g.socket.receive(buffer.data(), static_cast<int>(buffer.size()), &from, &from_size);
        if (n == 0) break;
        Reader r(buffer.data(), n);
        Type type;
        if (!our_packet(r, type)) continue;
        Link* l = link_from(from);
        if (l == nullptr || l->gone) continue;
        if (type == BYE) {
            link_gone(*l, true);
            continue;
        }
        if (type != INPUT) continue;
        l->last_heard = Clock::now();
        const unsigned sender = r.u8();
        r.u8();  // receiver (this PC)
        r.u8();  // players
        const unsigned paused_mask = r.u8();
        const unsigned block_count = r.u8();
        if (!r.ok || sender != l->player) continue;
        l->paused = (paused_mask >> sender) & 1;
        if (is_host()) {
            g.player_paused[sender] = l->paused;
        } else {
            for (unsigned p = 0; p < g.players; ++p) {
                if (p != g.local) g.player_paused[p] = (paused_mask >> p) & 1;
            }
        }
        for (unsigned b = 0; b < block_count && r.ok; ++b) {
            const unsigned p = r.u8();
            const uint64_t end = r.u32();
            const uint64_t first = r.u32();
            const unsigned count = r.u8();
            // A guest's own input only from that guest; everything from the host.
            const bool accept = p < g.players && p != g.local && (!is_host() || p == sender);
            for (unsigned i = 0; i < count && r.ok; ++i) {
                const PADStatus s = get_status(r);
                if (r.ok && accept && (g.end_frame[p] == 0 || first + i <= g.end_frame[p])) g.inputs[p].emplace(first + i, s);
            }
            if (!accept || !r.ok) continue;
            const uint64_t before = g.newest[p];
            while (g.inputs[p].count(g.newest[p] + 1)) ++g.newest[p];
            if (is_host() && g.newest[p] != before) g.relay_due = true;
            if (!is_host() && end != 0) end_player(p, end, true);
        }
        const uint64_t hash_frame = r.u32();
        const uint64_t hash = r.u64();
        if (r.ok && hash_frame > l->hash_frame) {
            l->hash_frame = hash_frame;
            l->hash = hash;
        }
        const uint32_t their_frame = r.u32();
        const uint32_t their_sent = r.u32();
        const uint32_t echo = r.u32();
        const uint16_t echo_held = r.u16();
        const int16_t their_advantage = static_cast<int16_t>(r.u16());
        if (r.ok) {
            l->remote_advantage = their_advantage / 100.0;
            if (their_frame > l->frame) l->frame = their_frame;
            if (their_sent - l->sent_ms < 0x80000000u || l->sent_ms == 0) {
                l->sent_ms = their_sent;
                l->sent_heard = Clock::now();
            }
            if (echo != 0) {
                const double rtt = static_cast<double>(static_cast<int32_t>(now_ms() - echo) - echo_held);
                // A sample far above the usual is mostly a PC busy loading (the packet waited in
                // its socket), not the network: it counts only a little.
                const double weight = l->rtt_ms >= 0 && rtt > l->rtt_ms * 2 + 30 ? 0.01 : 0.1;
                if (rtt >= 0 && rtt < 5000) l->rtt_ms = l->rtt_ms < 0 ? rtt : l->rtt_ms * (1 - weight) + rtt * weight;
            }
        }
    }
    // The host passes new input on to the other guests at once (not a frame later).
    if (is_host() && g.relay_due && g.links.size() > 1) send_inputs(false);
}

// The first player whose input for this frame has not arrived, or -1.
int missing_player() {
    for (unsigned p = 0; p < g.players; ++p) {
        if (p == g.local) continue;
        if (g.end_frame[p] != 0 && g.frame > g.end_frame[p]) continue;
        if (g.newest[p] + rb.max < g.frame) return static_cast<int>(p);
    }
    return -1;
}

// Time sync. A guest and the host each correct half of the gap between them, a slice per frame (at
// most 4 ms, ~25%), so it closes without a visible hitch. With several guests the host follows the
// one furthest behind (it holds back if it is ahead of anyone) and catches up only when it is
// behind everyone (by the smallest gap).
void sync_time() {
    bool any = false;
    double gap = 0;  // frames this PC is ahead (positive: hold back) or behind (negative: catch up)
    for (const auto& l : g.links) {
        if (l.gone || l.paused || !l.advantage_known) continue;
        const double ahead = (l.advantage - l.remote_advantage) / 2;
        gap = any ? std::max(gap, ahead) : ahead;
        any = true;
    }
    if (!any || std::abs(gap) <= 0.5) return;
    const double shift_ms = std::min(4.0, std::abs(gap) * (1000.0 / 60) / 8);
    const auto shift = std::chrono::nanoseconds(static_cast<int64_t>(shift_ms * 1e6));
    if (gap > 0) {
        game_clock::hold_back(shift);
        g.stats_held_ms += shift_ms;
    } else if (!one_way_sync()) {
        game_clock::catch_up(shift);
        g.stats_held_ms -= shift_ms;
    }
}

}  // namespace

bool connect(const ConnectOptions& o, session::Settings& settings, fs::path& card_folder) {
#ifdef _WIN32
    g.delay = std::clamp(o.delay, 0u, 30u);
    if (!g.socket.open(o.host ? o.port : o.bind_port)) {
        runtime_log::error("netplay", "could not open UDP port %u (already in use?)", o.host ? o.port : o.bind_port);
        return false;
    }
    bool ok;
    if (o.host) {
        g.local = 0;
        ok = host_handshake(o, settings, card_folder);
    } else {
        ok = guest_handshake(o, settings, card_folder);
    }
    g.connected = ok;
    for (auto& l : g.links) l.last_heard = Clock::now();
    if (ok) {
        std::error_code error;
        fs::create_directories(player_folder::path() / "Netplay", error);
        g.log = std::fopen((player_folder::path() / "Netplay" / "netplay.log").string().c_str(), "w");
        log_line("player %u of %u, input delay %u frames", g.local + 1, g.players, g.delay);
        runtime_log::info("netplay", "connected: player %u of %u, input delay %u frames", g.local + 1, g.players,
                          g.delay);
    }
    return ok;
#else
    return false;
#endif
}

bool connected() { return g.connected; }
unsigned local_player() { return g.local; }
unsigned player_count() { return g.connected ? g.players : 1; }

int local_controller_for_port(unsigned port) {
    if (!g.connected) return static_cast<int>(port);
    return port == g.local ? 0 : -1;
}

void exchange(PADStatus statuses[PAD_CHANMAX], uint32_t& rumble_ports) {
    if (!g.connected) return;
    ++g.frame;
    // Rollback: a frame played again takes the inputs it had (this PC's own) or now has (the
    // others'); nothing is sent, nobody is waited for.
    const bool replaying = game_clock::resimulating();
    // This PC's controller now plays `delay` frames from now. The first `delay` frames have no
    // input from anyone (the same idle controller on every PC).
    if (!replaying) {
        PADStatus mine = statuses[0];
        mine.err = PAD_ERR_NONE;
        g.inputs[g.local][g.frame + g.delay] = mine;
    }
    if (g.frame == 1) {
        // Rollback is on by default (6 frames, 100 ms of guessing); MP5_NETPLAY_ROLLBACK=0 is
        // lockstep. Each PC chooses for itself: it never changes the game, only the waiting.
        rb.max = rollback_window();
        if (rb.max != 0) {
            save_state::rollback_set_capacity(rb.max * 2 + 8);
            log_line("rollback on: guesses up to %u frames ahead", rb.max);
        }
        for (unsigned p = 0; p < g.players; ++p) {
            for (uint64_t f = 1; f <= g.delay; ++f) g.inputs[p].emplace(f, PADStatus{});
            if (p != g.local) {
                while (g.inputs[p].count(g.newest[p] + 1)) ++g.newest[p];
            }
        }
    }
    // Test of the desync check: MP5_NETPLAY_TEST_DESYNC=<frame> changes one byte of this PC's game
    // memory at that frame: the game's random seed (frand_seed), a real change to the game.
    static const uint64_t desync_test = [] {
        const char* v = std::getenv("MP5_NETPLAY_TEST_DESYNC");
        return v != nullptr && *v != 0 ? std::strtoull(v, nullptr, 10) : 0ull;
    }();
    if (g.frame == desync_test) {
        guest_memory::write8(0x8028889Bu, static_cast<uint8_t>(guest_memory::read8(0x8028889Bu) + 1));
        runtime_log::warning("netplay", "test: changed one byte of game memory at frame %llu",
                             static_cast<unsigned long long>(g.frame));
    }
    // The memory as this frame's input is read (the same moment on every PC).
    if (g.frame % HASH_EVERY_FRAMES == 0) {
        g.my_hashes[g.frame] = rules_hash();  // the game, not how each player displays it
        while (g.my_hashes.size() > 64) g.my_hashes.erase(g.my_hashes.begin());
    }
    // Test: MP5_NETPLAY_TEST_SLOW_LOADS=<factor> makes this PC a slower one: every frame that took
    // longer than 20 ms (scene loads) takes `factor` times as long: only the part beyond a
    // normal frame is stretched, and not right after a wait for the others.
    static const double slow_loads = [] {
        const char* v = std::getenv("MP5_NETPLAY_TEST_SLOW_LOADS");
        return v != nullptr && *v != 0 ? std::atof(v) : 0.0;
    }();
    if (!replaying && slow_loads > 1 && g.last_exchange != Clock::time_point{}) {
        const double took = std::chrono::duration<double, std::milli>(Clock::now() - g.last_exchange).count();
        if (took > 20 && g.last_wait_ms < 2) {
            std::this_thread::sleep_for(std::chrono::duration<double, std::milli>((took - 1000.0 / 60) * (slow_loads - 1)));
        }
    }
    if (!replaying) {
    send_inputs(false);

    // Wait for every other player's input for this frame (lockstep), or until it is at most
    // rb.max frames behind (rollback: the game guesses the rest).
    const auto waiting_since = Clock::now();
    if (g.last_exchange != Clock::time_point{}) {
        const double frame_ms = std::chrono::duration<double, std::milli>(waiting_since - g.last_exchange).count();
        g.stats_max_frame_ms = std::max(g.stats_max_frame_ms, frame_ms);
    }
    bool told = false;
    for (;;) {
        receive_all();
        const int waiting_for = missing_player();
        if (waiting_for < 0) break;
        if (Clock::now() - g.last_sent > RESEND_EVERY) send_inputs(false);
        if (!told && Clock::now() - waiting_since > std::chrono::seconds(1)) {
            told = true;
            runtime_log::info("netplay", "waiting for player %d%s ...", waiting_for + 1,
                              g.player_paused[waiting_for] ? " (in the PC Settings menu)" : "");
        }
        for (auto& l : g.links) {
            if (!l.gone && Clock::now() - l.last_heard > DISCONNECT_AFTER) link_gone(l, false);
        }
        pump_window();
        nap();
    }
    check_desync();
    {
        const auto now = Clock::now();
        const double waited = std::chrono::duration<double, std::milli>(now - waiting_since).count();
        g.last_exchange = now;
        g.last_wait_ms = waited;
        ++g.stats_frames;
        for (auto& l : g.links) {
            if (l.gone) continue;
            // How many frames this PC is ahead of the other end (their newest frame plus the half trip).
            const double half_trip_frames = l.rtt_ms < 0 ? 0 : l.rtt_ms / 2 / (1000.0 / 60);
            const double advantage = static_cast<double>(g.frame) - (static_cast<double>(l.frame) + half_trip_frames);
            l.stats_advantage += advantage;
            if (l.rtt_ms >= 0 && l.frame > 0) {
                l.advantage = l.advantage_known ? l.advantage * 0.95 + advantage * 0.05 : advantage;
                l.advantage_known = true;
            }
        }
        sync_time();
        if (waited > 2.0) {
            ++g.stats_stalls;
            g.stats_stall_ms += waited;
            g.stats_max_stall_ms = std::max(g.stats_max_stall_ms, waited);
            if (waited > 8.0) log_line("frame %llu: waited %.1f ms for the others", (unsigned long long)g.frame, waited);
        }
        if (now - g.stats_since >= std::chrono::seconds(1)) {
            std::string per_link;
            for (auto& l : g.links) {
                char text[160];
                std::snprintf(text, sizeof(text), "; player %u: round trip %.1f ms, ahead by %.2f (sync %.2f)%s",
                              l.player + 1, l.rtt_ms, g.stats_frames ? l.stats_advantage / g.stats_frames : 0.0,
                              (l.advantage - l.remote_advantage) / 2, l.gone ? " gone" : "");
                per_link += text;
                l.stats_advantage = 0;
            }
            log_line("second: %u frames, %u stalls (%.0f ms, longest %.1f ms), slowest frame %.1f ms, held back %.0f ms "
                     "(negative = caught up), delay %u%s",
                     g.stats_frames, g.stats_stalls, g.stats_stall_ms, g.stats_max_stall_ms, g.stats_max_frame_ms,
                     g.stats_held_ms, g.delay, per_link.c_str());
            g.stats_since = now;
            g.stats_frames = g.stats_stalls = 0;
            g.stats_stall_ms = g.stats_max_stall_ms = g.stats_max_frame_ms = g.stats_held_ms = 0;
            if (rb.max != 0) {
                log_line("rollback: %u rollbacks, %u frames played again, deepest %u, %u inputs guessed, %u too deep",
                         rb.rollbacks, rb.replayed, rb.deepest, rb.predicted, rb.too_deep);
                rb.rollbacks = rb.replayed = rb.deepest = rb.predicted = rb.too_deep = 0;
            }
        }
    }
    }  // !replaying

    // Every PC gives the game the same controllers: player p on port p (a player who left: an idle
    // controller), the ports beyond the players unplugged.
    for (unsigned port = 0; port < PAD_CHANMAX; ++port) {
        PADStatus s{};
        if (port < g.players) {
            if (rb.max != 0 && port != g.local) {
                s = input_for(port, g.frame);
                rb.used[port][g.frame] = s;
            } else if (g.end_frame[port] == 0 || g.frame <= g.end_frame[port]) {
                const auto it = g.inputs[port].find(g.frame);
                if (it != g.inputs[port].end()) s = it->second;
            }
            s.err = PAD_ERR_NONE;
        } else {
            s.err = PAD_ERR_NO_CONTROLLER;
        }
        statuses[port] = s;
    }
    rumble_ports = (1u << g.players) - 1;  // what the game sees must match too
    // Forget what no packet can ask for any more.
    for (auto& per_player : g.inputs) {
        while (!per_player.empty() && per_player.begin()->first + 2 * INPUTS_PER_PACKET + rb.max < g.frame) {
            per_player.erase(per_player.begin());
        }
    }
    for (auto& per_player : rb.used) {
        while (!per_player.empty() && per_player.begin()->first + 2 * INPUTS_PER_PACKET + rb.max < g.frame) {
            per_player.erase(per_player.begin());
        }
    }
}

unsigned rollback_window() {
    if (const char* v = std::getenv("MP5_NETPLAY_ROLLBACK"); v != nullptr && *v != 0) {
        return std::min(8u, static_cast<unsigned>(std::strtoul(v, nullptr, 10)));
    }
    return 6;
}

uint64_t current_frame() { return g.frame; }
uint64_t confirmed_frame() { return g.connected ? confirmed_through() : g.frame; }

void frame_boundary() {
    if (!g.connected || rb.max == 0 || g.frame == 0) return;
    ++rb.boundary;
    if (game_clock::resimulating() && g.frame >= rb.resim_target) {
        aurora_host::set_resimulating(false);  // caught up: this boundary is where the rollback began
    }
    rb.frame_at[rb.boundary] = g.frame;
    while (rb.frame_at.size() > rb.max * 2 + 8) rb.frame_at.erase(rb.frame_at.begin());
    const uint32_t pi_before_save = processor_interface::pending_interrupts();
    const bool was_loading = rb.just_loaded;
    save_state::rollback_save(rb.boundary);
    if (std::getenv("MP5_NETPLAY_ROLLBACK_VERIFY") != nullptr &&
        (pi_before_save != processor_interface::pending_interrupts() || rb.just_loaded != was_loading)) {
        log_line("verify: boundary %llu frame %llu: interrupts %x before the save call, %x after (%s)",
                 (unsigned long long)rb.boundary, (unsigned long long)g.frame, pi_before_save,
                 processor_interface::pending_interrupts(), rb.just_loaded ? "a rollback landed" : "saved");
    }
    // MP5_NETPLAY_ROLLBACK_VERIFY=1: the state at each boundary, compared when a replay comes back
    // to it with the same inputs (before the wrong guess): which part came out different.
    static const bool verify = std::getenv("MP5_NETPLAY_ROLLBACK_VERIFY") != nullptr;
    if (verify) {
        static std::map<uint64_t, std::vector<std::pair<std::string, uint64_t>>> first;
        auto now = save_state::state_hashes();
        now.emplace_back("rules", rules_hash());
        now.emplace_back("pi", processor_interface::pending_interrupts());
        now.emplace_back("boundary", rb.boundary);
        now.emplace_back("main", XXH3_64bits(guest_memory::host_pointer(guest_memory::CACHED_MAIN_MEMORY_BASE,
                                                                        guest_memory::MAIN_MEMORY_SIZE),
                                             guest_memory::MAIN_MEMORY_SIZE));
        const bool compare = rb.just_loaded || (game_clock::resimulating() && g.frame < rb.verify_wrong);
        if (compare) {
            const auto was = first.find(g.frame);
            if (was != first.end()) {
                std::string diff;
                for (size_t i = 0; i < now.size() && i < was->second.size(); ++i) {
                    if (now[i].second != was->second[i].second) diff += " " + now[i].first;
                    if (now[i].first == "pi" || now[i].first == "boundary") {
                        char t[64];
                        std::snprintf(t, sizeof(t), "(%llx was %llx)", (unsigned long long)now[i].second,
                                      (unsigned long long)was->second[i].second);
                        diff += t;
                    }
                }
                log_line("verify: replayed frame %llu (wrong guess at %llu)%s%s", (unsigned long long)g.frame,
                         (unsigned long long)rb.verify_wrong, diff.empty() ? " matches" : " DIFFERS:", diff.c_str());
            }
        }
        first[g.frame] = now;  // the newest state of this frame (a replay's is the corrected one)
        while (first.size() > 64) first.erase(first.begin());
    }
    if (rb.just_loaded) {  // a rollback landed here: play the frames again from this boundary
        rb.just_loaded = false;
        return;
    }
    if (game_clock::resimulating()) return;

    // Did a guess turn out wrong? The earliest frame whose real input differs from what the game got.
    receive_all();
    uint64_t wrong = UINT64_MAX;
    for (unsigned p = 0; p < g.players; ++p) {
        if (p == g.local) continue;
        const uint64_t upto = std::min(g.newest[p], g.frame);
        for (uint64_t f = rb.checked[p] + 1; f <= upto; ++f) {
            const auto used = rb.used[p].find(f);
            if (used == rb.used[p].end()) continue;
            const PADStatus real = input_for(p, f);
            if (!same_input(used->second, real)) {
                wrong = std::min(wrong, f);
                break;
            }
        }
        rb.checked[p] = std::max(rb.checked[p], upto);
    }
    if (wrong == UINT64_MAX) return;

    // Back to the newest kept boundary before that frame, then forward again to this one.
    uint64_t back_to = 0;
    for (const auto& [boundary, frame] : rb.frame_at) {
        if (frame < wrong) back_to = boundary;
    }
    if (back_to == 0 || back_to == rb.boundary) {
        ++rb.too_deep;
        log_line("frame %llu: a guess for frame %llu was wrong, but it is no longer kept (desync likely)",
                 (unsigned long long)g.frame, (unsigned long long)wrong);
        return;
    }
    const uint64_t now_boundary = rb.boundary, now_frame = g.frame;
    const uint64_t depth = now_frame - rb.frame_at[back_to];
    static const bool trace = std::getenv("MP5_NETPLAY_ROLLBACK_TRACE") != nullptr;
    if (trace) {
        log_line("rollback at frame %llu (boundary %llu): guess for frame %llu wrong, back to boundary %llu (frame %llu)",
                 (unsigned long long)now_frame, (unsigned long long)now_boundary, (unsigned long long)wrong,
                 (unsigned long long)back_to, (unsigned long long)rb.frame_at[back_to]);
    }
    ++rb.rollbacks;
    rb.replayed += static_cast<unsigned>(depth);
    rb.deepest = std::max(rb.deepest, static_cast<unsigned>(depth));
    rb.resim_target = now_frame;
    rb.verify_wrong = wrong;
    rb.boundary = back_to;
    g.frame = rb.frame_at[back_to];
    rb.just_loaded = true;
    aurora_host::set_resimulating(true);
    if (!save_state::rollback_load(back_to)) {  // not kept after all: carry on (desync likely)
        rb.just_loaded = false;
        aurora_host::set_resimulating(false);
        rb.boundary = now_boundary;
        g.frame = now_frame;
        ++rb.too_deep;
    }
}


void leave() {
    if (!g.connected || g.over) return;
    for (int i = 0; i < 3; ++i) {  // three, in case one is lost
        for (auto& l : g.links) {
            if (!l.gone) send_to(l, Writer(BYE));
        }
    }
    g.over = true;
    g.over_told = true;
}

bool take_disconnect(std::string& title, std::string& text) {
    if (!g.connected || !g.over || g.over_told) return false;
    g.over_told = true;
    const bool host_gone = !is_host();
    if (host_gone) {
        title = "Host disconnected";
        text = g.over_left ? "The host left the online match." : "The connection to the host was lost.";
    } else if (g.players > 2) {
        title = "Everyone left";
        text = "Every other player has left the online match.";
    } else {
        title = "Player " + std::to_string(g.over_player + 1) + " disconnected";
        text = g.over_left ? "They left the online match." : "The connection was lost.";
    }
    text += " The match has ended: reset to play on your own, or quit.";
    return true;
}

std::string last_message(double* age_seconds) {
    if (g.message.empty()) return {};
    if (age_seconds != nullptr) *age_seconds = std::chrono::duration<double>(Clock::now() - g.message_at).count();
    return g.message;
}

void keep_alive(bool paused) {
    if (!g.connected || g.over) return;
    receive_all();
    if (Clock::now() - g.last_sent > std::chrono::milliseconds(100)) send_inputs(paused);
    for (auto& l : g.links) {
        // A long menu visit on their side is fine.
        if (!l.gone && Clock::now() - l.last_heard > DISCONNECT_AFTER * 6) link_gone(l, false);
    }
}

}  // namespace netplay
