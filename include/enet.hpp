#pragma once
// C++17/C++23 RAII wrapper for ENet 1.3.18: messages over UDP between two programs, each sent as reliable or
// unreliable, in order on up to 255 channels. Errors carry the system's code or a std::errc.
// A Host does everything inside service(): call it often, or nothing is sent, received or noticed.

#if defined(_WIN32) && !defined(NOMINMAX)
#define NOMINMAX // enet.h includes <windows.h> through winsock2.h
#endif
#if defined(_WINSOCKAPI_) && !defined(_WINSOCK2API_) && defined(SOCKET_ERROR)
// <windows.h> has already included winsock.h, and winsock2.h, which enet.h includes, cannot follow it. enet.h needs
// nothing that winsock.h does not have.
#define _WINSOCK2API_
#include <enet/enet.h>
#undef _WINSOCK2API_
#else
#include <enet/enet.h>
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace enet {

// Everything up to the next #if is shared by the C++17 and C++23 variants below.

struct Error {
    std::error_code code; // compare: e.code == std::errc::address_in_use
    std::string message;  // code.message(), or a clearer text for the errors the wrapper itself finds
};

// IPv4 only, like ENet. A name (not an address) is looked up in DNS by the function that takes it, which waits.
struct Address {
    std::string host = "0.0.0.0"; // in Host::server: every network card of this computer
    std::uint16_t port = 0;       // in Host::server: the system picks a free one, see Host::address()

    friend bool operator==(const Address& a, const Address& b) { return a.port == b.port && a.host == b.host; }
    friend bool operator!=(const Address& a, const Address& b) { return !(a == b); }
};

// How a message travels. Messages of one channel never overtake one another, except the Unsequenced ones.
// A message over about 1350 bytes is cut into pieces. Those of Unreliable and Unsequenced are then sent like Reliable.
enum class Delivery {
    Reliable,            // sent again until confirmed; the later messages of the channel wait for it
    Unreliable,          // sent once: may vanish; one that comes too late is dropped
    Unsequenced,         // sent once: may vanish or come in another order
    UnreliableFragments, // like Unreliable, also when cut into pieces: one lost piece loses the message
};

// How long to wait. A negative time counts as 0.
using Timeout = std::chrono::milliseconds;
inline constexpr Timeout forever = (Timeout::max)();

// Value 0 of a bandwidth: no limit.
struct Settings {
    std::size_t maxPeers = 32; // connections at the same time, both ways, 1..4095. More are refused without an answer
    std::size_t channels = 1;  // 1..255; a connection gets the smaller number of its two sides, see Peer::channels()

    // The largest message, 1 byte..32 MiB. The other side needs the same limit: a larger message is refused without an
    // answer, sent again and again, and at last breaks the connection. A stranger can make a Host reserve twice this
    // much, plus 1 MiB, for each connection.
    std::size_t maxMessageSize = 32u << 20;

    // Bytes per second, up to 2'000'000 (over 4 MB/s ENet's 32-bit arithmetic overflows). ENet keeps to them by not
    // sending a part of the unreliable messages, see Peer::dropped().
    std::uint32_t incomingBandwidth = 0, outgoingBandwidth = 0;

    Timeout pingInterval{500}; // how often a silent connection is checked
    // A connection ends when a reliable message or a ping stays unconfirmed, and nothing else is confirmed, for
    // timeoutMax, or for timeoutMin if it was sent 6 times. ENet looks at this only when it is time to send it again,
    // which it does more and more rarely, so the end can come up to about twice as late, plus half a second.
    Timeout timeoutMin{5000}, timeoutMax{30000};

    // Both sides must have the same: otherwise they do not hear each other and connecting times out.
    bool compress = false; // ENet's range coder; worth it for text and repeated data
    bool checksum = false; // CRC-32 against damage on the way, on top of the weak sum of UDP; not against an attacker
};

namespace shared {

// Allocates zeroed memory and never aborts. A stranger can announce a message of 1000 bytes and fill two of them: ENet
// hands out the rest as it came from malloc, so old memory of the program, which an echo server would send back.
// Without memory ENet calls abort() by default; like this its functions fail and the message is not accepted.
inline void useSafeMemory()
{
    static const bool once = [] {
        ENetCallbacks c{};
        c.malloc = [](std::size_t n) -> void* { return std::calloc(1, n); };
        c.free = [](void* p) { std::free(p); };
        c.no_memory = [] {};
        if (enet_initialize_with_callbacks(ENET_VERSION, &c) == 0)
            enet_deinitialize(); // the callbacks stay
        return true;
    }();
    static_cast<void>(once);
}

// Winsock and its 1 ms timer, for as long as somebody needs them; both are counted by Windows.
struct Library {
    Library() : ready((useSafeMemory(), enet_initialize() == 0)) {}
    ~Library()
    {
        if (ready)
            enet_deinitialize();
    }
    Library(const Library&) = delete;
    Library& operator=(const Library&) = delete;
    const bool ready;
};

// Before every C call whose error is read with socketError().
inline void clearSocketError() noexcept
{
#ifdef _WIN32
    WSASetLastError(0);
#else
    errno = 0;
#endif
}

// Winsock codes as the errno values other systems give, because std::system_category() of GCC does not know them.
inline std::error_code socketError() noexcept
{
#ifdef _WIN32
    const auto is = [](std::errc c) { return std::make_error_code(c); };
    switch (const int e = WSAGetLastError()) {
    case WSAEACCES: return is(std::errc::permission_denied);
    case WSAEINVAL: return is(std::errc::invalid_argument);
    case WSAEMFILE: return is(std::errc::too_many_files_open);
    case WSAEMSGSIZE: return is(std::errc::message_size);
    case WSAEADDRINUSE: return is(std::errc::address_in_use);
    case WSAEADDRNOTAVAIL: return is(std::errc::address_not_available);
    case WSAENETDOWN: return is(std::errc::network_down);
    case WSAENETUNREACH: return is(std::errc::network_unreachable);
    case WSAENETRESET: return is(std::errc::network_reset);
    case WSAENOBUFS: return is(std::errc::no_buffer_space);
    case WSAEHOSTUNREACH: return is(std::errc::host_unreachable);
    default: return {e, std::system_category()};
    }
#else
    return {errno, std::generic_category()};
#endif
}

inline Address fromC(const ENetAddress& a)
{
    std::uint8_t b[4];
    std::memcpy(b, &a.host, 4); // in network order: the bytes as they are written
    const auto n = [&b](int i) { return std::to_string(b[i]); };
    return {n(0) + '.' + n(1) + '.' + n(2) + '.' + n(3), a.port};
}

} // namespace shared
} // namespace enet

// C++23: std::expected and std::span. Older: the header-only tl::expected and span-lite (which
// itself uses std::span in C++20), fetched by CMake and installed next to this header.
// Each variant opens its own inline namespace, so a program mixing C++17 and C++23 targets gets
// distinct symbols instead of one inline function name with two different return types.
#if __has_include(<version>)
#include <version>
#endif
#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
#include <expected>
#include <span>
namespace enet { inline namespace cxx23 {
using std::expected;
using std::span;
using std::unexpected;
#else
#include <nonstd/span.hpp>
#include <tl/expected.hpp>
namespace enet { inline namespace cxx17 {
using nonstd::span;
using tl::expected;
using tl::unexpected;
#endif

template <class T>
using Result = expected<T, Error>;

// The exception API for every function: throws std::system_error(code, message).
template <class T>
T orThrow(Result<T> r)
{
    if (!r) {
        const Error& e = r.error();
        if (e.message == e.code.message())
            throw std::system_error(e.code); // what() would repeat the same text twice
        throw std::system_error(e.code, e.message);
    }
    if constexpr (!std::is_void_v<T>)
        return std::move(*r);
}

// What every function reads: a std::string, std::string_view or literal (without the NUL at its end), a std::vector, std::array
// or span of std::uint8_t. Does not own the bytes: like a std::string_view, it is for parameters.
class Input : public span<const std::uint8_t> {
    using Span = span<const std::uint8_t>;

public:
    Input() = default;

    template <class T, std::enable_if_t<std::is_convertible_v<const T&, Span>, int> = 0>
    Input(const T& data) : Span(data)
    {
    }

    // Classes only. Not a char*: in f(p, n) the size n would be taken for the next parameter. Say
    // std::string_view(p, n).
    template <class T, std::enable_if_t<std::is_class_v<T> && !std::is_convertible_v<const T&, Span> &&
                                            std::is_convertible_v<const T&, std::string_view>, int> = 0>
    Input(const T& text)
        : Span(reinterpret_cast<const std::uint8_t*>(std::string_view(text).data()), std::string_view(text).size())
    {
    }

    // A literal or a constant array: all of it, but for one NUL at its end. A NUL inside is data.
    template <std::size_t N>
    Input(const char (&text)[N]) : Input(std::string_view(text, text[N - 1] == '\0' ? N - 1 : N))
    {
    }

    // A buffer, not text: say how much of it is data, std::string_view(buf, n).
    template <std::size_t N>
    Input(char (&)[N]) = delete;

    // {pointer, size} and {first, last}, as for a span.
    template <class It, std::enable_if_t<std::is_constructible_v<Span, It, std::size_t>, int> = 0>
    Input(It first, std::size_t size) : Span(first, size)
    {
    }
    template <class It, class End,
              std::enable_if_t<!std::is_integral_v<End> && std::is_constructible_v<Span, It, End>, int> = 0>
    Input(It first, End last) : Span(first, last)
    {
    }
};

namespace detail {

using namespace shared;
struct State;

inline unexpected<Error> fail(std::error_code e) { return unexpected<Error>(Error{e, e.message()}); }
inline unexpected<Error> fail(std::errc e, const char* why)
{
    return unexpected<Error>(Error{std::make_error_code(e), why});
}
inline unexpected<Error> noMemory() { return fail(std::make_error_code(std::errc::not_enough_memory)); }
inline unexpected<Error> movedFrom() { return fail(std::errc::invalid_argument, "the host was moved from"); }

struct Free {
    void operator()(ENetPacket* p) const noexcept { enet_packet_destroy(p); }
};

} // namespace detail

// Owns one received message; move-only. Empty after a move from it. May outlive the Host.
class Message {
public:
    // The content, whole. Valid as long as the message.
    span<const std::uint8_t> bytes() const noexcept
    {
        return packet_ ? span<const std::uint8_t>(packet_->data, packet_->dataLength) : span<const std::uint8_t>();
    }
    std::string_view text() const noexcept { return {reinterpret_cast<const char*>(bytes().data()), size()}; }
    std::size_t size() const noexcept { return packet_ ? packet_->dataLength : 0; }

private:
    friend struct detail::State;
    explicit Message(ENetPacket* p) noexcept : packet_(p) {}
    std::unique_ptr<ENetPacket, detail::Free> packet_;
};

// One connection of a Host. A small value: copy it, keep it, compare it. It does not keep the connection alive. When
// the connection is over (or the Host is gone) it stays over for good: functions give std::errc::not_connected and
// never touch a later connection, though ENet uses the same memory for it.
class Peer {
public:
    Peer() = default; // no connection

    // Different for every connection of one Host, also after they end: a key for your own data about it. 0: no connection.
    std::uint64_t id() const noexcept { return id_; }

    // Of the other side. Known also after the end.
    Address address() const { return detail::fromC(address_); }

    // Whether send() can be used: from the event Connected until a disconnect, or its first sign.
    bool connected() const noexcept;

    // Puts a copy of the message in the queue; service() or flush() sends it. So success does not mean that anybody
    // got it: see unconfirmed(). Nothing limits the queue but memory.
    // Errors: not_connected (not yet, or no longer), message_size (over Settings::maxMessageSize), invalid_argument
    // (channel not below channels()), not_enough_memory. The message is then not sent, not even in part.
    Result<void> send(Input message, Delivery how = Delivery::Reliable, std::size_t channel = 0) const;

    // Three ways to end. Nothing more is received from this peer, not even what has already come. The code goes to
    // the event Disconnected of the other side; ENet gives 0 there for a broken connection, so use another number.
    // All do nothing on a connection that is over.
    void disconnect(std::uint32_t code = 0) const;      // drops the messages not yet sent; Disconnected follows
    void disconnectLater(std::uint32_t code = 0) const; // first sends all of them; Disconnected follows
    void disconnectNow(std::uint32_t code = 0) const;   // like disconnect(), but over at once: no event. The other
                                                        // side is told once; if that is lost, it waits for its timeout

    // Like Settings::timeoutMin and timeoutMax. Errors: not_connected, invalid_argument.
    Result<void> setTimeout(Timeout min, Timeout max) const;

    // Errors of all that follow: not_connected.
    Result<std::size_t> channels() const;      // final once connected
    Result<Timeout> roundTripTime() const;     // the mean; 500 ms before the first answer
    Result<std::size_t> unconfirmed() const;   // Reliable messages the ENet of the other side has not confirmed yet
    Result<std::size_t> dropped() const;       // other messages that ENet decided not to send, for a slow connection

    friend bool operator==(const Peer& a, const Peer& b) noexcept
    {
        return a.id_ == b.id_ && !a.state_.owner_before(b.state_) && !b.state_.owner_before(a.state_);
    }
    friend bool operator!=(const Peer& a, const Peer& b) noexcept { return !(a == b); }

private:
    friend struct detail::State;
    Peer(std::weak_ptr<detail::State> s, std::size_t index, std::uint64_t id, ENetAddress a) noexcept
        : state_(std::move(s)), index_(index), id_(id), address_(a)
    {
    }
    std::shared_ptr<detail::State> live() const noexcept; // null when the connection is over
    void end(void (*how)(ENetPeer*, enet_uint32), std::uint32_t code) const;

    std::weak_ptr<detail::State> state_;
    std::size_t index_ = 0;
    std::uint64_t id_ = 0;
    ENetAddress address_{};
};

// A connection is ready, one that connect() began or a new one from outside.
struct Connected {
    Peer peer;
    std::uint32_t data; // what the other side gave to connect(); 0 if this side did
};

// A connection has ended, or could not be made. Comes once for every connection, except after disconnectNow().
struct Disconnected {
    Peer peer;                 // over: good for its id() and address()
    std::uint32_t code;        // from the other side; 0 when this side did it, or nothing was heard for too long
    std::size_t unconfirmed;   // Reliable messages that may not have arrived
    std::size_t dropped;       // the others that ENet has not sent; one cut into pieces may have been on its way
};

struct Received {
    Peer peer;
    std::uint8_t channel;
    Message data;
};

using Event = std::variant<Connected, Disconnected, Received>;

namespace detail {

// For each place in ENetHost::peers. The place is used again; id tells its connections apart, 0: none that the user
// knows. (ENet's connectID cannot: the other side chooses it, and it is 0 before the event of the end.)
struct Slot {
    std::uint64_t id = 0;
    std::size_t unconfirmed = 0;
    std::size_t dropped = 0;
};

inline bool validTimeouts(Timeout min, Timeout max) noexcept
{
    return min.count() > 0 && min <= max && max < std::chrono::hours(24); // ENet compares times modulo a day
}

// ENet's compressor reads a byte through a null pointer when there is an empty message among the buffers.
inline std::size_t ENET_CALLBACK compress(void* coder, const ENetBuffer* in, std::size_t count, std::size_t limit,
                                          enet_uint8* out, std::size_t outLimit) noexcept
{
    ENetBuffer full[ENET_BUFFER_MAXIMUM];
    const auto end = std::copy_if(in, in + count, full, [](const ENetBuffer& b) { return b.dataLength != 0; });
    return enet_range_coder_compress(coder, full, static_cast<std::size_t>(end - full), limit, out, outLimit);
}

// The insides of a Host, at an address that stays the same when the Host is moved.
struct State : std::enable_shared_from_this<State> {
    Library library; // first: everything else needs it
    std::vector<Slot> slots;
    std::deque<Event> pending; // to be given out before those that ENet has
    ENetHost* host = nullptr;
    std::uint64_t lastId = 0;
    Settings settings;
    bool accepts = false;

    State() = default;
    State(const State&) = delete;
    State& operator=(const State&) = delete;
    ~State()
    {
        if (!host)
            return;
        // C tells nobody: they would wait for their timeout, 30 s. One datagram each, without waiting for an answer.
        for (std::size_t i = 0; i < host->peerCount; ++i) {
            const auto state = host->peers[i].state;
            if (state == ENET_PEER_STATE_CONNECTED || state == ENET_PEER_STATE_DISCONNECT_LATER)
                enet_peer_disconnect(&host->peers[i], 0);
        }
        enet_host_flush(host);
        enet_host_destroy(host); // frees packets, which still use `slots`
    }

    Peer peer(std::size_t i) { return {weak_from_this(), i, slots[i].id, host->peers[i].address}; }

    void begin(std::size_t i)
    {
        slots[i] = Slot{++lastId, 0, 0};
        ENetPeer& p = host->peers[i];
        enet_peer_ping_interval(&p, static_cast<enet_uint32>(settings.pingInterval.count()));
        setTimeout(p, settings.timeoutMin, settings.timeoutMax);
    }

    static void setTimeout(ENetPeer& p, Timeout min, Timeout max) noexcept
    {
        enet_peer_timeout(&p, 0, static_cast<enet_uint32>(min.count()), static_cast<enet_uint32>(max.count()));
    }

    Disconnected end(std::size_t i, std::uint32_t code)
    {
        Disconnected d{peer(i), code, slots[i].unconfirmed, slots[i].dropped};
        slots[i].id = 0;
        return d;
    }

    // Nothing for a connection that the user does not know, or should not.
    std::optional<Event> translate(const ENetEvent& e)
    {
        const std::size_t i = e.peer->incomingPeerID; // its index, set once by enet_host_create
        if (e.type == ENET_EVENT_TYPE_RECEIVE) {
            Message data(e.packet);
            return Received{peer(i), e.channelID, std::move(data)};
        }
        if (e.type == ENET_EVENT_TYPE_DISCONNECT)
            return slots[i].id != 0 ? std::optional<Event>(end(i, e.data)) : std::nullopt;
        if (slots[i].id == 0) {
            if (!accepts) { // ENet lets strangers in also to a host created without an address
                enet_peer_disconnect_now(e.peer, 0);
                return std::nullopt;
            }
            begin(i);
        }
        return Connected{peer(i), e.data};
    }

    // Takes back what connectAndWait() has kept from a connection that the user ends now.
    void forget(std::uint64_t id, bool alsoConnected)
    {
        pending.erase(std::remove_if(pending.begin(), pending.end(),
                                     [&](const Event& e) {
                                         const auto* r = std::get_if<Received>(&e);
                                         const auto* c = std::get_if<Connected>(&e);
                                         return (r && r->peer.id() == id) || (alsoConnected && c && c->peer.id() == id);
                                     }),
                      pending.end());
    }

    // The bytes of messages from this peer that are not complete, or not given out yet.
    static std::size_t waiting(const ENetPeer& p) noexcept
    {
        std::size_t n = 0;
        const auto add = [&n](const ENetList& list) {
            for (const ENetListNode* c = enet_list_begin(&list); c != enet_list_end(&list); c = enet_list_next(c))
                n += reinterpret_cast<const ENetIncomingCommand*>(c)->packet->dataLength; // the node is its first member
        };
        add(p.dispatchedCommands);
        for (std::size_t i = 0; i < p.channelCount; ++i) {
            add(p.channels[i].incomingReliableCommands);
            add(p.channels[i].incomingUnreliableCommands);
        }
        return n;
    }

    // Two things that ENet leaves undone. For the moment when it has no events left and is going to use the network.
    void tidy()
    {
        for (std::size_t i = 0; i < slots.size(); ++i) {
            ENetPeer& p = host->peers[i];
            // It counts what waits, but not what it drops: unreliable messages that lost a piece or came too late. In
            // time they would fill the limit, and then it takes nothing more from this peer.
            if (p.totalWaitingData > host->maximumWaitingData / 2)
                p.totalWaitingData = waiting(p);
            // A hostile peer can bring it to a state where it waits for nothing and ends never: with a DISCONNECT that
            // cannot be confirmed, or a CONNECT confirmed but not answered.
            if (slots[i].id != 0 &&
                ((p.state == ENET_PEER_STATE_ACKNOWLEDGING_DISCONNECT && enet_list_empty(&p.acknowledgements)) ||
                 (p.state == ENET_PEER_STATE_CONNECTING && enet_list_empty(&p.sentReliableCommands) &&
                  enet_list_empty(&p.outgoingCommands)))) {
                const std::uint32_t code = p.eventData;
                enet_peer_reset(&p);
                pending.push_back(end(i, code));
            }
        }
    }

    std::optional<Event> takePending()
    {
        if (pending.empty())
            return std::nullopt;
        std::optional<Event> e(std::move(pending.front()));
        pending.pop_front();
        return e;
    }

    Address address() const
    {
        ENetAddress a{};
        enet_socket_get_address(host->socket, &a); // Windows: an error, and no change, before the first datagram
        return fromC(a);
    }

    Result<std::optional<Event>> service(Timeout timeout)
    {
        using Clock = std::chrono::steady_clock;
        timeout = (std::max<Timeout>)(timeout, Timeout(0));
        const auto start = Clock::now();
        for (;;) {
            if (enet_list_empty(&host->dispatchQueue))
                tidy();
            if (auto e = takePending())
                return e;
            const Timeout left = timeout - std::chrono::duration_cast<Timeout>(Clock::now() - start);
            // In small steps: during its own wait ENet sends nothing again, checks no timeouts and sends no pings. And
            // it takes a wait of over 49 days for one that has already ended.
            const Timeout step = std::clamp(left, Timeout(0), Timeout(20));
            ENetEvent raw;
            clearSocketError();
            const int r = enet_host_service(host, &raw, static_cast<enet_uint32>(step.count()));
            if (r < 0) {
                const std::error_code e = socketError();
#ifdef _WIN32 // a client that has sent nothing yet has no port to receive on; other systems just wait
                if (e == std::errc::invalid_argument && address().port == 0)
                    std::this_thread::sleep_for(step);
                else
#endif
                    return fail(e ? e : std::make_error_code(std::errc::io_error));
            }
            if (r > 0)
                if (auto e = translate(raw))
                    return e;
            if (left <= Timeout(0))
                return std::nullopt;
        }
    }

    Result<void> send(std::size_t i, Input data, Delivery how, std::size_t channel)
    {
        ENetPeer& p = host->peers[i];
        if (p.state != ENET_PEER_STATE_CONNECTED)
            return fail(std::errc::not_connected, p.state < ENET_PEER_STATE_CONNECTED
                                                      ? "not connected yet: wait for the event Connected"
                                                      : "the connection is being closed");
        if (channel >= p.channelCount)
            return fail(std::errc::invalid_argument, "the connection does not have this channel");
        if (data.size() > host->maximumPacketSize)
            return fail(std::errc::message_size, "the message is over Settings::maxMessageSize");
        const enet_uint32 flags = how == Delivery::Unreliable            ? 0
                                  : how == Delivery::Unsequenced         ? ENET_PACKET_FLAG_UNSEQUENCED
                                  : how == Delivery::UnreliableFragments ? ENET_PACKET_FLAG_UNRELIABLE_FRAGMENT
                                                                         : ENET_PACKET_FLAG_RELIABLE;
        std::unique_ptr<ENetPacket, Free> packet(enet_packet_create(data.data(), data.size(), flags));
        if (!packet || enet_peer_send(&p, static_cast<enet_uint8>(channel), packet.get()) < 0)
            return noMemory(); // the other reasons were checked above
        if (flags & ENET_PACKET_FLAG_RELIABLE)
            ++slots[i].unconfirmed;
        packet->userData = &slots[i]; // the packets of a connection are gone before its place is used again
        packet->freeCallback = [](ENetPacket* done) {
            auto& slot = *static_cast<Slot*>(done->userData);
            const bool sent = (done->flags & ENET_PACKET_FLAG_SENT) != 0; // Reliable: confirmed
            if (done->flags & ENET_PACKET_FLAG_RELIABLE)
                slot.unconfirmed -= sent;
            else
                slot.dropped += !sent;
        };
        packet.release(); // ENet's now
        return {};
    }
};

} // namespace detail

inline std::shared_ptr<detail::State> Peer::live() const noexcept
{
    auto s = state_.lock();
    return s && s->slots[index_].id == id_ ? s : nullptr;
}

inline bool Peer::connected() const noexcept
{
    const auto s = live();
    return s && s->host->peers[index_].state == ENET_PEER_STATE_CONNECTED;
}

namespace detail {
inline unexpected<Error> over() { return fail(std::errc::not_connected, "this connection is over"); }
} // namespace detail

inline Result<void> Peer::send(Input message, Delivery how, std::size_t channel) const
{
    const auto s = live();
    return s ? s->send(index_, message, how, channel) : detail::over();
}

inline void Peer::end(void (*how)(ENetPeer*, enet_uint32), std::uint32_t code) const
{
    const auto s = live();
    if (!s)
        return;
    ENetPeer& p = s->host->peers[index_];
    s->forget(id_, false);
    how(&p, code);
    if (p.state == ENET_PEER_STATE_DISCONNECTED) // it was still connecting: ENet forgets it without an event
        s->pending.push_back(s->end(index_, 0));
}

inline void Peer::disconnect(std::uint32_t code) const { end(enet_peer_disconnect, code); }
inline void Peer::disconnectLater(std::uint32_t code) const { end(enet_peer_disconnect_later, code); }

inline void Peer::disconnectNow(std::uint32_t code) const
{
    if (const auto s = live()) {
        s->forget(id_, true);
        enet_peer_disconnect_now(&s->host->peers[index_], code);
        s->slots[index_].id = 0;
    }
}

inline Result<void> Peer::setTimeout(Timeout min, Timeout max) const
{
    const auto s = live();
    if (!s)
        return detail::over();
    if (!detail::validTimeouts(min, max))
        return detail::fail(std::errc::invalid_argument, "the timeouts are not in 1 ms <= min <= max < 24 h");
    s->setTimeout(s->host->peers[index_], min, max);
    return {};
}

inline Result<std::size_t> Peer::channels() const
{
    const auto s = live();
    return s ? Result<std::size_t>(s->host->peers[index_].channelCount) : detail::over();
}

inline Result<Timeout> Peer::roundTripTime() const
{
    const auto s = live();
    return s ? Result<Timeout>(s->host->peers[index_].roundTripTime) : detail::over();
}

inline Result<std::size_t> Peer::unconfirmed() const
{
    const auto s = live();
    return s ? Result<std::size_t>(s->slots[index_].unconfirmed) : detail::over();
}

inline Result<std::size_t> Peer::dropped() const
{
    const auto s = live();
    return s ? Result<std::size_t>(s->slots[index_].dropped) : detail::over();
}

// A UDP port with its connections; move-only. Use it and its Peers from one thread at a time; two Hosts may be used
// from two threads. After a move from it functions give std::errc::invalid_argument, or nothing.
// The destructor tells the connected peers that this is the end, once and without waiting; what was not sent yet is
// lost. To lose nothing call disconnectLater() on each Peer, then service() until its Disconnected.
class Host {
public:
    Host(Host&&) noexcept = default; // no copies: they would share one ENetHost
    Host& operator=(Host&&) noexcept = default;

    // Accepts connections at the address, and can also connect to others.
    // Errors: invalid_argument (a setting out of its range, a bad address), address_not_available (not one of this
    // computer, or DNS does not know the name), address_in_use, or another from the system.
    static Result<Host> server(const Address& address, const Settings& settings = {}) { return create(&address, settings); }

    // Only connects to others; the system picks its port.
    static Result<Host> client(const Settings& settings = {}) { return create(nullptr, settings); }

    // Begins to connect and returns at once. Nothing is sent before the next service(), which later gives Connected, or
    // Disconnected if nobody answers in time (Settings::timeoutMax). `data` goes to the event Connected of the other side.
    // Errors: invalid_argument (port 0, a bad address), address_not_available (DNS does not know the name),
    // resource_unavailable_try_again (Settings::maxPeers connections already).
    Result<Peer> connect(const Address& to, std::uint32_t data = 0)
    {
        if (!state_)
            return detail::movedFrom();
        if (to.port == 0)
            return detail::fail(std::errc::invalid_argument, "cannot connect to port 0");
        const auto address = toC(to);
        if (!address)
            return unexpected<Error>(address.error());
        ENetHost& h = *state_->host;
        const ENetPeer* p = enet_host_connect(&h, &*address, state_->settings.channels, data);
        if (!p) {
            if (std::any_of(h.peers, h.peers + h.peerCount,
                            [](const ENetPeer& x) { return x.state == ENET_PEER_STATE_DISCONNECTED; }))
                return detail::noMemory();
            return detail::fail(std::errc::resource_unavailable_try_again,
                                "all Settings::maxPeers connections are in use");
        }
        state_->begin(p->incomingPeerID);
        return state_->peer(p->incomingPeerID);
    }

    // The same, but waits until the connection is ready. The events of other connections that come meanwhile are kept
    // for service(). Errors, besides those of connect() and service(): timed_out (nobody answered: nobody is there, or
    // it is full, or its settings `compress` and `checksum` differ), connection_aborted (refused, or timeoutMax
    // passed). The attempt is then given up, without an event.
    Result<Peer> connectAndWait(const Address& to, Timeout timeout, std::uint32_t data = 0)
    {
        auto peer = connect(to, data);
        if (!peer)
            return peer;
        const auto start = std::chrono::steady_clock::now();
        std::deque<Event> others;
        for (Result<Peer> result = detail::fail(std::errc::timed_out, "no answer from the other side");;) {
            const auto waited = std::chrono::duration_cast<Timeout>(std::chrono::steady_clock::now() - start);
            auto event = state_->service(timeout - (std::min<Timeout>)(waited, (std::max<Timeout>)(timeout, Timeout(0))));
            bool done = true;
            if (!event)
                result = unexpected<Error>(event.error());
            else if (!*event)
                ; // timed out
            else if (const auto* c = std::get_if<Connected>(&**event); c && c->peer == *peer)
                result = c->peer;
            else if (const auto* d = std::get_if<Disconnected>(&**event); d && d->peer == *peer)
                result = detail::fail(std::errc::connection_aborted, "the connection ended before it was ready");
            else {
                others.push_back(std::move(**event));
                done = waited >= timeout; // also when there is always something from them
            }
            if (!done)
                continue;
            if (!result)
                peer->disconnectNow();
            state_->pending.insert(state_->pending.begin(), std::make_move_iterator(others.begin()),
                                   std::make_move_iterator(others.end()));
            return result;
        }
    }

    // Sends what is queued, receives, and gives one event; nothing if none came within the time. It works during the
    // whole wait, unlike enet_host_service. Call it often, in one place, also when you expect nothing.
    // An error of the system (network_unreachable after connect(), for example) does not say which connection it
    // concerns. The Host works on: call it again, and a connection that is really broken ends with Disconnected.
    Result<std::optional<Event>> service(Timeout timeout = Timeout(0))
    {
        if (!state_)
            return detail::movedFrom();
        return state_->service(timeout);
    }

    // The next event that has already been received, without touching the network.
    std::optional<Event> checkEvents()
    {
        if (!state_)
            return std::nullopt;
        if (auto e = state_->takePending())
            return e;
        ENetEvent raw;
        while (enet_host_check_events(state_->host, &raw) > 0)
            if (auto e = state_->translate(raw))
                return e;
        return std::nullopt;
    }

    // Sends what is queued now, without waiting for the next service().
    void flush()
    {
        if (state_)
            enet_host_flush(state_->host);
    }

    // send() to every connected peer. Gives how many have it queued: those with too few channels are left out.
    // Errors: message_size, invalid_argument (no connection can have this channel), not_enough_memory (a part of
    // them has it queued).
    // shortcut: a copy of the message for each peer, share one when big messages go to many
    Result<std::size_t> broadcast(Input message, Delivery how = Delivery::Reliable, std::size_t channel = 0)
    {
        if (!state_)
            return detail::movedFrom();
        if (message.size() > state_->host->maximumPacketSize)
            return detail::fail(std::errc::message_size, "the message is over Settings::maxMessageSize");
        if (channel >= state_->settings.channels)
            return detail::fail(std::errc::invalid_argument, "the channel is not below Settings::channels");
        std::size_t n = 0;
        for (const Peer& p : peers())
            if (const auto sent = p.send(message, how, channel))
                ++n;
            else if (sent.error().code != std::errc::invalid_argument)
                return unexpected<Error>(sent.error());
        return n;
    }

    // The connected ones, those that send() can be used on.
    std::vector<Peer> peers() const
    {
        std::vector<Peer> all;
        for (std::size_t i = 0; state_ && i < state_->slots.size(); ++i)
            if (state_->slots[i].id != 0 && state_->host->peers[i].state == ENET_PEER_STATE_CONNECTED)
                all.push_back(state_->peer(i));
        return all;
    }

    // Of this side, with the port the system chose. A client has port 0 until it sends something.
    Address address() const { return state_ ? state_->address() : Address(); }

private:
    Host() = default;

    static Result<ENetAddress> toC(const Address& a)
    {
        // Checked here, because C stops at a NUL, and on Windows reads " 1.2.3.4" and "+1.2.3.4" as addresses.
        if (a.host.empty() || std::any_of(a.host.begin(), a.host.end(),
                                          [](char c) { return static_cast<unsigned char>(c) <= ' ' || c == '+'; }))
            return detail::fail(std::errc::invalid_argument, "not an IPv4 address or a name of a computer");
        ENetAddress c{};
        c.port = a.port;
        if (a.host.find_first_not_of("0123456789.") == std::string::npos) { // DNS would take "1.2" for 1.0.0.2
            if (enet_address_set_host_ip(&c, a.host.c_str()) != 0)
                return detail::fail(std::errc::invalid_argument, "not an IPv4 address");
        } else if (enet_address_set_host(&c, a.host.c_str()) != 0) {
            return detail::fail(std::errc::address_not_available, "no IPv4 address found for this name");
        }
        return c;
    }

    static Result<Host> create(const Address* address, const Settings& s)
    {
        const auto invalid = [](const char* why) { return detail::fail(std::errc::invalid_argument, why); };
        if (s.maxPeers < 1 || s.maxPeers > ENET_PROTOCOL_MAXIMUM_PEER_ID)
            return invalid("Settings::maxPeers is not in 1..4095");
        if (s.channels < 1 || s.channels > ENET_PROTOCOL_MAXIMUM_CHANNEL_COUNT)
            return invalid("Settings::channels is not in 1..255");
        if (s.maxMessageSize < 1 || s.maxMessageSize > ENET_HOST_DEFAULT_MAXIMUM_PACKET_SIZE)
            return invalid("Settings::maxMessageSize is not in 1 byte..32 MiB");
        if (s.incomingBandwidth > 2'000'000 || s.outgoingBandwidth > 2'000'000)
            return invalid("a bandwidth in Settings is over 2'000'000 bytes per second; 0 is no limit");
        if (!detail::validTimeouts(s.pingInterval, s.pingInterval))
            return invalid("Settings::pingInterval is not in 1 ms..24 h");
        if (!detail::validTimeouts(s.timeoutMin, s.timeoutMax))
            return invalid("the timeouts in Settings are not in 1 ms <= min <= max < 24 h");

        Host h;
        h.state_ = std::make_shared<detail::State>();
        detail::State& state = *h.state_;
        if (!state.library.ready)
            return detail::fail(std::errc::io_error, "Winsock did not start");
        state.settings = s;
        state.accepts = address != nullptr;
        state.slots.resize(s.maxPeers);
        ENetAddress c{};
        if (address) {
            const auto a = toC(*address);
            if (!a)
                return unexpected<Error>(a.error());
            c = *a;
        }
        detail::clearSocketError();
        // Without the address, because after a failed bind it closes the socket, and that clears the reason on Windows.
        state.host = enet_host_create(nullptr, s.maxPeers, s.channels, s.incomingBandwidth, s.outgoingBandwidth);
        if (!state.host || (address && enet_socket_bind(state.host->socket, &c) != 0)) {
            const std::error_code e = detail::socketError();
            return e ? detail::fail(e) : detail::noMemory();
        }
        state.host->maximumPacketSize = s.maxMessageSize;
        // Over maximumPacketSize, else a lost small message can never come in while a large one is being received
        // behind it, and the connection breaks.
        state.host->maximumWaitingData = s.maxMessageSize + (1u << 20);
        if (s.checksum)
            state.host->checksum = enet_crc32;
        if (s.compress) {
            ENetCompressor coder{};
            coder.context = enet_range_coder_create();
            if (!coder.context)
                return detail::noMemory();
            coder.compress = detail::compress;
            coder.decompress = enet_range_coder_decompress;
            coder.destroy = enet_range_coder_destroy;
            enet_host_compress(state.host, &coder);
        }
        return h;
    }

    std::shared_ptr<detail::State> state_;
};

}} // namespace enet::cxx23 or enet::cxx17
