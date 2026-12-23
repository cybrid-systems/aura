#include "core/scale_constants.hh"
// http_health.cpp — Issue #677 minimal HTTP health/metrics server.

#include "core/runtime_config.hh"
#include "http_health.h"
#include "compiler/runtime_paths.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

import std;

namespace aura::serve::http {
namespace {

    std::thread g_server_thread;
    std::atomic<bool> g_stop{false};
    std::atomic<bool> g_default_ready{true};
    HealthConfig g_cfg{};

    std::string http_response(int code, const char* status, std::string_view body,
                              const char* content_type) {
        const std::string code_text = std::to_string(code);
        const std::string len_text = std::to_string(body.size());
        std::string out;
        out.reserve(::aura::scale::kFortyEight + code_text.size() +
                    std::char_traits<char>::length(status) +
                    std::char_traits<char>::length(content_type) + len_text.size() + body.size());
        out.append("HTTP/1.1 ");
        out.append(code_text);
        out.push_back(' ');
        out.append(status);
        out.append("\r\nContent-Type: ");
        out.append(content_type);
        out.append("\r\nContent-Length: ");
        out.append(len_text);
        out.append("\r\nConnection: close\r\n\r\n");
        out.append(body);
        return out;
    }

    // Issue #4828: bound every client socket operation so a slow or
    // silent peer cannot pin the health-server thread (and therefore
    // stop_health_server's join) forever.
    constexpr int kClientIoTimeoutMs = 3000;

    bool send_all(int fd, const char* data, std::size_t len) {
        std::size_t off = 0;
        while (off < len) {
            const auto n = ::send(fd, data + off, len - off, MSG_NOSIGNAL);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                return false;
            }
            if (n == 0)
                return false;
            off += static_cast<std::size_t>(n);
        }
        return true;
    }

    void handle_client(int fd) {
        timeval io_tv{};
        io_tv.tv_sec = kClientIoTimeoutMs / ::aura::scale::kThousand;
        io_tv.tv_usec = static_cast<suseconds_t>(kClientIoTimeoutMs % ::aura::scale::kThousand) *
                        ::aura::scale::kThousand;
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &io_tv, sizeof(io_tv));
        ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &io_tv, sizeof(io_tv));
        std::array<char, 2048> buf{};
        ssize_t n = -1;
        do {
            n = ::recv(fd, buf.data(), buf.size() - 1, 0);
        } while (n < 0 && errno == EINTR);
        if (n <= 0) {
            ::close(fd);
            return;
        }
        buf[static_cast<std::size_t>(n)] = '\0';
        const std::string_view req(buf.data());
        const auto line_end = req.find("\r\n");
        const std::string_view line =
            line_end == std::string_view::npos ? req : req.substr(0, line_end);
        const auto sp1 = line.find(' ');
        const auto sp2 = line.find(' ', sp1 == std::string_view::npos ? 0 : sp1 + 1);
        std::string_view path = "/";
        if (sp1 != std::string_view::npos && sp2 != std::string_view::npos && sp2 > sp1 + 1)
            path = line.substr(sp1 + 1, sp2 - sp1 - 1);

        std::string resp;
        if (path == "/healthz") {
            resp = http_response(::aura::scale::kTwoHundred, "OK", "ok\n", "text/plain");
        } else if (path == "/readyz") {
            const bool ready_flag = g_cfg.ready ? g_cfg.ready->load(std::memory_order_acquire)
                                                : g_default_ready.load(std::memory_order_acquire);
            const bool runtime_ok = g_cfg.runtime_resolved ? g_cfg.runtime_resolved() : true;
            if (ready_flag && runtime_ok)
                resp = http_response(::aura::scale::kTwoHundred, "OK", "ready\n", "text/plain");
            else
                resp = http_response(503, "Service Unavailable", "not ready\n", "text/plain");
        } else if (path == "/metrics") {
            std::string body =
                "# HELP aura_up Aura process is running.\n# TYPE aura_up gauge\naura_up 1\n";
            if (g_cfg.metrics_prometheus)
                body += g_cfg.metrics_prometheus();
            resp =
                http_response(::aura::scale::kTwoHundred, "OK", body, "text/plain; version=0.0.4");
        } else {
            resp = http_response(404, "Not Found", "not found\n", "text/plain");
        }
        (void)send_all(fd, resp.data(), resp.size());
        ::close(fd);
    }

    void server_loop(int port) {
        const int srv = ::socket(AF_INET, SOCK_STREAM, 0);
        if (srv < 0)
            return;
        int opt = 1;
        ::setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(static_cast<uint16_t>(port));
        if (::bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(srv);
            return;
        }
        if (::listen(srv, ::aura::scale::kBits16) != 0) {
            ::close(srv);
            return;
        }
        while (!g_stop.load(std::memory_order_acquire)) {
            fd_set fds;
            FD_ZERO(&fds);
            FD_SET(srv, &fds);
            timeval tv{.tv_sec = 1, .tv_usec = 0};
            const int r = ::select(srv + 1, &fds, nullptr, nullptr, &tv);
            if (r <= 0)
                continue;
            const int client = ::accept(srv, nullptr, nullptr);
            if (client >= 0)
                handle_client(client);
        }
        ::close(srv);
    }

} // namespace

bool runtime_c_resolved() {
    // Issue #906: canonical resolution (AURA_RUNTIME_DIR + relatives + install).
    const std::string path = aura::compiler::paths::resolve_runtime_c();
    return ::access(path.c_str(), R_OK) == 0;
}

int port_from_env() {
    if (const char* raw = ::aura::config::raw(::aura::config::Key::AURA_HTTP_PORT)) {
        char* end = nullptr;
        const long v = std::strtol(raw, &end, 10);
        if (end != raw && *end == '\0' && v > 0 && v < ::aura::scale::kSixtyFourK)
            return static_cast<int>(v);
    }
    return 0;
}

void start_health_server(int port, const HealthConfig& cfg) {
    if (port <= 0 || g_server_thread.joinable())
        return;
    g_cfg = cfg;
    g_stop.store(false, std::memory_order_release);
    g_server_thread = std::thread([port] { server_loop(port); });
}

void stop_health_server() {
    g_stop.store(true, std::memory_order_release);
    if (g_server_thread.joinable())
        g_server_thread.join();
}

} // namespace aura::serve::http