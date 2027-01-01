#ifdef _WIN32
#include <windows.h> // without NOMINMAX or WIN32_LEAN_AND_MEAN on purpose: enet.hpp must live with its macros and winsock.h
#endif
#include <enet.hpp>

int main()
{
    auto server = enet::Host::server({"127.0.0.1", 0});
    auto client = enet::Host::client();
    if (!server || !client)
        return 1;
    const auto peer = client->connect(server->address());
    if (!peer)
        return 1;
    for (int i = 0; i < 2000; ++i) { // up to 20 s on a busy machine
        const auto here = client->service();
        if (!here || (*here && std::holds_alternative<enet::Connected>(**here) && !peer->send("ping")))
            return 1;
        const auto there = server->service(std::chrono::milliseconds(10));
        if (!there)
            return 1;
        if (*there)
            if (const auto* message = std::get_if<enet::Received>(&**there))
                return message->data.text() == "ping" ? 0 : 1;
    }
    return 1;
}
