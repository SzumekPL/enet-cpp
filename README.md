<p align="center">
  <img width="470" src="docs/logo.svg" alt="enet-cpp: game networking for modern C++">
</p>

<p align="center">
  <img src="https://img.shields.io/badge/C%2B%2B-17%20%7C%2023-eab308?style=flat-square" alt="C++17 and C++23">
  <img src="https://img.shields.io/badge/ENet-1.3.18-22c55e?style=flat-square" alt="ENet 1.3.18">
  <img src="https://img.shields.io/badge/wrapper-one%20header-0ea5e9?style=flat-square" alt="the wrapper is one header">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-3fb950?style=flat-square" alt="MIT license"></a>
</p>

<p align="center">
  <a href="#-quick-start">Quick start</a> ·
  <a href="#-api">API</a> ·
  <a href="#-errors">Errors</a> ·
  <a href="#-differences-from-the-c-api">Differences from C</a>
</p>

<h1></h1>

<img align="right" width="50%" src="docs/typed.svg" alt="The same job: 27 lines in C, 9 with enet-cpp">

**The ENet you know, without the pain of C.**

A small C++17/C++23 wrapper for [ENet](https://github.com/lsalzman/enet) 1.3.18, the C library that sends messages over UDP: some reliable and in order, others fast, without waiting for lost ones. It was made for games.

- **Easy:** events are a `std::variant`, messages are `std::string` or bytes.
- **Safe:** hosts and messages free themselves, and an old handle never writes to a stranger.
- **Clear:** errors are values (`std::expected`), or exceptions with `enet::orThrow`.
- **Small:** one header, C++17 or C++23.

<br clear="right">

## 🚀 Quick start

### Step 1. Add it to your project

<details>
<summary><b>As a subfolder</b></summary>
<br>

```cmake
add_subdirectory(enet-cpp)
target_link_libraries(my_app PRIVATE enet_cpp::enet_cpp)
```

</details>

<details>
<summary><b>As an installed package</b></summary>
<br>

First `cmake --install build --prefix <folder>`, then:

```cmake
find_package(enet_cpp CONFIG REQUIRED) # with -DCMAKE_PREFIX_PATH=<folder>
target_link_libraries(my_app PRIVATE enet_cpp::enet_cpp)
```

The install puts the C headers, the library and the two C++17 headers in `enet_cpp` subfolders, so it does not overwrite the files of a system ENet. It links `ws2_32` and `winmm` on Windows itself.

</details>

### Step 2. Use it

```cpp
#include <enet.hpp>
#include <iostream>

int main()
{
    auto server = enet::orThrow(enet::Host::server({"127.0.0.1", 0})); // the system chooses the port
    auto client = enet::orThrow(enet::Host::client());
    auto peer = enet::orThrow(client.connect(server.address()));

    for (;;) {
        if (auto event = enet::orThrow(server.service(std::chrono::milliseconds(10))))
            if (auto* message = std::get_if<enet::Received>(&*event))
                enet::orThrow(message->peer.send("Hello, " + std::string(message->data.text()) + "!"));

        if (auto event = enet::orThrow(client.service(std::chrono::milliseconds(10)))) {
            if (std::get_if<enet::Connected>(&*event))
                enet::orThrow(peer.send("Anna"));
            else if (auto* message = std::get_if<enet::Received>(&*event)) {
                std::cout << message->data.text() << '\n'; // Hello, Anna!
                return 0;
            }
        }
    }
}
```

A server for many players:

```cpp
#include <enet.hpp>
#include <iostream>
#include <map>

int main()
{
    enet::Settings settings;
    settings.maxPeers = 100;
    settings.channels = 2; // 0: chat, 1: positions
    auto host = enet::orThrow(enet::Host::server({"0.0.0.0", 7777}, settings));
    std::map<std::uint64_t, std::string> players; // your own data, not a void* in the connection

    for (;;) {
        auto event = host.service(std::chrono::seconds(1));
        if (!event)
            std::cerr << event.error().message << '\n'; // a network error; the host goes on
        else if (!*event)
            continue; // a second without events
        else if (auto* c = std::get_if<enet::Connected>(&**event))
            players[c->peer.id()] = c->peer.address().host;
        else if (auto* d = std::get_if<enet::Disconnected>(&**event)) {
            std::cout << players[d->peer.id()] << " leaves, code " << d->code << std::endl;
            players.erase(d->peer.id());
        } else if (auto* r = std::get_if<enet::Received>(&**event)) {
            const auto how = r->channel == 0 ? enet::Delivery::Reliable : enet::Delivery::Unreliable;
            enet::orThrow(host.broadcast(r->data.bytes(), how, r->channel));
        }
    }
}
```

A client that waits for the connection and ends only when everything has arrived:

```cpp
#include <enet.hpp>
#include <iostream>

int main()
{
    auto client = enet::orThrow(enet::Host::client());
    auto server = client.connectAndWait({"127.0.0.1", 7777}, std::chrono::seconds(5));
    if (!server) {
        std::cerr << server.error().message << '\n'; // e.g. "no answer from the other side"
        return 1;
    }
    enet::orThrow(server->send("hello"));
    server->disconnectLater(1);
    while (auto event = enet::orThrow(client.service(enet::forever)))
        if (auto* end = std::get_if<enet::Disconnected>(&*event)) {
            std::cout << "not confirmed: " << end->unconfirmed << '\n'; // 0
            return 0;
        }
}
```

## 📖 API

| Call | What it does |
|---|---|
| `Host::server({"0.0.0.0", 7777}, settings = {})` | Accepts connections at this address. Port 0: the system chooses, `address()` tells you which. |
| `Host::client(settings = {})` | Only connects to others. |
| `host.connect({"host", port}, data = 0)` | Starts connecting and returns a `Peer` at once. The result is the event `Connected` or `Disconnected`. |
| `host.connectAndWait(address, timeout, data = 0)` | The same, but it waits for the result. Events of other connections wait for `service()`. |
| `host.service(timeout = 0ms)` | Sends, receives and returns one event or nothing. `enet::forever`: without a time limit. |
| `host.checkEvents()` | The next event from those already received, without touching the network. |
| `host.flush()` | Sends the queue at once, without waiting for `service()`. |
| `host.broadcast(data, how = Reliable, channel = 0)` | To everybody connected. Returns how many got it in their queue: a peer with too few channels is skipped. |
| `host.peers()`, `host.address()` | Those who are connected; the address and port of this side. |
| `peer.send(data, how = Reliable, channel = 0)` | Copies the data to the queue. `data` is a `std::string`, a literal, a `std::vector<std::uint8_t>`. |
| `peer.disconnect(code = 0)` | Ends: what was not sent is lost, then `Disconnected` comes. |
| `peer.disconnectLater(code = 0)` | First sends everything and waits for confirmations, then ends. |
| `peer.disconnectNow(code = 0)` | Ends at once, without an event. The other side gets one datagram. |
| `peer.connected()`, `peer.id()`, `peer.address()` | Can you send; a number that does not repeat in this host; the address of the other side. |
| `peer.channels()`, `peer.roundTripTime()` | The number of channels (the smaller of both sides), the average time there and back. |
| `peer.unconfirmed()`, `peer.dropped()` | How many reliable messages wait for a confirmation; how many others ENet decided not to send. |
| `peer.setTimeout(min, max)` | Like `timeoutMin` and `timeoutMax`, for one connection. |
| `enet::orThrow(result)` | Returns the value or throws `std::system_error` with the same code. |

| Event | Fields |
|---|---|
| `Connected` | `peer`, `data` (the number from `connect()` of the other side) |
| `Disconnected` | `peer`, `code`, `unconfirmed`, `dropped`. It comes once for each connection, except for `disconnectNow()`. |
| `Received` | `peer`, `channel`, `data` (the owner of the message: `text()`, `bytes()`, `size()`) |

| `enet::Delivery` | Message |
|---|---|
| `Reliable` | sent until it is confirmed; the next ones on this channel wait for it |
| `Unreliable` | sent once: it can get lost, a late one is skipped |
| `Unsequenced` | sent once: it can get lost or come in another order |
| `UnreliableFragments` | like `Unreliable`, also when it does not fit in one datagram |

ENet splits a message over about 1350 bytes into parts. Then it sends `Unreliable` and `Unsequenced` like `Reliable`.

| `enet::Settings` | What it sets |
|---|---|
| `maxPeers` | How many connections at one time, 1–4095, default 32. |
| `channels` | How many channels, 1–255, default 1. Channels do not wait for each other. |
| `maxMessageSize` | The biggest message, up to 32 MiB (the default, as in C). Set the same on both sides. |
| `incomingBandwidth`, `outgoingBandwidth` | Bytes per second, up to 2 000 000; 0 is without a limit. |
| `pingInterval` | How often to check a silent connection, default 500 ms. |
| `timeoutMin`, `timeoutMax` | After what time without a confirmation the connection ends, default 5–30 s. ENet checks this only when it sends again, so the end can come even two times later. |
| `compress`, `checksum` | Compression and CRC-32. They must be the same on both sides, or the sides do not hear each other. |

<details>
<summary><b>Good to know: the loop, handles, threads</b></summary>
<br>

- **Call `service()` all the time**, best in one loop. Outside it nothing is sent, received or ended. A program that is silent longer than the `timeoutMax` of the other side is disconnected.
- **A `Peer` is a small handle.** You can copy it and keep it. When the connection ends, `send()` returns `not_connected` and never goes to somebody who took the same place. Keep your own data in a map under `peer.id()`.
- **Threads.** A host and its connections belong to one thread at a time. Two hosts can work in two threads.
- **The destructor of a host** sends one "end" datagram to those who are connected and does not wait. Messages that were not sent are lost, and when this datagram gets lost, the other side waits for its time limit.

</details>

## 🚫 What ENet does not do

- **It does not encrypt and does not check who writes.** Everybody on the way can read and change messages. Everybody who knows the port of a server can connect. Do not send passwords like this.
- **It does not protect from flooding.** A stranger can take all `maxPeers` places, and on each of them up to 2 × `maxMessageSize` + 1 MiB of memory. On the internet set a small `maxMessageSize`.
- **Only IPv4.**
- **`send()` without an error means only "it is in the queue".** The queue has no limit: when the other side is too slow, `peer.unconfirmed()` grows.
- **`Reliable` is reliable only as long as the connection lives.** When it breaks, messages on the way are lost. `Disconnected::unconfirmed` gives their number. ENet on the other side confirms them, not the program that should read them.
- **`Unreliable` and `Unsequenced` can disappear without a trace.** `dropped()` counts only those that ENet itself did not send because the connection was too slow. Nobody counts those lost in the network.
- **After `disconnect…()` nothing more comes**, also what the other side managed to send and has confirmed.
- **No answer has no reason.** A full server, another `checksum` or nobody at this address look the same: the time runs out.
- **`code` equal to 0** is also a broken connection. To disconnect with an agreed meaning, use other numbers.

## 🚨 Errors

`result.error()` is `enet::Error { std::error_code code; std::string message; }`. ENet returns only -1 or `NULL`. Here behind a code there is always a system error or something that the wrapper checked:

| Code (`std::errc`) | When |
|---|---|
| `invalid_argument` | a setting out of range, a wrong address, port 0 in `connect()`, a channel that does not exist, a moved host |
| `not_connected` | not connected yet, already closing, or ended |
| `message_size` | a message bigger than `maxMessageSize` |
| `resource_unavailable_try_again` | `connect()`: all `maxPeers` places are taken |
| `address_in_use`, `address_not_available`, `permission_denied` | the port is in use; this is not an address of this computer or DNS does not know the name; no permission |
| `timed_out`, `connection_aborted` | `connectAndWait()`: nobody answered; the connection ended before it was ready |
| `network_unreachable` and others | `service()`: this is what the system answered. The host goes on, you can call it again. |
| `not_enough_memory` | ENet did not get memory (in C this ends the whole program) |

## 🔍 Differences from the C API

The test connects the wrapper with raw ENet in both directions, with each kind of sending, with compression and CRC, and compares messages, disconnect codes and refusals. Only this is different on purpose:

<details>
<summary><b>Show all 13 differences</b></summary>
<br>

- **An old pointer.** In C an `ENetPeer *` becomes the next connection after a disconnect, and `enet_peer_send` writes to a stranger.
- **Long waiting.** For the whole 5 s, `enet_host_service(host, &event, 5000)` sends nothing again, does not ping and does not notice a break until something comes. `service()` does this all the time.
- **The end of a host.** `enet_host_destroy` tells nobody, and the other side waits up to 30 s.
- **Interrupted connecting.** `disconnect()` while connecting also gives `Disconnected`. C silently forgets about it.
- **A client does not accept strangers.** In C it does, although the documentation says something else.
- **The memory of the program does not leak to the network.** In C somebody who sends parts that do not cover the whole message gives the program its own old memory in the middle. Here there are zeros.
- **An empty message with compression** crashes the program in C (reading from `NULL`). Here it works.
- **A small message lost just before the biggest allowed one** can no longer arrive in C, and the connection breaks. Here it arrives.
- **Lost parts do not block the connection.** C counts incomplete `UnreliableFragments` in the limit of waiting data and never takes them off. After enough losses it accepts nothing more from this side. Here the limit becomes free again.
- **Every connection has an end.** In C a harmful other side can bring it to a state in which it waits for nothing and never ends, and the place stays taken. Here `Disconnected` comes.
- **Wrong values are rejected.** C takes channel 256 as 0 and silently cuts the number of channels. Over 4 MB/s its bandwidth limit overflows and it loses `Unreliable`. On Windows it reads `" 1.2.3.4"` as an address.
- **A client before the first `connect()`** can call `service()`. In C on Windows this is an error.
- **The reason of a port in use.** C on Windows loses it: `WSAGetLastError()` already returns 0.

</details>

## 🔧 For developers

<details>
<summary><b>Build and test</b></summary>
<br>

You need CMake 3.24 or newer, a C++17 compiler (MSVC 2022, GCC, Clang) and Git. CMake downloads ENet (git, the release tag from the first `GIT_TAG` in `CMakeLists.txt`) and builds a static library. It also downloads two headers that replace missing types in C++17: [tl::expected](https://github.com/TartanLlama/expected) v1.3.1 and [span-lite](https://github.com/martinmoene/span-lite) v0.11.0. C++23 does not use them.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
```

```powershell
cmake --build build --config Release
```

```powershell
ctest --test-dir build -C Release --output-on-failure
```

One test from the program: `enet_test oldPeer`. The tests use only the address 127.0.0.1 and ports from the system.

**Windows:** ENet includes `<winsock2.h>`, and with it `<windows.h>`. `enet.hpp` can stand before `<windows.h>` or after it, also without `WIN32_LEAN_AND_MEAN`. It defines `NOMINMAX`. The host starts Winsock itself, you do not need to call `WSAStartup`.

</details>

<details>
<summary><b>CI</b></summary>
<br>

- **CI** (`.github/workflows/ci.yml`) builds the project and runs the tests on every push to `main` and every PR: GCC and Clang on Ubuntu, MSVC on Windows, in Debug and Release (C++23), GCC in C++17, and GCC with ASan and UBSan (leaks, double free, access outside a buffer, undefined behavior). After the tests it installs the package and builds `test/consumer` with `find_package`, like another project would.
- **Upstream** (`.github/workflows/upstream.yml`) checks every Monday if there is a newer ENet release tag. If yes, it updates the first `GIT_TAG`, builds, runs the tests and opens an issue `Upstream <tag>: tests passed/failed` with the result and a ready change for `CMakeLists.txt` (one issue for each release). You can also start it by hand (Actions → Upstream → Run workflow).

</details>

## 🚧 Limits

- Not supported: raw ENet sockets, your own allocators, your own compression and checksum, and catching datagrams.
- You cannot wake up `service()` in one thread from another one. Use a shorter time in place of `enet::forever`.
- A name in place of an address in `connect()` and `server()` waits for DNS, without a time limit.
- Outside Windows ENet measures time with the system clock. Moving it forward by more than `timeoutMax` can break connections.
- `broadcast()` makes a separate copy of the message for each receiver.
- The wrapper sets the ENet allocator for the whole program. Do not call `enet_initialize_with_callbacks` next to it.

## 📄 License

ENet uses the MIT license and is linked statically here. The wrapper itself uses the MIT license (file `LICENSE`). The two C++17 headers installed with the package have their own licenses: tl::expected CC0, span-lite Boost Software License 1.0.

---

🤖 AI model used: Claude Opus 5.6 eXtra
