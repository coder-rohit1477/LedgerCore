#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>

#include "ledgercore/server/Api.h"

namespace ledgercore::server {

struct ServerOptions {
    // Loopback by default: the API has no authentication, so exposing it
    // beyond this machine is a deliberate choice (and belongs behind a
    // proxy that authenticates).
    std::string host = "127.0.0.1";
    int port = 8080;  // 0: any free port (see Server::bind)

    // Bounded everywhere, so load cannot exhaust memory or threads:
    // a fixed pool of worker threads, a bounded queue of accepted
    // connections waiting for one (beyond it, connections are refused),
    // a cap on request bodies (413 beyond it), and timeouts on slow
    // clients.
    std::size_t threads = 8;
    std::size_t maxQueuedConnections = 256;
    std::size_t maxBodyBytes = std::size_t{64} * 1024;
    std::chrono::seconds readTimeout{5};
    std::chrono::seconds writeTimeout{5};
    std::chrono::seconds keepAliveTimeout{5};

    // Receives one line per request ("POST /v1/entries 201 1.20ms"); may
    // be empty.
    std::function<void(const std::string&)> log;
};

// Serves an Api over HTTP/1.1 (cpp-httplib). Every response is JSON and
// marked Cache-Control: no-store; errors the HTTP layer itself produces
// (413, a malformed request line, ...) are JSON in the API's error shape.
class Server {
public:
    Server(const Api& api, ServerOptions options);
    ~Server();

    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;
    Server(Server&&) = delete;
    Server& operator=(Server&&) = delete;

    // Binds the listening socket and returns its port (the chosen one,
    // when options.port is 0). Throws std::runtime_error if it cannot.
    int bind();

    // Serves until stop(); call after bind(). Requests already being
    // handled when stop() is called are completed before run() returns.
    void run();

    // Safe from any thread, at any time, any number of times.
    void stop() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ledgercore::server
