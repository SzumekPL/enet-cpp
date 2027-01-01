#undef NDEBUG // asserts run in Release too
#include <enet.hpp>

#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <map>
#include <random>
#ifdef _MSC_VER
#include <crtdbg.h>
#endif

// The wrapper talks to raw ENet in both roles, on 127.0.0.1 with ports from the system, and must send, receive and
// refuse the same. It differs from C on purpose in these places, each asserted in the function named after it:
//  1. badSends: channel 256 is refused. C takes the number modulo 256 and sends on channel 0.
//  2. settings: values out of range are refused. C changes the number of channels silently, and with an outgoing
//     bandwidth over 4 MB/s its arithmetic overflows and it drops unreliable messages that would fit.
//  3. addresses: " 1.2.3.4", "+1.2.3.4" and a text with a NUL inside are refused. C on Windows reads them as addresses.
//  4. waiting: service() sends again, pings and notices timeouts during its whole wait, and waits as long as it was
//     told. C does so only when something comes in, and a wait of 2^32 - 1 ms ends at once.
//  5. oldPeer: a Peer whose connection is over gives not_connected. In C the ENetPeer* is then the next connection.
//  6. endings: disconnect() while connecting is reported as Disconnected. C forgets the peer without an event.
//  7. hostGone: destroying the Host tells its peers. C tells nobody.
//  8. strangers: a client does not accept connections. C does, although enet_host_create says it does not.
//  9. notYetConnected: service() of a client that has sent nothing is not an error on Windows.
// 10. halfFilled: what a hostile peer leaves out of a message is zero. C hands out old memory of the program.
// 11. smallBehindLarge: a lost small message comes in while a large one is being received. In C it cannot, when the
//     large one is as large as allowed, and the connection breaks.
// 12. emptyAndCompressed: an empty message can be compressed. C reads through a null pointer.
// 13. droppedPieces: unreliable messages that lost a piece do not count for ever. In C they fill the limit of waiting
//     data, and then nothing more is received from this peer.
// 14. stuck: a hostile peer cannot make a connection that never ends. In C it keeps its place until the host is gone.

using namespace std::chrono_literals;
using enet::Address, enet::Delivery, enet::Host, enet::Input, enet::orThrow, enet::Peer, enet::Settings, enet::Timeout;
using Log = std::vector<std::string>;

static std::atomic<int> progress{0};

static std::error_code codeOf(const enet::Error& e) { return e.code; }
template <class T>
static bool failed(const enet::Result<T>& r, std::errc e)
{
    if (!r && r.error().code != e)
        std::fprintf(stderr, "unexpected: %s\n", r.error().message.c_str());
    return !r && codeOf(r.error()) == e && !r.error().message.empty();
}

static Address loopback(std::uint16_t port = 0) { return {"127.0.0.1", port}; }
static ENetAddress rawLoopback(std::uint16_t port = 0)
{
    ENetAddress a{};
    assert(enet_address_set_host_ip(&a, "127.0.0.1") == 0);
    a.port = port;
    return a;
}

static const char* const texts[] = {"connected ", "disconnected ", "received "};

// Raw ENet, used as its tutorial says.
struct Raw {
    ENetHost* host;
    ENetPeer* peer = nullptr; // of the newest connection
    enet_uint32 cameAs = 0;   // the flags of the newest message
    Log log;

    explicit Raw(bool server, const Settings& s = {})
    {
        const ENetAddress a = rawLoopback();
        host = enet_host_create(server ? &a : nullptr, s.maxPeers, s.channels, s.incomingBandwidth, s.outgoingBandwidth);
        assert(host);
        channels = s.channels;
        if (s.compress)
            assert(enet_host_compress_with_range_coder(host) == 0);
        if (s.checksum)
            host->checksum = enet_crc32;
    }
    Raw(const Raw&) = delete;
    Raw& operator=(const Raw&) = delete;
    ~Raw() { enet_host_destroy(host); }

    std::uint16_t port() const { return host->address.port; }
    void connect(std::uint16_t to, std::uint32_t data = 0)
    {
        const ENetAddress a = rawLoopback(to);
        peer = enet_host_connect(host, &a, channels, data);
        assert(peer);
    }
    int send(Input data, Delivery how = Delivery::Reliable, std::size_t channel = 0)
    {
        const enet_uint32 flags = how == Delivery::Reliable      ? ENET_PACKET_FLAG_RELIABLE
                                  : how == Delivery::Unsequenced ? ENET_PACKET_FLAG_UNSEQUENCED
                                  : how == Delivery::Unreliable  ? 0
                                                                 : ENET_PACKET_FLAG_UNRELIABLE_FRAGMENT;
        ENetPacket* p = enet_packet_create(data.data(), data.size(), flags);
        const int r = enet_peer_send(peer, static_cast<enet_uint8>(channel), p);
        if (r < 0)
            enet_packet_destroy(p);
        return r;
    }
    void disconnect(std::uint32_t code) { enet_peer_disconnect(peer, code); }
    void disconnectLater(std::uint32_t code) { enet_peer_disconnect_later(peer, code); }
    void disconnectNow(std::uint32_t code) { enet_peer_disconnect_now(peer, code); }

    void step(int wait = 1)
    {
        ENetEvent e;
        int r;
        for (; (r = enet_host_service(host, &e, static_cast<enet_uint32>(wait))) > 0; wait = 0) {
            std::string text = texts[e.type - 1];
            if (e.type == ENET_EVENT_TYPE_RECEIVE) {
                text += std::to_string(e.channelID) + ' ';
                text.append(reinterpret_cast<const char*>(e.packet->data), e.packet->dataLength);
                cameAs = e.packet->flags;
                enet_packet_destroy(e.packet);
            } else {
                text += std::to_string(e.data);
            }
            if (e.type == ENET_EVENT_TYPE_CONNECT)
                peer = e.peer;
            log.push_back(std::move(text));
        }
        assert(r == 0);
    }

private:
    std::size_t channels;
};

// The same with the wrapper.
struct Cpp {
    Host host;
    Peer peer;
    Log log;
    std::vector<enet::Event> events;

    explicit Cpp(bool server, const Settings& s = {}) : host(orThrow(server ? Host::server(loopback(), s) : Host::client(s))) {}

    std::uint16_t port() const { return host.address().port; }
    void connect(std::uint16_t to, std::uint32_t data = 0) { peer = orThrow(host.connect(loopback(to), data)); }
    int send(Input data, Delivery how = Delivery::Reliable, std::size_t channel = 0)
    {
        return peer.send(data, how, channel) ? 0 : -1;
    }
    void disconnect(std::uint32_t code) { peer.disconnect(code); }
    void disconnectLater(std::uint32_t code) { peer.disconnectLater(code); }
    void disconnectNow(std::uint32_t code) { peer.disconnectNow(code); }

    void step(int wait = 1)
    {
        for (; auto e = orThrow(host.service(Timeout(wait))); wait = 0) {
            std::string text = texts[e->index()];
            if (const auto* c = std::get_if<enet::Connected>(&*e)) {
                text += std::to_string(c->data);
                peer = c->peer;
            } else if (const auto* d = std::get_if<enet::Disconnected>(&*e)) {
                text += std::to_string(d->code);
            } else {
                const auto& r = std::get<enet::Received>(*e);
                text += std::to_string(r.channel) + ' ' + std::string(r.data.text());
                assert(r.data.size() == r.data.bytes().size() && r.data.size() == r.data.text().size());
            }
            log.push_back(std::move(text));
            events.push_back(std::move(*e));
        }
    }
};

// Lets all sides work until done(). A wait that never ends is stopped in main().
template <class Done, class... Sides>
static void pump(Done done, Sides&... sides)
{
    while (!done())
        (sides.step(), ...);
}
// Lets them work for a while, to see that something does not happen.
template <class... Sides>
static void pumpFor(Timeout time, Sides&... sides)
{
    const auto end = std::chrono::steady_clock::now() + time;
    pump([&] { return std::chrono::steady_clock::now() >= end; }, sides...);
}
template <class Server, class Client>
static void connectPair(Server& server, Client& client, std::uint32_t data = 0)
{
    const auto s = server.log.size(), c = client.log.size();
    client.connect(server.port(), data);
    pump([&] { return server.log.size() > s && client.log.size() > c; }, server, client);
    assert(server.log[s] == "connected " + std::to_string(data) && client.log[c] == "connected 0");
}

// One datagram from the port of a connected raw client, as if its ENet had made it: hostile, but well addressed.
template <class Command>
static void inject(Raw& from, const Command& command, std::string_view data, bool withTime = true)
{
    ENetProtocolHeader h;
    h.peerID = ENET_HOST_TO_NET_16(static_cast<enet_uint16>(from.peer->outgoingPeerID | from.peer->outgoingSessionID << 12 |
                                                            (withTime ? ENET_PROTOCOL_HEADER_FLAG_SENT_TIME : 0)));
    h.sentTime = 0;
    std::string bytes(reinterpret_cast<const char*>(&h), withTime ? sizeof h : sizeof h.peerID);
    bytes.append(reinterpret_cast<const char*>(&command), sizeof command).append(data);
    ENetBuffer b;
    b.data = bytes.data();
    b.dataLength = bytes.size();
    assert(enet_socket_send(from.host->socket, &from.peer->address, &b, 1) == static_cast<int>(bytes.size()));
}

static constexpr int acknowledge = ENET_PROTOCOL_COMMAND_FLAG_ACKNOWLEDGE;

static ENetProtocolSendFragment fragment(int start, int number, int count, int total, int size)
{
    ENetProtocolSendFragment f{};
    f.header.command = ENET_PROTOCOL_COMMAND_SEND_FRAGMENT | acknowledge;
    f.header.reliableSequenceNumber = ENET_HOST_TO_NET_16(static_cast<enet_uint16>(start + number));
    f.startSequenceNumber = ENET_HOST_TO_NET_16(static_cast<enet_uint16>(start));
    f.dataLength = ENET_HOST_TO_NET_16(static_cast<enet_uint16>(size));
    f.fragmentCount = ENET_HOST_TO_NET_32(static_cast<enet_uint32>(count));
    f.fragmentNumber = ENET_HOST_TO_NET_32(static_cast<enet_uint32>(number));
    f.totalLength = ENET_HOST_TO_NET_32(static_cast<enet_uint32>(total));
    return f;
}

// ---------------------------------------------------------------------------------------------------------------------

template <class From, class To>
static void sendAndSee(From& from, To& to, const std::string& data, Delivery how, std::size_t channel)
{
    const std::string expected = "received " + std::to_string(channel) + ' ' + data;
    to.log.push_back("nothing yet"); // the one before may have been the same
    while (to.log.back() != expected) { // an unreliable one may be dropped by ENet: send it again
        assert(from.send(data, how, channel) == 0);
        const auto again = std::chrono::steady_clock::now() + (how == Delivery::Reliable ? Timeout(1h) : Timeout(100));
        while (to.log.back() != expected && std::chrono::steady_clock::now() < again) {
            from.step(0);
            to.step();
        }
    }
}

// What ENet makes of it: a message in pieces is sent reliably, except as UnreliableFragments.
static enet_uint32 flagsOf(Delivery how, bool pieces)
{
    if (how == Delivery::UnreliableFragments)
        return pieces ? ENET_PACKET_FLAG_UNRELIABLE_FRAGMENT : 0;
    return how == Delivery::Reliable || pieces ? ENET_PACKET_FLAG_RELIABLE : how == Delivery::Unsequenced ? ENET_PACKET_FLAG_UNSEQUENCED : 0;
}

template <class Server, class Client>
static void conversation(const Settings& s)
{
    Server server(true, s);
    Client client(false, s);
    connectPair(server, client, 4'000'000'000u);
    std::string big;
    std::mt19937 random(7);
    for (int i = 0; i < 100'000; ++i)
        big += static_cast<char>(random() % 7 * 40); // 0 too
    // 0 bytes; the last size in one datagram and the first in two, without and with the checksum; many pieces.
    for (const std::size_t size : {0, 1, 1000, 1359, 1360, 1361, 1364, 1365, 5000, 90'000}) {
        if (size == 0 && s.compress && (std::is_same_v<Server, Raw> || std::is_same_v<Client, Raw>))
            continue; // C crashes, see emptyAndCompressed
        for (const auto how : {Delivery::Reliable, Delivery::Unreliable, Delivery::Unsequenced, Delivery::UnreliableFragments})
            for (std::size_t channel = 0; channel < s.channels; ++channel) {
                const enet_uint32 flags = flagsOf(how, size > (s.checksum ? 1360u : 1364u));
                const auto start = static_cast<std::size_t>(how) * 10 + channel; // a different text each time
                sendAndSee(client, server, big.substr(start, size), how, channel);
                sendAndSee(server, client, big.substr(start + 5, size), how, channel);
                if constexpr (std::is_same_v<Server, Raw>)
                    assert(server.cameAs == flags);
                if constexpr (std::is_same_v<Client, Raw>)
                    assert(client.cameAs == flags);
            }
    }
    client.disconnect(3'000'000'000u);
    pump([&] { return server.log.back() == "disconnected 3000000000" && client.log.back() == "disconnected 0"; }, server, client);
}

static void conversations()
{
    Settings s;
    s.channels = 3;
    conversation<Raw, Raw>(s);
    conversation<Raw, Cpp>(s);
    conversation<Cpp, Raw>(s);
    conversation<Cpp, Cpp>(s);
    s.channels = 2;
    s.compress = true;
    conversation<Raw, Cpp>(s);
    conversation<Cpp, Raw>(s);
    conversation<Cpp, Cpp>(s);
    s.checksum = true;
    conversation<Raw, Cpp>(s);
    conversation<Cpp, Raw>(s);
    s.compress = false;
    conversation<Cpp, Cpp>(s);
}

static void badSends()
{
    Settings s;
    s.channels = 2;
    s.maxMessageSize = 3000;
    Raw server(true, s), rawClient(false, s);
    rawClient.host->maximumPacketSize = 3000;
    Cpp client(false, s);

    // Before the connection is ready.
    client.connect(server.port());
    rawClient.connect(server.port());
    assert(rawClient.send("x") == -1 && failed(client.peer.send("x"), std::errc::not_connected) && !client.peer.connected());
    pump([&] { return server.log.size() == 2 && client.log.size() == 1 && rawClient.log.size() == 1; }, server, client, rawClient);
    assert(client.peer.connected() && orThrow(client.peer.channels()) == 2);

    const std::string tooBig(3001, 'x');
    for (const auto how : {Delivery::Reliable, Delivery::Unreliable, Delivery::Unsequenced, Delivery::UnreliableFragments}) {
        assert(rawClient.send("x", how, 2) == -1 && failed(client.peer.send("x", how, 2), std::errc::invalid_argument));
        assert(rawClient.send(tooBig, how) == -1 && failed(client.peer.send(tooBig, how), std::errc::message_size));
        // Both at once: any error, but nothing is sent.
        assert(rawClient.send(tooBig, how, 200) == -1 && !client.peer.send(tooBig, how, 200));
    }
    assert(failed(client.host.broadcast("x", Delivery::Reliable, 2), std::errc::invalid_argument));
    assert(failed(client.host.broadcast(tooBig), std::errc::message_size));

    const auto before = server.log.size();
    assert(failed(client.peer.send("x", Delivery::Reliable, 256), std::errc::invalid_argument)); // on purpose
    assert(failed(client.peer.send("x", Delivery::Reliable, static_cast<std::size_t>(-1)), std::errc::invalid_argument));
    assert(rawClient.send("C", Delivery::Reliable, 256) == 0);
    assert(client.send(std::string(3000, 'y')) == 0); // exactly the limit
    pump([&] { return server.log.size() == before + 2; }, server, client, rawClient);
    assert(server.log[before] == "received 0 C" || server.log[before + 1] == "received 0 C");

    client.peer.disconnectLater(1); // closing: nothing more is taken
    enet_peer_disconnect_later(rawClient.peer, 1);
    assert(rawClient.send("x") == -1 && failed(client.peer.send("x"), std::errc::not_connected));
    pump([&] { return client.log.size() == 2; }, server, client);
    assert(failed(client.peer.send("x"), std::errc::not_connected)); // over
}

static void settings()
{
    const auto refused = [](auto change) {
        Settings s;
        change(s);
        return failed(Host::client(s), std::errc::invalid_argument) && failed(Host::server(loopback(), s), std::errc::invalid_argument);
    };
    const auto accepted = [](auto change) {
        Settings s;
        change(s);
        return Host::client(s) && Host::server(loopback(), s);
    };
    assert(!enet_host_create(nullptr, 4096, 1, 0, 0)); // the same limit as C
    assert(refused([](Settings& s) { s.maxPeers = 4096; }) && accepted([](Settings& s) { s.maxPeers = 4095; }));
    assert(refused([](Settings& s) { s.maxPeers = 0; }) && accepted([](Settings& s) { s.maxPeers = 1; }));
    assert(refused([](Settings& s) { s.maxPeers = static_cast<std::size_t>(-1); }));
    assert(refused([](Settings& s) { s.channels = 256; }) && accepted([](Settings& s) { s.channels = 255; }));
    assert(refused([](Settings& s) { s.channels = 0; }));
    ENetHost* clipped = enet_host_create(nullptr, 1, 256, 0, 0);
    assert(clipped && clipped->channelLimit == 255);
    enet_host_destroy(clipped);
    assert(refused([](Settings& s) { s.maxMessageSize = 0; }) && accepted([](Settings& s) { s.maxMessageSize = 1; }));
    assert(refused([](Settings& s) { s.maxMessageSize = (32u << 20) + 1; }) && accepted([](Settings& s) { s.maxMessageSize = 32u << 20; }));
    assert(refused([](Settings& s) { s.pingInterval = 0ms; }) && refused([](Settings& s) { s.pingInterval = 24h; }));
    assert(refused([](Settings& s) { s.pingInterval = -1ms; }) && accepted([](Settings& s) { s.pingInterval = 1ms; }));
    assert(refused([](Settings& s) { s.timeoutMin = 0ms; }) && refused([](Settings& s) { s.timeoutMin = 30'001ms; }));
    assert(refused([](Settings& s) { s.timeoutMax = 24h; }) && refused([](Settings& s) { s.timeoutMax = enet::forever; }));
    assert(refused([](Settings& s) { s.outgoingBandwidth = 2'000'001; }) && refused([](Settings& s) { s.incomingBandwidth = 0xFFFFFFFF; }));
    assert(accepted([](Settings& s) { s.outgoingBandwidth = s.incomingBandwidth = 2'000'000; }));
    // Several at once, and a wrong address besides.
    assert(refused([](Settings& s) { s.maxPeers = s.channels = 0; s.timeoutMin = -5ms; }));

    // Applied to connections of both directions.
    Settings s;
    s.channels = 3;
    s.pingInterval = 123ms;
    s.timeoutMin = 1234ms;
    s.timeoutMax = 23456ms;
    Cpp server(true, s);
    Raw client(false, s);
    connectPair(server, client);
    assert(orThrow(server.peer.channels()) == 3);
    assert(orThrow(server.peer.roundTripTime()) > 0ms);
    assert(failed(server.peer.setTimeout(0ms, 1ms), std::errc::invalid_argument));
    assert(failed(server.peer.setTimeout(2ms, 1ms), std::errc::invalid_argument));
    assert(server.peer.setTimeout(1ms, 1ms));

    // They work: compared with C, which has its defaults, 500 ms and 5 to 30 s.
    Settings quick;
    quick.pingInterval = 20ms;
    quick.timeoutMin = quick.timeoutMax = 300ms;
    Settings patient;
    patient.timeoutMin = patient.timeoutMax = 12h;
    Cpp often(true, quick), changed(true, patient);
    Raw usual(true), a(false), b(false), c(false);
    connectPair(often, a);
    connectPair(usual, b);
    connectPair(changed, c);
    assert(changed.peer.setTimeout(300ms, 300ms));
    pump([&] { return a.host->totalReceivedPackets > 5 * b.host->totalReceivedPackets; }, often, usual, a, b);
    pump([&] { return often.log.size() == 2 && changed.log.size() == 2; }, often, usual, changed); // the clients are silent now
    assert(often.log[1] == "disconnected 0" && changed.log[1] == "disconnected 0" && usual.log.size() == 1);

    // Why a bandwidth has a limit: 4.3 MB/s in C becomes 5 kB/s, so it stops sending the unreliable messages.
    Settings fast;
    fast.outgoingBandwidth = 4'300'000;
    Raw from(false, fast), to(true);
    connectPair(to, from);
    struct {
        Raw& to;
        void step() { to.send(std::string(1000, 'k'), Delivery::Unreliable); } // about 1 MB/s
    } feeder{from};
    pump([&] { return from.peer->packetThrottleLimit < ENET_PEER_PACKET_THROTTLE_SCALE / 2; }, to, from, feeder);
}

static void addresses()
{
    Cpp host(true);
    assert(host.host.address() == loopback(host.port()) && host.port() != 0 && Address() == (Address{"0.0.0.0", 0}));
    Raw rawHost(true);

    // A taken port. C loses the reason on Windows when it cleans up.
    ENetAddress taken = rawLoopback(host.port());
    assert(!enet_host_create(&taken, 1, 1, 0, 0));
    assert(failed(Host::server(loopback(host.port())), std::errc::address_in_use));
    assert(failed(Host::server(loopback(rawHost.port())), std::errc::address_in_use));
    // Not an address of this computer (192.0.2.0/24 belongs to nobody).
    ENetAddress foreign{};
    assert(enet_address_set_host_ip(&foreign, "192.0.2.1") == 0 && !enet_host_create(&foreign, 1, 1, 0, 0));
    assert(failed(Host::server({"192.0.2.1", 0}), std::errc::address_not_available));

    for (const char* text : {"127.0.0.1", "127.0.0.0", "1.2.3", "1.2.3.4.5", "256.0.0.1", "127.0.0.1.", ".127.0.0.1", "127..0.1",
                             "1", "127.0.0.01", "0127.0.0.1", "1234.0.0.1", "99999999999999999999.0.0.1", ".", "...", "00.0.0.0"}) {
        ENetAddress a{};
        const bool good = enet_address_set_host_ip(&a, text) == 0;
        const auto peer = Host::client().value().connect({text, 1});
        assert(good ? bool(peer) : failed(peer, std::errc::invalid_argument));
        assert(!good || peer->address() == (Address{text, 1}));
    }
    using namespace std::string_literals;
    for (const std::string& text : {""s, " "s, " 127.0.0.1"s, "127.0.0.1 "s, "+127.0.0.1"s, "127.0.0.1\0"s, "127.0.0.1\0.example.com"s,
                                    "127.0.0.1\n"s, "\0"s})
        for (const std::uint16_t port : {std::uint16_t(0), std::uint16_t(7)}) {
            assert(failed(host.host.connect({text, port}), std::errc::invalid_argument));
            assert(failed(Host::server({text, port}), std::errc::invalid_argument));
        }
    assert(failed(host.host.connect(loopback(0)), std::errc::invalid_argument));
    assert(host.host.connect({"localhost", 9})->address() == loopback(9)); // a name; needs no DNS server
    assert(failed(host.host.connect({"::1", 9}), std::errc::address_not_available)); // no IPv6
    assert(orThrow(Host::server({"localhost", 0})).address().host == "127.0.0.1");
}

// A port where somebody listens, but never answers.
struct Silence {
    ENetSocket socket = enet_socket_create(ENET_SOCKET_TYPE_DATAGRAM);
    ENetAddress address = rawLoopback();
    Silence()
    {
        assert(socket != ENET_SOCKET_NULL && enet_socket_bind(socket, &address) == 0);
        assert(enet_socket_get_address(socket, &address) == 0 && enet_socket_set_option(socket, ENET_SOCKOPT_NONBLOCK, 1) == 0);
    }
    ~Silence() { enet_socket_destroy(socket); }
    int received()
    {
        char bytes[4096];
        ENetBuffer b;
        b.data = bytes;
        b.dataLength = sizeof bytes;
        ENetAddress from;
        int n = 0;
        while (enet_socket_receive(socket, &from, &b, 1) > 0)
            ++n;
        return n;
    }
};

static void waiting()
{
    Silence silence;
    Settings s;
    s.timeoutMin = s.timeoutMax = 1s;

    // C: one long wait sends one datagram and does not notice that the time to connect is over.
    Raw c(false);
    c.connect(silence.address.port);
    enet_peer_timeout(c.peer, 0, 2000, 2000);
    ENetEvent e;
    assert(enet_host_service(c.host, &e, 0xFFFFFFFF) == 0); // the longest one is over at once
    assert(enet_host_service(c.host, &e, 2500) == 0 && silence.received() <= 2); // 2 only after a pause of the machine

    auto client = orThrow(Host::client(s));
    const auto peer = orThrow(client.connect(loopback(silence.address.port), 5));
    auto event = orThrow(client.service(enet::forever));
    const auto& end = std::get<enet::Disconnected>(*event);
    assert(end.peer == peer && end.code == 0 && end.unconfirmed == 0 && end.dropped == 0);
    assert(silence.received() >= 2 && !peer.connected() && peer.address() == loopback(silence.address.port));

    // The same as a function that waits. The place is free again after every failure.
    s.maxPeers = 1;
    client = orThrow(Host::client(s));
    assert(failed(client.connectAndWait(loopback(silence.address.port), 100ms), std::errc::timed_out));
    assert(failed(client.connectAndWait(loopback(silence.address.port), -5ms), std::errc::timed_out));
    assert(failed(client.connectAndWait(loopback(silence.address.port), enet::forever), std::errc::connection_aborted));
    assert(failed(client.connectAndWait(loopback(0), 1ms), std::errc::invalid_argument));
    assert(!orThrow(client.service()) && !client.checkEvents());

    // Nobody listens at all: also no answer, not an error of service().
    std::uint16_t closed;
    {
        const Silence gone;
        closed = gone.address.port;
    }
    assert(failed(client.connectAndWait(loopback(closed), 100ms), std::errc::timed_out));

    // Nor does a server that has another setting `checksum`; with the same one it does.
    s.checksum = true;
    s.timeoutMax = 30s;
    Raw server(true, s);
    std::atomic<bool> stop{false};
    std::thread other([&] {
        while (!stop)
            server.step();
    });
    assert(failed(client.connectAndWait(loopback(server.port()), 100ms), std::errc::timed_out));
    client = orThrow(Host::client(s));
    assert(orThrow(client.connectAndWait(loopback(server.port()), enet::forever)).connected());
    stop = true;
    other.join();
}

static void notYetConnected()
{
    Raw c(false);
    ENetEvent e;
#ifdef _WIN32
    assert(enet_host_service(c.host, &e, 0) == -1 && WSAGetLastError() == WSAEINVAL);
#else
    assert(enet_host_service(c.host, &e, 0) == 0);
#endif
    auto client = orThrow(Host::client());
    const auto start = std::chrono::steady_clock::now();
    assert(!orThrow(client.service()) && !orThrow(client.service(50ms)) && !orThrow(client.service(-1ms)));
    assert(std::chrono::steady_clock::now() - start >= 50ms);
    assert(!client.checkEvents() && client.peers().empty() && client.address() == Address());
    client.flush();
    assert(orThrow(client.broadcast("nobody")) == 0);

    // The system refuses the first datagram: its reason, and the host works on. (Linux sends it to itself.)
    const Peer nowhere = orThrow(client.connect({"0.0.0.0", 9}));
#ifdef _WIN32
    assert(failed(client.service(), std::errc::address_not_available));
#endif
    for (int i = 0; i < 3; ++i)
        assert(!orThrow(client.service(1ms)));
    nowhere.disconnectNow();
    Raw server(true);
    const auto peer = client.connect(loopback(server.port()));
    pump([&] {
        const auto r = client.service();
        return r && *r && std::holds_alternative<enet::Connected>(**r);
    }, server);
    assert(peer->connected() && client.address().port != 0 && client.peers() == std::vector<Peer>{*peer});
}

static void maxPeers()
{
    Settings one;
    one.maxPeers = 1;
    Cpp server(true, one), first(false, one);
    connectPair(server, first);
    assert(failed(first.host.connect(loopback(server.port())), std::errc::resource_unavailable_try_again));
    const ENetAddress a = rawLoopback(server.port());
    Raw second(false, one);
    second.connect(server.port());
    assert(!enet_host_connect(second.host, &a, 1, 0)); // the same in C
    pumpFor(200ms, server, first, second);
    assert(second.log.empty() && server.log.size() == 1 && first.peer.connected());
    first.disconnect(0); // now there is a place, and the waiting one gets it
    pump([&] { return second.log.size() == 1; }, server, first, second);
    pump([&] { return server.log.size() == 3; }, server, second);
    assert((server.log == Log{"connected 0", "disconnected 0", "connected 0"}));
}

static void oldPeer()
{
    Settings one;
    one.maxPeers = 1;
    Raw rawServer(true, one);
    Cpp server(true, one);
    auto clients = [&](auto& to, auto&& between) {
        Raw a(false), b(false);
        connectPair(to, a, 1);
        a.disconnect(0);
        pump([&] { return to.log.back() == "disconnected 0" && a.log.size() == 2; }, to, a);
        connectPair(to, b, 2);
        between(b);
    };
    ENetPeer* rawOld = rawServer.host->peers;
    clients(rawServer, [&](Raw& b) { // C: the pointer has become the next connection
        assert(rawServer.peer == rawOld);
        enet_peer_send(rawOld, 0, enet_packet_create("for a", 5, ENET_PACKET_FLAG_RELIABLE));
        pump([&] { return b.log.size() == 2; }, rawServer, b);
        assert(b.log[1] == "received 0 for a");
    });
    clients(server, [&](Raw& b) {
        const Peer old = std::get<enet::Connected>(server.events[0]).peer;
        const Peer current = server.peer;
        assert(old != current && old.id() != 0 && current.id() != old.id() && !old.connected() && current.connected());
        assert(old == std::get<enet::Disconnected>(server.events[1]).peer);
        assert(failed(old.send("for a"), std::errc::not_connected) && failed(old.channels(), std::errc::not_connected));
        assert(failed(old.roundTripTime(), std::errc::not_connected) && failed(old.unconfirmed(), std::errc::not_connected));
        assert(failed(old.dropped(), std::errc::not_connected) && failed(old.setTimeout(1ms, 1ms), std::errc::not_connected));
        old.disconnect(1);
        old.disconnectLater(2);
        old.disconnectNow(3);
        assert(orThrow(server.host.broadcast("for b")) == 1);
        pump([&] { return b.log.size() == 2; }, server, b);
        assert(b.log[1] == "received 0 for b" && current.connected() && server.host.peers() == std::vector<Peer>{current});
        server.disconnectNow(4); // over at once, without an event
        assert(!current.connected() && server.host.peers().empty() && failed(current.send("x"), std::errc::not_connected));
        pump([&] { return b.log.size() == 3; }, server, b);
        assert(b.log[2] == "disconnected 4" && server.log.size() == 3);
        Raw c(false);
        connectPair(server, c, 3);
        assert(server.peer.id() != current.id() && !current.connected() && failed(current.send("x"), std::errc::not_connected));
    });
    const Peer none;
    assert(!none.connected() && none == Peer() && none.id() == 0 && failed(none.send("x"), std::errc::not_connected));
    none.disconnect();
}

// What each way of ending gives to the other side, the same from C and from the wrapper.
template <class Client>
static void ending()
{
    Raw server(true);
    const std::string big(200'000, 'b'); // more than ENet sends at once
    for (int way = 0; way < 3; ++way) {
        Client client(false);
        connectPair(server, client);
        const auto before = server.log.size();
        for (int i = 0; i < 20; ++i)
            assert(client.send(std::to_string(i) + big) == 0);
        if (way == 0) {
            client.disconnectLater(9);
            server.step();
            client.step(); // some are on their way now
            client.disconnectLater(10); // only the code changes
        } else {
            way == 1 ? client.disconnect(11) : client.disconnectNow(12);
        }
        pump([&] { return server.log.back() == "disconnected " + std::to_string(10 + way); }, server, client);
        assert(server.log.size() == before + (way == 0 ? 21 : 1)); // all of it, or nothing
        if (way != 2)
            pump([&] { return client.log.back() == "disconnected 0"; }, server, client);
        assert(client.log.size() == (way == 2 ? 1u : 2u));
        if constexpr (std::is_same_v<Client, Cpp>) {
            assert(!client.peer.connected());
            if (way != 2)
                assert(std::get<enet::Disconnected>(client.events[1]).unconfirmed == (way == 0 ? 0u : 20u));
        }
    }
}

static void endings()
{
    ending<Raw>();
    ending<Cpp>();

    // Unsent unreliable messages are counted, too.
    Raw server(true);
    {
        Cpp client(false);
        connectPair(server, client);
        for (int i = 0; i < 5; ++i)
            assert(client.send("r") == 0 && client.send("u", Delivery::Unreliable) == 0 && client.send("n", Delivery::Unsequenced) == 0);
        assert(orThrow(client.peer.unconfirmed()) == 5 && orThrow(client.peer.dropped()) == 0);
        client.disconnect(0);
        pump([&] { return client.log.size() == 2; }, server, client);
        const auto& end = std::get<enet::Disconnected>(client.events[1]);
        assert(end.unconfirmed == 5 && end.dropped == 10);
    }
    {
        Cpp client(false);
        connectPair(server, client);
        for (int i = 0; i < 5; ++i)
            assert(client.send("r") == 0 && client.send("u", Delivery::Unreliable) == 0);
        pump([&] { return orThrow(client.peer.unconfirmed()) == 0; }, server, client);
        assert(orThrow(client.peer.dropped()) == 0); // sent, as far as ENet knows
    }

    // While still connecting.
    Raw rawClient(false);
    rawClient.connect(server.port());
    enet_peer_disconnect(rawClient.peer, 0);
    pumpFor(50ms, rawClient, server);
    assert(rawClient.log.empty());
    for (const bool later : {false, true}) {
        Cpp client(false);
        client.connect(server.port());
        const Peer peer = client.peer;
        later ? peer.disconnectLater(3) : peer.disconnect(3);
        assert(failed(peer.send("x"), std::errc::not_connected));
        client.step();
        assert(client.log == Log{"disconnected 0"} && std::get<enet::Disconnected>(client.events[0]).peer == peer);
        client.connect(server.port());
        client.peer.disconnectNow();
        client.step();
        assert(client.log.size() == 1);
    }
}

static void hostGone()
{
    Raw rawA(false), rawB(false);
    Cpp a(false);
    {
        Raw server(true);
        connectPair(server, rawA);
    }
    {
        Settings s;
        s.maxPeers = 5;
        Cpp server(true, s);
        connectPair(server, rawB);
        connectPair(server, a);
        const Peer peer = server.peer;
        Cpp moved(std::move(server)); // `server` has nothing to say in its destructor
        assert(peer.connected() && moved.peer == peer);
    }
    pump([&] { return rawB.log.size() == 2 && a.log.size() == 2; }, rawA, rawB, a);
    assert(rawB.log[1] == "disconnected 0" && a.log[1] == "disconnected 0");
    assert(rawA.log.size() == 1 && rawA.peer->state == ENET_PEER_STATE_CONNECTED); // still waits for its timeout
}

static void strangers()
{
    Raw server(true);
    Raw rawClient(false), stranger(false);
    Cpp client(false);
    connectPair(server, rawClient);
    connectPair(server, client);
    ENetAddress a;
    assert(enet_socket_get_address(rawClient.host->socket, &a) == 0);
    stranger.connect(a.port, 6);
    pump([&] { return rawClient.log.back() == "connected 6" && stranger.log.size() == 1; }, rawClient, stranger); // C ...
    stranger.connect(client.port());
    const auto seen = stranger.log.size();
    pump([&] { return stranger.log.size() == seen + 2; }, client, stranger, server);
    assert(stranger.log.back() == "disconnected 0"); // ... the wrapper: refused, and the user never knows
    assert(client.log.size() == 1 && client.host.peers().size() == 1);
    assert(client.send("still here") == 0);
    pump([&] { return server.log.back() == "received 0 still here"; }, server, client);
}

static void moves()
{
    Raw server(true);
    Cpp c(false);
    connectPair(server, c);
    const Peer peer = c.peer;
    Host b = std::move(c.host);
    Host& same = b;
    b = std::move(same); // onto itself
    assert(peer.connected() && peer.send("after a move") && b.peers().size() == 1);
    // c.host is empty.
    assert(failed(c.host.service(), std::errc::invalid_argument) && failed(c.host.connect(loopback(1)), std::errc::invalid_argument));
    assert(failed(c.host.connectAndWait(loopback(1), 1ms), std::errc::invalid_argument) && failed(c.host.broadcast("x"), std::errc::invalid_argument));
    assert(!c.host.checkEvents() && c.host.peers().empty() && c.host.address() == Address());
    c.host.flush();
    c.host = std::move(b); // and back
    pump([&] { return server.log.size() == 2; }, server, c);
    assert(server.log[1] == "received 0 after a move");

    // A message and a Peer outlive the Host.
    server.send(std::string("kept\0too", 8));
    pump([&] { return c.log.size() == 2; }, server, c);
    enet::Message kept = std::move(std::get<enet::Received>(c.events[1]).data);
    assert(std::get<enet::Received>(c.events[1]).data.size() == 0 && std::get<enet::Received>(c.events[1]).data.text().empty());
    c.host = orThrow(Host::client()); // the old one is destroyed here
    assert(kept.text() == std::string_view("kept\0too", 8));
    assert(!peer.connected() && failed(peer.send("x"), std::errc::not_connected) && peer.address() == loopback(server.port()));
    peer.disconnect();
    assert(peer != orThrow(c.host.connect(loopback(1)))); // both have the id 1, of different hosts
    static_assert(!std::is_copy_constructible_v<Host> && std::is_nothrow_move_constructible_v<Host>);
    static_assert(!std::is_copy_constructible_v<enet::Message> && std::is_copy_constructible_v<Peer>);
}

static void broadcasts()
{
    Settings s, two;
    two.channels = 2;
    Raw rawServer(true, two);
    Cpp server(true, two);
    Raw a(false, s), b(false, two), c(false, two), d(false, s), e(false, two), f(false, two);
    for (Raw* x : {&a, &b, &c})
        connectPair(server, *x);
    for (Raw* x : {&d, &e, &f})
        connectPair(rawServer, *x);
    assert(orThrow(server.host.broadcast("one", Delivery::Reliable, 1)) == 2); // `a` has no channel 1
    enet_host_broadcast(rawServer.host, 1, enet_packet_create("one", 3, ENET_PACKET_FLAG_RELIABLE));
    assert(orThrow(server.host.broadcast("zero")) == 3);
    enet_host_broadcast(rawServer.host, 0, enet_packet_create("zero", 4, ENET_PACKET_FLAG_RELIABLE));
    pump([&] { return a.log.size() == 2 && b.log.size() == 3 && c.log.size() == 3 && d.log.size() == 2 && e.log.size() == 3 && f.log.size() == 3; },
         server, rawServer, a, b, c, d, e, f);
    assert(a.log == d.log && b.log == e.log && c.log == f.log && a.log[1] == "received 0 zero");
    assert(server.host.peers().size() == 3);
}

static void throttled()
{
    Settings slow;
    slow.outgoingBandwidth = 5000; // bytes per second
    Raw server(true);
    Cpp client(false, slow);
    connectPair(server, client);
    std::size_t sent = 0;
    const std::string kilobyte(1000, 'k');
    pump([&] {
        for (int i = 0; i < 5; ++i, ++sent)
            assert(client.send(kilobyte, Delivery::Unreliable) == 0);
        return orThrow(client.peer.dropped()) > 100;
    }, client, server);
    pump([&] { return server.log.size() - 1 + orThrow(client.peer.dropped()) >= sent; }, client, server); // nothing vanishes unseen
    assert(orThrow(client.peer.unconfirmed()) == 0);
}

static void keptEvents()
{
    // connectAndWait() keeps what other connections do meanwhile, in order.
    Raw first(true), second(true);
    Cpp c(false);
    connectPair(first, c);
    first.send("one");
    first.send("two");
    enet_host_flush(first.host);
    std::atomic<bool> stop{false};
    std::thread other([&] {
        while (!stop) {
            first.step();
            second.step();
        }
    });
    const Peer peer = orThrow(c.host.connectAndWait(loopback(second.port()), enet::forever, 8));
    assert(peer.connected());
    pump([&] { return c.log.size() == 3; }, c);
    stop = true;
    other.join();
    assert((c.log == Log{"connected 0", "received 0 one", "received 0 two"}) && second.log == Log{"connected 8"});

    // Nothing comes from a connection after its end, not even what was kept.
    const Silence silence;
    first.send("late");
    enet_host_flush(first.host);
    const Peer a = c.host.peers().front();
    assert(a.address() == loopback(first.port()));
    assert(failed(c.host.connectAndWait(loopback(silence.address.port), 100ms), std::errc::timed_out));
    a.disconnect(1);
    pump([&] { return c.log.size() == 4 && first.log.size() == 2; }, first, c);
    assert(c.log[3] == "disconnected 0" && first.log[1] == "disconnected 1");
    connectPair(first, c);
    first.send("late");
    enet_host_flush(first.host);
    assert(failed(c.host.connectAndWait(loopback(silence.address.port), 100ms), std::errc::timed_out));
    c.peer.disconnectNow();
    assert(!orThrow(c.host.service()) && !c.host.checkEvents());
    pump([&] { return first.log.back() == "disconnected 0"; }, first);
    connectPair(first, c);

    // And no beginning of one that has ended before anybody saw it.
    Cpp server(true);
    Raw guest(false);
    guest.connect(server.port());
    std::thread comes([&] { pump([&] { return guest.log.size() == 1; }, guest); });
    while (server.host.peers().empty())
        assert(failed(server.host.connectAndWait(loopback(silence.address.port), 100ms), std::errc::timed_out));
    server.host.peers().front().disconnectNow();
    assert(!orThrow(server.host.service()) && !server.host.checkEvents());
    comes.join();

    // Everything received at once is given one by one, also without touching the network.
    for (const std::string text : {"a", "b", "c"})
        first.send(text);
    enet_host_flush(first.host); // in one datagram
    const auto one = orThrow(c.host.service(enet::forever));
    std::string all(std::get<enet::Received>(*one).data.text());
    while (const auto e = c.host.checkEvents())
        all += std::get<enet::Received>(*e).data.text();
    assert(all == "abc");
}

static void halfFilled()
{
    Cpp server(true);
    Raw client(false);
    connectPair(server, client);
    std::vector<std::uint8_t*> blocks(500);
    const auto dirty = [&] { // so that malloc has something to show
        for (auto& p : blocks)
            std::memset(p = static_cast<std::uint8_t*>(std::malloc(1000)), 0xEE, 1000);
        for (auto* p : blocks)
            std::free(p);
    };
    dirty();
    for (auto& p : blocks) {
        p = static_cast<std::uint8_t*>(enet_malloc(1000));
        assert(std::count(p, p + 1000, 0) == 1000);
    }
    for (auto* p : blocks)
        enet_free(p);
    dirty();
    inject(client, fragment(1, 0, 2, 1000, 1), "A"); // both pieces at offset 0: 999 bytes are never sent
    inject(client, fragment(1, 1, 2, 1000, 1), "B");
    pump([&] { return server.log.size() == 2; }, server);
    assert(server.log[1] == "received 0 B" + std::string(999, '\0'));
}

static void smallBehindLarge()
{
    static constexpr int limit = 100'000;
    const auto lostSmallMessage = [](Raw& client) {
        inject(client, fragment(2, 0, 100, limit, 1), "x"); // the largest message allowed has begun to come,
        ENetProtocolSendReliable first{};                   // and the small one before it comes at the second try
        first.header.command = ENET_PROTOCOL_COMMAND_SEND_RELIABLE | acknowledge;
        first.header.reliableSequenceNumber = ENET_HOST_TO_NET_16(1);
        first.dataLength = ENET_HOST_TO_NET_16(5);
        inject(client, first, "small");
    };
    Raw rawServer(true), a(false), b(false);
    rawServer.host->maximumPacketSize = rawServer.host->maximumWaitingData = limit; // as the defaults of C: equal
    connectPair(rawServer, a);
    lostSmallMessage(a);
    pumpFor(200ms, rawServer);
    assert(rawServer.log.size() == 1);

    Settings s;
    s.maxMessageSize = limit;
    Cpp server(true, s);
    connectPair(server, b);
    lostSmallMessage(b);
    pump([&] { return server.log.size() == 2; }, server);
    assert(server.log[1] == "received 0 small");
}

static void emptyAndCompressed()
{
    // C: an empty buffer in the middle adds a byte that nobody sent. It reads it from where the buffer points, and
    // for an empty packet that is null. Shown here with a pointer that can be read.
    char one = 1, stray = 77, three = 3;
    ENetBuffer in[3];
    in[0].data = &one;
    in[1].data = &stray;
    in[2].data = &three;
    in[0].dataLength = in[2].dataLength = 1;
    in[1].dataLength = 0;
    enet_uint8 packed[64], plain[64];
    void* coder = enet_range_coder_create();
    std::size_t n = enet_range_coder_compress(coder, in, 3, 2, packed, sizeof packed);
    assert(enet_range_coder_decompress(coder, packed, n, plain, sizeof plain) == 3 && plain[1] == 77);
    n = enet::detail::compress(coder, in, 3, 2, packed, sizeof packed);
    assert(enet_range_coder_decompress(coder, packed, n, plain, sizeof plain) == 2 && plain[1] == 3);
    enet_range_coder_destroy(coder);

    Settings s;
    s.compress = true;
    Raw server(true, s);
    Cpp client(false, s);
    connectPair(server, client);
    for (const auto how : {Delivery::Reliable, Delivery::Unreliable, Delivery::Unsequenced, Delivery::UnreliableFragments}) {
        sendAndSee(client, server, std::string(300, 'z'), how, 0);
        sendAndSee(client, server, "", how, 0);
    }
    const auto before = server.log.size();
    for (int i = 0; i < 100; ++i) // many in one datagram, empty ones between the others
        assert(client.send(std::string(i % 3 * 10, 'z')) == 0);
    pump([&] { return server.log.size() == before + 100; }, server, client);
    for (int i = 0; i < 100; ++i)
        assert(server.log[before + i] == "received 0 " + std::string(i % 3 * 10, 'z'));
}

static void droppedPieces()
{
    const auto lossy = [](auto& server, Raw& client, int i) {
        auto piece = fragment(2 * i + 1, 0, 2, 50'000, 1); // the first of two, the other one is lost
        piece.header.command = ENET_PROTOCOL_COMMAND_SEND_UNRELIABLE_FRAGMENT;
        piece.header.reliableSequenceNumber = 0;
        inject(client, piece, "x");
        ENetProtocolSendUnreliable next{}; // ENet gives up the former when the next one comes
        next.header.command = ENET_PROTOCOL_COMMAND_SEND_UNRELIABLE;
        next.unreliableSequenceNumber = ENET_HOST_TO_NET_16(static_cast<enet_uint16>(2 * i + 2));
        next.dataLength = ENET_HOST_TO_NET_16(4);
        inject(client, next, "next");
        server.step(0);
    };
    Raw rawServer(true), a(false), b(false);
    rawServer.host->maximumPacketSize = 50'000;
    rawServer.host->maximumWaitingData = 50'000 + (1 << 20); // as in the wrapper
    connectPair(rawServer, a);
    for (int i = 0; i < 100; ++i)
        lossy(rawServer, a, i);
    pumpFor(100ms, rawServer);
    assert(rawServer.log.size() < 30); // of 101

    Settings s;
    s.maxMessageSize = 50'000;
    Cpp server(true, s);
    connectPair(server, b);
    for (int i = 0; i < 100; ++i) {
        lossy(server, b, i);
        pump([&] { return server.log.size() == static_cast<std::size_t>(i) + 2; }, server);
    }
    assert(server.log.back() == "received 0 next");
}

static void stuck()
{
    // A DISCONNECT that wants to be confirmed, but has no time to put in the confirmation.
    ENetProtocolDisconnect bye{};
    bye.header.command = ENET_PROTOCOL_COMMAND_DISCONNECT | acknowledge;
    bye.header.channelID = 0xFF;
    bye.data = ENET_HOST_TO_NET_32(77);
    Raw rawServer(true), a(false), b(false);
    Cpp server(true);
    connectPair(rawServer, a);
    connectPair(server, b);
    inject(a, bye, "", false);
    inject(b, bye, "", false);
    pump([&] { return server.log.size() == 2; }, server, rawServer);
    assert(server.log[1] == "disconnected 77" && server.host.peers().empty());
    pumpFor(100ms, rawServer);
    assert(rawServer.log.size() == 1 && rawServer.peer->state == ENET_PEER_STATE_ACKNOWLEDGING_DISCONNECT &&
           enet_list_empty(&rawServer.peer->acknowledgements)); // it waits for nothing

    // A server that confirms the CONNECT, but never answers it.
    const Silence hostile;
    const auto confirm = [&] {
        enet_uint8 bytes[4096];
        ENetBuffer in;
        in.data = bytes;
        in.dataLength = sizeof bytes;
        ENetAddress from;
        while (enet_socket_receive(hostile.socket, &from, &in, 1) <= 0)
            std::this_thread::sleep_for(1ms);
        ENetProtocolHeader h;
        ENetProtocolConnect connect;
        std::memcpy(&h, bytes, sizeof h);
        std::memcpy(&connect, bytes + sizeof h, sizeof connect);
        ENetProtocolAcknowledge ack{};
        ack.header.command = ENET_PROTOCOL_COMMAND_ACKNOWLEDGE;
        ack.header.channelID = 0xFF;
        ack.receivedReliableSequenceNumber = connect.header.reliableSequenceNumber;
        ack.receivedSentTime = h.sentTime;
        std::string answer(reinterpret_cast<const char*>(&connect.outgoingPeerID), 2);
        answer.append(reinterpret_cast<const char*>(&ack), sizeof ack);
        ENetBuffer out;
        out.data = answer.data();
        out.dataLength = answer.size();
        assert(enet_socket_send(hostile.socket, &from, &out, 1) == static_cast<int>(answer.size()));
    };
    Raw c(false);
    c.connect(hostile.address.port);
    c.step(0);
    confirm();
    pump([&] { return enet_list_empty(&c.peer->sentReliableCommands); }, c);
    assert(c.log.empty() && c.peer->state == ENET_PEER_STATE_CONNECTING && enet_list_empty(&c.peer->outgoingCommands));
    Cpp client(false);
    client.connect(hostile.address.port);
    client.step(0);
    confirm();
    const auto end = orThrow(client.host.service(enet::forever));
    assert(std::get<enet::Disconnected>(*end).peer == client.peer && !client.peer.connected());
}

// Garbage, from a stranger and from a connected peer. The server must survive and serve the others.
static void garbage()
{
    for (const bool compress : {false, true})
        for (const bool checksum : {false, true}) {
            Settings s;
            s.channels = 2;
            s.maxPeers = 200; // a half-made connection keeps its place for some time
            s.maxMessageSize = 100'000;
            s.compress = compress;
            s.checksum = checksum;
            Cpp server(true, s);
            Silence stranger;
            std::mt19937 random(compress * 2 + checksum);
            const ENetAddress to = rawLoopback(server.port());
            auto hostile = std::make_unique<Raw>(false, s);
            connectPair(server, *hostile);
            for (int i = 0; i < 6000; ++i) {
                std::string bytes(random() % 4 ? random() % 80 : random() % 4500, '\0');
                for (char& c : bytes)
                    c = static_cast<char>(random() % 3 ? random() : random() % 3);
                const bool known = random() % 4 != 0;
                if (bytes.size() >= 6 && random() % 8) { // a header that ENet accepts, then a real command
                    const enet_uint16 id = ENET_HOST_TO_NET_16(static_cast<enet_uint16>(
                        (known ? hostile->peer->outgoingPeerID | hostile->peer->outgoingSessionID << 12 : random() % 5 | 0xFFF * (random() % 2)) |
                        (random() % 4 ? 0x8000 : 0) | (random() % 2 ? 0x4000 : 0)));
                    std::memcpy(bytes.data(), &id, 2);
                    bytes[4] = static_cast<char>(random() % 13 | (random() % 2 ? 0x80 : 0));
                    bytes[5] = static_cast<char>(random() % 3);
                }
                ENetBuffer b;
                b.data = bytes.data();
                b.dataLength = bytes.size();
                enet_socket_send(known ? hostile->host->socket : stranger.socket, &to, &b, 1);
                if (i % 50 == 0)
                    server.step(0);
                if (i % 1000 == 999) { // the server has a place for somebody else, and serves them
                    server.disconnectNow(0);
                    hostile = std::make_unique<Raw>(false, s);
                    server.log.clear();
                    const auto has = [&](const char* text) {
                        return std::find(server.log.begin(), server.log.end(), text) != server.log.end();
                    };
                    hostile->connect(server.port(), 5);
                    pump([&] { return has("connected 5") && hostile->log.size() == 1; }, server, *hostile);
                    assert(hostile->send("still works", Delivery::Reliable, 1) == 0);
                    pump([&] { return has("received 1 still works"); }, server, *hostile);
                }
            }
        }
}

static void bigMessages()
{
    const std::string big(32u << 20, 'B'); // the largest allowed; its number of pieces is near what ENet can count
    Cpp server(true);
    Raw client(false);
    connectPair(server, client);
    const auto carry = [&](const Log& to) {
        while (to.size() < 2) { // without a pause: it takes hundreds of rounds
            server.step(0);
            client.step(0);
        }
    };
    assert(client.send(big) == 0);
    carry(server.log);
    assert(server.log[1].size() == 11 + big.size());
    assert(server.send(big) == 0 && failed(server.peer.send(big + 'x'), std::errc::message_size));
    carry(client.log);
    assert(client.log[1] == server.log[1]);
}

static void threads()
{
    // Two pairs of hosts on two threads.
    const auto talk = [] {
        Cpp server(true), client(false);
        connectPair(server, client);
        for (int i = 0; i < 300; ++i)
            assert(client.send(std::to_string(i)) == 0);
        pump([&] { return server.log.size() == 301; }, server, client);
        for (int i = 0; i < 300; ++i)
            assert(server.log[i + 1] == "received 0 " + std::to_string(i));
    };
    std::thread a(talk), b(talk);
    a.join();
    b.join();
}

static void inputsAndErrors()
{
    static_assert(std::is_convertible_v<std::string, Input> && std::is_convertible_v<std::string_view, Input>);
    static_assert(std::is_convertible_v<std::vector<std::uint8_t>, Input> && std::is_convertible_v<const char (&)[4], Input>);
    static_assert(!std::is_constructible_v<Input, const char*> && !std::is_constructible_v<Input, char (&)[4]> &&
                  !std::is_constructible_v<Input, std::nullptr_t> && !std::is_constructible_v<Input, std::vector<int>>);
    assert(Input("a\0b").size() == 3 && Input("").empty());
#ifdef _WIN32
    const std::map<int, std::errc> codes = {
        {WSAEACCES, std::errc::permission_denied},     {WSAEINVAL, std::errc::invalid_argument},
        {WSAEMFILE, std::errc::too_many_files_open},   {WSAEMSGSIZE, std::errc::message_size},
        {WSAEADDRINUSE, std::errc::address_in_use},    {WSAEADDRNOTAVAIL, std::errc::address_not_available},
        {WSAENETDOWN, std::errc::network_down},        {WSAENETUNREACH, std::errc::network_unreachable},
        {WSAENETRESET, std::errc::network_reset},      {WSAENOBUFS, std::errc::no_buffer_space},
        {WSAEHOSTUNREACH, std::errc::host_unreachable}};
    for (const auto& [code, same] : codes) {
        WSASetLastError(code);
        assert(enet::shared::socketError() == same);
    }
    enet::shared::clearSocketError();
    assert(!enet::shared::socketError());
#endif
    try {
        orThrow(Host::server({"1.2.3", 0}));
        assert(false);
    } catch (const std::system_error& e) {
        assert(e.code() == std::errc::invalid_argument && std::string(e.what()).find("not an IPv4 address") != std::string::npos);
    }
#ifndef __SANITIZE_ADDRESS__ // it stops the program itself
    // Out of memory in ENet is an error, not abort().
    assert(!enet_packet_create(nullptr, static_cast<std::size_t>(-1) / 2, 0));
#endif
}

#if defined(_MSC_VER) && defined(_DEBUG) // elsewhere the sanitizers look for them
static void leaks()
{
    for (const auto run : {conversation<Cpp, Cpp>, conversation<Raw, Cpp>})
        for (const bool warm : {true, false}) {
            _CrtMemState before, after, difference;
            _CrtMemCheckpoint(&before);
            run(Settings());
            for (const auto other : {oldPeer, endings, hostGone, strangers, moves, broadcasts, keptEvents, badSends})
                other();
            _CrtMemCheckpoint(&after);
            assert(warm || !_CrtMemDifference(&difference, &before, &after));
        }
}
#endif

int main(int argc, char** argv)
{
#ifdef _MSC_VER // a failed assert prints and exits instead of opening a dialog
    _set_error_mode(_OUT_TO_STDERR);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
#endif
    std::set_terminate([] { // orThrow outside a try: say what it was
        try {
            if (const auto e = std::current_exception())
                std::rethrow_exception(e);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "exception: %s\n", e.what());
        }
        std::abort();
    });
    std::thread([] { // a wait that never ends must not hang the build
        for (int last = -1; last != progress; std::this_thread::sleep_for(5min))
            last = progress;
        std::fprintf(stderr, "no progress for 5 minutes\n");
        std::abort();
    }).detach();

    orThrow(Host::client()); // the wrapper's allocator from the start
    assert(enet_initialize() == 0); // for the raw side
    const struct {
        const char* name;
        void (*run)();
    } tests[] = {{"inputsAndErrors", inputsAndErrors}, {"conversations", conversations}, {"badSends", badSends},
                 {"settings", settings}, {"addresses", addresses}, {"waiting", waiting},
                 {"notYetConnected", notYetConnected}, {"maxPeers", maxPeers}, {"oldPeer", oldPeer}, {"endings", endings},
                 {"hostGone", hostGone}, {"strangers", strangers}, {"moves", moves}, {"broadcasts", broadcasts},
                 {"throttled", throttled}, {"keptEvents", keptEvents}, {"halfFilled", halfFilled},
                 {"smallBehindLarge", smallBehindLarge}, {"emptyAndCompressed", emptyAndCompressed},
                 {"droppedPieces", droppedPieces},
                 {"stuck", stuck}, {"garbage", garbage}, {"bigMessages", bigMessages}, {"threads", threads},
#if defined(_MSC_VER) && defined(_DEBUG)
                 {"leaks", leaks},
#endif
    };
    for (const auto& t : tests) { // enet_test <name> runs only that one
        if (argc > 1 && std::string(argv[1]) != t.name)
            continue;
        const auto begin = std::chrono::steady_clock::now();
        t.run();
        ++progress;
        const std::chrono::duration<double> took = std::chrono::steady_clock::now() - begin;
        std::printf("%-20s ok %6.2f s\n", t.name, took.count());
        std::fflush(stdout);
    }
    enet_deinitialize();
}
