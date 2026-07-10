/**
 * SimpleServer.hpp — Minimal HTTP/1.0 server for TSE
 *
 * Uses POSIX sockets (available on macOS) with bounded process concurrency.
 * Serves static files and dispatches API routes to handlers.
 */
#pragma once

#include <iostream>
#include <string>
#include <sstream>
#include <map>
#include <fstream>
#include <functional>
#include <vector>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <poll.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <csignal>

namespace tse {

// ── graceful-shutdown machinery ────────────────────────────────────
namespace {
    volatile sig_atomic_t g_shutdown = 0;

    void SignalHandler(int) { g_shutdown = 1; }
}

struct HttpRequest {
    std::string method;
    std::string path;
    std::string query_string;
    std::map<std::string, std::string> params;
};

struct HttpResponse {
    int status = 200;
    std::string content_type = "text/html; charset=utf-8";
    std::string body;

    std::string ToString() const {
        std::ostringstream oss;
        oss << "HTTP/1.0 " << status << " " << StatusText() << "\r\n";
        oss << "Content-Type: " << content_type << "\r\n";
        oss << "Content-Length: " << body.size() << "\r\n";
        if (status == 405) oss << "Allow: GET\r\n";
        oss << "Connection: close\r\n";
        oss << "\r\n";
        oss << body;
        return oss.str();
    }

private:
    const char* StatusText() const {
        if (status == 200) return "OK";
        if (status == 404) return "Not Found";
        if (status == 400) return "Bad Request";
        if (status == 405) return "Method Not Allowed";
        if (status == 408) return "Request Timeout";
        if (status == 414) return "URI Too Long";
        if (status == 500) return "Internal Server Error";
        if (status == 503) return "Service Unavailable";
        return "Unknown";
    }
};

using RouteHandler = std::function<void(const HttpRequest&, HttpResponse&)>;

class SimpleServer {
public:
    SimpleServer(uint16_t port, const std::string& web_root,
                 const std::string& bind_address = "127.0.0.1")
        : port_(port), web_root_(web_root), bind_address_(bind_address) {}

    void AddRoute(const std::string& prefix, RouteHandler handler) {
        routes_[prefix] = std::move(handler);
    }

    bool Run() {
        g_shutdown = 0;
        int sock = socket(AF_INET, SOCK_STREAM, 0);
        if (sock < 0) {
            std::cerr << "Failed to create socket\n";
            return false;
        }

        int opt = 1;
        setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        struct sockaddr_in addr{};
        addr.sin_family = AF_INET;
        if (inet_pton(AF_INET, bind_address_.c_str(), &addr.sin_addr) != 1) {
            std::cerr << "Invalid bind address: " << bind_address_ << "\n";
            close(sock);
            return false;
        }
        addr.sin_port = htons(port_);

        if (bind(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
            std::cerr << "Failed to bind to port " << port_ << "\n";
            close(sock);
            return false;
        }

        if (listen(sock, SOMAXCONN) < 0) {
            std::cerr << "Failed to listen\n";
            close(sock);
            return false;
        }

        // Register signal handlers for graceful shutdown.
        struct sigaction sa{};
        sa.sa_handler = SignalHandler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        sigaction(SIGTERM, &sa, nullptr);
        sigaction(SIGINT,  &sa, nullptr);
        signal(SIGPIPE, SIG_IGN);

        std::cout << "\n  TSE Server listening on http://" << bind_address_
                  << ":" << port_ << "/\n"
                  << "  Press Ctrl+C to stop.\n\n";

        long long req_count = 0;
        size_t active_children = 0;
        constexpr size_t max_children = 64;

        while (!g_shutdown) {
            while (waitpid(-1, nullptr, WNOHANG) > 0) {
                if (active_children > 0) active_children--;
            }

            struct pollfd listener {sock, POLLIN, 0};
            const int ready = poll(&listener, 1, 250);
            if (ready == 0) continue;
            if (ready < 0) {
                if (errno == EINTR) continue;
                std::cerr << "Failed while waiting for a connection\n";
                close(sock);
                return false;
            }

            struct sockaddr_in client_addr{};
            socklen_t client_len = sizeof(client_addr);
            int client = accept(sock, (struct sockaddr*)&client_addr, &client_len);
            if (client < 0) {
                if (g_shutdown) break;
                continue;
            }

            while (active_children >= max_children && !g_shutdown) {
                const pid_t finished = waitpid(-1, nullptr, 0);
                if (finished > 0) {
                    active_children--;
                } else if (finished < 0 && errno != EINTR) {
                    active_children = 0;
                    break;
                }
            }
            if (g_shutdown) {
                close(client);
                break;
            }

            // Fork a child to handle the request — simple per-request concurrency.
            pid_t pid = fork();
            if (pid == 0) {
                // Child: serve this request then exit.
                close(sock);
                HandleClient(client);
                close(client);
                _exit(0);
            }

            if (pid < 0) {
                // Resource pressure should degrade to serial handling instead
                // of silently dropping an accepted request.
                HandleClient(client);
            } else {
                active_children++;
            }

            // Parent: close client fd and continue accepting.
            close(client);
            req_count++;

        }

        std::cout << "\n  Shutting down gracefully...\n"
                  << "  Requests served: " << req_count << "\n";

        close(sock);
        while (active_children > 0) {
            const pid_t finished = waitpid(-1, nullptr, 0);
            if (finished > 0) {
                active_children--;
            } else if (finished < 0 && errno != EINTR) {
                break;
            }
        }
        return true;
    }

private:
    uint16_t port_;
    std::string web_root_;
    std::string bind_address_;
    std::map<std::string, RouteHandler> routes_;

    void HandleClient(int client) {
        HttpResponse res;
        std::string request_data;
        request_data.reserve(4096);

        struct timeval timeout {1, 0};
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        // Keep each blocking send short so SendAll can observe its absolute
        // deadline and graceful-shutdown requests promptly.
        struct timeval send_timeout {1, 0};
        setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &send_timeout, sizeof(send_timeout));

        char buf[4096];
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (request_data.find("\r\n\r\n") == std::string::npos &&
               request_data.find("\n\n") == std::string::npos) {
            if (g_shutdown) return;
            if (std::chrono::steady_clock::now() >= deadline) {
                res.status = 408;
                res.body = "Request Timeout";
                SendAll(client, res.ToString());
                return;
            }
            const ssize_t n = recv(client, buf, sizeof(buf), 0);
            if (n == 0) break;
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
                return;
            }
            request_data.append(buf, static_cast<size_t>(n));
            if (request_data.size() > 16384) {
                res.status = 414;
                res.body = "URI Too Long";
                SendAll(client, res.ToString());
                return;
            }
        }

        HttpRequest req = ParseRequest(request_data.data(), request_data.size());
        if (req.method.empty() || req.path.empty()) {
            res.status = 400;
            res.body = "Bad Request";
            SendAll(client, res.ToString());
            return;
        }
        if (req.method != "GET") {
            res.status = 405;
            res.body = "Method Not Allowed";
            SendAll(client, res.ToString());
            return;
        }

        // API endpoints are exact routes; a lookalike prefix must not dispatch.
        bool handled = false;
        for (const auto& [prefix, handler] : routes_) {
            if (req.path == prefix) {
                handler(req, res);
                handled = true;
                break;
            }
        }

        // Fall through to static file serving
        if (!handled) {
            ServeStaticFile(req.path, res);
        }

        std::string response = res.ToString();
        SendAll(client, response);
    }

    static bool SendAll(int client, const std::string& response) {
        constexpr auto send_budget = std::chrono::seconds(15);
        const auto deadline = std::chrono::steady_clock::now() + send_budget;
        size_t sent = 0;
        while (sent < response.size()) {
            if (g_shutdown || std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
#ifdef MSG_NOSIGNAL
            const ssize_t n = send(client, response.data() + sent,
                                   response.size() - sent, MSG_NOSIGNAL);
#else
            const ssize_t n = send(client, response.data() + sent,
                                   response.size() - sent, 0);
#endif
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
                return false;
            }
            if (n == 0) return false;
            sent += static_cast<size_t>(n);
        }
        return true;
    }

    HttpRequest ParseRequest(const char* raw, size_t len) {
        HttpRequest req;
        std::string data(raw, len);

        // Parse first line: GET /path?query HTTP/1.0
        size_t pos = data.find("\r\n");
        if (pos == std::string::npos) pos = data.find('\n');
        if (pos == std::string::npos) return req;
        std::string first_line = data.substr(0, pos);

        size_t sp1 = first_line.find(' ');
        size_t sp2 = first_line.rfind(' ');
        if (sp1 == std::string::npos || sp2 == std::string::npos || sp2 <= sp1 + 1)
            return req;
        if (first_line.compare(sp2 + 1, 5, "HTTP/") != 0) return req;

        req.method = first_line.substr(0, sp1);
        std::string full_path = first_line.substr(sp1 + 1, sp2 - sp1 - 1);
        if (full_path.empty() || full_path.front() != '/') return HttpRequest{};

        // Split path and query string
        size_t qpos = full_path.find('?');
        if (qpos != std::string::npos) {
            req.path = full_path.substr(0, qpos);
            req.query_string = full_path.substr(qpos + 1);
            ParseQueryString(req.query_string, req.params);
        } else {
            req.path = full_path;
        }

        // URL decode path
        req.path = UrlDecode(req.path);

        return req;
    }

    void ParseQueryString(const std::string& qs,
                          std::map<std::string, std::string>& params) {
        size_t pos = 0;
        while (pos < qs.size()) {
            size_t eq = qs.find('=', pos);
            size_t amp = qs.find('&', pos);
            if (amp == std::string::npos) amp = qs.size();
            if (eq != std::string::npos && eq < amp) {
                std::string key = qs.substr(pos, eq - pos);
                std::string val = qs.substr(eq + 1, amp - eq - 1);
                params[UrlDecode(key)] = UrlDecode(val);
            }
            pos = amp + 1;
        }
    }

    static std::string UrlDecode(const std::string& src) {
        std::string result;
        for (size_t i = 0; i < src.size(); i++) {
            if (src[i] == '%' && i + 2 < src.size()) {
                const auto hex = [](char c) -> int {
                    if (c >= '0' && c <= '9') return c - '0';
                    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                    return -1;
                };
                const int high = hex(src[i + 1]);
                const int low = hex(src[i + 2]);
                if (high >= 0 && low >= 0) {
                    result += static_cast<char>((high << 4) | low);
                    i += 2;
                } else {
                    result += src[i];
                }
            } else if (src[i] == '+') {
                result += ' ';
            } else {
                result += src[i];
            }
        }
        return result;
    }

    void ServeStaticFile(const std::string& path, HttpResponse& res) {
        // Prevent directory traversal
        if (path.find("..") != std::string::npos) {
            res.status = 404;
            res.body = "Not Found";
            return;
        }

        std::string file_path = web_root_ + path;
        if (path == "/") file_path = web_root_ + "/index.html";

        struct stat st{};
        if (stat(file_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
            res.status = 404;
            res.body = "Not Found";
            return;
        }

        std::ifstream ifs(file_path, std::ios::binary);
        if (!ifs) {
            res.status = 404;
            res.body = "Not Found";
            return;
        }

        std::ostringstream oss;
        oss << ifs.rdbuf();
        res.body = oss.str();

        // Set content type based on extension
        if (file_path.find(".css") != std::string::npos)
            res.content_type = "text/css; charset=utf-8";
        else if (file_path.find(".js") != std::string::npos)
            res.content_type = "application/javascript; charset=utf-8";
        else if (file_path.find(".html") != std::string::npos)
            res.content_type = "text/html; charset=utf-8";
        else if (file_path.find(".jpg") != std::string::npos)
            res.content_type = "image/jpeg";
        else if (file_path.find(".gif") != std::string::npos)
            res.content_type = "image/gif";
    }
};

} // namespace tse
