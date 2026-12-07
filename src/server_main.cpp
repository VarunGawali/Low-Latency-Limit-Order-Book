// lob_server: the matching engine behind a TCP order-entry gateway.
//
//   lob_server [port] [--host 0.0.0.0] [--busy-poll]
//
// Two threads: the gateway (sockets + routing) on the main thread and the
// matching engine on its own thread, connected by two SPSC rings.
// Ctrl+C stops it cleanly.
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>

#include "lob/matching_engine.hpp"
#include "lob/net/gateway.hpp"

namespace {
std::atomic<bool> g_stop{false};
void on_signal(int) { g_stop.store(true); }
}  // namespace

int main(int argc, char** argv) {
    lob::net::GatewayConfig cfg;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--busy-poll") == 0) cfg.idle_poll_ms = 0;
        else if (std::strcmp(argv[i], "--host") == 0 && i + 1 < argc) cfg.host = argv[++i];
        else cfg.port = static_cast<std::uint16_t>(std::strtoul(argv[i], nullptr, 10));
    }

    lob::net::NetInit net;
    if (!net.ok()) {
        std::fprintf(stderr, "network init failed\n");
        return 1;
    }

    auto to_engine = std::make_unique<lob::net::TcpGateway::ToEngine>();
    auto from_engine = std::make_unique<lob::net::TcpGateway::FromEngine>();
    lob::net::TcpGateway gateway(*to_engine, *from_engine, cfg);
    if (!gateway.listen()) {
        std::fprintf(stderr, "could not listen on %s:%u\n", cfg.host, cfg.port);
        return 1;
    }

    auto engine = std::make_unique<lob::MatchingEngine>(lob::BookConfig{.max_orders = std::size_t{1} << 20});
    std::atomic<bool> engine_stop{false};
    std::thread engine_thread([&] { engine->run(*to_engine, *from_engine, engine_stop); });

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    std::printf("lob_server listening on %s:%u (%s). Ctrl+C to stop.\n", cfg.host, gateway.port(),
                cfg.idle_poll_ms == 0 ? "busy-poll" : "idle poll 1 ms");
    std::fflush(stdout);

    gateway.run(g_stop);

    engine_stop.store(true, std::memory_order_release);
    engine_thread.join();
    const auto& s = gateway.stats();
    std::printf("\nstopped: %llu sessions, %llu messages in, %llu exec reports, %llu fills, %llu orders processed\n",
                static_cast<unsigned long long>(s.sessions_accepted), static_cast<unsigned long long>(s.messages_in),
                static_cast<unsigned long long>(s.exec_reports_out), static_cast<unsigned long long>(s.fills_out),
                static_cast<unsigned long long>(engine->processed()));
    return 0;
}
