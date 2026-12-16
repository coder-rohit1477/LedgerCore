#include "ledgercore/server/Server.h"

#include <chrono>
#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string>
#include <utility>

#include <httplib.h>

namespace ledgercore::server {

namespace {

const char* const kJson = "application/json";

std::string errorBody(const std::string& code, const std::string& message) {
    // Fixed text only, so no JSON escaping is needed.
    return R"({"error":{"code":")" + code + R"(","message":")" + message + R"("}})";
}

// The API's view of a request; httplib has already decoded the path and
// query and capped the body.
HttpRequest toApiRequest(const httplib::Request& request) {
    HttpRequest result;
    result.method = request.method;
    result.path = request.path;
    for (const auto& [name, value] : request.params) {
        result.query.emplace(name, value);  // the first of repeated names
    }
    if (request.has_header("Content-Type")) {
        result.contentType = request.get_header_value("Content-Type");
    }
    if (request.has_header("Idempotency-Key")) {
        result.idempotencyKey = request.get_header_value("Idempotency-Key");
    }
    result.body = request.body;
    return result;
}

} // namespace

struct Server::Impl {
    Impl(const Api& a, ServerOptions o) : api(a), options(std::move(o)) {}

    const Api& api;
    ServerOptions options;
    httplib::Server http;
};

Server::Server(const Api& api, ServerOptions options) : impl_(std::make_unique<Impl>(api, std::move(options))) {
    httplib::Server& http = impl_->http;
    const ServerOptions& o = impl_->options;

    const std::size_t threads = o.threads;
    const std::size_t queued = o.maxQueuedConnections;
    http.new_task_queue = [threads, queued] { return new httplib::ThreadPool(threads, threads, queued); };
    http.set_payload_max_length(o.maxBodyBytes);
    http.set_read_timeout(o.readTimeout);
    http.set_write_timeout(o.writeTimeout);
    http.set_keep_alive_timeout(o.keepAliveTimeout);

    // cpp-httplib's default is SO_REUSEPORT where it exists, which lets a
    // second process bind the same port and take a share of the
    // connections. Only rebinding after a restart (SO_REUSEADDR) is
    // wanted; on Windows SO_REUSEADDR itself would allow the takeover, so
    // the port is claimed exclusively instead.
    http.set_socket_options([](socket_t socket) {
#ifdef _WIN32
        httplib::set_socket_opt(socket, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1);
#else
        httplib::set_socket_opt(socket, SOL_SOCKET, SO_REUSEADDR, 1);
#endif
    });

    const Api& apiRef = impl_->api;
    const auto handler = [&apiRef](const httplib::Request& request, httplib::Response& response) {
        const HttpResponse result = apiRef.handle(toApiRequest(request));
        response.status = result.status;
        for (const auto& [name, value] : result.headers) {
            response.set_header(name, value);
        }
        response.set_header("Cache-Control", "no-store");
        response.set_content(result.body, kJson);
    };
    // Every path and method goes to the API, which owns 404 and 405.
    http.Get(".*", handler);
    http.Post(".*", handler);
    http.Put(".*", handler);
    http.Patch(".*", handler);
    http.Delete(".*", handler);
    http.Options(".*", handler);

    // Errors httplib produces itself, before or instead of the API: a
    // body over the limit (413), a malformed request (400), ... The API's
    // own error responses already have a body and are left alone.
    http.set_error_handler([](const httplib::Request&, httplib::Response& response) {
        if (!response.body.empty()) {
            return httplib::Server::HandlerResponse::Unhandled;
        }
        const std::string code = response.status == 413 ? "payload_too_large" : "invalid_request";
        const std::string message = response.status == 413 ? "the request body is too large"
                                                            : httplib::status_message(response.status);
        response.set_header("Cache-Control", "no-store");
        response.set_content(errorBody(code, message), kJson);
        return httplib::Server::HandlerResponse::Handled;
    });
    // Api::handle() does not throw for a request; this covers the rest
    // (an allocation failure while copying the request, say).
    http.set_exception_handler([](const httplib::Request&, httplib::Response& response, const std::exception_ptr&) {
        response.status = 500;
        response.set_header("Cache-Control", "no-store");
        response.set_content(errorBody("internal", "internal error"), kJson);
    });

    if (o.log) {
        const auto log = o.log;
        http.set_logger([log](const httplib::Request& request, const httplib::Response& response) {
            const auto elapsed = std::chrono::steady_clock::now() - request.start_time_;
            const double ms = std::chrono::duration<double, std::milli>(elapsed).count();
            char latency[32];
            std::snprintf(latency, sizeof latency, "%.2fms", ms);
            log(request.method + " " + request.path + " " + std::to_string(response.status) + " " + latency);
        });
    }
}

Server::~Server() {
    stop();
}

int Server::bind() {
    const ServerOptions& o = impl_->options;
    const int port = o.port == 0 ? impl_->http.bind_to_any_port(o.host)
                                 : (impl_->http.bind_to_port(o.host, o.port) ? o.port : -1);
    if (port < 0) {
        throw std::runtime_error("cannot listen on " + o.host + ":" + std::to_string(o.port));
    }
    return port;
}

void Server::run() {
    impl_->http.listen_after_bind();
}

void Server::stop() noexcept {
    impl_->http.stop();
}

} // namespace ledgercore::server
